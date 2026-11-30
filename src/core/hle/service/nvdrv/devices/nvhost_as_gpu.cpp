// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include <utility>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/hle/service/nvdrv/devices/ioctl_serialization.h"
#include "core/hle/service/nvdrv/devices/nvhost_as_gpu.h"
#include "core/savestate_hooks.h"
#include "core/hle/service/nvdrv/devices/nvhost_gpu.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"

namespace Service::Nvidia::Devices {

nvhost_as_gpu::nvhost_as_gpu(Core::System& system_, Module& module_, NvCore::Container& core)
    : nvdevice{system_}, module{module_}, container{core}, nvmap{core.GetNvMapFile()}, vm{},
      gmmu{} {
    // Save states: the game's view of graphics memory (which address shows which handle) travels
    // with a state file and is rebuilt when the file is loaded.
    Core::SaveStateHooks::Register(
        "as_gpu", this,
        [this](Core::SaveStateHooks::Writer& w) {
            std::scoped_lock lock(mutex);
            const bool ready = vm.initialised && gmmu && vm.big_page_allocator &&
                               vm.small_page_allocator;
            w.Pod(static_cast<u8>(ready ? 1 : 0));
            if (!ready) {
                return;
            }
            w.Pod(vm.big_page_size);
            w.Pod(vm.big_page_size_bits);
            w.Pod(vm.va_range_start);
            w.Pod(vm.va_range_split);
            w.Pod(vm.va_range_end);
            vm.big_page_allocator->SaveState(w);
            vm.small_page_allocator->SaveState(w);
            w.Pod(static_cast<u32>(allocation_map.size()));
            for (const auto& [key, a] : allocation_map) {
                w.Pod(key);
                w.Pod(a.size);
                w.Pod(a.page_size);
                w.Pod(static_cast<u8>(a.sparse ? 1 : 0));
                w.Pod(static_cast<u8>(a.big_pages ? 1 : 0));
                w.Pod(static_cast<u32>(a.mappings.size()));
                for (const u64 m : a.mappings) {
                    w.Pod(m);
                }
            }
            w.Pod(static_cast<u32>(mapping_map.size()));
            for (const auto& [key, m] : mapping_map) {
                w.Pod(key);
                w.Pod(static_cast<u32>(m.handle));
                w.Pod(m.offset);
                w.Pod(m.size);
                w.Pod(static_cast<u8>(m.fixed ? 1 : 0));
                w.Pod(static_cast<u8>(m.big_page ? 1 : 0));
                w.Pod(static_cast<u8>(m.sparse_alloc ? 1 : 0));
                const u64 base = static_cast<u64>(nvmap.GetHandleAddress(m.handle));
                w.Pod(static_cast<u64>(m.ptr) - base);
            }
            w.Pod(static_cast<u32>(map_buffer_offsets.size()));
            for (const auto offset : map_buffer_offsets) {
                w.Pod(static_cast<s64>(offset));
            }
            const std::vector<SaveStatePiece> pieces = SaveStateBuildPieces();
            w.Pod(static_cast<u32>(pieces.size()));
            for (const auto& piece : pieces) {
                w.Pod(piece.gpu_addr);
                w.Pod(piece.size);
                w.Pod(piece.offset);
                w.Pod(piece.handle);
                w.Pod(piece.kind);
                w.Pod(piece.type);
                w.Pod(piece.big);
            }
        },
        [this](Core::SaveStateHooks::Reader& r) {
            std::scoped_lock lock(mutex);
            const bool ready = r.Pod<u8>() != 0;
            if (!ready || !r.ok || !vm.initialised || !gmmu || !vm.big_page_allocator ||
                !vm.small_page_allocator) {
                return;
            }
            vm.big_page_size = r.Pod<u32>();
            vm.big_page_size_bits = r.Pod<u32>();
            vm.va_range_start = r.Pod<u64>();
            vm.va_range_split = r.Pod<u64>();
            vm.va_range_end = r.Pod<u64>();
            vm.big_page_allocator->LoadState(r);
            vm.small_page_allocator->LoadState(r);
            if (!r.ok) {
                return;
            }
            allocation_map.clear();
            const u32 alloc_count = r.Pod<u32>();
            for (u32 n = 0; n < alloc_count && r.ok; ++n) {
                const u64 key = r.Pod<u64>();
                Allocation a{};
                a.size = r.Pod<u64>();
                a.page_size = r.Pod<u32>();
                a.sparse = r.Pod<u8>() != 0;
                a.big_pages = r.Pod<u8>() != 0;
                const u32 mappings = r.Pod<u32>();
                for (u32 k = 0; k < mappings && r.ok; ++k) {
                    a.mappings.push_back(r.Pod<u64>());
                }
                allocation_map.insert_or_assign(key, std::move(a));
            }
            mapping_map.clear();
            const u32 map_count = r.Pod<u32>();
            for (u32 n = 0; n < map_count && r.ok; ++n) {
                const u64 key = r.Pod<u64>();
                const u32 handle = r.Pod<u32>();
                const u64 offset = r.Pod<u64>();
                const u64 size = r.Pod<u64>();
                const bool fixed = r.Pod<u8>() != 0;
                const bool big_page = r.Pod<u8>() != 0;
                const bool sparse_alloc = r.Pod<u8>() != 0;
                const u64 rel = r.Pod<u64>();
                const u64 base = static_cast<u64>(nvmap.GetHandleAddress(handle));
                mapping_map.insert_or_assign(
                    key, Mapping(handle, static_cast<DAddr>(base + rel), offset, size, fixed,
                                 big_page, sparse_alloc));
            }
            map_buffer_offsets.clear();
            const u32 offset_count = r.Pod<u32>();
            for (u32 n = 0; n < offset_count && r.ok; ++n) {
                map_buffer_offsets.insert(r.Pod<s64>());
            }
            if (!r.ok) {
                return;
            }
            // Only the differences between what is mapped now and what the state had are
            // applied, so a load inside the same run leaves the graphics memory map alone.
            const u32 piece_count = r.Pod<u32>();
            std::vector<SaveStatePiece> wanted;
            for (u32 n = 0; n < piece_count && r.ok; ++n) {
                SaveStatePiece p{};
                p.gpu_addr = r.Pod<u64>();
                p.size = r.Pod<u64>();
                p.offset = r.Pod<u64>();
                p.handle = r.Pod<u32>();
                p.kind = r.Pod<u32>();
                p.type = r.Pod<u8>();
                p.big = r.Pod<u8>();
                wanted.push_back(p);
            }
            if (!r.ok) {
                return;
            }
            const std::vector<SaveStatePiece> current = SaveStateBuildPieces();
            const auto same = [](const SaveStatePiece& a, const SaveStatePiece& b) {
                return a.gpu_addr == b.gpu_addr && a.size == b.size && a.offset == b.offset &&
                       a.handle == b.handle && a.kind == b.kind && a.type == b.type &&
                       a.big == b.big;
            };
            using Key = std::pair<u64, u8>;
            std::map<Key, const SaveStatePiece*> current_index;
            std::map<Key, const SaveStatePiece*> wanted_index;
            for (const auto& p : current) {
                current_index.emplace(Key{p.gpu_addr, p.big}, std::addressof(p));
            }
            for (const auto& p : wanted) {
                wanted_index.emplace(Key{p.gpu_addr, p.big}, std::addressof(p));
            }
            const auto in_index = [&same](const std::map<Key, const SaveStatePiece*>& index,
                                          const SaveStatePiece& p) {
                const auto it = index.find(Key{p.gpu_addr, p.big});
                return it != index.end() && same(*it->second, p);
            };
            std::size_t unmapped = 0;
            std::size_t mapped = 0;
            // Unmap clears big and small pages alike, so it can also wipe a neighbouring piece
            // that was already right; remember what was cleared and map those pieces again.
            std::vector<std::pair<u64, u64>> cleared;
            for (const auto& p : current) {
                if (!in_index(wanted_index, p)) {
                    gmmu->Unmap(p.gpu_addr, p.size);
                    cleared.emplace_back(p.gpu_addr, p.gpu_addr + p.size);
                    ++unmapped;
                }
            }
            const auto was_cleared = [&cleared](const SaveStatePiece& p) {
                return std::any_of(cleared.begin(), cleared.end(), [&p](const auto& range) {
                    return p.gpu_addr < range.second && range.first < p.gpu_addr + p.size;
                });
            };
            std::size_t missing = 0;
            for (const auto& p : wanted) {
                if (in_index(current_index, p) && !was_cleared(p)) {
                    continue;
                }
                if (p.type == 1) {
                    gmmu->MapSparse(p.gpu_addr, p.size, p.big != 0);
                    ++mapped;
                } else if (p.type == 2) {
                    u64 dev = p.offset;
                    if (p.handle != 0) {
                        const u64 base = static_cast<u64>(nvmap.GetHandleAddress(p.handle));
                        if (base == 0) {
                            ++missing;
                            continue;
                        }
                        dev = base + p.offset;
                    }
                    gmmu->Map(p.gpu_addr, static_cast<DAddr>(dev), p.size,
                              static_cast<Tegra::PTEKind>(p.kind), p.big != 0);
                    ++mapped;
                }
            }
            Core::SaveStateHooks::Note("graphics map: " + std::to_string(unmapped) +
                                       " removed, " + std::to_string(mapped) + " set" +
                                       (missing != 0 ? ", " + std::to_string(missing) +
                                                           " without memory"
                                                     : std::string{}));
        });
}

nvhost_as_gpu::~nvhost_as_gpu() {
    Core::SaveStateHooks::Unregister(this);
}

std::vector<nvhost_as_gpu::SaveStatePiece> nvhost_as_gpu::SaveStateBuildPieces() {
    std::vector<Tegra::MemoryManager::SaveStateRun> runs;
    gmmu->SaveStateExport(runs);
    // Describe every mapped piece by handle, as device addresses change between runs.
    std::vector<SaveStatePiece> pieces;
    for (const auto& run : runs) {
        if (run.type != 2) {
            pieces.push_back(SaveStatePiece{run.gpu_addr, run.size, 0, 0, run.kind, run.type,
                                   run.big});
            continue;
        }
        u64 done = 0;
        while (done < run.size) {
            u32 id = 0;
            u64 offset = 0;
            u64 remaining = 0;
            u64 part = run.size - done;
            if (nvmap.SaveStateFindHandle(static_cast<DAddr>(run.dev_addr + done), id,
                                          offset, remaining)) {
                part = (std::min)(part, remaining);
                const u64 unit = run.big ? vm.big_page_size : VM::YUZU_PAGESIZE;
                if (part < unit) {
                    part = unit;
                }
            } else {
                id = 0;
                offset = run.dev_addr + done;
            }
            pieces.push_back(SaveStatePiece{run.gpu_addr + done, part, offset, id, run.kind,
                                   run.type, run.big});
            done += part;
        }
    }
    return pieces;
}

NvResult nvhost_as_gpu::Ioctl1(DeviceFD fd, Ioctl command, std::span<const u8> input,
                               std::span<u8> output) {
    switch (command.group) {
    case 'A':
        switch (command.cmd) {
        case 0x1:
            return WrapFixed(this, &nvhost_as_gpu::BindChannel, input, output);
        case 0x2:
            return WrapFixed(this, &nvhost_as_gpu::AllocateSpace, input, output);
        case 0x3:
            return WrapFixed(this, &nvhost_as_gpu::FreeSpace, input, output);
        case 0x5:
            return WrapFixed(this, &nvhost_as_gpu::UnmapBuffer, input, output);
        case 0x6:
            return WrapFixed(this, &nvhost_as_gpu::MapBufferEx, input, output);
        case 0x8:
            return WrapFixed(this, &nvhost_as_gpu::GetVARegions1, input, output);
        case 0x9:
            return WrapFixed(this, &nvhost_as_gpu::AllocAsEx, input, output);
        case 0x14:
            return WrapVariable(this, &nvhost_as_gpu::Remap, input, output);
        default:
            break;
        }
        break;
    default:
        break;
    }

    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_as_gpu::Ioctl2(DeviceFD fd, Ioctl command, std::span<const u8> input,
                               std::span<const u8> inline_input, std::span<u8> output) {
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

NvResult nvhost_as_gpu::Ioctl3(DeviceFD fd, Ioctl command, std::span<const u8> input,
                               std::span<u8> output, std::span<u8> inline_output) {
    switch (command.group) {
    case 'A':
        switch (command.cmd) {
        case 0x8:
            return WrapFixedInlOut(this, &nvhost_as_gpu::GetVARegions3, input, output,
                                   inline_output);
        default:
            break;
        }
        break;
    default:
        break;
    }
    UNIMPLEMENTED_MSG("Unimplemented ioctl={:08X}", command.raw);
    return NvResult::NotImplemented;
}

void nvhost_as_gpu::OnOpen(NvCore::SessionId session_id, DeviceFD fd) {}
void nvhost_as_gpu::OnClose(DeviceFD fd) {}

NvResult nvhost_as_gpu::AllocAsEx(IoctlAllocAsEx& params) {
    LOG_DEBUG(Service_NVDRV, "called, big_page_size={:#X}", params.big_page_size);

    std::scoped_lock lock(mutex);

    if (vm.initialised) {
        ASSERT_MSG(false, "Cannot initialise an address space twice!");
        return NvResult::InvalidState;
    }

    if (params.big_page_size) {
        if (!std::has_single_bit(params.big_page_size)) {
            LOG_ERROR(Service_NVDRV, "Non power-of-2 big page size: {:#X}!", params.big_page_size);
            return NvResult::BadValue;
        }

        if ((params.big_page_size & VM::SUPPORTED_BIG_PAGE_SIZES) == 0) {
            LOG_ERROR(Service_NVDRV, "Unsupported big page size: {:#X}!", params.big_page_size);
            return NvResult::BadValue;
        }

        vm.big_page_size = params.big_page_size;
        vm.big_page_size_bits = static_cast<u32>(std::countr_zero(params.big_page_size));

        vm.va_range_start = params.big_page_size << VM::VA_START_SHIFT;
    }

    // If this is unspecified then default values should be used
    if (params.va_range_start) {
        vm.va_range_start = params.va_range_start;
        vm.va_range_split = params.va_range_split;
        vm.va_range_end = params.va_range_end;
    }

    const u64 max_big_page_bits = Common::Log2Ceil64(vm.va_range_end);

    const auto start_pages{static_cast<u32>(vm.va_range_start >> VM::PAGE_SIZE_BITS)};
    const auto end_pages{static_cast<u32>(vm.va_range_split >> VM::PAGE_SIZE_BITS)};
    vm.small_page_allocator.emplace(start_pages, end_pages);

    const auto start_big_pages{static_cast<u32>(vm.va_range_split >> vm.big_page_size_bits)};
    const auto end_big_pages{
        static_cast<u32>((vm.va_range_end - vm.va_range_split) >> vm.big_page_size_bits)};
    vm.big_page_allocator.emplace(start_big_pages, end_big_pages);

    gmmu = std::make_shared<Tegra::MemoryManager>(system, max_big_page_bits, vm.va_range_split,
                                                  vm.big_page_size_bits, VM::PAGE_SIZE_BITS);
    system.GPU().InitAddressSpace(*gmmu);
    vm.initialised = true;

    return NvResult::Success;
}

NvResult nvhost_as_gpu::AllocateSpace(IoctlAllocSpace& params) {
    LOG_DEBUG(Service_NVDRV, "called, pages={:X}, page_size={:X}, flags={:X}", params.pages,
              params.page_size, params.flags);

    std::scoped_lock lock(mutex);

    if (!vm.initialised) {
        return NvResult::BadValue;
    }

    if (params.page_size != VM::YUZU_PAGESIZE && params.page_size != vm.big_page_size) {
        return NvResult::BadValue;
    }

    if (params.page_size != vm.big_page_size &&
        ((params.flags & MappingFlags::Sparse) != MappingFlags::None)) {
        UNIMPLEMENTED_MSG("Sparse small pages are not implemented!");
        return NvResult::NotImplemented;
    }

    const u32 page_size_bits{params.page_size == VM::YUZU_PAGESIZE ? VM::PAGE_SIZE_BITS
                                                                   : vm.big_page_size_bits};

    auto& allocator{params.page_size == VM::YUZU_PAGESIZE ? *vm.small_page_allocator
                                                          : *vm.big_page_allocator};

    if ((params.flags & MappingFlags::Fixed) != MappingFlags::None) {
        allocator.AllocateFixed(static_cast<u32>(params.offset >> page_size_bits), params.pages);
    } else {
        params.offset = static_cast<u64>(allocator.Allocate(params.pages)) << page_size_bits;
        if (!params.offset) {
            ASSERT_MSG(false, "Failed to allocate free space in the GPU AS!");
            return NvResult::InsufficientMemory;
        }
    }

    u64 size{static_cast<u64>(params.pages) * params.page_size};

    if ((params.flags & MappingFlags::Sparse) != MappingFlags::None) {
        gmmu->MapSparse(params.offset, size);
    }

    allocation_map[params.offset] = {
        .mappings{},
        .size = size,
        .page_size = params.page_size,
        .sparse = (params.flags & MappingFlags::Sparse) != MappingFlags::None,
        .big_pages = params.page_size != VM::YUZU_PAGESIZE,
    };

    return NvResult::Success;
}

bool nvhost_as_gpu::FreeMappingLocked(u64 offset) noexcept {
    if (auto const it = mapping_map.find(offset); it != mapping_map.end()) {
        auto const mapping = it->second;
        if (!mapping.fixed) {
            auto& allocator{mapping.big_page ? *vm.big_page_allocator : *vm.small_page_allocator};
            u32 page_size_bits{mapping.big_page ? vm.big_page_size_bits : VM::PAGE_SIZE_BITS};
            u32 page_size{mapping.big_page ? vm.big_page_size : VM::YUZU_PAGESIZE};
            u64 aligned_size{Common::AlignUp(mapping.size, page_size)};
            allocator.Free(u32(mapping.offset >> page_size_bits), u32(aligned_size >> page_size_bits));
        }
        nvmap.UnpinHandle(mapping.handle);
        // Sparse mappings shouldn't be fully unmapped, just returned to their sparse state
        // Only FreeSpace can unmap them fully
        if (mapping.sparse_alloc) {
            gmmu->MapSparse(offset, mapping.size, mapping.big_page);
        } else {
            gmmu->Unmap(offset, mapping.size);
        }
        mapping_map.erase(offset);
        return true;
    }
    return false;
}

NvResult nvhost_as_gpu::FreeSpace(IoctlFreeSpace& params) {
    LOG_DEBUG(Service_NVDRV, "called, offset={:X}, pages={:X}, page_size={:X}", params.offset, params.pages, params.page_size);
    std::scoped_lock lock(mutex);
    if (!vm.initialised) {
        return NvResult::BadValue;
    }
    if (auto const it = allocation_map.find(params.offset); it != allocation_map.end()) {
        auto const allocation = it->second;
        if (allocation.page_size != params.page_size || allocation.size != (u64(params.pages) * params.page_size))
            return NvResult::BadValue;

        for (const auto mapping_offset : allocation.mappings)
            if (!FreeMappingLocked(mapping_offset))
                return NvResult::BadValue;

        // Unset sparse flag if required
        if (allocation.sparse)
            gmmu->Unmap(params.offset, allocation.size);

        auto& allocator{params.page_size == VM::YUZU_PAGESIZE ? *vm.small_page_allocator : *vm.big_page_allocator};
        u32 page_size_bits{params.page_size == VM::YUZU_PAGESIZE ? VM::PAGE_SIZE_BITS : vm.big_page_size_bits};

        allocator.Free(u32(params.offset >> page_size_bits), u32(allocation.size >> page_size_bits));
        allocation_map.erase(params.offset);
        return NvResult::Success;
    }
    return NvResult::BadValue;
}

NvResult nvhost_as_gpu::Remap(std::span<IoctlRemapEntry> entries) {
    LOG_DEBUG(Service_NVDRV, "called, num_entries={:#X}", entries.size());

    if (!vm.initialised) {
        return NvResult::BadValue;
    }

    for (const auto& entry : entries) {
        GPUVAddr virtual_address{static_cast<u64>(entry.as_offset_big_pages)
                                 << vm.big_page_size_bits};
        u64 size{static_cast<u64>(entry.big_pages) << vm.big_page_size_bits};

        auto alloc{allocation_map.upper_bound(virtual_address)};

        if (alloc-- == allocation_map.begin() ||
            (virtual_address - alloc->first) + size > alloc->second.size) {
            LOG_WARNING(Service_NVDRV, "Cannot remap into an unallocated region!");
            return NvResult::BadValue;
        }

        if (!alloc->second.sparse) {
            LOG_WARNING(Service_NVDRV, "Cannot remap a non-sparse mapping!");
            return NvResult::BadValue;
        }

        const bool use_big_pages = alloc->second.big_pages;
        if (!entry.handle) {
            gmmu->MapSparse(virtual_address, size, use_big_pages);
        } else {
            auto handle{nvmap.GetHandle(entry.handle)};
            if (!handle) {
                return NvResult::BadValue;
            }

            DAddr base = nvmap.PinHandle(entry.handle, false);
            DAddr device_address{static_cast<DAddr>(
                base + (static_cast<u64>(entry.handle_offset_big_pages) << vm.big_page_size_bits))};

            gmmu->Map(virtual_address, device_address, size,
                      static_cast<Tegra::PTEKind>(entry.kind), use_big_pages);
        }
    }

    return NvResult::Success;
}

NvResult nvhost_as_gpu::MapBufferEx(IoctlMapBufferEx& params) {
    LOG_DEBUG(Service_NVDRV,
              "called, flags={:X}, nvmap_handle={:X}, buffer_offset={}, mapping_size={}"
              ", offset={:#X}",
              params.flags, params.handle, params.buffer_offset, params.mapping_size,
              params.offset);

    std::scoped_lock lock(mutex);

    if (!vm.initialised) {
        return NvResult::BadValue;
    }

    // Remaps a subregion of an existing mapping to a different PA
    if ((params.flags & MappingFlags::Remap) != MappingFlags::None) {
        if (auto const it = mapping_map.find(params.offset); it != mapping_map.end()) {
            auto const mapping = it->second;
            if (mapping.size < params.mapping_size) {
                LOG_WARNING(Service_NVDRV, "Cannot remap a partially mapped GPU address space region: {:#X}", params.offset);
                return NvResult::BadValue;
            }
            u64 gpu_address = u64(params.offset + params.buffer_offset);
            VAddr device_address{mapping.ptr + params.buffer_offset};
            gmmu->Map(gpu_address, device_address, params.mapping_size, Tegra::PTEKind(params.kind), mapping.big_page);
            return NvResult::Success;
        } else {
            LOG_WARNING(Service_NVDRV, "Cannot remap an unmapped GPU address space region: {:#X}", params.offset);
            return NvResult::BadValue;
        }
    }

    auto handle{nvmap.GetHandle(params.handle)};
    if (!handle) {
        return NvResult::BadValue;
    }

    DAddr device_address = DAddr(nvmap.PinHandle(params.handle, false) + params.buffer_offset);
    u64 size{params.mapping_size ? params.mapping_size : handle->orig_size};

    bool big_page{[&]() {
        if (Common::IsAligned(handle->align, vm.big_page_size)) {
            return true;
        } else if (Common::IsAligned(handle->align, VM::YUZU_PAGESIZE)) {
            return false;
        } else {
            ASSERT(false);
            return false;
        }
    }()};

    if ((params.flags & MappingFlags::Fixed) != MappingFlags::None) {
        auto alloc{allocation_map.upper_bound(params.offset)};

        if (alloc-- == allocation_map.begin() ||
            (params.offset - alloc->first) + size > alloc->second.size) {
            ASSERT_MSG(false, "Cannot perform a fixed mapping into an unallocated region!");
            return NvResult::BadValue;
        }

        const bool use_big_pages = alloc->second.big_pages && big_page;
        gmmu->Map(params.offset, device_address, size, static_cast<Tegra::PTEKind>(params.kind), use_big_pages);

        alloc->second.mappings.push_back(params.offset);
        mapping_map.insert_or_assign(params.offset, Mapping(params.handle, device_address, params.offset, size, true, use_big_pages, alloc->second.sparse));
    } else {
        auto& allocator{big_page ? *vm.big_page_allocator : *vm.small_page_allocator};
        u32 page_size{big_page ? vm.big_page_size : VM::YUZU_PAGESIZE};
        u32 page_size_bits{big_page ? vm.big_page_size_bits : VM::PAGE_SIZE_BITS};

        params.offset = u64(allocator.Allocate(u32(Common::AlignUp(size, page_size) >> page_size_bits))) << page_size_bits;
        if (!params.offset) {
            ASSERT_MSG(false, "Failed to allocate free space in the GPU AS!");
            return NvResult::InsufficientMemory;
        }
        gmmu->Map(params.offset, device_address, Common::AlignUp(size, page_size), Tegra::PTEKind(params.kind), big_page);
        mapping_map.insert_or_assign(params.offset, Mapping(params.handle, device_address, params.offset, size, false, big_page, false));
    }

    map_buffer_offsets.insert(params.offset);

    return NvResult::Success;
}

NvResult nvhost_as_gpu::UnmapBuffer(IoctlUnmapBuffer& params) {
    std::scoped_lock lock(mutex);
    if (auto const offset_it = map_buffer_offsets.find(params.offset); offset_it != map_buffer_offsets.end()) {
        LOG_DEBUG(Service_NVDRV, "called, offset={:#X}", params.offset);
        if (!vm.initialised) {
            return NvResult::BadValue;
        }

        auto const it = mapping_map.find(params.offset);
        auto const mapping = it->second;
        if (!mapping.fixed) {
            auto& allocator{mapping.big_page ? *vm.big_page_allocator : *vm.small_page_allocator};
            u32 page_size_bits{mapping.big_page ? vm.big_page_size_bits : VM::PAGE_SIZE_BITS};
            allocator.Free(u32(mapping.offset >> page_size_bits), u32(mapping.size >> page_size_bits));
        }

        // Sparse mappings shouldn't be fully unmapped, just returned to their sparse state
        // Only FreeSpace can unmap them fully
        if (mapping.sparse_alloc) {
            gmmu->MapSparse(params.offset, mapping.size, mapping.big_page);
        } else {
            gmmu->Unmap(params.offset, mapping.size);
        }

        nvmap.UnpinHandle(mapping.handle);
        mapping_map.erase(params.offset);
        map_buffer_offsets.erase(params.offset);
    }
    return NvResult::Success;
}

NvResult nvhost_as_gpu::BindChannel(IoctlBindChannel& params) {
    LOG_DEBUG(Service_NVDRV, "called, fd={:X}", params.fd);

    auto gpu_channel_device = module.GetDevice<nvhost_gpu>(params.fd);
    gpu_channel_device->channel_state->memory_manager = gmmu;
    return NvResult::Success;
}

void nvhost_as_gpu::GetVARegionsImpl(IoctlGetVaRegions& params) {
    params.buf_size = 2 * sizeof(VaRegion);

    params.regions = std::array<VaRegion, 2>{
        VaRegion{
            .offset = vm.small_page_allocator->GetVAStart() << VM::PAGE_SIZE_BITS,
            .page_size = VM::YUZU_PAGESIZE,
            ._pad0_{},
            .pages = vm.small_page_allocator->GetVALimit() - vm.small_page_allocator->GetVAStart(),
        },
        VaRegion{
            .offset = vm.big_page_allocator->GetVAStart() << vm.big_page_size_bits,
            .page_size = vm.big_page_size,
            ._pad0_{},
            .pages = vm.big_page_allocator->GetVALimit() - vm.big_page_allocator->GetVAStart(),
        },
    };
}

NvResult nvhost_as_gpu::GetVARegions1(IoctlGetVaRegions& params) {
    LOG_DEBUG(Service_NVDRV, "called, buf_addr={:X}, buf_size={:X}", params.buf_addr, params.buf_size);

    std::scoped_lock lock(mutex);

    if (!vm.initialised) {
        return NvResult::BadValue;
    }

    GetVARegionsImpl(params);

    return NvResult::Success;
}

NvResult nvhost_as_gpu::GetVARegions3(IoctlGetVaRegions& params, std::span<VaRegion> regions) {
    LOG_DEBUG(Service_NVDRV, "called, buf_addr={:X}, buf_size={:X}", params.buf_addr,
              params.buf_size);

    std::scoped_lock lock(mutex);

    if (!vm.initialised) {
        return NvResult::BadValue;
    }

    GetVARegionsImpl(params);

    const size_t num_regions = (std::min)(params.regions.size(), regions.size());
    for (size_t i = 0; i < num_regions; i++) {
        regions[i] = params.regions[i];
    }

    return NvResult::Success;
}

Kernel::KEvent* nvhost_as_gpu::QueryEvent(u32 event_id) {
    LOG_CRITICAL(Service_NVDRV, "Unknown AS GPU Event {}", event_id);
    return nullptr;
}

} // namespace Service::Nvidia::Devices
