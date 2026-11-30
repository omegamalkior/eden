// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/core.h"
#include "core/hle/kernel/k_shared_memory.h"
#include "hid_core/hid_result.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/shared_memory_format.h"
#include <string>

#include "core/savestate_hooks.h"
#include "hid_core/resources/shared_memory_holder.h"

namespace Service::HID {
SharedMemoryHolder::SharedMemoryHolder() {}

SharedMemoryHolder::~SharedMemoryHolder() {
    Finalize();
}

Result SharedMemoryHolder::Initialize(Core::System& system) {
    shared_memory = Kernel::KSharedMemory::Create(system.Kernel());
    const Result result = shared_memory->Initialize(
        system.DeviceMemory(), nullptr, Kernel::Svc::MemoryPermission::None,
        Kernel::Svc::MemoryPermission::Read, sizeof(SharedMemoryFormat));
    if (result.IsError()) {
        return result;
    }
    Kernel::KSharedMemory::Register(system.Kernel(), shared_memory);

    is_created = true;
    is_mapped = true;
    address = std::construct_at(reinterpret_cast<SharedMemoryFormat*>(shared_memory->GetPointer()));
    // Save states: remember where the controller data lives so a load can tell if it moved.
    Core::SaveStateHooks::Register(
        "hid_shmem", this,
        [this](Core::SaveStateHooks::Writer& w) {
            w.Pod(static_cast<u64>(reinterpret_cast<uintptr_t>(address)));
        },
        [this](Core::SaveStateHooks::Reader& r) {
            const u64 saved = r.Pod<u64>();
            const u64 now = static_cast<u64>(reinterpret_cast<uintptr_t>(address));
            if (r.ok && saved != 0 && now != 0 && saved != now) {
                // The game's view of this memory is where the saved run had it.
                Core::SaveStateHooks::AddRelocation(now, saved, sizeof(SharedMemoryFormat));
                address = reinterpret_cast<SharedMemoryFormat*>(static_cast<uintptr_t>(saved));
                Core::SaveStateHooks::Note("controller memory re-pointed");
            }
        });
    return ResultSuccess;
}

void SharedMemoryHolder::Finalize() {
    Core::SaveStateHooks::Unregister(this);
    if (address != nullptr) {
        shared_memory->Close();
    }
    is_created = false;
    is_mapped = false;
    address = nullptr;
}

bool SharedMemoryHolder::IsMapped() {
    return is_mapped;
}

SharedMemoryFormat* SharedMemoryHolder::GetAddress() {
    return address;
}

Kernel::KSharedMemory* SharedMemoryHolder::GetHandle() {
    return shared_memory;
}
} // namespace Service::HID
