// SPDX-FileCopyrightText: Copyright 2026 omegamalkior
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <map>
#include <mutex>

#include "core/savestate_hooks.h"

namespace Core::SaveStateHooks {

namespace {
struct Entry {
    std::string name;
    const void* owner;
    SaveFn save;
    LoadFn load;
};
std::mutex g_hooks_mutex;
std::atomic<bool> g_loaded_from_file{false};
std::vector<Entry>& Entries() {
    static std::vector<Entry> entries;
    return entries;
}
} // namespace

namespace {
std::string g_notes;
struct Relocation {
    u64 old_base;
    u64 new_base;
    u64 size;
};
std::vector<Relocation> g_relocations;
struct Post {
    const void* owner;
    std::function<void()> fn;
};
std::vector<Post>& Posts() {
    static std::vector<Post> posts;
    return posts;
}
} // namespace

void Register(const std::string& name, const void* owner, SaveFn save, LoadFn load) {
    std::scoped_lock lk{g_hooks_mutex};
    Entries().push_back(Entry{name, owner, std::move(save), std::move(load)});
}

namespace {
std::map<const void*, std::string>& ObjectNames() {
    static std::map<const void*, std::string> names;
    return names;
}
} // namespace

void NameObject(const void* object, const std::string& name) {
    std::scoped_lock lk{g_hooks_mutex};
    ObjectNames()[object] = name;
}

std::string ObjectName(const void* object) {
    std::scoped_lock lk{g_hooks_mutex};
    const auto it = ObjectNames().find(object);
    return it != ObjectNames().end() ? it->second : std::string{};
}

void Unregister(const void* owner) {
    std::scoped_lock lk{g_hooks_mutex};
    std::erase_if(Entries(), [owner](const Entry& e) { return e.owner == owner; });
    std::erase_if(Posts(), [owner](const Post& e) { return e.owner == owner; });
}

std::vector<Blob> SaveAll() {
    std::vector<Entry> copy;
    {
        std::scoped_lock lk{g_hooks_mutex};
        copy = Entries();
    }
    std::vector<Blob> out;
    std::map<std::string, u32> counts;
    for (const Entry& e : copy) {
        Writer w;
        e.save(w);
        out.push_back(Blob{e.name, counts[e.name]++, std::move(w.data)});
    }
    return out;
}

void AddRelocation(u64 old_base, u64 new_base, u64 size) {
    std::scoped_lock lk{g_hooks_mutex};
    g_relocations.push_back(Relocation{old_base, new_base, size});
}

u64 RelocateAddress(u64 address) {
    std::scoped_lock lk{g_hooks_mutex};
    for (const Relocation& r : g_relocations) {
        if (address >= r.old_base && address < r.old_base + r.size) {
            return address - r.old_base + r.new_base;
        }
    }
    return address;
}

void RegisterPost(const void* owner, std::function<void()> fn) {
    std::scoped_lock lk{g_hooks_mutex};
    Posts().push_back(Post{owner, std::move(fn)});
}

void Note(const std::string& text) {
    std::scoped_lock lk{g_hooks_mutex};
    g_notes += "; " + text;
}

bool LoadedFromFile() {
    return g_loaded_from_file.load(std::memory_order_relaxed);
}

std::size_t RegisteredCount() {
    std::scoped_lock lk{g_hooks_mutex};
    return Entries().size();
}

std::string LoadAll(const std::vector<Blob>& blobs) {
    g_loaded_from_file.store(true);
    std::vector<Entry> copy;
    std::vector<Post> posts;
    {
        std::scoped_lock lk{g_hooks_mutex};
        copy = Entries();
        posts = Posts();
        g_relocations.clear();
    }
    std::map<std::string, u32> counts;
    u32 applied = 0;
    u32 missing = 0;
    u32 bad = 0;
    for (const Entry& e : copy) {
        const u32 index = counts[e.name]++;
        bool found = false;
        for (const Blob& b : blobs) {
            if (b.name == e.name && b.index == index) {
                Reader r{std::span<const u8>(b.data.data(), b.data.size())};
                e.load(r);
                if (r.ok) {
                    ++applied;
                } else {
                    ++bad;
                }
                found = true;
                break;
            }
        }
        if (!found) {
            ++missing;
        }
    }
    for (const Post& post : posts) {
        post.fn();
    }
    std::string text = std::to_string(applied) + " host parts restored";
    {
        std::scoped_lock lk{g_hooks_mutex};
        text += g_notes;
        g_notes.clear();
    }
    if (missing != 0) {
        text += ", " + std::to_string(missing) + " not in file";
    }
    if (bad != 0) {
        text += ", " + std::to_string(bad) + " unreadable";
    }
    return text;
}

} // namespace Core::SaveStateHooks
