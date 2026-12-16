// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <span>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "common/common_types.h"
#include "common/savestate/map_diff.h"
#include "common/savestate/memory_image.h"

namespace Core {
class System;
}

namespace Kernel {
class KProcess;
}

namespace Core::SaveState {

/// The ranges of guest physical memory that can hold data, as offsets into the backing memory:
/// every 64 KiB granule that the kernel's page allocator handed out, and the kernel's own
/// regions (object slabs, page heap management). The memory image of a save state holds these.
[[nodiscard]] std::vector<Common::SaveState::MemoryRange> GuestMemoryRanges(System& system);

/// The counts and times of a memory image's save (`restore` false) or restore, for a report.
[[nodiscard]] nlohmann::json MemoryImageJson(const Common::SaveState::MemoryImageStats& stats,
                                             bool restore);

/// One block of a process's memory map.
struct MapBlock {
    u64 address{};
    u64 size{};
    u32 state{};
    u32 permission{};
    u32 attribute{};
    u16 ipc_lock_count{};
    u16 device_use_count{};
    bool executable{};

    bool operator==(const MapBlock&) const = default;
};

/// The mapped blocks of a process, in address order.
[[nodiscard]] std::vector<MapBlock> MemoryMap(Kernel::KProcess& process);

/// The host side of a process's page table: each run of pages with the memory it shows. The
/// target is an offset into the backing memory (DeviceMemory::buffer). The tag holds the
/// read, write and execute permissions. The page table entries and fastmem maps are host state.
inline constexpr u64 HostMapRead = 1;
inline constexpr u64 HostMapWrite = 2;
inline constexpr u64 HostMapExecute = 4;
[[nodiscard]] std::vector<Common::SaveState::MapRun> HostMap(System& system,
                                                            Kernel::KProcess& process);

/// Changes the host side of the page table: the page table entries and the fastmem maps. The
/// kernel's records and the page reference counts are not touched. A load calls it with the
/// change from the present table to the table of the save, and with that table (`result`).
void ApplyHostMap(System& system, Kernel::KProcess& process,
                  const Common::SaveState::MapChange& change,
                  std::span<const Common::SaveState::MapRun> result, size_t* mapped = nullptr);

/// Restore the software translations needed to release pages after a failed host remap.
void RestoreHostTranslations(System& system, Kernel::KProcess& process,
                             std::span<const Common::SaveState::MapRun> changed,
                             std::span<const Common::SaveState::MapRun> removed) noexcept;

/// A hash of all executable memory of a process. A load compares it with the hash of the save:
/// when they are equal, the JIT code caches still fit and stay.
[[nodiscard]] u64 CodeHash(Kernel::KProcess& process);

} // namespace Core::SaveState
