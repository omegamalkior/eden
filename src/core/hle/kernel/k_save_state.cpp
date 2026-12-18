// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <system_error>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/assert.h"
#include "common/common_types.h"
#include "common/fiber.h"
#include "common/host_memory.h"
#include "common/logging.h"
#include "common/lz4_compression.h"
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/zstd_compression.h"
#include <zstd.h>
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/device_memory.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/board/nintendo/nx/k_system_control.h"
#include "core/hle/kernel/global_scheduler_context.h"
#include "core/hle/kernel/k_address_arbiter.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_code_memory.h"
#include "core/hle/kernel/k_condition_variable.h"
#include "core/hle/kernel/k_device_address_space.h"
#include "core/hle/kernel/k_dynamic_page_manager.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_event_info.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_hardware_timer_base.h"
#include "core/hle/kernel/k_light_session.h"
#include "core/hle/kernel/k_memory_block.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_object_name.h"
#include "core/hle/kernel/k_page_table_slab_heap.h"
#include "core/hle/kernel/k_port.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_save_state.h"
#include "core/savestate_hooks.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_session_request.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "core/hle/kernel/k_shared_memory_info.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_timer_task.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/gpu.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace Kernel {

namespace {

constexpr std::size_t ChunkSize = 1ULL << 20;
/// Worker limit for memory copies and decompression done while the game is paused.
constexpr unsigned PausedWorkers = 12;

/// Runs fn(i) for i in [0, count) on a few threads (memory copies and compression scale well).
/// max_workers: 6 for work that runs beside the game (file compression); more while it is paused.
template <typename F>
void ParallelForWithWorker(std::size_t count, F&& fn, unsigned max_workers) {
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned workers =
        max_workers <= 6 ? std::clamp<unsigned>(hw / 2, 1, 6)
                         : std::clamp<unsigned>(hw > 2 ? hw - 2 : 1, 1,
                                                (std::min)(max_workers, PausedWorkers));
    if (workers <= 1 || count < 64) {
        for (std::size_t i = 0; i < count; ++i) {
            fn(i, 0);
        }
        return;
    }
    std::atomic<std::size_t> next{0};
    std::atomic<bool> stopped{false};
    std::exception_ptr failure;
    const auto body = [&](unsigned worker) {
        try {
            while (!stopped.load(std::memory_order_relaxed)) {
                const std::size_t begin = next.fetch_add(32, std::memory_order_relaxed);
                if (begin >= count) {
                    return;
                }
                const std::size_t end = (std::min)(begin + 32, count);
                for (std::size_t i = begin; i < end; ++i) {
                    fn(i, worker);
                }
            }
        } catch (...) {
            // Only the first failing worker writes this slot. Joining all workers
            // makes it safe to read the exception on the caller's thread.
            if (!stopped.exchange(true, std::memory_order_relaxed)) {
                failure = std::current_exception();
            }
        }
    };
    // A thread pool is optional. Finish the queue on the threads we have if
    // the host cannot start another one, including during a RAM restore.
    std::array<std::thread, PausedWorkers - 1> threads;
    unsigned started = 0;
    for (; started + 1 < workers; ++started) {
        try {
            threads[started] = std::thread(body, started + 1);
        } catch (const std::exception&) {
            break;
        }
    }
    body(0);
    for (unsigned i = 0; i < started; ++i) {
        threads[i].join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}

template <typename F>
void ParallelFor(std::size_t count, F&& fn, unsigned max_workers = 6) {
    ParallelForWithWorker(
        count, [&](std::size_t i, unsigned) { fn(i); }, max_workers);
}

// A checkpoint can contain several GiB of mostly empty RAM. Keep dense blocks
// directly accessible and use an exact-sized, in-memory copy for sparse ones.
// Only disk reads populate this cache. Capture can still reuse every full-sized
// allocation, and never treats a packed allocation as a writable RAM block.
class FileChunkCache {
public:
    void Prepare(std::size_t count) {
        packed.resize(count);
        scratch = std::make_unique_for_overwrite<u8[]>(PausedWorkers * ChunkSize);
    }

    bool TryPack(std::size_t index, unsigned worker, const u8* bytes, u32 disk_size) {
        // The on-disk size is a cheap filter. Skip the extra work on noisy pages.
        if (disk_size > ChunkSize / 4) {
            return false;
        }
        const auto compressed = Common::Compression::CompressDataLZ4(bytes, ChunkSize);
        if (compressed.empty() || compressed.size() > ChunkSize / 3) {
            return false;
        }
        // Check the complete round trip before accepting a block. The LZ4 data
        // is local and immutable, and never comes directly from a state file.
        auto* const buffer = Scratch(worker);
        if (Common::Compression::DecompressDataLZ4(buffer, ChunkSize, compressed.data(),
                                                   compressed.size()) != static_cast<int>(ChunkSize) ||
            std::memcmp(buffer, bytes, ChunkSize) != 0) {
            return false;
        }
        // Moving the encoder output would retain its full compression bound.
        packed[index].assign(compressed.begin(), compressed.end());
        return true;
    }

    const u8* Read(std::size_t index, unsigned worker, const u8* raw) const {
        if (raw || packed.empty() || packed[index].empty()) {
            return raw;
        }
        // This is the exact decode verified above. No allocation or I/O is
        // allowed here, as the guest memory copy has already started.
        auto* const buffer = Scratch(worker);
        const auto& block = packed[index];
        [[maybe_unused]] const auto decoded = Common::Compression::DecompressDataLZ4(
            buffer, ChunkSize, block.data(), block.size());
        ASSERT(decoded == static_cast<int>(ChunkSize));
        return buffer;
    }

private:
    u8* Scratch(unsigned worker) const {
        return scratch.get() + worker * ChunkSize;
    }

    std::vector<std::vector<u8>> packed;
    std::unique_ptr<u8[]> scratch;
};

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Region {
    u8* addr{};
    std::vector<u8> data;
};

// A word inside a kernel object or host-side blob that holds a host pointer and therefore has
// to be re-pointed when the state is loaded by a different run of the emulator.
struct Fixup {
    u64 base;     // address of the object / blob in the run that saved the state
    u32 kind;     // 0 = kernel slab object, 1 = host-side blob
    u32 type;     // slab type id, or blob index
    u32 offset;   // offset of the word
    s32 range_id; // >= 0: known host range, -1: unknown host pointer, -2: program image
    u64 range_off;
};

struct SlabInfo {
    u32 type{};
    uintptr_t start{};
    std::size_t obj_size{};
    std::vector<uintptr_t> objects;
};

struct ThreadSnap {
    KThread* thread{};
    bool is_dummy{};
    std::shared_ptr<Common::Fiber> fiber;
    std::vector<u8> stack;
};

// Local metadata only. Never serialize machine-specific file identities.
struct SlotStamp {
    bool present{};
    u64 volume{}, index{}, bytes{}, written{}, changed{};
    bool operator==(const SlotStamp&) const = default;
};

bool ReadSlotStamp(const std::string& path, SlotStamp& out) {
    out = {};
#ifdef _WIN32
    const auto file = CreateFileW(std::filesystem::path(path).c_str(), FILE_READ_ATTRIBUTES | FILE_READ_DATA,
                                  FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    const bool ok = GetFileInformationByHandle(file, &info) &&
                    GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic));
    CloseHandle(file);
    if (!ok || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE |
                                         FILE_ATTRIBUTE_REPARSE_POINT))) {
        return false;
    }
    out.volume = info.dwVolumeSerialNumber;
    out.index = (u64(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    if (!out.index) {
        return false;
    }
    out.bytes = (u64(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    out.written = static_cast<u64>(basic.LastWriteTime.QuadPart);
    out.changed = static_cast<u64>(basic.ChangeTime.QuadPart);
#else
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return !ec;
    }
    out.bytes = std::filesystem::file_size(path, ec);
    if (ec) return false;
    out.written = static_cast<u64>(std::filesystem::last_write_time(path, ec).time_since_epoch().count());
    if (ec) return false;
#endif
    out.present = true;
    return true;
}

bool SlotUnchanged(const std::string& path, const SlotStamp& expected) {
    SlotStamp current;
    return ReadSlotStamp(path, current) && expected == current;
}

struct SlotReceipt {
    SlotStamp published{};
    std::atomic<bool> committed{false};
    bool matches(const std::string& path) const {
        // An in-flight or failed F5 remains recoverable from memory.
        return !committed.load(std::memory_order_acquire) || SlotUnchanged(path, published);
    }
};

struct Snapshot {
    // Process-local ownership bookkeeping. Never written to the checkpoint.
    std::unordered_set<KAutoObject*> pinned_objects;
    KProcess* app{};
    u64 process_id{};
    std::size_t mem_size{};
    std::vector<std::unique_ptr<u8[]>> chunks;
    FileChunkCache file_cache;
    std::vector<Region> regions;
    std::vector<ThreadSnap> threads;
    GlobalSchedulerContext::ThreadList thread_list;
    GlobalSchedulerContext::ThreadList woken_dummy_threads;
    std::vector<KAutoObject*> registered;
    std::vector<KAutoObject*> registered_in_use;
    std::vector<u64> layout;
    const void* maxwell{};
    std::vector<u8> maxwell_regs;
    std::vector<u8> maxwell_shadow;
    bool quiescent{};

    // Extra data used when the state is written to / read from a file.
    bool from_file{};
    std::vector<u32> region_list_index;
    u64 program_id{};
    u64 exe_id{};
    u64 dm_base{};
    u64 image_base{};
    u64 app_addr{};
    std::vector<std::pair<u64, u64>> slab_starts;
    std::vector<std::pair<u64, u64>> ranges;
    std::vector<Fixup> fixups;
    std::vector<u64> thread_list_raw;
    std::vector<u64> woken_raw;
    std::vector<u64> registered_raw;
    std::vector<u64> registered_in_use_raw;

    // Everything a load "from file" needs is held here too, so that loading the same state
    // again does not have to read and unpack the file again.
    bool cross_ready{};
    // A parsed file can be cached before the first restore succeeds.
    bool needs_graphics_rebuild{};
    std::vector<Core::SaveStateHooks::Blob> blobs;
    std::string file_path;
    std::shared_ptr<SlotReceipt> receipt;
};

std::mutex g_mutex;
std::unique_ptr<Snapshot> g_snapshot;
std::size_t g_last_adopted = 0;

// Serialize joining the old writer, choosing a snapshot, and starting the next writer.
// SaveToFile also calls Capture. The background writer never takes this lock.
std::recursive_mutex g_file_transaction;
std::thread g_file_writer;
std::string g_file_writer_error;
std::function<std::string(bool&)> g_retry_writer;
using WriteStatus = SaveStateAccess::FileWriteStatus;
std::atomic<WriteStatus> g_write_status{WriteStatus::Idle};

// Read-only view of a whole file. Memory-mapped on Windows; read into memory elsewhere (or if
// mapping fails).
struct FileView {
    const u8* data{};
    u64 size{};
    explicit FileView(const std::string& path) {
#ifdef _WIN32
        file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER length{};
            if (GetFileSizeEx(file, &length) && length.QuadPart > 0) {
                mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
                if (mapping != nullptr) {
                    data = static_cast<const u8*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
                    if (data != nullptr) {
                        size = static_cast<u64>(length.QuadPart);
                        return;
                    }
                }
            }
        }
        // No view was established. Release both handles before the fallback
        // allocates, since a failed constructor does not run ~FileView().
        CloseHandles();
#endif
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            return;
        }
        const auto end = in.tellg();
        if (end <= 0 || !in.seekg(0)) {
            return;
        }
        const auto length = static_cast<std::size_t>(end);
        fallback.resize(length);
        in.read(reinterpret_cast<char*>(fallback.data()), static_cast<std::streamsize>(length));
        if (in) {
            data = fallback.data();
            size = length;
        }
    }
    ~FileView() {
#ifdef _WIN32
        if (data != nullptr && fallback.empty()) {
            UnmapViewOfFile(data);
        }
        CloseHandles();
#endif
    }
    FileView(const FileView&) = delete;
    FileView& operator=(const FileView&) = delete;

private:
    std::vector<u8> fallback;
#ifdef _WIN32
    void CloseHandles() noexcept {
        if (mapping != nullptr) {
            CloseHandle(mapping);
            mapping = nullptr;
        }
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
            file = INVALID_HANDLE_VALUE;
        }
    }
    HANDLE file{INVALID_HANDLE_VALUE};
    HANDLE mapping{};
#endif
};

