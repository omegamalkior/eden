// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace Kernel {

class KernelCore;
class KProcess;
class KThread;

/// Experimental in-session save states.
/// The emulated system must be paused while Save/Load are called.
struct SaveStateAccess {
    /// Fails with a message starting with "busy:" if a game thread is in the middle of a
    /// system call that cannot be captured; the caller should run the game briefly and retry.
    static bool Save(Core::System& system, std::string& message, bool require_quiescent = true);
    static bool Load(Core::System& system, std::string& message);
    /// Returns the file slot for this title and exact build. Loading never creates directories.
    static std::string SlotPath(const std::string& root, u64 title, bool save);
    /// True means a new capture was queued. A retry writes the previous capture instead.
    static bool SaveToFile(Core::System& system, const std::string& path, std::string& message,
                           bool* retrying = nullptr);
    enum class FileWriteStatus { Idle, Writing, Saved, Failed, Conflict };
    static FileWriteStatus GetFileWriteStatus();
    /// Wait for publication and return the failure, if any, without discarding the capture.
    static std::string FinishFileWrite();
    static bool LoadFromFile(Core::System& system, const std::string& path, std::string& message);
    static void Discard();
    /// 0 = nothing captured, 1 = captured in this session, 2 = came from a state file.
    static int SnapshotKind();
    /// True if the state in memory also holds everything its state file holds.
    static bool HoldsFileState();
    /// Milliseconds spent waiting for the background file writer since the last call.
    static s64 TakeWriterWaitMs();
    /// True (with the reason in message) while a game thread is in the middle of a system call.
    static bool Busy(Core::System& system, std::string& message);
    /// Experimental: rebuild game threads on load instead of restoring their host stacks.
    static void SetThreadRebuild(bool enabled);
    /// Diagnostic report about the paused system (object layout and host pointer usage).
    static std::string Census(Core::System& system);
    /// Diagnostic list of the game's threads (state, program counter, current system call).
    static std::string ThreadReport(Core::System& system);

private:
    template <typename Prepare>
    static bool Capture(Core::System& system, std::string& message, bool require_quiescent,
                        Prepare&& prepare);
    static bool ReadCheckpoint(Core::System& system, const std::string& path, std::string& message);
    static bool LoadImpl(Core::System& system, std::string& message);
    static void EnumAllSlabs(KernelCore& kernel, void* slab_infos);
    static void BuildKnownRanges(KernelCore& kernel, std::vector<std::pair<u64, u64>>& out);
    static void CollectFixups(Core::System& system, void* snapshot);
    static void EnumThreads(KernelCore& kernel, std::vector<KThread*>& out);
    template <typename T>
    static bool AdoptSlot(KernelCore& kernel, uintptr_t p);
    template <typename T>
    static void EnumSlab(KernelCore& kernel, std::vector<uintptr_t>& out, std::size_t& obj_size,
                         uintptr_t& start);
    template <typename T>
    static void CensusSlab(KernelCore& kernel, const char* name, void* classifier,
                           std::string& out);
    static void BuildLayout(KProcess* process, std::vector<u64>& out);
    static void CollectRegions(KernelCore& kernel,
                               std::vector<std::pair<void*, std::size_t>>& list);
};

} // namespace Kernel
