// SPDX-FileCopyrightText: Copyright 2026 omegamalkior
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <functional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Core::SaveStateHooks {

/// Bumped after every save state load.
inline std::atomic<u64> g_load_epoch{0};

/// Set for a load whose state comes from another run, or that changed the game's memory layout.
/// Graphics memory handles of this run that happen to look like the state's are then not kept:
/// their device mapping still shows the memory pages from before the load.
inline std::atomic<bool> g_rebuild_graphics{false};

/// True while LoadImpl has temporarily moved out the live page table to overwrite guest RAM.
/// Background threads (such as ADSP AudioRenderer) must not dereference the page table during this
/// window.
inline std::atomic<bool> g_restoring_ram{false};

/// Steady-clock timestamp (ms) until which audio output is silenced after a save-state load,
/// followed by a short smooth fade-in so stale post-load audio buffers cannot blast loud noise.
inline std::atomic<s64> g_audio_mute_until_ms{0};

/// True the first time state is seen after the latest save state load. Host code that keeps
/// working state inside game memory (audio effect delay lines, for example) uses it to rebuild
/// that state once, since the restored memory may hold another run's state.
inline bool FirstUseSinceLoad(const void* state) {
    const u64 epoch = g_load_epoch.load(std::memory_order_acquire);
    if (epoch == 0) {
        return false;
    }
    static std::mutex lock;
    static u64 seen_epoch = 0;
    static std::unordered_set<const void*> done;
    std::scoped_lock lk{lock};
    if (seen_epoch != epoch) {
        done.clear();
        seen_epoch = epoch;
    }
    return done.insert(state).second;
}

/// Small byte writer/reader used by host-side components to describe their state.
struct Writer {
    std::vector<u8> data;
    template <typename T>
    void Pod(const T& v) {
        const auto* p = reinterpret_cast<const u8*>(std::addressof(v));
        data.insert(data.end(), p, p + sizeof(T));
    }
};

struct Reader {
    std::span<const u8> data;
    std::size_t pos{};
    bool ok{true};
    template <typename T>
    T Pod() {
        T v{};
        if (pos + sizeof(T) > data.size()) {
            ok = false;
            return v;
        }
        std::memcpy(static_cast<void*>(std::addressof(v)), data.data() + pos, sizeof(T));
        pos += sizeof(T);
        return v;
    }
};

using SaveFn = std::function<void(Writer&)>;
using LoadFn = std::function<void(Reader&)>;

/// Host-side objects register themselves here (in creation order) so that a state file can carry
/// the part of their state the game depends on.
void Register(const std::string& name, const void* owner, SaveFn save, LoadFn load);
void Unregister(const void* owner);

/// Ties the callbacks an object registered to that object's lifetime. Declared as the last
/// member, it registers when everything else is constructed and unregisters before anything else
/// is destroyed.
class Registration {
public:
    explicit Registration(const void* owner_) : owner{owner_} {}
    template <typename Fn>
    Registration(const void* owner_, Fn&& register_callbacks) : owner{owner_} {
        register_callbacks();
    }
    ~Registration() {
        Unregister(owner);
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;

private:
    const void* owner;
};

/// (name, index among objects of that name, data)
struct Blob {
    std::string name;
    u32 index{};
    std::vector<u8> data;
};
std::vector<Blob> SaveAll();
/// Memory that lives at a different host address than in the run that made the state file.
void AddRelocation(u64 old_base, u64 new_base, u64 size);
/// Returns the moved address for a pointer inside a relocated block (or the value unchanged).
u64 RelocateAddress(u64 address);
template <typename T>
void Relocate(T*& pointer) {
    pointer = reinterpret_cast<T*>(static_cast<uintptr_t>(
        RelocateAddress(static_cast<u64>(reinterpret_cast<uintptr_t>(pointer)))));
}
/// Runs after every component has loaded its part.
void RegisterPost(const void* owner, std::function<void()> fn);

/// Names a kernel object created by host code (service events, mostly). A load uses this to
/// tell service events, which stay as they are, from events the game created itself.
void NameObject(const void* object, const std::string& name);
std::string ObjectName(const void* object);

/// Remarks from components while loading; shown with the load result.
void Note(const std::string& text);
/// True once a state file has been loaded into this process.
bool LoadedFromFile();
/// Number of currently registered host-side save-state hooks.
std::size_t RegisteredCount();
/// Returns a short report.
std::string LoadAll(const std::vector<Blob>& blobs);

} // namespace Core::SaveStateHooks
