// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/common_types.h"
#include "common/savestate/map_diff.h"
#include "common/savestate/state_file.h"

namespace Common::SaveState {
class MemoryStoreLock;
class Progress;
}

namespace Core {
class System;
}

namespace Core::SaveState {

/// The kernel of a stopped machine as a file, for a load in another process: the memory of the slab
/// heaps, and each entry of the kernel's host state list (KernelCore::CaptureHostState) in the
/// order of the list, the wait lists of the objects that the game's threads wait on
/// (WaitListsAtStop), and the host side of the game's page table (HostMap). `guest_time_ns` is the
/// guest time at which the machine stopped (StopPoint::GuestTimeNs): the due times of the timer
/// events in the list count from it. Nothing is changed. The machine must be stopped, or have no
/// running thread.
[[nodiscard]] nlohmann::json SaveKernelImageAtStop(System& system,
                                                   const std::filesystem::path& path,
                                                   s64 guest_time_ns);

/// A file of SaveKernelImageAtStop, read and unpacked one time for all the calls of a load:
/// its check, its host map and the load itself. `layout` is data of the file: each call checks
/// what it uses.
struct KernelImageFile {
    Common::SaveState::StateFile file;
    nlohmann::json layout;
    /// For the report, in ms: the read of the file, the unpack of its blocks, the parse of the
    /// layout.
    nlohmann::json step_ms;

    /// Empty when this boot can use the saved build and game.
    [[nodiscard]] std::string CheckIdentity(const System& system) const;
};

/// The file at `path`, or no answer with the reason in `error`: no file, a file of another
/// version, or a damaged one.
[[nodiscard]] std::optional<KernelImageFile> ReadKernelImage(const std::filesystem::path& path,
                                                             std::string& error);

using ThreadRebuilder = std::function<void(const nlohmann::json& wait_lists)>;
/// Resources of one load. Pass the same object to the check and the load of the same file.
struct PreparedHostState {
    std::map<size_t, std::function<void()>> steps;
};

/// Puts the kernel of a file of SaveKernelImageAtStop into this machine: the slab heaps and
/// each entry of the host state list, with every pointer moved to its place in this process.
///
/// - A pointer into guest memory or into the module moves with its base. A pointer to host
///   memory moves when an anchor has it (HostAnchorsAtStop).
/// - Any other host pointer of the file cannot be used here. In a kernel object it becomes
///   null and the report counts it by field: a rule by member must set it. In an entry of the
///   list, this machine's own word stays. In a list of pointers, this machine's own host
///   pointers stay and the file's are left out.
///
/// - The members of a thread, a process and a process's own system resource that belong to the
///   host process (ForEachHostMember) keep this machine's bytes, when this machine has an
///   object at the same slot. A thread that only the file has gets new ones
///   (KThread::MakeHostMembers): it has no host stack. A process that only one side has makes
///   the load refuse.
///
/// The machine must be of the file's build, with its slab heaps at the file's places, and
/// stopped or with no running thread. A full load applies the host map inside rebuild.
///
/// The scheduled core timing events: a type that the list names (HostCapture::Timer) gets the
/// file's events. Every other event of this machine stays (SetLoadedTimers). `guest_time_ns`
/// is the guest time at which this machine stopped. The caller sets guest time to the
/// report's "timers.guest_time_ns", the stop time of the saving boot.
/// The load checks the file before writing any bytes. If a later step fails, the report
/// indicates that the machine can no longer run.
///
/// `memory_image`, when given, locks the memory image of the saving boot's guest memory
/// (Common::SaveState::WriteMemoryImage with GuestMemoryRanges). The kernel image supplies the
/// fixed slab region. Guest memory outside the heaps must contain no pointers to the saving
/// process. The load checks both images before making any changes.
///
/// With `check_only` the call ends after the checks: it changes nothing and returns
/// {"checked": true}, or the error. A caller that must change other things first (the GPU
/// maps of a whole load) asks this way if the load will be refused.
///
/// `progress`, when given, moves with the memory image's restore.
///
/// For a full restore, rebuild installs the stacks and waits after the kernel roots
/// are ready. If it throws before publishing them, the live lists and slabs go back.
///
/// The report has "step_ms": where the time of the call went.
[[nodiscard]] nlohmann::json LoadKernelImageAtStop(
    System& system, const KernelImageFile& file, s64 guest_time_ns,
    Common::SaveState::MemoryStoreLock* memory_image = nullptr, bool check_only = false,
    Common::SaveState::Progress* progress = nullptr, const ThreadRebuilder& rebuild = {},
    PreparedHostState* prepared = nullptr);
/// The same with the file at `path`.
[[nodiscard]] nlohmann::json LoadKernelImageAtStop(System& system,
                                                   const std::filesystem::path& path,
                                                   s64 guest_time_ns,
                                                   const std::filesystem::path& memory_image = {},
                                                   bool check_only = false);

/// The host map of the saving boot from a file of SaveKernelImageAtStop: what the load report
/// has as "host_map", for a caller that needs it before the load. Or an object with "error".
[[nodiscard]] nlohmann::json ReadKernelImageHostMap(const KernelImageFile& file);

struct HostMapRestore {
    std::vector<Common::SaveState::MapRun> saved;
    Common::SaveState::MapChange change;
    /// The address ranges that the GPU must map again, in order without overlap.
    std::vector<Common::SaveState::MapRun> changed;
};

/// Prepare the CPU map before any mutation. No answer if the file's map is not usable.
[[nodiscard]] std::optional<HostMapRestore> PlanHostMapRestore(
    System& system, std::span<const Common::SaveState::MapRun> own, const nlohmann::json& file_map);

/// Apply the map inside the kernel rollback window. Restore the live translations
/// if the map or the thread rebuild fails before the new stacks are published.
void CommitHostMap(System& system, std::span<const Common::SaveState::MapRun> own,
                   HostMapRestore& plan, const std::function<void()>& rebuild);

/// The host page table of the game after a load from another boot. The kernel's records of
/// the game's memory map come with the kernel image. The page table entries and the fastmem
/// maps are host state of this process, and they still show this machine's own map.
///
/// `own` is HostMap of the game from BEFORE the kernel load: after it the kernel's records are
/// the file's, and this machine's own map cannot be listed any more. `file_map` is the
/// "host_map" of the load report (HostMap of the saving boot). It is data of a file: each run
/// must lie in the game's address space and in guest memory, or nothing is changed.
/// The machine must be stopped. Returns an empty string on success or an error message.
[[nodiscard]] std::string ApplyLoadedHostMap(System& system,
                                             std::span<const Common::SaveState::MapRun> own,
                                             const nlohmann::json& file_map);

} // namespace Core::SaveState
