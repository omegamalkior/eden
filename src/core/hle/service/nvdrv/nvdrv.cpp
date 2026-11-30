// SPDX-FileCopyrightText: 2021 yuzu Emulator Project
// SPDX-FileCopyrightText: 2021 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>
#include <vector>
#include <utility>

#include <fmt/ranges.h>
#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/devices/nvdevice.h"
#include "core/hle/service/nvdrv/devices/nvdisp_disp0.h"
#include "core/hle/service/nvdrv/devices/nvhost_as_gpu.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl_gpu.h"
#include "core/hle/service/nvdrv/devices/nvhost_gpu.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvdec.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvdec_common.h"
#include "core/hle/service/nvdrv/devices/nvhost_nvjpg.h"
#include "core/hle/service/nvdrv/devices/nvhost_vic.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/savestate_hooks.h"
#include "video_core/host1x/host1x.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nvdrv/nvmemp.h"
#include "core/hle/service/nvnflinger/nvnflinger.h"
#include "core/hle/service/server_manager.h"
#include "video_core/gpu.h"

namespace Service::Nvidia {

EventInterface::EventInterface(Module& module_) : module{module_}, guard{}, on_signal{} {}

EventInterface::~EventInterface() = default;

Kernel::KEvent* EventInterface::CreateEvent(std::string name) {
    Kernel::KEvent* new_event = module.service_context.CreateEvent(std::move(name));
    return new_event;
}

void EventInterface::FreeEvent(Kernel::KEvent* event) {
    module.service_context.CloseEvent(event);
}

void LoopProcess(Core::System& system) {
    auto server_manager = std::make_unique<ServerManager>(system);
    auto module = std::make_shared<Module>(system);
    const auto NvdrvInterfaceFactoryForApplication = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv");
    };
    const auto NvdrvInterfaceFactoryForApplets = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv:a");
    };
    const auto NvdrvInterfaceFactoryForSysmodules = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv:s");
    };
    const auto NvdrvInterfaceFactoryForTesting = [&, module] {
        return std::make_shared<NVDRV>(system, module, "nvdrv:t");
    };
    server_manager->RegisterNamedService("nvdrv", NvdrvInterfaceFactoryForApplication);
    server_manager->RegisterNamedService("nvdrv:a", NvdrvInterfaceFactoryForApplets);
    server_manager->RegisterNamedService("nvdrv:s", NvdrvInterfaceFactoryForSysmodules);
    server_manager->RegisterNamedService("nvdrv:t", NvdrvInterfaceFactoryForTesting);
    server_manager->RegisterNamedService("nvmemp", std::make_shared<NVMEMP>(system));
    ServerManager::RunServer(std::move(server_manager));
}

