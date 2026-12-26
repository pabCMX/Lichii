// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <optional>
#include <span>

#include "common/common_types.h"
#include "common/scratch_buffer.h"
#include <vector>

#include "video_core/gpu_trace/map_log.h"
#include "video_core/gpu_trace/trace_file.h"

namespace Tegra {
class GPU;
class MemoryManager;
struct WaitingState;
namespace Control {
struct ChannelState;
}
namespace Host1x {
class SyncpointManager;
}
} // namespace Tegra

namespace VideoCommon::GpuTrace {

/// What a State record holds.
enum class StateKind : u32 {
    /// Per channel: the DmaPusher's method state and subchannel bindings, and the Puller's.
    Pusher = 1,
    Maxwell3D = 2,
    KeplerCompute = 3,
    Fermi2D = 4,
    MaxwellDMA = 5,
    KeplerMemory = 6,
    /// The Switch 2 macro RAM all channels share (both macro engines and their bind tables).
    MacroContext = 7,
    /// NativeQmdScheduler: per QMD address its descriptor and dependency counters.
    QmdStates = 8,
    /// Host1x syncpoint values, guest and host.
    Syncpoints = 9,
    /// Switch 2 queue semaphore regions (their GPU address starts).
    SemaphoreRegions = 10,
    /// Per channel, Switch 1 only: the 3D engine's uploaded macro code and its bind table.
    Macros = 11,
    /// Switch 2: the semaphore words that get no mirrored releases (Nx2DirectReleaseWords). After
    /// SemaphoreRegions, whose restore clears them.
    DirectReleaseWords = 12,
    /// Save states only: the device ranges whose bytes are in the native GOB order with no image
    /// over them (the texture cache's native order pages). VideoCore::SaveState puts them back at
    /// a load; a trace's restore skips the record.
    NativeOrderPages = 13,
    /// Save states only. The samples count since the last guest reset.
    SamplesCounter = 14,
    /// Per channel. Inline uploads can cross command list boundaries.
    Uploads = 15,
    /// Per channel: the semaphore words whose acquires check the copies of its command lists
    /// (DmaPusher::SaveGates).
    Gates = 16,
    /// Switch 2: the words that channels acquire, and which of them the GPU wrote
    /// (Nx2AcquiredWords). After SemaphoreRegions, whose restore clears them.
    AcquiredWords = 17,
    /// Switch 2: the device pages that the GPU wrote (g_nx2_gpu_written_pages), as the index and
    /// the value of each word of the bitmap that is not zero.
    WrittenPages = 18,
};

/// Reads and writes the GPU state a replay needs that isn't in memory. Every engine it reads
/// names it a friend.
struct StateAccess {
    /// Writes the State records of one channel. Call on the thread that owns the engines, with
    /// the channel at a command boundary (no macro call in flight, the split's front
    /// handed back). With `waiting`, a save state's: the Pusher record ends with the state of a
    /// channel that waits at an acquire (DmaPusher::SaveWaitingState), when it waits. A build
    /// without it finds bytes left in the record and refuses the load.
    static void CaptureChannel(Writer& writer, Tegra::Control::ChannelState& channel,
                               bool waiting = false);
    /// Writes the State records shared by every channel.
    static void CaptureGlobals(Writer& writer, Tegra::Control::ChannelState* any_channel,
                               Tegra::Host1x::SyncpointManager& syncpoints);

    struct PreparedChannel {
        void PrepareUploads();

        std::array<Common::ScratchBuffer<u8>, 3> uploads;
        std::array<u32, 3> upload_sizes{};
        // Borrowed from the retained snapshot records until PrepareUploads.
        std::array<std::span<const u8>, 3> upload_prefixes{};
        std::shared_ptr<Tegra::WaitingState> wait;
    };
    static bool UploadsFit(const Tegra::Control::ChannelState& channel);
    static bool HasSharedMacros(const Tegra::Control::ChannelState& channel);

    /// Applies a State record of a trace in format `version` (Reader::Version). `channel` is the
    /// record's channel, initialized (GPU::InitChannel), or null for a global one. Returns false
    /// if the record does not fit this build. With apply false, check and prepare the buffers.
    static bool Restore(const Record& record, u32 version, Tegra::Control::ChannelState* channel,
                        Tegra::Control::ChannelState* any_channel,
                        Tegra::Host1x::SyncpointManager& syncpoints, bool apply = true,
                        PreparedChannel* prepared = nullptr, u64* upload_budget = nullptr);

    /// After every State record: points the rasterizer at the restored constant buffers. Runs on
    /// the GPU thread with the channel bound.
    static void Rebind(Tegra::Control::ChannelState& channel);

    /// Hands the split's front state back to the engines and applies batched writes, so the
    /// engine objects hold the channel's whole state (before CaptureChannel).
    static void Settle(Tegra::Control::ChannelState& channel);

    /// A GPU address space's page geometry.
    static AddressSpaceRecord AddressSpace(const Tegra::MemoryManager& memory_manager);
    /// The range log can hold only one page size at each address.
    static bool HasOtherPageSize(const Tegra::MemoryManager& memory, const MapLog::Entry& entry);
    /// Read one translation, including a page hidden by a later map of the other size.
    static std::optional<MapLog::Entry> PageAt(const Tegra::MemoryManager& memory, u64 address,
                                                bool big, u32 kind);
    using Kinds = std::vector<std::pair<u64, u32>>;
    static Kinds PageKinds(const Tegra::MemoryManager& memory);
    static void RestoreKinds(Tegra::MemoryManager& memory, const Kinds& kinds);
    /// What it maps.
    static std::vector<MapLog::Entry> Maps(const Tegra::MemoryManager& memory_manager);
};

} // namespace VideoCommon::GpuTrace