// Puts 'from' in the place of 'to' even while another program (a virus scanner, typically, for
// some seconds after the old file was read) still has 'to' open. Windows only; false if it
// did not work, and the caller then falls back to an ordinary rename.
bool ReplaceEvenIfOpen(const std::string& from, const std::string& to) {
#ifdef _WIN32
    std::error_code ec;
    const std::wstring target = std::filesystem::absolute(std::filesystem::path(to), ec).wstring();
    if (ec || target.empty()) {
        return false;
    }
    const HANDLE file =
        CreateFileW(std::filesystem::path(from).c_str(), DELETE | SYNCHRONIZE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    SCOPE_EXIT { CloseHandle(file); };
    // FILE_RENAME_INFO with the "Ex" flags: replace if it exists (1), POSIX semantics (2).
    const std::size_t name_bytes = target.size() * sizeof(wchar_t);
    std::vector<u8> buffer(sizeof(FILE_RENAME_INFO) + name_bytes + sizeof(wchar_t));
    auto* const info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    info->Flags = 0x1 | 0x2;
    info->RootDirectory = nullptr;
    info->FileNameLength = static_cast<DWORD>(name_bytes);
    std::memcpy(info->FileName, target.data(), name_bytes);
    const BOOL ok = SetFileInformationByHandle(file, static_cast<FILE_INFO_BY_HANDLE_CLASS>(22),
                                               info, static_cast<DWORD>(buffer.size()));
    return ok != 0;
#else
    (void)from;
    (void)to;
    return false;
#endif
}

std::atomic<s64> g_writer_wait_ms{0};

std::string JoinFileWriter() {
    if (g_file_writer.joinable()) {
        const s64 wait_start = NowMs();
        g_file_writer.join();
        g_writer_wait_ms.fetch_add(NowMs() - wait_start);
    }
    return g_file_writer_error;
}
bool g_rebuild_threads = false;
// Set while a state made in this run is loaded the way a state file is (see LoadFromFile).
bool g_force_cross = false;

bool IsZeroChunk(const u8* p, std::size_t n) {
    u64 first{};
    std::memcpy(&first, p, sizeof(u64));
    return first == 0 && std::memcmp(p, p + sizeof(u64), n - sizeof(u64)) == 0;
}

void AddRegion(std::vector<Region>& regions, void* addr, std::size_t size) {
    if (addr == nullptr || size == 0) {
        return;
    }
    Region r;
    r.addr = static_cast<u8*>(addr);
    r.data.resize(size);
    std::memcpy(r.data.data(), addr, size);
    regions.push_back(std::move(r));
}

struct MapRun {
    u64 v{};
    u64 size{};
    u64 phys{};
    u64 perm{};
};

std::vector<MapRun> DecodeRuns(const std::vector<u64>& in) {
    std::vector<MapRun> runs;
    runs.reserve(in.size() / 4);
    for (std::size_t i = 0; i + 4 <= in.size(); i += 4) {
        runs.push_back(MapRun{in[i], in[i + 1], in[i + 2], in[i + 3]});
    }
    return runs;
}

// Computes which ranges of `cur` must be unmapped and which ranges of `want` must be mapped
// to turn the current host mapping into the wanted one. Both inputs are sorted by address.
void DiffRuns(const std::vector<MapRun>& cur, const std::vector<MapRun>& want,
              std::vector<MapRun>& unmap_list, std::vector<MapRun>& map_list) {
    std::vector<u64> points;
    points.reserve((cur.size() + want.size()) * 2);
    for (const auto& r : cur) {
        points.push_back(r.v);
        points.push_back(r.v + r.size);
    }
    for (const auto& r : want) {
        points.push_back(r.v);
        points.push_back(r.v + r.size);
    }
    std::sort(points.begin(), points.end());
    points.erase(std::unique(points.begin(), points.end()), points.end());

    std::size_t ci = 0;
    std::size_t wi = 0;
    for (std::size_t k = 0; k + 1 < points.size(); ++k) {
        const u64 p = points[k];
        const u64 q = points[k + 1];
        while (ci < cur.size() && cur[ci].v + cur[ci].size <= p) {
            ++ci;
        }
        while (wi < want.size() && want[wi].v + want[wi].size <= p) {
            ++wi;
        }
        const MapRun* const c = (ci < cur.size() && cur[ci].v <= p) ? &cur[ci] : nullptr;
        const MapRun* const w = (wi < want.size() && want[wi].v <= p) ? &want[wi] : nullptr;
        if (c == nullptr && w == nullptr) {
            continue;
        }
        if (c != nullptr && w != nullptr && c->phys + (p - c->v) == w->phys + (p - w->v) &&
            c->perm == w->perm) {
            continue;
        }
        if (c != nullptr) {
            if (!unmap_list.empty() && unmap_list.back().v + unmap_list.back().size == p) {
                unmap_list.back().size += q - p;
            } else {
                unmap_list.push_back(MapRun{p, q - p, 0, 0});
            }
        }
        if (w != nullptr) {
            const u64 phys = w->phys + (p - w->v);
            if (!map_list.empty() && map_list.back().v + map_list.back().size == p &&
                map_list.back().phys + map_list.back().size == phys &&
                map_list.back().perm == w->perm) {
                map_list.back().size += q - p;
            } else {
                map_list.push_back(MapRun{p, q - p, phys, w->perm});
            }
        }
    }
}

struct PtrClassifier {
    uintptr_t dm_begin{};
    uintptr_t dm_end{};
    uintptr_t img_begin{};
    uintptr_t img_end{};
    std::unordered_map<uintptr_t, u8> page_cache;
    std::unordered_map<u64, u32> heap_targets;

    // 0 = not a pointer, 1 = guest RAM / kernel slab, 2 = program image, 3 = host heap, 4 = other
    u8 Classify(u64 value) {
        if (value >= dm_begin && value < dm_end) {
            return 1;
        }
        if (value >= img_begin && value < img_end) {
            return 2;
        }
        if (value < 0x10000ULL || value >= 0x00007FFFFFFF0000ULL) {
            return 0;
        }
#ifdef _WIN32
        const uintptr_t page = static_cast<uintptr_t>(value) & ~static_cast<uintptr_t>(0xFFF);
        if (const auto it = page_cache.find(page); it != page_cache.end()) {
            return it->second;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        u8 result = 0;
        if (VirtualQuery(reinterpret_cast<LPCVOID>(page), &mbi, sizeof(mbi)) != 0 &&
            mbi.State == MEM_COMMIT) {
            result = (mbi.Type == MEM_PRIVATE) ? 3 : 4;
        }
        page_cache.emplace(page, result);
        return result;
#else
        return 0;
#endif
    }
};

struct WordStats {
    u64 dm{};
    u64 img{};
    u64 heap{};
    u64 other{};
};

WordStats ScanWords(PtrClassifier& pc, const u8* data, std::size_t size) {
    WordStats st;
    for (std::size_t off = 0; off + sizeof(u64) <= size; off += sizeof(u64)) {
        u64 value{};
        std::memcpy(&value, data + off, sizeof(u64));
        switch (pc.Classify(value)) {
        case 1:
            ++st.dm;
            break;
        case 2:
            ++st.img;
            break;
        case 3:
            ++st.heap;
            ++pc.heap_targets[value];
            break;
        case 4:
            ++st.other;
            break;
        default:
            break;
        }
    }
    return st;
}

void InitClassifier(Core::System& system, PtrClassifier& pc) {
    const std::size_t mem_size = Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize();
    pc.dm_begin = reinterpret_cast<uintptr_t>(system.DeviceMemory().buffer.BackingBasePointer());
    pc.dm_end = pc.dm_begin + mem_size;
#ifdef _WIN32
    const auto* const image = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    pc.img_begin = reinterpret_cast<uintptr_t>(image);
    pc.img_end = pc.img_begin + nt->OptionalHeader.SizeOfImage;
#endif
}

u64 ExecutableId() {
#ifdef _WIN32
    const auto* const image = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    return (static_cast<u64>(nt->FileHeader.TimeDateStamp) << 32) |
           static_cast<u64>(nt->OptionalHeader.SizeOfImage);
#else
    return 0;
#endif
}

template <typename T>
void WritePod(std::ofstream& f, const T& value) {
    f.write(reinterpret_cast<const char*>(std::addressof(value)), sizeof(T));
}

template <typename T>
bool ReadPod(std::ifstream& f, T& value) {
    f.read(reinterpret_cast<char*>(std::addressof(value)), sizeof(T));
    return static_cast<bool>(f);
}

template <typename T>
void WriteVec(std::ofstream& f, const std::vector<T>& v) {
    const u64 n = v.size();
    WritePod(f, n);
    if (n != 0) {
        f.write(reinterpret_cast<const char*>(v.data()),
                static_cast<std::streamsize>(n * sizeof(T)));
    }
}

template <typename T>
bool ReadVec(std::ifstream& f, std::vector<T>& v, u64 max_count) {
    u64 n{};
    if (!ReadPod(f, n) || n > max_count) {
        return false;
    }
    v.resize(static_cast<std::size_t>(n));
    if (n != 0) {
        f.read(reinterpret_cast<char*>(v.data()), static_cast<std::streamsize>(n * sizeof(T)));
    }
    return static_cast<bool>(f);
}

std::string g_stage_times;
s64 g_stage_last_ms = 0;

// Crash diagnostics: appends a line to savestate_progress.txt next to the executable. Also keeps
// how long each stage took, for the status message.
void Mark(const char* stage) {
    {
        const s64 now = NowMs();
        if (std::strcmp(stage, "load: begin") == 0) {
            g_stage_times.clear();
        } else {
            g_stage_times += fmt::format(" {}", now - g_stage_last_ms);
        }
        g_stage_last_ms = now;
    }
#ifdef _WIN32
    wchar_t path[1024]{};
    const DWORD len = GetModuleFileNameW(nullptr, path, 1000);
    if (len == 0) {
        return;
    }
    std::wstring file(path, len);
    const auto slash = file.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return;
    }
    file = file.substr(0, slash + 1) + L"savestate_progress.txt";
    std::ofstream f(file.c_str(), std::ios::app);
    f << stage << "\n";
    f.flush();
#else
    (void)stage;
#endif
}

// Returns true if no game thread is inside a system call that cannot be re-issued later.
bool IsQuiescent(const std::vector<KThread*>& threads, const KProcess* app, std::string& why) {
    for (KThread* thread : threads) {
        if (thread->GetOwnerProcess() != app || thread->IsDummyThread()) {
            continue;
        }
        const auto& sp = thread->GetStackParameters();
        if (!sp.is_calling_svc) {
            continue;
        }
        const u8 svc = sp.current_svc_id;
        const ThreadState state = thread->GetState();
        if (state == ThreadState::Terminated) {
            continue;
        }
        if (state != ThreadState::Waiting) {
            why = fmt::format("busy: thread {} is running system call {:#x}", thread->GetThreadId(),
                              svc);
            return false;
        }
        if (svc == 0x20 || svc == 0x21 || svc == 0x22 || svc == 0x43 || svc == 0x44) {
            why = fmt::format("busy: thread {} is waiting on service request {:#x}",
                              thread->GetThreadId(), svc);
            return false;
        }
    }
    return true;
}

template <typename T>
std::vector<u8> RawBytes(const T& object) {
    std::vector<u8> out(sizeof(T));
    std::memcpy(out.data(), static_cast<const void*>(std::addressof(object)), sizeof(T));
    return out;
}

template <typename T>
void PutRawBytes(T& object, const std::vector<u8>& bytes) {
    if (bytes.size() == sizeof(T)) {
        std::memcpy(static_cast<void*>(std::addressof(object)), bytes.data(), sizeof(T));
    }
}

} // Anonymous namespace

void SaveStateAccess::EnumThreads(KernelCore& kernel, std::vector<KThread*>& out) {
    auto& heap = kernel.SlabHeap<KThread>();
    auto& base = static_cast<KSlabHeapBase<false>&>(heap);
    auto& heap_impl = static_cast<impl::KSlabHeapImpl&>(base);

    std::unordered_set<uintptr_t> free_slots;
    for (auto* node = heap_impl.m_head.load(); node != nullptr; node = node->next) {
        free_slots.insert(reinterpret_cast<uintptr_t>(node));
    }
    if (base.m_obj_size == 0) {
        return;
    }
    for (uintptr_t p = base.m_start; p + base.m_obj_size <= base.m_end; p += base.m_obj_size) {
        if (!free_slots.contains(p)) {
            out.push_back(reinterpret_cast<KThread*>(p));
        }
    }
}

void SaveStateAccess::BuildLayout(KProcess* process, std::vector<u64>& out) {
    // Emits the host mapping of the process as runs of four values:
    // virtual address, size, physical address, permission bits (1 = read, 2 = write).
    KPageTableBase& base = process->m_page_table.GetBasePageTable();
    const Common::PageTable& impl = base.m_impl;
    auto& manager = base.m_memory_block_manager;

    u64 run_v = 0;
    u64 run_size = 0;
    u64 run_phys = 0;
    u64 run_perm = 0;
    const auto flush = [&] {
        if (run_size != 0) {
            out.push_back(run_v);
            out.push_back(run_size);
            out.push_back(run_phys);
            out.push_back(run_perm);
        }
        run_size = 0;
    };

    for (auto it = manager.FindIterator(base.m_address_space_start); it != manager.end(); ++it) {
        const auto state = it->GetState();
        if (state == KMemoryState::Free || state == KMemoryState::Inaccessible) {
            continue;
        }
        const u64 start = static_cast<u64>(GetInteger(it->GetAddress()));
        const u64 end = static_cast<u64>(GetInteger(it->GetEndAddress()));
        const KMemoryPermission block_perm = it->GetPermission();
        u64 perm = 0;
        if (True(block_perm & KMemoryPermission::UserRead)) {
            perm |= 1;
        }
        if (True(block_perm & KMemoryPermission::UserWrite)) {
            perm |= 2;
        }
        for (u64 v = start; v < end; v += 0x1000) {
            const u64 addr = impl.entries[v >> 12].addr;
            if (addr == 0) {
                flush();
                continue;
            }
            const u64 phys = addr + v;
            if (run_size != 0 && run_v + run_size == v && run_phys + run_size == phys &&
                run_perm == perm) {
                run_size += 0x1000;
            } else {
                flush();
                run_v = v;
                run_size = 0x1000;
                run_phys = phys;
                run_perm = perm;
            }
        }
    }
    flush();
}

void SaveStateAccess::CollectRegions(KernelCore& kernel,
                                     std::vector<std::pair<void*, std::size_t>>& list) {
    kernel.CollectSaveStateRegions(list);

    auto& mm = kernel.MemoryManager();
    for (std::size_t i = 0; i < mm.m_num_managers; ++i) {
        auto& manager = mm.m_managers[i];
        list.emplace_back(static_cast<void*>(manager.m_heap.m_management_data.data()),
                          manager.m_heap.m_management_data.size() * sizeof(u64));
        list.emplace_back(static_cast<void*>(manager.m_page_reference_counts.data()),
                          manager.m_page_reference_counts.size() *
                              sizeof(manager.m_page_reference_counts[0]));
    }

    if (auto* dpm = kernel.SaveStateResourcePageManager(); dpm != nullptr) {
        list.emplace_back(static_cast<void*>(dpm->m_backing_memory.data()),
                          dpm->m_backing_memory.size());
    }
    if (auto* pth = kernel.SaveStatePageTableHeap(); pth != nullptr) {
        list.emplace_back(static_cast<void*>(pth->m_ref_counts.data()),
                          pth->m_ref_counts.size() * sizeof(pth->m_ref_counts[0]));
    }

    auto& gsc = kernel.GlobalSchedulerContext();
    list.emplace_back(static_cast<void*>(std::addressof(gsc.m_priority_queue)),
                      sizeof(gsc.m_priority_queue));
}

bool SaveStateAccess::Save(Core::System& system, std::string& message, bool require_quiescent) {
    return Capture(system, message, require_quiescent, [](Snapshot&) {});
}

