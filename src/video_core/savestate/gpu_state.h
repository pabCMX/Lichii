// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "common/savestate/map_diff.h"
#include "common/savestate/memory_image.h"
#include "video_core/rasterizer_download_area.h"
#include "video_core/suspended_channel.h"

namespace Core {
class System;
}

namespace Tegra {
class GPU;
class MemoryManager;
namespace Control {
struct ChannelState;
}
}

/// The GPU's part of a save state. The state of the engines, the
/// command pusher, the Switch 2 macros, the QMD scheduler and the syncpoints is read and written
/// by the GPU trace code (video_core/gpu_trace/state.h), in a file of the trace format. This
/// file adds what a save state needs around it: the caches are told what a load changed, and a
/// check that the memory maps are those of the save.
///
/// Call every function on the GPU thread, held at a command boundary (GPU::RunAtBoundary), with
/// no channel that waits on a semaphore.
namespace VideoCore::SaveState {

/// Initialized channels with an address space and engine state.
[[nodiscard]] std::vector<std::shared_ptr<Tegra::Control::ChannelState>> LiveChannels(
    Tegra::GPU& gpu);

/// The id of a GPU address space in a state: its MemoryManager::GetID from the first address
/// space of this boot (GPU::FirstAddressSpaceId), the same in each boot of the game.
[[nodiscard]] u32 AddressSpaceId(Core::System& system, const Tegra::MemoryManager& manager);

/// The map tables of the GPU side, each in address order.
struct MapTables {
    /// The device maps (SMMU): a device address shows a process address. The tag is the
    /// address space id of the process and, shifted left by 32, the continuity tracking flag.
    std::vector<Common::SaveState::MapRun> device;
    /// A GPU address space: a GPU address shows a device address, or nothing (a sparse range,
    /// not linear). The tag is the PTE kind and, shifted left by 32, the big pages flag.
    struct Space {
        u32 id{};
        std::vector<Common::SaveState::MapRun> maps;
    };
    std::vector<Space> spaces;
};
[[nodiscard]] MapTables CurrentMaps(Core::System& system);

/// What a load does to the map tables of the GPU side to make them those of a save.
struct MapRestore {
    Common::SaveState::MapChange device;
    struct Space {
        u32 id{};
        Common::SaveState::MapChange maps;
    };
    std::vector<Space> spaces;
    /// Not empty when this build cannot make the tables those of the save.
    std::string refusal;
};

/// Plans the restore: the change from the present tables to `saved`. `host_changed` holds the
/// process address ranges where the game's host page table changes in the same load, in address
/// order. A device map over such a range is mapped again, because a device map keeps the host
/// memory that its process addresses showed when it was made.
[[nodiscard]] MapRestore PlanMapRestore(Core::System& system, const MapTables& saved,
                                        std::span<const Common::SaveState::MapRun> host_changed);

/// The first half of the restore, before the game's host page table changes: the GPU unmaps and
/// then the device unmaps. The pages that the device memory manager keeps for sparse blocks go,
/// so the maps of the second half write nothing into guest memory.
void UnmapForRestore(Core::System& system, const MapRestore& restore);

/// The second half, after the game's host page table is that of the save: the device maps and
/// then the GPU maps.
void MapForRestore(Core::System& system, const MapRestore& restore);

/// Brings the GPU to a stable point: the fence thread ran its pending work and the pending read
/// downloads landed (RasterizerInterface::WaitFenceWork), no sync request is queued, and no
/// frame of the time before is still to be presented. With the GPU thread held nothing queues
/// more, so nothing of the time before writes guest memory or reaches the screen after it.
/// False when the present thread is not idle, the fence thread takes longer than the limit, the
/// work does not settle, or a syncpoint action is left: the work is then still pending.
bool WaitFenceWork(Core::System& system, std::chrono::milliseconds limit);

/// The host's side of the samples counter (occlusion queries) now, for the report of a save and
/// of a load (RasterizerInterface::SamplesCounter). No state holds it: after a load the count
/// that runs is that of the time before the load.
VideoCore::SamplesCounterState SamplesCounter(Core::System& system);

/// The command readers' split register writes at a stop, for the report of a save and of a load.
/// No state holds them (DmaPusher::parked_methods, DmaPusher::split_method_end).
struct ParkedSplits {
    size_t parked_methods{}; ///< Parked methods of every channel
    /// A channel has a method unfinished at the end of an entry: method words still to come and
    /// a split_method_end where they continue. split_method_end alone stays set after its
    /// method ends.
    bool split_method_end{};
};
ParkedSplits ParkedSplitsNow(Core::System& system);

/// Deletes the cached buffers (RasterizerInterface::DropGuestBuffers). A save does it with a
/// write-back, so guest memory has the data that only the host GPU had. A load does it without,
/// before guest memory is written. Returns what guest memory still held placeholders of: a save
/// landed the words, a load dropped them.
VideoCore::ListPlaceholders DropBuffers(Core::System& system, bool write_back);

/// Whether the renderer has the calls of a save state (RasterizerInterface::HasSaveStates).
/// False without a renderer.
[[nodiscard]] bool RendererHasSaveStates(Core::System& system);

/// After WaitFenceWork, drop the channel waits and clear the list of suspended channels.
/// This stops the snapshot copier from reading their command lists before the load changes
/// GPU maps or guest memory. The load restores the waits from the saved state.
void DropWaits(Core::System& system);

/// A save: guest memory gets the contents of the images that only the host GPU holds
/// (RasterizerInterface::FlushGuestImages). Call it after DropBuffers.
VideoCore::GuestImageStats FlushImages(Core::System& system);

/// A load: no image keeps its contents. Every image goes and is made again from the restored
/// guest memory at its next use (RasterizerInterface::ReloadGuestImages). Then the native order
/// marks are those of the save.
VideoCore::GuestImageStats ReloadImages(Core::System& system);

/// A load wrote these pieces of guest memory (offsets into the backing memory). The caches hear
/// of each one as of a CPU write: a buffer or shader on such memory is read again. No image
/// stays: ReloadImages, which the load calls next, deletes every image.
void InvalidateRestored(Core::System& system,
                        std::span<const Common::SaveState::MemoryRange> restored);

/// On the GPU thread only: what each suspended channel waits for, read without changing anything
/// (no flush, drain, resume or submit).
[[nodiscard]] std::vector<Tegra::SuspendedChannelView> SuspendedChannelsNow(Core::System& system);

/// Queue func on the GPU thread at the next command boundary after all pending lists.
/// The stop holds the GPU thread inside func until release.
void RunAtBoundary(Core::System& system, std::function<void()> func);

/// Writes the GPU state to `file`.
[[nodiscard]] bool Save(Core::System& system, const std::filesystem::path& file,
                        std::string& error);

/// Why Load of `file` would not fit the GPU now, empty when it fits: the file must be whole (up
/// to its snapshot end), and the state's channels must be the live channels, each bound to the
/// same address space. A load asks it before it changes anything. Load checks each record as it
/// reads it, after the load changed guest memory. On the GPU thread only.
[[nodiscard]] std::string CheckLoad(Core::System& system, const std::filesystem::path& file);

/// Puts the GPU state of `file` back. Guest memory must be that of the save already, and the
/// caches dropped. The channels of the file must exist.
[[nodiscard]] bool Load(Core::System& system, const std::filesystem::path& file,
                        std::string& error);

} // namespace VideoCore::SaveState