Module::Module(Core::System& system)
    : container{system.Host1x()}, service_context{system, "nvdrv"}, events_interface{*this} {
    builders["/dev/nvhost-as-gpu"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_as_gpu>(system, *this, container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-gpu"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_gpu>(system, events_interface, container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-ctrl-gpu"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_ctrl_gpu>(system, events_interface);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvmap"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvmap>(system, container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvdisp_disp0"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvdisp_disp0>(system, container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-ctrl"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_ctrl>(system, events_interface, container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-nvdec"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_nvdec>(system, container);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-nvjpg"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_nvjpg>(system);
        return open_files.emplace(fd, std::move(device)).first;
    };
    builders["/dev/nvhost-vic"] = [this, &system](DeviceFD fd) {
        auto device = std::make_shared<Devices::nvhost_vic>(system, container);
        return open_files.emplace(fd, std::move(device)).first;
    };

    // Save states: the game refers to its graphics devices by file descriptor number, so the
    // table of open descriptors travels with a state file. Devices the state has but this run
    // does not (video decoders, mostly) are opened again under the same number; ones only this
    // run has are closed.
    Core::SaveStateHooks::Register(
        "nvdrv_fds", this,
        [this, &system](Core::SaveStateHooks::Writer& w) {
            w.Pod(static_cast<s32>(next_fd));
            w.Pod(static_cast<u32>(open_files.size()));
            for (auto& entry : open_files) {
                const DeviceFD fd = entry.first;
                const auto name_it = fd_names.find(fd);
                const std::string name = name_it != fd_names.end() ? name_it->second : "";
                std::array<u32, 4> fields{};
                entry.second->SaveStateFields(fields, false);
                w.Pod(static_cast<s32>(fd));
                w.Pod(static_cast<u32>(name.size()));
                w.data.insert(w.data.end(), name.begin(), name.end());
                w.Pod(fields);
                std::vector<u8> regs;
                system.Host1x().SaveStateDevice(fd, regs);
                w.Pod(static_cast<u32>(regs.size()));
                w.data.insert(w.data.end(), regs.begin(), regs.end());
            }
        },
        [this, &system](Core::SaveStateHooks::Reader& r) {
            struct Saved {
                std::string name;
                std::array<u32, 4> fields{};
                std::vector<u8> regs;
            };
            const s32 saved_next = r.Pod<s32>();
            const u32 count = r.Pod<u32>();
            if (!r.ok || count > 4096) {
                r.ok = false;
                return;
            }
            ankerl::unordered_dense::map<DeviceFD, Saved> saved;
            for (u32 n = 0; n < count; ++n) {
                const DeviceFD fd = r.Pod<s32>();
                const u32 len = r.Pod<u32>();
                if (!r.ok || len > 256 || r.pos + len > r.data.size()) {
                    r.ok = false;
                    return;
                }
                Saved e;
                e.name.assign(reinterpret_cast<const char*>(r.data.data() + r.pos), len);
                r.pos += len;
                e.fields = r.Pod<std::array<u32, 4>>();
                const u32 regs_size = r.Pod<u32>();
                if (!r.ok || regs_size > (1U << 20) || r.pos + regs_size > r.data.size()) {
                    r.ok = false;
                    return;
                }
                e.regs.assign(r.data.data() + r.pos, r.data.data() + r.pos + regs_size);
                r.pos += regs_size;
                saved.emplace(fd, std::move(e));
            }
            if (!r.ok) {
                return;
            }
            const auto is_video = [](const std::string& name) {
                return name.find("nvdec") != std::string::npos ||
                       name.find("vic") != std::string::npos ||
                       name.find("nvjpg") != std::string::npos;
            };
            // Close what the state does not have, and video devices in any case (their decoder
            // belongs to a different stream).
            std::vector<DeviceFD> to_close;
            for (auto& entry : open_files) {
                const auto name_it = fd_names.find(entry.first);
                const std::string name = name_it != fd_names.end() ? name_it->second : "";
                const auto it = saved.find(entry.first);
                if (it == saved.end() || it->second.name != name || is_video(name)) {
                    to_close.push_back(entry.first);
                }
            }
            for (const DeviceFD fd : to_close) {
                const auto itr = open_files.find(fd);
                itr->second->OnClose(fd);
                open_files.erase(itr);
                fd_names.erase(fd);
            }
            std::size_t opened = 0;
            std::size_t missing = 0;
            for (auto& [fd, e] : saved) {
                if (open_files.find(fd) != open_files.end()) {
                    continue;
                }
                const auto builder = builders.find(e.name);
                if (builder == builders.end() || !is_video(e.name)) {
                    // Only video devices can be brought back from nothing.
                    ++missing;
                    continue;
                }
                auto device = builder->second(fd)->second;
                device->SaveStateFields(e.fields, true);
                fd_names[fd] = e.name;
                device->OnOpen(last_session_id, fd);
                if (!e.regs.empty()) {
                    system.Host1x().LoadStateDevice(fd, e.regs.data(), e.regs.size());
                }
                ++opened;
            }
            next_fd = saved_next;
            if (!to_close.empty() || opened != 0 || missing != 0) {
                std::string note = "devices: " + std::to_string(to_close.size()) + " closed, " +
                                   std::to_string(opened) + " reopened";
                if (missing != 0) {
                    note += ", " + std::to_string(missing) + " could not be restored";
                }
                Core::SaveStateHooks::Note(note);
            }
        });
}

Module::~Module() {
    Core::SaveStateHooks::Unregister(this);
}

NvResult Module::VerifyFD(DeviceFD fd) const {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    if (open_files.find(fd) == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return NvResult::Success;
}

DeviceFD Module::Open(const std::string& device_name, NvCore::SessionId session_id) {
    auto it = builders.find(device_name);
    if (it == builders.end()) {
        LOG_ERROR(Service_NVDRV, "Trying to open unknown device {}", device_name);
        return INVALID_NVDRV_FD;
    }

    const DeviceFD fd = next_fd++;
    auto& builder = it->second;
    auto device = builder(fd)->second;
    fd_names[fd] = device_name;
    last_session_id = session_id;

    device->OnOpen(session_id, fd);

    return fd;
}

NvResult Module::Ioctl1(DeviceFD fd, Ioctl command, std::span<const u8> input,
                        std::span<u8> output) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return itr->second->Ioctl1(fd, command, input, output);
}

NvResult Module::Ioctl2(DeviceFD fd, Ioctl command, std::span<const u8> input,
                        std::span<const u8> inline_input, std::span<u8> output) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return itr->second->Ioctl2(fd, command, input, inline_input, output);
}

NvResult Module::Ioctl3(DeviceFD fd, Ioctl command, std::span<const u8> input, std::span<u8> output,
                        std::span<u8> inline_output) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    return itr->second->Ioctl3(fd, command, input, output, inline_output);
}

NvResult Module::Close(DeviceFD fd) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    itr->second->OnClose(fd);

    open_files.erase(itr);
    fd_names.erase(fd);

    return NvResult::Success;
}

NvResult Module::QueryEvent(DeviceFD fd, u32 event_id, Kernel::KEvent*& event) {
    if (fd < 0) {
        LOG_ERROR(Service_NVDRV, "Invalid DeviceFD={}!", fd);
        return NvResult::InvalidState;
    }

    const auto itr = open_files.find(fd);

    if (itr == open_files.end()) {
        LOG_ERROR(Service_NVDRV, "Could not find DeviceFD={}!", fd);
        return NvResult::NotImplemented;
    }

    event = itr->second->QueryEvent(event_id);
    if (!event) {
        return NvResult::BadParameter;
    }
    return NvResult::Success;
}

} // namespace Service::Nvidia