template <typename Prepare>
bool SaveStateAccess::Capture(Core::System& system, std::string& message, bool require_quiescent,
                              Prepare&& prepare) try {
    std::scoped_lock transaction{g_file_transaction};
    Core::SaveStateHooks::TraceMark("SAVE");
    if (const auto failure = JoinFileWriter(); !failure.empty()) {
        message = "The previous checkpoint is still in memory. Retry it first. " + failure;
        return false;
    }
    g_retry_writer = {};
    std::scoped_lock lock{g_mutex};
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        message = "emulation is not paused";
        return false;
    }
    auto& kernel = system.Kernel();
    KProcess* const app = kernel.ApplicationProcess();
    if (app == nullptr) {
        message = "no application process";
        return false;
    }
    // A video (title screen background, movie cutscene) is decoded by game threads that do not
    // pick up again after a load: the game then freezes at the next screen change. Refuse, so a
    // good state is never replaced by one that cannot be used.
    if (system.GetNVDECActive()) {
        message = "not saved: a video is playing here (title screen or movie), and a state made "
                  "now would freeze the game after loading. Save again once you are in the game";
        return false;
    }

    // Give in-flight HLE service requests a moment to settle, and let the GPU thread finish
    // everything the game has queued (it reads commands straight from game memory).
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    if (!system.GPU().DrainForSaveState()) {
        message = "GPU work is still pending. Retry the save once it finishes";
        return false;
    }

    auto snap = std::make_unique<Snapshot>();
    snap->app = app;
    snap->process_id = app->GetProcessId();

    // Threads and their host fiber stacks.
    std::array<KThread*, Core::Hardware::NUM_CPU_CORES> current{};
    for (std::size_t i = 0; i < Core::Hardware::NUM_CPU_CORES; ++i) {
        current[i] = kernel.Scheduler(i).GetSchedulerCurrentThread();
    }
    std::vector<KThread*> threads;
    EnumThreads(kernel, threads);
    {
        std::string why;
        snap->quiescent = IsQuiescent(threads, app, why);
        if (!snap->quiescent && require_quiescent) {
            message = why;
            return false;
        }
    }
    // Do not retain handle references for a rejected busy capture.
    // Pin every object referenced by a handle table so it cannot be destroyed later.
    // Those references already keep the objects alive across consecutive captures.
    // A new session or a file restore has no local ownership information to inherit.
    const bool same_process = g_snapshot && !g_snapshot->from_file &&
                              g_snapshot->app == app && g_snapshot->process_id == snap->process_id;
    if (same_process) {
        snap->pinned_objects = g_snapshot->pinned_objects;
    }
    const std::vector<KProcess*> processes = kernel.SaveStateGetProcesses();
    std::vector<KAutoObject*> acquired;
    SCOPE_EXIT {
        for (auto* const opened : acquired) {
            opened->Close();
        }
    };
    std::size_t pinned = 0;
    for (KProcess* process : processes) {
        auto& table = process->m_handle_table;
        for (s32 i = 0; i < static_cast<s32>(table.m_table_size); ++i) {
            KAutoObject* const object = table.m_objects[i];
            if (object == nullptr) {
                continue;
            }
            ++pinned;
            if (!snap->pinned_objects.insert(object).second) {
                continue;
            }
            acquired.push_back(object);
            if (!object->Open()) {
                acquired.pop_back();
                message = "busy: a handle was released during capture";
                return false;
            }
        }
    }

    std::size_t stacks = 0;
    std::size_t stack_bytes = 0;
    for (KThread* thread : threads) {
        ThreadSnap ts;
        ts.thread = thread;
        ts.is_dummy = thread->IsDummyThread();
        ts.fiber = thread->m_host_context;
        const bool is_current = std::find(current.begin(), current.end(), thread) != current.end();
        if (ts.fiber && !is_current && !ts.is_dummy) {
            ts.fiber->SaveStackState(ts.stack);
            if (!ts.stack.empty()) {
                ++stacks;
                stack_bytes += ts.stack.size();
            }
        }
        snap->threads.push_back(std::move(ts));
    }

    // Host-side kernel state.
    {
        std::vector<std::pair<void*, std::size_t>> list;
        CollectRegions(kernel, list);
        for (std::size_t index = 0; index < list.size(); ++index) {
            const std::size_t before = snap->regions.size();
            AddRegion(snap->regions, list[index].first, list[index].second);
            if (snap->regions.size() != before) {
                snap->region_list_index.push_back(static_cast<u32>(index));
            }
        }
    }
    {
        auto& gsc = kernel.GlobalSchedulerContext();
        snap->thread_list = gsc.m_thread_list;
        snap->woken_dummy_threads = gsc.m_woken_dummy_threads;
    }
    kernel.SaveStateGetRegisteredObjects(snap->registered, snap->registered_in_use);
    BuildLayout(app, snap->layout);

    // GPU register state.
    {
        auto& maxwell = system.GPU().Maxwell3D();
        snap->maxwell = std::addressof(maxwell);
        snap->maxwell_regs = RawBytes(maxwell.regs);
        snap->maxwell_shadow = RawBytes(maxwell.shadow_state);
    }

    // Guest RAM (also holds the kernel slab objects).
    auto& device_memory = system.DeviceMemory();
    const std::size_t mem_size = Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize();
    const u8* const mem = device_memory.buffer.BackingBasePointer();
    snap->mem_size = mem_size;
    const std::size_t num_chunks = mem_size / ChunkSize;
    snap->chunks.resize(num_chunks);
    std::atomic<std::size_t> used_chunks_counter{0};
    const s64 copy_start = NowMs();
    // Do not overwrite the previous capture until all new allocations have
    // succeeded. Reuse its populated blocks without a second full-sized copy.
    Snapshot* const previous = g_snapshot.get();
    std::vector<u8> reuse(num_chunks);
    ParallelFor(
        num_chunks,
        [&](std::size_t i) {
            const u8* const bytes = mem + i * ChunkSize;
            if (IsZeroChunk(bytes, ChunkSize)) {
                return;
            }
            if (previous && i < previous->chunks.size() && previous->chunks[i]) {
                reuse[i] = 1;
            } else {
                snap->chunks[i] = std::make_unique_for_overwrite<u8[]>(ChunkSize);
                std::memcpy(snap->chunks[i].get(), bytes, ChunkSize);
            }
            used_chunks_counter.fetch_add(1, std::memory_order_relaxed);
        },
        PausedWorkers);
    const std::size_t used_chunks = used_chunks_counter.load();
    // Host metadata and the retry closure can allocate too. If either fails,
    // discard only the new pins and blocks. Leave the last snapshot intact.
    prepare(*snap);
    if (previous) {
        ParallelFor(
            num_chunks,
            [&](std::size_t i) noexcept {
                if (reuse[i]) {
                    snap->chunks[i] = std::move(previous->chunks[i]);
                    std::memcpy(snap->chunks[i].get(), mem + i * ChunkSize, ChunkSize);
                }
            },
            PausedWorkers);
    }
    acquired.clear();
    g_snapshot = std::move(snap);
    // Publication is now possible. A diagnostic allocation must not undo a capture.
    try {
        const auto& captured = *g_snapshot;
        const s64 copy_ms = NowMs() - copy_start;

        std::size_t region_bytes = 0;
        for (const auto& r : captured.regions) {
            region_bytes += r.data.size();
        }
        message = fmt::format("saved: {} MB RAM, {} threads ({} stacks, {} KB), {} KB kernel state, "
                              "{} pinned handles, {} mapping runs",
                              used_chunks, captured.threads.size(), stacks, stack_bytes / 1024,
                              region_bytes / 1024, pinned, captured.layout.size() / 4);
        message += fmt::format(", copy {} ms", copy_ms);
        LOG_INFO(Core, "SaveState: {}", message);
    } catch (const std::bad_alloc&) {
        message = "saved";
    }
    return true;
} catch (const std::bad_alloc&) {
    message = "Low memory";
    return false;
}

bool SaveStateAccess::Load(Core::System& system, std::string& message) {
    std::scoped_lock transaction{g_file_transaction};
    // No need to wait for the state file to be written: the writer and a load both only read
    // the captured state.
    std::scoped_lock lock{g_mutex};
    if (g_snapshot && g_snapshot->from_file) {
        message = "the state in memory came from a file; save a new one first";
        return false;
    }
    return LoadImpl(system, message);
}

bool SaveStateAccess::LoadImpl(Core::System& system, std::string& message) {
    Core::SaveStateHooks::TraceMark("LOAD");
    if (!g_snapshot) {
        message = "no save state in this session";
        return false;
    }
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        message = "emulation is not paused";
        return false;
    }
    Snapshot& snap = *g_snapshot;
    auto& kernel = system.Kernel();
    KProcess* const app = kernel.ApplicationProcess();
    const bool cross = snap.from_file || g_force_cross;
    if (app == nullptr) {
        message = "no game running";
        return false;
    }
    if (cross) {
        if (app->GetProgramId() != snap.program_id || reinterpret_cast<u64>(app) != snap.app_addr) {
            message = "the save state file belongs to a different game or layout";
            return false;
        }
        snap.app = app;
    } else if (app != snap.app || app->GetProcessId() != snap.process_id) {
        message = "save state belongs to a different game session";
        return false;
    }

    Mark("load: begin");
    g_last_adopted = 0;
    const s64 load_start_ms = NowMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    // The GPU thread reads commands straight from game memory; it has to be idle before that
    // memory is replaced.
    if (!system.GPU().DrainForSaveState()) {
        message = "GPU work is still pending. Retry the load once it finishes";
        return false;
    }

    // A thread that is still finishing a system call keeps running while the game is paused,
    // so nothing may be touched until every game thread has settled.
    {
        std::vector<KThread*> settle_threads;
        EnumThreads(kernel, settle_threads);
        std::string why;
        if (!IsQuiescent(settle_threads, app, why)) {
            message = why;
            return false;
        }
    }

    // Host mapping of the game's memory right now; compared with the saved one after restore.
    std::vector<u64> layout_now;
    BuildLayout(app, layout_now);

    // Thread rebuild mode: everything that belongs to Eden's own services is kept exactly as it
    // is now; only the game's own threads and objects come from the save state.
    const bool rebuild = g_rebuild_threads || cross;
    struct KeptWaiters {
        KSynchronizationObject* object{};
        std::vector<KSynchronizationObject::ThreadListNode*> nodes;
        uintptr_t parent{};
        int kind{};
        std::vector<u8> parent_bytes; // the containing object as it is right now
    };
    std::vector<KeptWaiters> kept_waiters;
    std::vector<std::pair<u8*, std::vector<u8>>> kept_threads;
    std::vector<std::pair<u8*, std::vector<u8>>> kept_processes;
    std::vector<u8> kept_timer;
    // kind: 0 = KEvent, 1 = KThread, 2 = KProcess, 3 = KSession, 4 = KPort. fn receives the
    // waitable object plus the slab object that contains it.
    const auto for_each_sync_object = [&kernel](const auto& fn) {
        std::vector<uintptr_t> objects;
        std::size_t obj_size = 0;
        uintptr_t start = 0;
        EnumSlab<KEvent>(kernel, objects, obj_size, start);
        for (const uintptr_t p : objects) {
            fn(static_cast<KSynchronizationObject*>(
                   std::addressof(reinterpret_cast<KEvent*>(p)->GetReadableEvent())),
               p, sizeof(KEvent), 0);
        }
        objects.clear();
        EnumSlab<KThread>(kernel, objects, obj_size, start);
        for (const uintptr_t p : objects) {
            fn(static_cast<KSynchronizationObject*>(reinterpret_cast<KThread*>(p)), p,
               sizeof(KThread), 1);
        }
        objects.clear();
        EnumSlab<KProcess>(kernel, objects, obj_size, start);
        for (const uintptr_t p : objects) {
            fn(static_cast<KSynchronizationObject*>(reinterpret_cast<KProcess*>(p)), p,
               sizeof(KProcess), 2);
        }
        objects.clear();
        EnumSlab<KSession>(kernel, objects, obj_size, start);
        for (const uintptr_t p : objects) {
            fn(static_cast<KSynchronizationObject*>(
                   std::addressof(reinterpret_cast<KSession*>(p)->GetServerSession())),
               p, sizeof(KSession), 3);
        }
        objects.clear();
        EnumSlab<KPort>(kernel, objects, obj_size, start);
        for (const uintptr_t p : objects) {
            fn(static_cast<KSynchronizationObject*>(
                   std::addressof(reinterpret_cast<KPort*>(p)->GetServerPort())),
               p, sizeof(KPort), 4);
        }
    };
    std::vector<KThread*> game_threads_to_replace;
    std::vector<std::shared_ptr<Common::Fiber>> retired_game_fibers;
    if (rebuild) {
        if (!snap.quiescent) {
            message = "this save state was taken while a game thread was mid system call";
            return false;
        }
        std::vector<KThread*> now;
        EnumThreads(kernel, now);
        {
            std::string why;
            if (!IsQuiescent(now, app, why)) {
                message = why;
                return false;
            }
        }
        // A late switch must reject the whole load before we detach any timers or fibers.
        for (std::size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
            const auto* current = kernel.Scheduler(core).GetSchedulerCurrentThread();
            if (current && current->GetOwnerProcess() == app && !current->IsDummyThread()) {
                message = "busy: a game thread is still scheduled";
                return false;
            }
        }
        game_threads_to_replace.reserve(now.size());
        retired_game_fibers.reserve(now.size());
        auto& timer = kernel.HardwareTimer();
        for (KThread* thread : now) {
            if (thread->GetOwnerProcess() == app && !thread->IsDummyThread()) {
                game_threads_to_replace.push_back(thread);
                KTimerTask* const task = thread;
                if (task->GetTime() > 0) {
                    static_cast<KHardwareTimerBase&>(timer).RemoveTaskFromTree(task);
                }
            } else {
                std::vector<u8> bytes(sizeof(KThread));
                std::memcpy(bytes.data(), static_cast<const void*>(thread), sizeof(KThread));
                kept_threads.emplace_back(reinterpret_cast<u8*>(thread), std::move(bytes));
            }
        }
        {
            std::vector<uintptr_t> processes;
            std::size_t obj_size = 0;
            uintptr_t start = 0;
            EnumSlab<KProcess>(kernel, processes, obj_size, start);
            for (const uintptr_t p : processes) {
                if (reinterpret_cast<KProcess*>(p) == app) {
                    continue;
                }
                std::vector<u8> bytes(sizeof(KProcess));
                std::memcpy(bytes.data(), reinterpret_cast<const void*>(p), sizeof(KProcess));
                kept_processes.emplace_back(reinterpret_cast<u8*>(p), std::move(bytes));
            }
        }
        kept_timer = RawBytes(timer);
        for_each_sync_object([&](KSynchronizationObject* object, uintptr_t parent,
                                 std::size_t parent_size, int kind) {
            KeptWaiters kept;
            kept.object = object;
            kept.parent = parent;
            kept.kind = kind;
            std::size_t guard = 0;
            for (auto* node = object->m_thread_list_head; node != nullptr && guard < 4096;
                 node = node->next, ++guard) {
                if (node->thread != nullptr &&
                    (node->thread->GetOwnerProcess() != app || node->thread->IsDummyThread())) {
                    kept.nodes.push_back(node);
                }
            }
            if (!kept.nodes.empty()) {
                kept.parent_bytes.resize(parent_size);
                std::memcpy(kept.parent_bytes.data(), reinterpret_cast<const void*>(parent),
                            parent_size);
                kept_waiters.push_back(std::move(kept));
            }
        });
    }

    Mark("load: stash");
    // Stash host-only state that must survive the restore.
    struct DummyStash {
        KThread* thread{};
        bool runnable{};
        std::vector<u8> mutex_bytes;
        std::vector<u8> cv_bytes;
    };
    std::vector<DummyStash> dummy_stash;
    {
        std::vector<KThread*> now;
        EnumThreads(kernel, now);
        const std::unordered_set<KThread*> now_set(now.begin(), now.end());
        for (const auto& ts : snap.threads) {
            // (A state read from a file has no thread records; one loaded the same way from
            // memory is treated alike.)
            if (cross || !ts.is_dummy || !now_set.contains(ts.thread) ||
                !ts.thread->IsDummyThread()) {
                continue;
            }
            DummyStash d;
            d.thread = ts.thread;
            d.runnable = ts.thread->m_dummy_thread_runnable;
            d.mutex_bytes = RawBytes(ts.thread->m_dummy_thread_mutex);
            d.cv_bytes = RawBytes(ts.thread->m_dummy_thread_cv);
            dummy_stash.push_back(std::move(d));
        }
    }
    struct ProcessStash {
        KProcess* process{};
        std::vector<u8> debug_refcounts;
        std::vector<u8> post_handlers;
    };
    std::vector<ProcessStash> process_stash;
    for (KProcess* process : kernel.SaveStateGetProcesses()) {
        ProcessStash p;
        p.process = process;
        p.debug_refcounts = RawBytes(process->m_debug_page_refcounts);
        process_stash.push_back(std::move(p));
    }

    // Loading a state made by another run: remember what this run's kernel objects and blobs
    // look like, so host pointers can be re-pointed afterwards.
    std::unordered_map<u64, std::vector<u8>> b_objects;
    std::vector<std::unordered_map<u32, u64>> consensus;
    std::vector<std::vector<u8>> b_regions;
    std::vector<std::pair<u64, u64>> ranges_now;
    PtrClassifier pc_now;
    if (cross) {
        InitClassifier(system, pc_now);
        BuildKnownRanges(kernel, ranges_now);
        std::vector<SlabInfo> slabs;
        EnumAllSlabs(kernel, static_cast<void*>(std::addressof(slabs)));
        u32 max_type = 0;
        for (const auto& slab : slabs) {
            max_type = (std::max)(max_type, slab.type);
        }
        consensus.resize(max_type + 1);
        for (const auto& slab : slabs) {
            bool first = true;
            auto& agreed = consensus[slab.type];
            for (const uintptr_t p : slab.objects) {
                std::vector<u8> bytes(slab.obj_size);
                std::memcpy(bytes.data(), reinterpret_cast<const void*>(p), slab.obj_size);
                std::unordered_map<u32, u64> mine;
                for (std::size_t off = 0; off + sizeof(u64) <= slab.obj_size; off += sizeof(u64)) {
                    u64 value{};
                    std::memcpy(&value, bytes.data() + off, sizeof(u64));
                    if (pc_now.Classify(value) == 3) {
                        mine.emplace(static_cast<u32>(off), value);
                    }
                }
                if (first) {
                    agreed = mine;
                    first = false;
                } else {
                    for (auto it = agreed.begin(); it != agreed.end();) {
                        const auto found = mine.find(it->first);
                        if (found == mine.end() || found->second != it->second) {
                            it = agreed.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
                b_objects.emplace(static_cast<u64>(p), std::move(bytes));
            }
        }
        b_regions.reserve(snap.regions.size());
        for (const auto& r : snap.regions) {
            b_regions.emplace_back(r.addr, r.addr + r.data.size());
        }
    }

    Mark("load: ram");
    // Restoring the thread storage overwrites its shared_ptr without releasing it.
    // Move live owners out before the first copy. Keep the parked stacks alive
    // until the scheduler and waiter lists have been rebuilt.
    for (KThread* thread : game_threads_to_replace) {
        retired_game_fibers.push_back(std::move(thread->m_host_context));
    }

    // The process is part of the guest RAM image, but the page table belongs to
    // this host session. Keep the same allocation that the active CPU cores use.
    auto& page_table = app->GetPageTable().GetImpl();
    auto live_table = std::move(page_table);
    const auto restore_table = [&]() noexcept {
        // The copied bytes do not own a buffer. Never free a saved host address.
        std::construct_at(std::addressof(page_table), std::move(live_table));
    };
    auto table_guard = SCOPE_GUARD { restore_table(); };

    // Guest RAM.
    auto& device_memory = system.DeviceMemory();
    u8* const mem = device_memory.buffer.BackingBasePointer();
    std::atomic<std::size_t> rewritten_counter{0};
    {
        const Snapshot* const sp = std::addressof(snap);
        ParallelForWithWorker(
            snap.chunks.size(),
            [sp, mem, &rewritten_counter](std::size_t i, unsigned worker) {
                u8* const p = mem + i * ChunkSize;
                const auto* const source = sp->file_cache.Read(i, worker, sp->chunks[i].get());
                if (source) {
                    if (std::memcmp(p, source, ChunkSize) != 0) {
                        std::memcpy(p, source, ChunkSize);
                        rewritten_counter.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (!IsZeroChunk(p, ChunkSize)) {
                    std::memset(p, 0, ChunkSize);
                    rewritten_counter.fetch_add(1, std::memory_order_relaxed);
                }
            },
            PausedWorkers);
    }
    const std::size_t rewritten = rewritten_counter.load();

    Mark("load: regions");
    // Host-side kernel state.
    for (const auto& r : snap.regions) {
        std::memcpy(r.addr, r.data.data(), r.data.size());
    }
    Mark("load: lists");
    std::size_t fixups_applied = 0;
    std::size_t fixups_dropped = 0;
    if (cross) {
        for (const Fixup& f : snap.fixups) {
            u64 value = 0;
            bool have = false;
            if (f.range_id == -2) {
                value = static_cast<u64>(pc_now.img_begin) + f.range_off;
                have = true;
            } else if (f.range_id >= 0 &&
                       static_cast<std::size_t>(f.range_id) < ranges_now.size()) {
                value = ranges_now[static_cast<std::size_t>(f.range_id)].first + f.range_off;
                have = true;
            }
            u8* target = nullptr;
            if (f.kind == 0) {
                target = reinterpret_cast<u8*>(static_cast<uintptr_t>(f.base)) + f.offset;
                if (!have) {
                    if (const auto it = b_objects.find(f.base);
                        it != b_objects.end() && f.offset + sizeof(u64) <= it->second.size()) {
                        u64 word{};
                        std::memcpy(&word, it->second.data() + f.offset, sizeof(u64));
                        if (pc_now.Classify(word) == 3) {
                            value = word;
                            have = true;
                        }
                    }
                }
                if (!have && f.type < consensus.size()) {
                    if (const auto it = consensus[f.type].find(f.offset);
                        it != consensus[f.type].end()) {
                        value = it->second;
                        have = true;
                    }
                }
            } else {
                for (std::size_t k = 0; k < snap.regions.size(); ++k) {
                    if (snap.region_list_index[k] != f.type) {
                        continue;
                    }
                    if (f.offset + sizeof(u64) > snap.regions[k].data.size()) {
                        break;
                    }
                    target = snap.regions[k].addr + f.offset;
                    if (!have) {
                        u64 word{};
                        std::memcpy(&word, b_regions[k].data() + f.offset, sizeof(u64));
                        if (pc_now.Classify(word) == 3) {
                            value = word;
                            have = true;
                        }
                    }
                    break;
                }
            }
            if (target == nullptr) {
                continue;
            }
            if (have) {
                ++fixups_applied;
            } else {
                value = 0;
                ++fixups_dropped;
            }
            std::memcpy(target, &value, sizeof(u64));
        }
    }

    // Restore before any remap, including when the guest layout did not change.
    restore_table();
    table_guard.Cancel();

    {
        auto& gsc = kernel.GlobalSchedulerContext();
        if (cross) {
            gsc.m_thread_list.clear();
            for (const u64 t : snap.thread_list_raw) {
                gsc.m_thread_list.push_back(reinterpret_cast<KThread*>(static_cast<uintptr_t>(t)));
            }
            gsc.m_woken_dummy_threads.clear();
        } else {
            gsc.m_thread_list = snap.thread_list;
            gsc.m_woken_dummy_threads = snap.woken_dummy_threads;
        }
    }
    if (cross) {
        std::vector<KAutoObject*> registered;
        std::vector<KAutoObject*> registered_in_use;
        for (const u64 o : snap.registered_raw) {
            registered.push_back(reinterpret_cast<KAutoObject*>(static_cast<uintptr_t>(o)));
        }
        for (const u64 o : snap.registered_in_use_raw) {
            registered_in_use.push_back(reinterpret_cast<KAutoObject*>(static_cast<uintptr_t>(o)));
        }
        kernel.SaveStateSetRegisteredObjects(registered, registered_in_use);
    } else {
        kernel.SaveStateSetRegisteredObjects(snap.registered, snap.registered_in_use);
    }

    Mark("load: remap");
    // Rebuild the host mappings of the game's memory if its layout changed since the save.
    std::size_t unmapped_runs = 0;
    std::size_t mapped_runs = 0;
    if (layout_now != snap.layout) {
        std::vector<MapRun> unmap_list;
        std::vector<MapRun> map_list;
        DiffRuns(DecodeRuns(layout_now), DecodeRuns(snap.layout), unmap_list, map_list);
        KPageTableBase& base = app->m_page_table.GetBasePageTable();
        Core::Memory::Memory& memory = *base.m_memory;
        for (const MapRun& run : unmap_list) {
            memory.UnmapRegion(base.m_impl, Common::ProcessAddress(run.v), run.size, false);
        }
        for (const MapRun& run : map_list) {
            Common::MemoryPermission perms{};
            if ((run.perm & 1) != 0) {
                perms |= Common::MemoryPermission::Read;
            }
            if ((run.perm & 2) != 0) {
                perms |= Common::MemoryPermission::Write;
            }
            memory.MapMemoryRegion(base.m_impl, Common::ProcessAddress(run.v), run.size,
                                   Common::PhysicalAddress(run.phys), perms, false);
        }
        unmapped_runs = unmap_list.size();
        mapped_runs = map_list.size();
    }
    if (unmapped_runs != 0 || mapped_runs != 0) {
        Core::SaveStateHooks::g_rebuild_graphics.store(true);
    }
    if (cross || unmapped_runs != 0 || mapped_runs != 0) {
        // The recompiled code cache may describe a different memory layout.
        for (std::size_t i = 0; i < Core::Hardware::NUM_CPU_CORES; ++i) {
            if (auto* const arm = app->GetArmInterface(i); arm != nullptr) {
                arm->ClearInstructionCache();
            }
        }
    }

    Mark("load: fixups");
    // Fix up host-only members that were overwritten with stale bytes.
    for (const auto& p : process_stash) {
        PutRawBytes(p.process->m_debug_page_refcounts, p.debug_refcounts);
    }
    for (const auto& d : dummy_stash) {
        d.thread->m_dummy_thread_runnable = d.runnable;
        PutRawBytes(d.thread->m_dummy_thread_mutex, d.mutex_bytes);
        PutRawBytes(d.thread->m_dummy_thread_cv, d.cv_bytes);
    }
    std::size_t stacks = 0;
    std::size_t stack_failures = 0;
    std::size_t rebuilt_threads = 0;
    std::size_t rewound_calls = 0;
    std::size_t phantom_retired = 0;
    std::size_t phantom_runnable = 0;
    std::size_t threads_relisted = 0;
    if (!rebuild) {
        for (const auto& ts : snap.threads) {
            KThread* const thread = ts.thread;
            new (static_cast<void*>(std::addressof(thread->m_wait_objects_for_debugging)))
                std::vector<KSynchronizationObject*>();
            new (static_cast<void*>(std::addressof(thread->m_host_context)))
                std::shared_ptr<Common::Fiber>(ts.fiber);
            if (ts.fiber && !ts.stack.empty()) {
                if (ts.fiber->LoadStackState(ts.stack)) {
                    ++stacks;
                } else {
                    ++stack_failures;
                }
            }
        }

        // Re-arm the kernel timer for the restored wait deadlines.
        auto& timer = kernel.HardwareTimer();
        const s64 wakeup = timer.m_wakeup_time;
        if (wakeup != (std::numeric_limits<s64>::max)()) {
            timer.EnableInterrupt(wakeup);
        } else {
            timer.DisableInterrupt();
        }
    } else {
        // Which thread and process slots exist in the restored state?
        std::vector<KThread*> restored_threads;
        EnumThreads(kernel, restored_threads);
        const std::unordered_set<KThread*> restored_thread_set(restored_threads.begin(),
                                                               restored_threads.end());
        std::unordered_set<uintptr_t> restored_process_set;
        {
            std::vector<uintptr_t> processes;
            std::size_t obj_size = 0;
            uintptr_t start = 0;
            EnumSlab<KProcess>(kernel, processes, obj_size, start);
            restored_process_set.insert(processes.begin(), processes.end());
        }

        // Service-side threads, processes and the timer stay exactly as they were just now.
        // Their link into the kernel's object registry is the exception: the registry itself
        // comes from the save state, so that link has to stay as the save state has it.
        using RegistryHook = boost::intrusive::set_base_hook<>;
        const auto put_back = [](u8* addr, const std::vector<u8>& bytes,
                                 KAutoObjectWithList* list_object) {
            auto* const hook = static_cast<RegistryHook*>(list_object);
            u8 saved_hook[sizeof(RegistryHook)];
            std::memcpy(saved_hook, static_cast<const void*>(hook), sizeof(RegistryHook));
            std::memcpy(addr, bytes.data(), bytes.size());
            std::memcpy(static_cast<void*>(hook), saved_hook, sizeof(RegistryHook));
        };
        for (const auto& [addr, bytes] : kept_threads) {
            if (restored_thread_set.contains(reinterpret_cast<KThread*>(addr))) {
                put_back(addr, bytes,
                         static_cast<KAutoObjectWithList*>(reinterpret_cast<KThread*>(addr)));
            }
        }
        for (const auto& [addr, bytes] : kept_processes) {
            if (restored_process_set.contains(reinterpret_cast<uintptr_t>(addr))) {
                put_back(addr, bytes,
                         static_cast<KAutoObjectWithList*>(reinterpret_cast<KProcess*>(addr)));
            }
        }
        auto& timer = kernel.HardwareTimer();
        PutRawBytes(timer, kept_timer);

        // Objects Eden's own services are waiting on right now but which the save state does not
        // have (a session or event created after the state was made, or by a different run):
        // the services still hold them, so they stay alive exactly as they are instead of their
        // memory being handed out again.
        std::size_t adopted = 0;
        {
            const auto adopt = [&kernel](int kind, uintptr_t parent) {
                switch (kind) {
                case 0:
                    return AdoptSlot<KEvent>(kernel, parent);
                case 1:
                    return AdoptSlot<KThread>(kernel, parent);
                case 2:
                    return AdoptSlot<KProcess>(kernel, parent);
                case 3:
                    return AdoptSlot<KSession>(kernel, parent);
                case 4:
                    return AdoptSlot<KPort>(kernel, parent);
                default:
                    return false;
                }
            };
            for (const auto& [addr, bytes] : kept_threads) {
                if (!restored_thread_set.contains(reinterpret_cast<KThread*>(addr)) &&
                    adopt(1, reinterpret_cast<uintptr_t>(addr))) {
                    std::memcpy(addr, bytes.data(), bytes.size());
                    kernel.GlobalSchedulerContext().m_thread_list.push_back(
                        reinterpret_cast<KThread*>(addr));
                    ++adopted;
                }
            }
            for (const auto& [addr, bytes] : kept_processes) {
                if (!restored_process_set.contains(reinterpret_cast<uintptr_t>(addr)) &&
                    adopt(2, reinterpret_cast<uintptr_t>(addr))) {
                    std::memcpy(addr, bytes.data(), bytes.size());
                    ++adopted;
                }
            }
            for (const auto& kept : kept_waiters) {
                if (kept.kind == 1 || kept.kind == 2) {
                    continue;
                }
                if (adopt(kept.kind, kept.parent)) {
                    std::memcpy(reinterpret_cast<void*>(kept.parent), kept.parent_bytes.data(),
                                kept.parent_bytes.size());
                    ++adopted;
                }
            }
        }
        g_last_adopted = adopted;

        // Waiter lists: keep only the service-side waiters; game threads will wait again.
        for_each_sync_object([&](KSynchronizationObject* object, uintptr_t, std::size_t, int) {
            const KeptWaiters* found = nullptr;
            for (const auto& kept : kept_waiters) {
                if (kept.object == object) {
                    found = std::addressof(kept);
                    break;
                }
            }
            if (found == nullptr) {
                object->m_thread_list_head = nullptr;
                object->m_thread_list_tail = nullptr;
                return;
            }
            for (std::size_t i = 0; i < found->nodes.size(); ++i) {
                found->nodes[i]->next =
                    (i + 1 < found->nodes.size()) ? found->nodes[i + 1] : nullptr;
            }
            object->m_thread_list_head = found->nodes.front();
            object->m_thread_list_tail = found->nodes.back();
        });

        // The game's lock and condition variable bookkeeping starts empty.
        new (static_cast<void*>(std::addressof(app->m_cond_var.m_tree)))
            KConditionVariable::ThreadTree();
        new (static_cast<void*>(std::addressof(app->m_address_arbiter.m_tree)))
            KAddressArbiter::ThreadTree();

        // Rebuild every game thread: a fresh host fiber, and if it was blocked inside a system
        // call, it is put back in front of that call so it issues it again.
        for (KThread* thread : restored_threads) {
            if (thread->GetOwnerProcess() != app || thread->IsDummyThread()) {
                continue;
            }
            new (static_cast<void*>(std::addressof(thread->m_wait_objects_for_debugging)))
                std::vector<KSynchronizationObject*>();

            const ThreadState raw = thread->m_thread_state.load();
            const ThreadState base = raw & ThreadState::Mask;
            if (base == ThreadState::Terminated) {
                new (static_cast<void*>(std::addressof(thread->m_host_context)))
                    std::shared_ptr<Common::Fiber>();
                continue;
            }
            auto& sp = thread->m_stack_parameters;
            ThreadState new_base = base;
            u8 wait_mode = 0;
            if (base == ThreadState::Waiting) {
                if (sp.is_calling_svc) {
                    thread->m_thread_context.pc -= 4;
                    if (sp.current_svc_id == 0x1C) {
                        if (thread->m_condvar_tree != nullptr) {
                            wait_mode = 1;
                        } else if (thread->m_waiting_lock_info != nullptr) {
                            wait_mode = 2;
                        } else {
                            wait_mode = 1;
                        }
                    }
                    ++rewound_calls;
                }
                new_base = ThreadState::Runnable;
            }
            thread->m_thread_state.store(new_base | (raw & ThreadState::SuspendFlagMask));
            thread->m_save_state_wait_mode = wait_mode;
            thread->m_wait_queue = nullptr;
            thread->m_wait_cancelled = false;
            thread->m_cancellable = false;
            thread->m_condvar_tree = nullptr;
            thread->m_waiting_lock_info = nullptr;
            new (static_cast<void*>(std::addressof(thread->m_condvar_arbiter_tree_node)))
                Common::IntrusiveRedBlackTreeNode();
            new (static_cast<void*>(std::addressof(thread->m_held_lock_info_list)))
                KThread::LockWithPriorityInheritanceInfoList();
            new (static_cast<void*>(std::addressof(thread->m_pinned_waiter_list)))
                KThread::WaiterList();
            thread->m_priority = thread->m_base_priority;
            thread->m_num_kernel_waiters = 0;
            {
                KTimerTask* const task = thread;
                task->SetTime(0);
                auto* const node =
                    static_cast<Common::IntrusiveRedBlackTreeBaseNode<KTimerTask>*>(task);
                std::memset(static_cast<void*>(node), 0, sizeof(*node));
            }
            sp.disable_count = 1;
            sp.is_calling_svc = false;
            sp.is_in_exception_handler = false;
            new (static_cast<void*>(std::addressof(thread->m_host_context)))
                std::shared_ptr<Common::Fiber>(
                    std::make_shared<Common::Fiber>(system.GetCpuManager().GetGuestThreadFunc()));
            ++rebuilt_threads;
        }

        // Service-side threads that only exist in the save state: their host thread belonged to
        // the run that made the state, so nothing will ever run them again. Left as they are
        // they keep that run's host pointers (wait queue, lock, condition variable), and closing
        // the services at shutdown wakes them through those pointers. Retire them: terminated,
        // no wait queue, fresh lock and condition variable, out of the scheduler's thread list.
        {
            std::unordered_set<KThread*> kept_set;
            for (const auto& entry : kept_threads) {
                kept_set.insert(reinterpret_cast<KThread*>(entry.first));
            }
            auto& thread_list = kernel.GlobalSchedulerContext().m_thread_list;
            for (KThread* thread : restored_threads) {
                if ((thread->GetOwnerProcess() == app && !thread->IsDummyThread()) ||
                    kept_set.contains(thread)) {
                    continue;
                }
                const ThreadState raw = thread->m_thread_state.load();
                const ThreadState base = raw & ThreadState::Mask;
                if (base == ThreadState::Terminated) {
                    continue;
                }
                if (base == ThreadState::Runnable &&
                    (raw & ThreadState::SuspendFlagMask) == ThreadState{}) {
                    // Still queued for a core; pulling it out of the queue is not safe here.
                    ++phantom_runnable;
                    continue;
                }
                thread->m_thread_state.store(ThreadState::Terminated);
                thread->m_wait_queue = nullptr;
                thread->m_signaled = true;
                new (static_cast<void*>(std::addressof(thread->m_host_context)))
                    std::shared_ptr<Common::Fiber>();
                new (static_cast<void*>(std::addressof(thread->m_wait_objects_for_debugging)))
                    std::vector<KSynchronizationObject*>();
                new (static_cast<void*>(std::addressof(thread->m_dummy_thread_mutex))) std::mutex();
                new (static_cast<void*>(std::addressof(thread->m_dummy_thread_cv)))
                    std::condition_variable();
                thread->m_dummy_thread_runnable = true;
                thread_list.erase(std::remove(thread_list.begin(), thread_list.end(), thread),
                                  thread_list.end());
                ++phantom_retired;
            }

            // The thread list came from the save state. Threads of this run that live on (the
            // service-side ones put back above) must be in it, or removing them when they exit
            // fails.
            std::scoped_lock list_lock{kernel.GlobalSchedulerContext().m_global_list_guard};
            for (const auto& entry : kept_threads) {
                KThread* const thread = reinterpret_cast<KThread*>(entry.first);
                if (!restored_thread_set.contains(thread)) {
                    continue; // adopted above, already added
                }
                if (std::find(thread_list.begin(), thread_list.end(), thread) ==
                    thread_list.end()) {
                    thread_list.push_back(thread);
                    ++threads_relisted;
                }
            }
        }

        // Re-arm the kernel timer for what is left in it (service-side waits only).
        if (KTimerTask* const next = static_cast<KHardwareTimerBase&>(timer).m_next_task;
            next != nullptr) {
            timer.EnableInterrupt(next->GetTime());
        } else {
            timer.DisableInterrupt();
        }
    }

    Mark("load: gpu");
    // GPU: restore register state and drop everything cached from guest memory.
    {
        auto& gpu = system.GPU();
        auto& maxwell = gpu.Maxwell3D();
        if (cross || std::addressof(maxwell) == snap.maxwell) {
            PutRawBytes(maxwell.regs, snap.maxwell_regs);
            PutRawBytes(maxwell.shadow_state, snap.maxwell_shadow);
            maxwell.dirty.flags.set();
        }
        gpu.InvalidateRegion(0x1000, (1ULL << 34) - 0x1000);
    }

    Mark("load: done");
    // Host code that keeps working state in game memory rebuilds it once (see FirstUseSinceLoad).
    Core::SaveStateHooks::g_load_epoch.fetch_add(1, std::memory_order_release);
    if (cross) {
        message = fmt::format("loaded from file: {} MB rewritten, {} game threads rebuilt, {} put "
                              "back before their system call, {} service waits kept, {} host "
                              "pointers re-pointed, {} dropped, memory layout: {} ranges "
                              "unmapped, {} mapped",
                              rewritten, rebuilt_threads, rewound_calls, kept_waiters.size(),
                              fixups_applied, fixups_dropped, unmapped_runs, mapped_runs);
        message += fmt::format(", {} leftover service threads retired, {} live threads re-listed",
                               phantom_retired, threads_relisted);
        if (phantom_runnable != 0) {
            message += fmt::format(" ({} still queued)", phantom_runnable);
        }
    } else if (rebuild) {
        message = fmt::format("loaded (thread rebuild): {} MB rewritten, {} game threads rebuilt, "
                              "{} put back before their system call, {} service waits kept, "
                              "memory layout: {} ranges unmapped, {} mapped",
                              rewritten, rebuilt_threads, rewound_calls, kept_waiters.size(),
                              unmapped_runs, mapped_runs);
    } else {
        message = fmt::format("loaded: {} MB rewritten, {} thread stacks restored ({} failed), "
                              "memory layout: {} ranges unmapped, {} mapped",
                              rewritten, stacks, stack_failures, unmapped_runs, mapped_runs);
    }
    if (g_last_adopted != 0) {
        message += fmt::format(", {} service objects kept alive", g_last_adopted);
    }
    message += fmt::format(", apply {} ms", NowMs() - load_start_ms);
    LOG_INFO(Core, "SaveState: load stages (ms):{}", g_stage_times);
    LOG_INFO(Core, "SaveState: {}", message);
    return true;
}

template <typename T>
bool SaveStateAccess::AdoptSlot(KernelCore& kernel, uintptr_t p) {
    auto& heap = kernel.SlabHeap<T>();
    auto& base = static_cast<KSlabHeapBase<false>&>(heap);
    auto& heap_impl = static_cast<impl::KSlabHeapImpl&>(base);
    if (p < base.m_start || p >= base.m_end) {
        return false;
    }
    auto* node = heap_impl.m_head.load();
    decltype(node) prev = nullptr;
    for (; node != nullptr; prev = node, node = node->next) {
        if (reinterpret_cast<uintptr_t>(node) == p) {
            if (prev != nullptr) {
                prev->next = node->next;
            } else {
                heap_impl.m_head.store(node->next);
            }
            return true;
        }
    }
    // Not on the free list: the restored state has an object there already.
    return false;
}

template <typename T>
void SaveStateAccess::EnumSlab(KernelCore& kernel, std::vector<uintptr_t>& out,
                               std::size_t& obj_size, uintptr_t& start) {
    auto& heap = kernel.SlabHeap<T>();
    auto& base = static_cast<KSlabHeapBase<false>&>(heap);
    auto& heap_impl = static_cast<impl::KSlabHeapImpl&>(base);
    obj_size = base.m_obj_size;
    start = base.m_start;
    std::unordered_set<uintptr_t> free_slots;
    for (auto* node = heap_impl.m_head.load(); node != nullptr; node = node->next) {
        free_slots.insert(reinterpret_cast<uintptr_t>(node));
    }
    if (obj_size == 0) {
        return;
    }
    for (uintptr_t p = base.m_start; p + obj_size <= base.m_end; p += obj_size) {
        if (!free_slots.contains(p)) {
            out.push_back(p);
        }
    }
}

template <typename T>
void SaveStateAccess::CensusSlab(KernelCore& kernel, const char* name, void* classifier,
                                 std::string& out) {
    PtrClassifier& pc = *static_cast<PtrClassifier*>(classifier);
    std::vector<uintptr_t> objects;
    std::size_t obj_size = 0;
    uintptr_t start = 0;
    EnumSlab<T>(kernel, objects, obj_size, start);

    out += fmt::format("SLAB {} start=+{:#x} obj_size={:#x} allocated={}\n", name,
                       static_cast<u64>(start - pc.dm_begin), obj_size, objects.size());
    out += "  slots:";
    std::size_t printed = 0;
    for (const uintptr_t p : objects) {
        if (printed++ >= 400) {
            out += " ...";
            break;
        }
        out += fmt::format(" {}", (p - start) / obj_size);
    }
    out += "\n";

    // Per-offset statistics of host heap pointers.
    std::map<std::size_t, std::pair<u32, std::unordered_set<u64>>> heap_offsets;
    u64 img_words = 0;
    u64 dm_words = 0;
    for (const uintptr_t p : objects) {
        const u8* const data = reinterpret_cast<const u8*>(p);
        for (std::size_t off = 0; off + sizeof(u64) <= obj_size; off += sizeof(u64)) {
            u64 value{};
            std::memcpy(&value, data + off, sizeof(u64));
            const u8 cls = pc.Classify(value);
            if (cls == 3) {
                auto& entry = heap_offsets[off];
                ++entry.first;
                if (entry.second.size() < 64) {
                    entry.second.insert(value);
                }
                ++pc.heap_targets[value];
            } else if (cls == 2) {
                ++img_words;
            } else if (cls == 1) {
                ++dm_words;
            }
        }
    }
    out += fmt::format("  words: slab_ptr={} image_ptr={} heap_ptr_offsets={}\n", dm_words,
                       img_words, heap_offsets.size());
    std::size_t lines = 0;
    for (const auto& [off, entry] : heap_offsets) {
        if (lines++ >= 120) {
            out += "  ...\n";
            break;
        }
        out += fmt::format("  heap +{:#x}: objects={} distinct={}{} sample={:#x}\n", off,
                           entry.first, entry.second.size(), entry.second.size() >= 64 ? "+" : "",
                           *entry.second.begin());
    }
}

std::string SaveStateAccess::Census(Core::System& system) {
    std::scoped_lock lock{g_mutex};
    std::string out;
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        return "census: emulation is not paused\n";
    }
    auto& kernel = system.Kernel();
    KProcess* const app = kernel.ApplicationProcess();
    if (app == nullptr) {
        return "census: no application process\n";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    PtrClassifier pc;
    auto& device_memory = system.DeviceMemory();
    const std::size_t mem_size = Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize();
    pc.dm_begin = reinterpret_cast<uintptr_t>(device_memory.buffer.BackingBasePointer());
    pc.dm_end = pc.dm_begin + mem_size;
#ifdef _WIN32
    {
        const auto* const image = reinterpret_cast<const u8*>(GetModuleHandleW(nullptr));
        const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
        pc.img_begin = reinterpret_cast<uintptr_t>(image);
        pc.img_end = pc.img_begin + nt->OptionalHeader.SizeOfImage;
    }
#endif
    out += fmt::format(
        "ADDR ram={:#x} ram_size={:#x} fastmem={:#x} image={:#x} image_size={:#x} "
        "system={:#x} kernel={:#x} app={:#x}\n",
        static_cast<u64>(pc.dm_begin), mem_size,
        static_cast<u64>(reinterpret_cast<uintptr_t>(device_memory.buffer.VirtualBasePointer())),
        static_cast<u64>(pc.img_begin), static_cast<u64>(pc.img_end - pc.img_begin),
        static_cast<u64>(reinterpret_cast<uintptr_t>(std::addressof(system))),
        static_cast<u64>(reinterpret_cast<uintptr_t>(std::addressof(kernel))),
        static_cast<u64>(reinterpret_cast<uintptr_t>(app) - pc.dm_begin));

    void* const cls = static_cast<void*>(std::addressof(pc));
    CensusSlab<KProcess>(kernel, "KProcess", cls, out);
    CensusSlab<KThread>(kernel, "KThread", cls, out);
    CensusSlab<KEvent>(kernel, "KEvent", cls, out);
    CensusSlab<KSession>(kernel, "KSession", cls, out);
    CensusSlab<KClientSession>(kernel, "KClientSession", cls, out);
    CensusSlab<KLightSession>(kernel, "KLightSession", cls, out);
    CensusSlab<KPort>(kernel, "KPort", cls, out);
    CensusSlab<KSharedMemory>(kernel, "KSharedMemory", cls, out);
    CensusSlab<KSharedMemoryInfo>(kernel, "KSharedMemoryInfo", cls, out);
    CensusSlab<KTransferMemory>(kernel, "KTransferMemory", cls, out);
    CensusSlab<KCodeMemory>(kernel, "KCodeMemory", cls, out);
    CensusSlab<KDeviceAddressSpace>(kernel, "KDeviceAddressSpace", cls, out);
    CensusSlab<KResourceLimit>(kernel, "KResourceLimit", cls, out);
    CensusSlab<KObjectName>(kernel, "KObjectName", cls, out);
    CensusSlab<KSessionRequest>(kernel, "KSessionRequest", cls, out);
    CensusSlab<KSecureSystemResource>(kernel, "KSecureSystemResource", cls, out);
    CensusSlab<KEventInfo>(kernel, "KEventInfo", cls, out);

    // Handle tables of every process.
    for (KProcess* process : kernel.SaveStateGetProcesses()) {
        auto& table = process->m_handle_table;
        out += fmt::format("PROCESS +{:#x} id={} app={} handles:\n",
                           static_cast<u64>(reinterpret_cast<uintptr_t>(process) - pc.dm_begin),
                           process->GetProcessId(), process == app ? 1 : 0);
        for (s32 i = 0; i < static_cast<s32>(table.m_table_size); ++i) {
            if (KAutoObject* object = table.m_objects[i]; object != nullptr) {
                out += fmt::format(
                    "  h{} {} +{:#x}\n", i, object->GetTypeName(),
                    static_cast<u64>(reinterpret_cast<uintptr_t>(object) - pc.dm_begin));
            }
        }
    }

    // Thread host stacks: where do their host pointers lead?
    {
        std::array<KThread*, Core::Hardware::NUM_CPU_CORES> current{};
        for (std::size_t i = 0; i < Core::Hardware::NUM_CPU_CORES; ++i) {
            current[i] = kernel.Scheduler(i).GetSchedulerCurrentThread();
        }
        std::vector<KThread*> threads;
        EnumThreads(kernel, threads);

        std::vector<std::pair<uintptr_t, uintptr_t>> stack_ranges;
        for (KThread* thread : threads) {
            const auto fiber = thread->m_host_context;
            uintptr_t base = 0;
            uintptr_t top = 0;
            if (fiber && fiber->GetStackRange(base, top)) {
                stack_ranges.emplace_back(base, top);
            }
        }
        std::vector<std::pair<uintptr_t, uintptr_t>> known_ranges;
        {
            std::vector<std::pair<void*, std::size_t>> list;
            kernel.SaveStateSingletons(list);
            CollectRegions(kernel, list);
            for (const auto& [addr, size] : list) {
                if (addr != nullptr && size != 0) {
                    const auto begin = reinterpret_cast<uintptr_t>(addr);
                    known_ranges.emplace_back(begin, begin + size);
                }
            }
        }
        const auto in_ranges = [](const std::vector<std::pair<uintptr_t, uintptr_t>>& ranges,
                                  u64 value) {
            for (const auto& [begin, end] : ranges) {
                if (value >= begin && value <= end) {
                    return true;
                }
            }
            return false;
        };

        u64 slab_ptr = 0;
        u64 image_ptr = 0;
        u64 stack_ptr = 0;
        u64 known_ptr = 0;
        u64 unresolved = 0;
        u64 other_ptr = 0;
        std::size_t stacks = 0;
        std::size_t bytes = 0;
        std::unordered_map<u64, u32> unresolved_targets;
        for (KThread* thread : threads) {
            const auto fiber = thread->m_host_context;
            if (!fiber || thread->IsDummyThread() ||
                std::find(current.begin(), current.end(), thread) != current.end()) {
                continue;
            }
            std::vector<u8> stack;
            fiber->SaveStackState(stack);
            if (stack.size() <= sizeof(u64)) {
                continue;
            }
            ++stacks;
            bytes += stack.size();
            for (std::size_t off = sizeof(u64); off + sizeof(u64) <= stack.size();
                 off += sizeof(u64)) {
                u64 value{};
                std::memcpy(&value, stack.data() + off, sizeof(u64));
                if (in_ranges(stack_ranges, value)) {
                    ++stack_ptr;
                    continue;
                }
                if (in_ranges(known_ranges, value)) {
                    ++known_ptr;
                    continue;
                }
                switch (pc.Classify(value)) {
                case 1:
                    ++slab_ptr;
                    break;
                case 2:
                    ++image_ptr;
                    break;
                case 3:
                    ++unresolved;
                    ++unresolved_targets[value & ~0xFFFULL];
                    break;
                case 4:
                    ++other_ptr;
                    break;
                default:
                    break;
                }
            }
        }
        out += fmt::format("STACKS threads={} parked_stacks={} bytes={} fiber_stack_ptr={} "
                           "known_host_ptr={} slab_ptr={} image_ptr={} unresolved_heap_ptr={} "
                           "other_ptr={} unresolved_pages={}\n",
                           threads.size(), stacks, bytes, stack_ptr, known_ptr, slab_ptr, image_ptr,
                           unresolved, other_ptr, unresolved_targets.size());
        std::vector<std::pair<u64, u32>> pages(unresolved_targets.begin(),
                                               unresolved_targets.end());
        std::sort(pages.begin(), pages.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        for (std::size_t i = 0; i < pages.size() && i < 40; ++i) {
            out += fmt::format("  unresolved page {:#x} x{}\n", pages[i].first, pages[i].second);
        }
    }

    // Host-side kernel state blobs.
    {
        std::vector<std::pair<void*, std::size_t>> list;
        CollectRegions(kernel, list);
        std::size_t index = 0;
        for (const auto& [addr, size] : list) {
            if (addr == nullptr || size == 0) {
                ++index;
                continue;
            }
            const WordStats st = ScanWords(pc, static_cast<const u8*>(addr), size);
            out += fmt::format("REGION {} size={} slab_ptr={} image_ptr={} heap_ptr={}\n", index,
                               size, st.dm, st.img, st.heap);
            ++index;
        }
    }

    // Most referenced host heap targets.
    {
        std::vector<std::pair<u64, u32>> targets(pc.heap_targets.begin(), pc.heap_targets.end());
        std::sort(targets.begin(), targets.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        out += fmt::format("HEAP_TARGETS distinct={}\n", targets.size());
        for (std::size_t i = 0; i < targets.size() && i < 60; ++i) {
            out += fmt::format("  {:#x} x{}\n", targets[i].first, targets[i].second);
        }
    }
    return out;
}

std::string SaveStateAccess::ThreadReport(Core::System& system) {
    std::scoped_lock lock{g_mutex};
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        return "threads: emulation is not paused\n";
    }
    auto& kernel = system.Kernel();
    KProcess* const app = kernel.ApplicationProcess();
    if (app == nullptr) {
        return "threads: no application process\n";
    }
    std::vector<KThread*> threads;
    EnumThreads(kernel, threads);
    std::string out;
    auto& table = app->m_handle_table;
    auto& memory = app->GetMemory();
    const auto describe = [&table](u32 handle) -> std::string {
        const u32 index = handle & 0x7FFF;
        if (index >= static_cast<u32>(table.m_table_size)) {
            return "invalid handle";
        }
        KAutoObject* const object = table.m_objects[index];
        if (object == nullptr) {
            return "empty slot";
        }
        std::string text = object->GetTypeName();
        if (auto* const event = object->DynamicCast<KReadableEvent*>(); event != nullptr) {
            const KEvent* const parent = event->GetParent();
            const KProcess* const owner = parent != nullptr ? parent->GetOwner() : nullptr;
            text += fmt::format(" signaled={} owner={} at +{:#x} name={}",
                                event->m_is_signaled ? 1 : 0,
                                owner != nullptr ? owner->GetName() : "?",
                                reinterpret_cast<uintptr_t>(parent) & 0xFFFFFFFF,
                                Core::SaveStateHooks::ObjectName(parent));
        } else if (auto* const waited = object->DynamicCast<KThread*>(); waited != nullptr) {
            text += fmt::format(" T{}", waited->GetThreadId());
        } else {
            text += fmt::format(" at +{:#x}", reinterpret_cast<uintptr_t>(object) & 0xFFFFFFFF);
        }
        return text;
    };
    for (KThread* thread : threads) {
        if (thread->GetOwnerProcess() != app || thread->IsDummyThread()) {
            continue;
        }
        const auto& sp = thread->m_stack_parameters;
        const KTimerTask* const task = thread;
        out +=
            fmt::format("T{} state={:#x} svc={} id={:#x} pc={:#x} lr={:#x} x0={:#x} x1={:#x} "
                        "prio={}/{} cv={} lockwait={} timer={} queue={} mode={} disable={} "
                        "core={}\n",
                        thread->GetThreadId(), static_cast<u32>(thread->m_thread_state.load()),
                        sp.is_calling_svc ? 1 : 0, sp.current_svc_id, thread->m_thread_context.pc,
                        thread->m_thread_context.lr, thread->m_thread_context.r[0],
                        thread->m_thread_context.r[1], thread->m_priority, thread->m_base_priority,
                        thread->m_condvar_tree != nullptr ? 1 : 0,
                        thread->m_waiting_lock_info != nullptr ? 1 : 0, task->GetTime(),
                        thread->m_wait_queue != nullptr ? 1 : 0, thread->m_save_state_wait_mode,
                        static_cast<s32>(sp.disable_count), thread->m_core_id);

        // Guest call stack (frame pointer chain).
        {
            out += "    stack:";
            u64 fp = thread->m_thread_context.fp;
            for (int depth = 0; depth < 14 && fp != 0 && (fp & 7) == 0; ++depth) {
                if (!memory.IsValidVirtualAddressRange(fp, 16)) {
                    break;
                }
                const u64 next = memory.Read64(fp);
                const u64 ret = memory.Read64(fp + 8);
                out += fmt::format(" {:#x}", ret);
                if (next <= fp) {
                    break;
                }
                fp = next;
            }
            out += "\n";
        }

        // What is it waiting for?
        const ThreadState base = thread->m_thread_state.load() & ThreadState::Mask;
        if (base != ThreadState::Waiting || !sp.is_calling_svc) {
            continue;
        }
        const auto& ctx = thread->m_thread_context;
        if (sp.current_svc_id == 0x1A) {
            const auto* const lock_info = thread->m_waiting_lock_info;
            const KThread* const real_owner = lock_info != nullptr ? lock_info->GetOwner() : nullptr;
            out += fmt::format("    lock at {:#x} word={:#x} owner {} (kernel says T{})\n", ctx.r[1],
                               memory.Read32(ctx.r[1]), describe(static_cast<u32>(ctx.r[0])),
                               real_owner != nullptr ? static_cast<s64>(real_owner->GetThreadId())
                                                     : -1);
        } else if (sp.current_svc_id == 0x18) {
            const s32 count = static_cast<s32>(ctx.r[2]);
            for (s32 n = 0; n < count && n < 16; ++n) {
                const u32 handle = memory.Read32(ctx.r[1] + static_cast<u64>(n) * 4);
                out += fmt::format("    waits on handle {:#x}: {}\n", handle, describe(handle));
            }
        } else if (sp.current_svc_id == 0x1C) {
            out += fmt::format("    condvar key {:#x}, lock at {:#x} word={:#x}\n", ctx.r[1],
                               ctx.r[0], memory.Read32(ctx.r[0]));
        } else if (sp.current_svc_id == 0x21) {
            const u64 tls = GetInteger(thread->GetTlsAddress());
            out += "    ipc:";
            for (u32 n = 0; n < 24; ++n) {
                out += fmt::format(" {:08x}", memory.Read32(tls + n * 4));
            }
            out += "\n";
            const u32 index = static_cast<u32>(ctx.r[0]) & 0x7FFF;
            KAutoObject* const object =
                index < static_cast<u32>(table.m_table_size) ? table.m_objects[index] : nullptr;
            if (object != nullptr) {
                if (auto* client = object->DynamicCast<KClientSession*>(); client != nullptr) {
                    KServerSession& server = client->GetParent()->GetServerSession();
                    u32 pending = 0;
                    for (auto it = server.m_request_list.begin();
                         it != server.m_request_list.end(); ++it) {
                        ++pending;
                    }
                    out += fmt::format("    session: pending={} current={} waiters={}\n", pending,
                                       server.m_current_request != nullptr ? 1 : 0,
                                       server.m_thread_list_head != nullptr ? 1 : 0);
                }
            }
        } else if (sp.current_svc_id == 0x34) {
            out += fmt::format("    address {:#x} word={:#x} expected {:#x}\n", ctx.r[0],
                               memory.Read32(ctx.r[0]), ctx.r[2]);
        }
    }

    out += Core::SaveStateHooks::ReportAll();
    if (Core::SaveStateHooks::TraceOn()) {
        out += Core::SaveStateHooks::TraceDump();
    }
    out += "HANDLES\n";
    for (s32 n = 0; n < static_cast<s32>(table.m_table_size); ++n) {
        if (table.m_objects[n] != nullptr) {
            out += fmt::format("  h{}: {}\n", n, describe(static_cast<u32>(n)));
        }
    }
    return out;
}

#define SAVE_STATE_SLAB_TYPES(X)                                                                   \
    X(0, KProcess)                                                                                 \
    X(1, KThread)                                                                                  \
    X(2, KEvent)                                                                                   \
    X(3, KSession)                                                                                 \
    X(4, KPort)                                                                                    \
    X(5, KSharedMemory)                                                                            \
    X(6, KSharedMemoryInfo)                                                                        \
    X(7, KTransferMemory)                                                                          \
    X(8, KCodeMemory)                                                                              \
    X(9, KDeviceAddressSpace)                                                                      \
    X(10, KResourceLimit)                                                                          \
    X(11, KObjectName)                                                                             \
    X(12, KSessionRequest)                                                                         \
    X(13, KSecureSystemResource)                                                                   \
    X(14, KEventInfo)

void SaveStateAccess::EnumAllSlabs(KernelCore& kernel, void* slab_infos) {
    auto& out = *static_cast<std::vector<SlabInfo>*>(slab_infos);
#define SAVE_STATE_ENUM_SLAB(id, T)                                                                \
    {                                                                                              \
        SlabInfo info;                                                                             \
        info.type = id;                                                                            \
        EnumSlab<T>(kernel, info.objects, info.obj_size, info.start);                              \
        out.push_back(std::move(info));                                                            \
    }
    SAVE_STATE_SLAB_TYPES(SAVE_STATE_ENUM_SLAB)
#undef SAVE_STATE_ENUM_SLAB
}

void SaveStateAccess::BuildKnownRanges(KernelCore& kernel, std::vector<std::pair<u64, u64>>& out) {
    std::vector<std::pair<void*, std::size_t>> list;
    kernel.SaveStateSingletons(list);
    CollectRegions(kernel, list);
    for (const auto& [addr, size] : list) {
        out.emplace_back(static_cast<u64>(reinterpret_cast<uintptr_t>(addr)),
                         static_cast<u64>(size));
    }
}

void SaveStateAccess::CollectFixups(Core::System& system, void* snapshot) {
    Snapshot& snap = *static_cast<Snapshot*>(snapshot);
    auto& kernel = system.Kernel();
    PtrClassifier pc;
    InitClassifier(system, pc);

    snap.ranges.clear();
    BuildKnownRanges(kernel, snap.ranges);
    snap.fixups.clear();
    snap.dm_base = static_cast<u64>(pc.dm_begin);
    snap.image_base = static_cast<u64>(pc.img_begin);
    snap.exe_id = ExecutableId();

    const auto classify = [&](u64 value, s32& range_id, u64& range_off) {
        if (value >= pc.dm_begin && value < pc.dm_end) {
            return false;
        }
        for (std::size_t i = 0; i < snap.ranges.size(); ++i) {
            const auto& [begin, size] = snap.ranges[i];
            if (size != 0 && value >= begin && value <= begin + size) {
                range_id = static_cast<s32>(i);
                range_off = value - begin;
                return true;
            }
        }
        const u8 cls = pc.Classify(value);
        if (cls == 2) {
            range_id = -2;
            range_off = value - pc.img_begin;
            return true;
        }
        if (cls == 3) {
            range_id = -1;
            range_off = 0;
            return true;
        }
        return false;
    };

    // Kernel slab objects.
    std::vector<SlabInfo> slabs;
    EnumAllSlabs(kernel, static_cast<void*>(std::addressof(slabs)));
    snap.slab_starts.clear();
    for (const auto& slab : slabs) {
        snap.slab_starts.emplace_back(static_cast<u64>(slab.start),
                                      static_cast<u64>(slab.obj_size));
        for (const uintptr_t p : slab.objects) {
            std::size_t skip_begin = 0;
            std::size_t skip_end = 0;
            if (slab.type == 1) {
                // Registers of a game thread are plain data, never host pointers.
                const KThread* const thread = reinterpret_cast<const KThread*>(p);
                skip_begin = static_cast<std::size_t>(
                    reinterpret_cast<const u8*>(std::addressof(thread->m_thread_context)) -
                    reinterpret_cast<const u8*>(thread));
                skip_end = skip_begin + sizeof(thread->m_thread_context);
            }
            const u8* const data = reinterpret_cast<const u8*>(p);
            for (std::size_t off = 0; off + sizeof(u64) <= slab.obj_size; off += sizeof(u64)) {
                if (off >= skip_begin && off < skip_end) {
                    continue;
                }
                u64 value{};
                std::memcpy(&value, data + off, sizeof(u64));
                s32 range_id = 0;
                u64 range_off = 0;
                if (classify(value, range_id, range_off)) {
                    snap.fixups.push_back(Fixup{static_cast<u64>(p), 0, slab.type,
                                                static_cast<u32>(off), range_id, range_off});
                }
            }
        }
    }

    // Host-side blobs (as captured in the snapshot).
    for (std::size_t k = 0; k < snap.regions.size(); ++k) {
        const auto& region = snap.regions[k];
        for (std::size_t off = 0; off + sizeof(u64) <= region.data.size(); off += sizeof(u64)) {
            u64 value{};
            std::memcpy(&value, region.data.data() + off, sizeof(u64));
            s32 range_id = 0;
            u64 range_off = 0;
            if (classify(value, range_id, range_off)) {
                snap.fixups.push_back(
                    Fixup{static_cast<u64>(reinterpret_cast<uintptr_t>(region.addr)), 1,
                          snap.region_list_index[k], static_cast<u32>(off), range_id, range_off});
            }
        }
    }
}

// Preserve states from other games and incompatible executables. Never adopt a legacy slot.
std::string SaveStateAccess::SlotPath(const std::string& root, u64 title, bool save) {
    namespace fs = std::filesystem;
    if (!title || root.empty())
        return {};
    const auto hex = [](u64 value) {
        std::string result(16, '0');
        for (int i = 15; i >= 0; --i, value >>= 4)
            result[i] = "0123456789ABCDEF"[value & 15];
        return result;
    };
    std::error_code ec;
    fs::path base = fs::path(std::u8string(root.begin(), root.end()));
    if (!base.is_absolute())
        return {};
    for (const auto& part : {std::string{"savestates"}, hex(title), hex(ExecutableId())}) {
        base /= part;
        if (save)
            fs::create_directory(base, ec);
        if (ec || !fs::is_directory(fs::symlink_status(base, ec)) || ec)
            return {};
#ifdef _WIN32
        const auto attrs = GetFileAttributesW(base.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES ||
            (attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE)))
            return {};
#endif
    }
    base /= "slot0.state";
    // The existing writer uses narrow native paths. Reject lossy conversions.
    std::string native;
    try {
        native = base.string();
    } catch (const std::system_error&) {
        return {};
    }
    if (fs::path(native) != base)
        return {};
    return native;
}

static bool StartFileWriter(std::string& message) {
    g_write_status.store(WriteStatus::Writing);
    try {
        g_file_writer = std::thread([] {
            const s64 start = NowMs();
            bool conflict = false;
            try {
                g_file_writer_error = g_retry_writer(conflict);
            } catch (...) {
                g_file_writer_error = "writer failed";
            }
            if (g_file_writer_error.empty()) {
                g_write_status.store(WriteStatus::Saved);
                LOG_INFO(Core, "SaveState: state file written in {} ms", NowMs() - start);
            } else {
                g_write_status.store(conflict ? WriteStatus::Conflict : WriteStatus::Failed);
                LOG_ERROR(Core, "SaveState: {}", g_file_writer_error);
            }
        });
    } catch (const std::exception&) {
        g_file_writer_error = "could not start the state writer";
        g_write_status.store(WriteStatus::Failed);
        message = g_file_writer_error;
        return false;
    }
    return true;
}

static std::function<std::string(bool&)> MakeFileWriter(const Snapshot& snap,
                                                        const std::string& path,
                                                        const SlotStamp& previous) {
    const auto receipt = snap.receipt;
    const Snapshot* const snap_ptr = std::addressof(snap);
    // Only the joined writer owns the unconfirmed stamp. If reopening the newly
    // published file fails, F5 retries that check without replacing any file.
    return [snap_ptr, path, previous, receipt, unconfirmed = SlotStamp{}](
                         bool& conflict) mutable -> std::string {
        const auto confirm = [&]() -> std::string {
            SlotStamp published;
            if (!ReadSlotStamp(path, published)) {
                return "could not confirm the published state file";
            }
            if (!published.present || published.volume != unconfirmed.volume ||
                published.index != unconfirmed.index || published.bytes != unconfirmed.bytes ||
                published.written != unconfirmed.written) {
                conflict = true;
                return "The published file changed. The checkpoint is still in memory.";
            }
            receipt->published = published;
            receipt->committed.store(true, std::memory_order_release);
            return {};
        };
        if (unconfirmed.present) {
            return confirm();
        }
        SlotStamp current;
        if (!ReadSlotStamp(path, current)) {
            return "could not verify the previous checkpoint";
        }
        if (current != previous) {
            conflict = true;
            return "The checkpoint file changed. The new capture is still in memory.";
        }
        static std::atomic<u64> serial{};
        const auto temp_dir = path + "." +
#ifdef _WIN32
            std::to_string(GetCurrentProcessId()) + "." +
#endif
            std::to_string(NowMs()) + "." + std::to_string(serial.fetch_add(1)) + ".tmp";
        // Reserve a fresh sibling directory. Never truncate a pre-existing temporary file.
        const auto temp_path = (std::filesystem::path(temp_dir) / "checkpoint").string();
        std::error_code create_error;
        if (!std::filesystem::create_directory(temp_dir, create_error)) {
            return "could not create a temporary checkpoint directory";
        }
        bool preserve_temp = false;
        SCOPE_EXIT {
            if (!preserve_temp) {
                std::error_code ignored;
                std::filesystem::remove(temp_path, ignored);
                std::filesystem::remove(temp_dir, ignored);
            }
        };
        const Snapshot& ws = *snap_ptr;
        const auto& blobs = ws.blobs;
        std::ofstream f(temp_path, std::ios::binary | std::ios::trunc);
        if (!f) {
            return std::string("could not open the state file for writing");
        }
        const char magic[8] = {'E', 'D', 'E', 'N', 'S', 'S', '0', '4'};
        f.write(magic, sizeof(magic));
        WritePod(f, ws.exe_id);
        WritePod(f, ws.program_id);
        WritePod(f, ws.dm_base);
        WritePod(f, static_cast<u64>(ws.mem_size));
        WritePod(f, ws.app_addr);
        WritePod(f, ws.image_base);
        WriteVec(f, ws.slab_starts);

        // Guest RAM.
        std::vector<u8> present(ws.chunks.size());
        for (std::size_t i = 0; i < ws.chunks.size(); ++i) {
            present[i] = ws.chunks[i] ? 1 : 0;
        }
        WriteVec(f, present);
        if (!f) {
            return "writing the checkpoint header failed";
        }
        {
            // Compressed in batches on a few threads, written in order.
            std::vector<std::size_t> used;
            for (std::size_t i = 0; i < ws.chunks.size(); ++i) {
                if (ws.chunks[i]) {
                    used.push_back(i);
                }
            }
            constexpr std::size_t Batch = 256;
            std::vector<std::vector<u8>> packed(Batch);
            for (std::size_t base = 0; base < used.size(); base += Batch) {
                const std::size_t n = (std::min)(Batch, used.size() - base);
                ParallelFor(n, [&](std::size_t k) {
                    packed[k] = Common::Compression::CompressDataZSTD(ws.chunks[used[base + k]].get(),
                                                                      ChunkSize, 1);
                });
                for (std::size_t k = 0; k < n; ++k) {
                    const bool raw = packed[k].empty() || packed[k].size() >= ChunkSize;
                    const u32 size = raw ? static_cast<u32>(ChunkSize)
                                         : static_cast<u32>(packed[k].size());
                    WritePod(f, size);
                    if (raw) {
                        f.write(reinterpret_cast<const char*>(ws.chunks[used[base + k]].get()),
                                static_cast<std::streamsize>(ChunkSize));
                    } else {
                        f.write(reinterpret_cast<const char*>(packed[k].data()),
                                static_cast<std::streamsize>(size));
                    }
                    if (!f) {
                        return "writing the checkpoint memory failed";
                    }
                }
            }
        }

        // Host-side blobs.
        WriteVec(f, ws.region_list_index);
        for (const auto& region : ws.regions) {
            WriteVec(f, region.data);
        }
        WriteVec(f, ws.ranges);
        WriteVec(f, ws.fixups);
        WriteVec(f, ws.layout);

        std::vector<u64> raw;
        for (KThread* t : ws.thread_list) {
            raw.push_back(static_cast<u64>(reinterpret_cast<uintptr_t>(t)));
        }
        WriteVec(f, raw);
        raw.clear();
        for (KAutoObject* o : ws.registered) {
            raw.push_back(static_cast<u64>(reinterpret_cast<uintptr_t>(o)));
        }
        WriteVec(f, raw);
        raw.clear();
        for (KAutoObject* o : ws.registered_in_use) {
            raw.push_back(static_cast<u64>(reinterpret_cast<uintptr_t>(o)));
        }
        WriteVec(f, raw);
        WriteVec(f, ws.maxwell_regs);
        WriteVec(f, ws.maxwell_shadow);
        {
            WritePod(f, static_cast<u32>(blobs.size()));
            for (const auto& blob : blobs) {
                const std::vector<char> name(blob.name.begin(), blob.name.end());
                WriteVec(f, name);
                WritePod(f, blob.index);
                WriteVec(f, blob.data);
            }
        }
        f.flush();
        if (!f) {
            return std::string("writing the state file failed");
        }
        f.close();
        SlotStamp staged;
        if (!f || !ReadSlotStamp(temp_path, staged) || !staged.present) {
            return "could not verify the temporary state file";
        }
#ifdef _WIN32
        // Serialize validation, replacement, and confirmation for writers starting
        // from the same file. Unrelated slots can still publish concurrently.
        // Creation of a missing slot is already exclusive via MoveFileExW below.
        HANDLE publication = nullptr;
        if (previous.present) {
            const auto name = L"Local\\Eden.SaveState." + std::to_wstring(previous.volume) +
                              L"." + std::to_wstring(previous.index);
            publication = CreateMutexW(nullptr, FALSE, name.c_str());
            if (!publication) {
                return "could not coordinate saving this checkpoint";
            }
            const DWORD acquired = WaitForSingleObject(publication, 0);
            if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED) {
                CloseHandle(publication);
                return acquired == WAIT_TIMEOUT ? "another instance is saving this checkpoint"
                                                : "could not reserve this checkpoint";
            }
        }
        SCOPE_EXIT {
            if (publication) {
                ReleaseMutex(publication);
                CloseHandle(publication);
            }
        };
#endif
        // A freshly written file is often held open for a moment by a virus scanner or the search
        // indexer, which makes replacing the old file fail; keep trying for a while.
        std::error_code ec;
        for (int attempt = 0; attempt < 40; ++attempt) {
            ec.clear();
            if (!SlotUnchanged(temp_path, staged)) {
                preserve_temp = true;
                return "could not confirm the temporary checkpoint";
            }
            if (!ReadSlotStamp(path, current)) {
                return "could not verify the destination before saving";
            }
            if (current != previous) {
                conflict = true;
                preserve_temp = true;
                return "The checkpoint changed during saving. Both versions were kept.";
            }
            if (previous.present && ReplaceEvenIfOpen(temp_path, path)) {
                break;
            }
#ifdef _WIN32
            if (!previous.present) {
                if (!MoveFileExW(std::filesystem::path(temp_path).c_str(),
                                 std::filesystem::path(path).c_str(), MOVEFILE_WRITE_THROUGH)) {
                    ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
                }
            } else
#endif
            {
                std::filesystem::rename(temp_path, path, ec);
            }
            if (!ec) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        if (ec) {
            return "could not replace the state file: " + ec.message();
        }
        unconfirmed = staged;
        return confirm();
    };
}

bool SaveStateAccess::SaveToFile(Core::System& system, const std::string& path,
                                 std::string& message, bool* retrying) {
    std::scoped_lock transaction{g_file_transaction};
    if (retrying) {
        *retrying = false;
    }
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        message = "emulation is not paused";
        return false;
    }
    if (const auto failure = JoinFileWriter(); !failure.empty()) {
        std::scoped_lock lock{g_mutex};
        const auto* app = system.Kernel().ApplicationProcess();
        if (!g_snapshot || !g_retry_writer || g_snapshot->file_path != path || !app ||
            app != g_snapshot->app || app->GetProgramId() != g_snapshot->program_id) {
            message = "A checkpoint is pending in another slot. " + failure;
            return false;
        }
        if (StartFileWriter(message)) {
            if (retrying) {
                *retrying = true;
            }
            message = "Retrying the previous checkpoint. The current position was not captured.";
        }
        return false;
    }
    SlotStamp previous;
    if (!ReadSlotStamp(path, previous)) {
        message = "Cannot confirm the current save file. Retry when it is available.";
        return false;
    }
    std::string detail;
    std::function<std::string(bool&)> writer;
    const auto prepare = [&](Snapshot& snap) {
        KProcess* const app = snap.app;
        CollectFixups(system, static_cast<void*>(std::addressof(snap)));
        snap.program_id = app->GetProgramId();
        snap.app_addr = static_cast<u64>(reinterpret_cast<uintptr_t>(app));

        // Host-side parts must be read now, while the game is paused; the file itself is written in
        // the background (to a temporary name first, so a failed write never destroys the old file).
        snap.blobs = Core::SaveStateHooks::SaveAll();
        // Keep what a load from the file would read, so such a load can be served from memory.
        snap.thread_list_raw.clear();
        for (KThread* t : snap.thread_list) {
            snap.thread_list_raw.push_back(static_cast<u64>(reinterpret_cast<uintptr_t>(t)));
        }
        snap.registered_raw.clear();
        for (KAutoObject* o : snap.registered) {
            snap.registered_raw.push_back(static_cast<u64>(reinterpret_cast<uintptr_t>(o)));
        }
        snap.registered_in_use_raw.clear();
        for (KAutoObject* o : snap.registered_in_use) {
            snap.registered_in_use_raw.push_back(static_cast<u64>(reinterpret_cast<uintptr_t>(o)));
        }
        snap.file_path = path;
        snap.receipt = std::make_shared<SlotReceipt>();
        snap.cross_ready = true;
        std::size_t unknown = 0;
        for (const Fixup& fx : snap.fixups) {
            if (fx.range_id == -1) {
                ++unknown;
            }
        }
        detail = fmt::format("; writing to file ({} host pointers recorded, {} of unknown target)",
                             snap.fixups.size(), unknown);
        writer = MakeFileWriter(snap, path, previous);
    };
    if (!Capture(system, message, true, prepare)) {
        return false;
    }
    g_retry_writer = std::move(writer);
    if (!StartFileWriter(message)) {
        return false;
    }
    try {
        message += detail;
    } catch (const std::bad_alloc&) {
        // A queued checkpoint remains pending even without the optional detail.
    }
    return true;
}

bool SaveStateAccess::LoadFromFile(Core::System& system, const std::string& path,
                                   std::string& message) {
    std::scoped_lock transaction{g_file_transaction};
    const s64 file_start_ms = NowMs();
    // Both paths hold g_mutex. An unsuccessful first attempt must leave the
    // rebuild pending for the same cached file, without leaking global flags.
    const auto restore = [&](bool cached, s64 read_ms) {
        auto& snapshot = *g_snapshot;
        Core::SaveStateHooks::g_rebuild_graphics.store(snapshot.needs_graphics_rebuild);
        g_force_cross = true;
        SCOPE_EXIT {
            g_force_cross = false;
            Core::SaveStateHooks::g_rebuild_graphics.store(false);
        };
        if (!LoadImpl(system, message)) {
            return false;
        }
        g_force_cross = false;
        message += cached ? ", from memory; " : fmt::format(", file read {} ms; ", read_ms);
        message += Core::SaveStateHooks::LoadAll(snapshot.blobs);
        snapshot.needs_graphics_rebuild = false;
        return true;
    };
    {
        // The state held in memory is the one in the file (it was saved in this run, or read
        // from the file and the file has not changed since): load it straight from memory, the
        // same way, without waiting for the file writer or reading the file again.
        std::scoped_lock lock{g_mutex};
        if (g_snapshot && g_snapshot->cross_ready && g_snapshot->file_path == path &&
            g_snapshot->receipt && g_snapshot->receipt->matches(path)) {
            return restore(true, 0);
        }
    }
    if (const auto failure = JoinFileWriter(); !failure.empty()) {
        message = "Load cancelled to keep the unsaved checkpoint in memory. " + failure;
        return false;
    }
    g_retry_writer = {};
    std::scoped_lock lock{g_mutex};
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        message = "emulation is not paused";
        return false;
    }
    if (!ReadCheckpoint(system, path, message)) {
        return false;
    }
    return restore(false, NowMs() - file_start_ms);
}

// Only handle allocation failures before restoring guest memory. Once the
// restore starts, the caller must never assume a partial restore is safe.
bool SaveStateAccess::ReadCheckpoint(Core::System& system, const std::string& path,
                                     std::string& message) try {
    auto& kernel = system.Kernel();
    KProcess* const app = kernel.ApplicationProcess();
    if (app == nullptr) {
        message = "no game running";
        return false;
    }
    SlotStamp opened;
    if (!ReadSlotStamp(path, opened) || !opened.present) {
        message = "state unavailable";
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        message = "no state file found";
        return false;
    }
    char magic[8]{};
    f.read(magic, sizeof(magic));
    if (!f || std::memcmp(magic, "EDENSS04", 8) != 0) {
        message = "not a state file of this build";
        return false;
    }
    auto snap = std::make_unique<Snapshot>();
    snap->from_file = true;
    snap->needs_graphics_rebuild = true;
    snap->quiescent = true;
    u64 mem_size{};
    if (!ReadPod(f, snap->exe_id) || !ReadPod(f, snap->program_id) || !ReadPod(f, snap->dm_base) ||
        !ReadPod(f, mem_size) || !ReadPod(f, snap->app_addr) || !ReadPod(f, snap->image_base) ||
        !ReadVec(f, snap->slab_starts, 64)) {
        message = "state file is truncated";
        return false;
    }
    snap->mem_size = static_cast<std::size_t>(mem_size);

    PtrClassifier pc;
    InitClassifier(system, pc);
    if (snap->exe_id != ExecutableId()) {
        message = "the state file was made by a different build of the emulator";
        return false;
    }
    if (snap->program_id != app->GetProgramId()) {
        message = "the state file belongs to a different game";
        return false;
    }
    // Reject incompatible process slots before decoding RAM or evicting a valid checkpoint.
    // LoadImpl also verifies the slot on every cached restore.
    if (reinterpret_cast<u64>(app) != snap->app_addr) {
        message = "the save state file belongs to a different process layout";
        return false;
    }
    if (snap->dm_base != static_cast<u64>(pc.dm_begin) ||
        snap->mem_size != Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize()) {
        message = "guest memory is at a different address or size than when the state was saved";
        return false;
    }
    {
        std::vector<SlabInfo> slabs;
        EnumAllSlabs(kernel, static_cast<void*>(std::addressof(slabs)));
        if (slabs.size() != snap->slab_starts.size()) {
            message = "kernel table layout differs";
            return false;
        }
        for (std::size_t i = 0; i < slabs.size(); ++i) {
            if (static_cast<u64>(slabs[i].start) != snap->slab_starts[i].first ||
                static_cast<u64>(slabs[i].obj_size) != snap->slab_starts[i].second) {
                message = fmt::format("kernel table {} is at a different address", i);
                return false;
            }
        }
    }

    // Guest RAM.
    std::vector<u8> present;
    if (!ReadVec(f, present, 1ULL << 20) || present.size() != snap->mem_size / ChunkSize) {
        message = "state file is truncated (memory map)";
        return false;
    }
    snap->chunks.resize(present.size());
    {
        std::vector<std::size_t> used;
        for (std::size_t i = 0; i < present.size(); ++i) {
            if (present[i] != 0) {
                used.push_back(i);
            }
        }
        // The file is mapped into memory rather than read through the stream, so the blocks are
        // fetched from disk and unpacked by all workers at once.
        FileView view(path);
        if (view.data == nullptr) {
            message = "could not open the state file for reading";
            return false;
        }
        std::vector<std::pair<u64, u32>> where(used.size()); // offset of the data, stored size
        u64 pos = static_cast<u64>(f.tellg());
        for (std::size_t k = 0; k < used.size(); ++k) {
            u32 size{};
            if (pos + sizeof(u32) > view.size) {
                message = "state file is truncated (memory)";
                return false;
            }
            std::memcpy(&size, view.data + pos, sizeof(u32));
            pos += sizeof(u32);
            if (size == 0 || size > ChunkSize) {
                message = "state file is damaged (memory block size)";
                return false;
            }
            if (pos + size > view.size) {
                message = "state file is truncated (memory)";
                return false;
            }
            where[k] = {pos, size};
            pos += size;
        }
        f.seekg(static_cast<std::streamoff>(pos));
        std::atomic<bool> bad{false};
        Snapshot* const sp = snap.get();
        try {
            sp->file_cache.Prepare(present.size());
            ParallelForWithWorker(
                used.size(),
                [&](std::size_t k, unsigned worker) {
                    const u8* const src = view.data + where[k].first;
                    const u32 size = where[k].second;
                    auto block = std::make_unique_for_overwrite<u8[]>(ChunkSize);
                    if (size == ChunkSize) {
                        std::memcpy(block.get(), src, ChunkSize);
                    } else {
                        // Straight into the block (no temporary copy).
                        const std::size_t got = ZSTD_decompress(block.get(), ChunkSize, src, size);
                        if (ZSTD_isError(got) || got != ChunkSize) {
                            bad.store(true);
                            return;
                        }
                    }
                    if (!sp->file_cache.TryPack(used[k], worker, block.get(), size)) {
                        sp->chunks[used[k]] = std::move(block);
                    }
                },
                PausedWorkers);
        } catch (const std::bad_alloc&) {
            message = "Low memory";
            return false;
        }
        if (bad.load()) {
            message = "state file is damaged (memory block)";
            return false;
        }
    }

    // Host-side blobs, matched to this run's blobs by position.
    std::vector<std::pair<void*, std::size_t>> list;
    CollectRegions(kernel, list);
    {
        std::vector<std::pair<void*, std::size_t>> singletons;
        kernel.SaveStateSingletons(singletons);
        // region_list_index refers to the list returned by CollectRegions alone.
    }
    if (!ReadVec(f, snap->region_list_index, 4096)) {
        message = "state file is truncated (blobs)";
        return false;
    }
    for (const u32 index : snap->region_list_index) {
        Region region;
        if (!ReadVec(f, region.data, 1ULL << 31)) {
            message = "state file is truncated (blob data)";
            return false;
        }
        if (index >= list.size() || list[index].second != region.data.size() ||
            list[index].first == nullptr) {
            message = fmt::format("host-side blob {} has a different size in this run", index);
            return false;
        }
        region.addr = static_cast<u8*>(list[index].first);
        snap->regions.push_back(std::move(region));
    }
    if (!ReadVec(f, snap->ranges, 4096) || !ReadVec(f, snap->fixups, 1ULL << 26) ||
        !ReadVec(f, snap->layout, 1ULL << 24) || !ReadVec(f, snap->thread_list_raw, 1ULL << 16) ||
        !ReadVec(f, snap->registered_raw, 1ULL << 20) ||
        !ReadVec(f, snap->registered_in_use_raw, 1ULL << 20) ||
        !ReadVec(f, snap->maxwell_regs, 1ULL << 24) ||
        !ReadVec(f, snap->maxwell_shadow, 1ULL << 24)) {
        message = "state file is truncated (tables)";
        return false;
    }

    std::vector<Core::SaveStateHooks::Blob> blobs;
    u32 blob_count{};
    if (!ReadPod(f, blob_count) || blob_count > 4096) {
        message = "state file is truncated (host parts)";
        return false;
    }
    for (u32 n = 0; n < blob_count; ++n) {
        std::vector<char> name;
        Core::SaveStateHooks::Blob blob;
        if (!ReadVec(f, name, 256) || !ReadPod(f, blob.index) ||
            !ReadVec(f, blob.data, 1ULL << 30)) {
            message = "state file is truncated (host part data)";
            return false;
        }
        blob.name.assign(name.begin(), name.end());
        blobs.push_back(std::move(blob));
    }

    f.close();
    snap->file_path = path;
    if (!SlotUnchanged(path, opened)) {
        message = "state changed during loading";
        return false;
    }
    snap->receipt = std::make_shared<SlotReceipt>();
    snap->receipt->published = opened;
    snap->receipt->committed.store(true, std::memory_order_release);
    snap->cross_ready = true;
    snap->blobs = std::move(blobs);
    g_snapshot = std::move(snap);
    return true;
} catch (const std::bad_alloc&) {
    message = "Low memory";
    return false;
}

void SaveStateAccess::SetThreadRebuild(bool enabled) {
    std::scoped_lock lock{g_mutex};
    g_rebuild_threads = enabled;
}

bool SaveStateAccess::Busy(Core::System& system, std::string& message) {
    std::scoped_lock lock{g_mutex};
    if (!system.IsPoweredOn() || !system.IsPaused()) {
        return false;
    }
    auto& kernel = system.Kernel();
    KProcess* const app = kernel.ApplicationProcess();
    if (app == nullptr) {
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    std::vector<KThread*> threads;
    EnumThreads(kernel, threads);
    return !IsQuiescent(threads, app, message);
}

s64 SaveStateAccess::TakeWriterWaitMs() {
    return g_writer_wait_ms.exchange(0);
}

bool SaveStateAccess::HoldsFileState() {
    std::scoped_lock lock{g_mutex};
    return g_snapshot && g_snapshot->cross_ready;
}

int SaveStateAccess::SnapshotKind() {
    std::scoped_lock lock{g_mutex};
    if (!g_snapshot) {
        return 0;
    }
    return g_snapshot->from_file ? 2 : 1;
}

SaveStateAccess::FileWriteStatus SaveStateAccess::GetFileWriteStatus() {
    return g_write_status.load();
}

std::string SaveStateAccess::FinishFileWrite() {
    std::scoped_lock transaction{g_file_transaction};
    return JoinFileWriter();
}

void SaveStateAccess::Discard() {
    std::scoped_lock transaction{g_file_transaction};
    JoinFileWriter();
    g_retry_writer = {};
    g_file_writer_error.clear();
    g_write_status.store(WriteStatus::Idle);
    std::scoped_lock lock{g_mutex};
    g_snapshot.reset();
}

} // namespace Kernel
