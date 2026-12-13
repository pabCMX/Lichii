// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU engine side of a save state: the engines and channels, the images, the render thread.
// The memory side (maps, buffers, fence work) is in gpu_memory.cpp.

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/logging.h"
#include "core/core.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/engine_interface.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/gpu_trace/state.h"
#include "video_core/gpu_trace/trace_file.h"
#include "video_core/host1x/host1x.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "video_core/savestate/gpu_state.h"

namespace VideoCore::SaveState {

std::vector<std::shared_ptr<Tegra::Control::ChannelState>> LiveChannels(Tegra::GPU& gpu) {
    auto channels = gpu.Channels();
    std::erase_if(channels, [](const auto& channel) {
        return !channel->initialized || channel->memory_manager == nullptr || !channel->payload;
    });
    return channels;
}

namespace {

using VideoCommon::GpuSplit;
using VideoCommon::GpuTrace::ChannelRecord;
using VideoCommon::GpuTrace::Record;
using VideoCommon::GpuTrace::RecordType;
using VideoCommon::GpuTrace::StateAccess;
using VideoCommon::GpuTrace::StateRecord;

/// Calls func for each engine of a channel.
template <typename Func>
void ForEachEngine(Tegra::Control::ChannelState& channel, Func&& func) {
    auto& payload = *channel.payload;
    func(payload.maxwell_3d);
    func(payload.fermi_2d);
    func(payload.kepler_compute);
    func(payload.maxwell_dma);
    func(payload.kepler_memory);
    func(payload.nv01_timer);
}

/// The engines take their state back from the split's front, so the engine objects hold all of
/// it. The front takes it again by itself at its next use.
void Settle(Tegra::GPU& gpu) {
    auto& split = GpuSplit::Get();
    if (split.Active()) {
        split.Drain();
    }
    for (const auto& channel : LiveChannels(gpu)) {
        StateAccess::Settle(*channel);
    }
    // An engine that gives its list words back to its registers sends the writes to the back
    // (Nx2ListIndirect). The back runs them before the registers are read or written.
    if (split.Active()) {
        split.Drain();
    }
}

/// A composite GPURender plays queues the back's frame tick as a sync request, and fence work can
/// reach a present's fences, so a few rounds can be needed. More than this is a chain that does
/// not end.
constexpr int MaxSettleRounds = 8;
/// How long the settle waits for the present thread to be idle.
constexpr std::chrono::milliseconds PresentWaitLimit{2000};

/// The GPU at a stable point for a save state, on the GPU thread with the split's back drained.
/// No frame of the old machine can reach the screen once no sync request is queued, the
/// scheduler's worker ran every command recorded so far (Present records the frame's enqueue
/// there), the present queue is empty and the present thread holds no frame. First the present
/// thread must be idle, before anything that takes a frame or submits: a stalled present holds
/// frames and the submit lock and would block the stop. Then the sync requests run (a present
/// whose fences were all reached composites, a present still waiting registers its syncpoint
/// actions, a frame tick runs) and GPURender plays every packet, in rounds. With `fence_limit`
/// each round first runs the fence work (RasterizerInterface::WaitFenceWork, which ends with the
/// scheduler's Finish), the rounds end when a fence round leaves no sync request, and the present
/// thread must be idle again with no syncpoint action left. False when a wait runs out or the
/// rounds do not end: the work is then still pending.
bool SettleGpu(Core::System& system, std::optional<std::chrono::milliseconds> fence_limit) {
    auto& gpu = system.GPU();
    auto& split = GpuSplit::Get();
    split.WaitRenderIdle();
    if (!gpu.Renderer().WaitPresent(PresentWaitLimit)) {
        return false;
    }
    for (int round = 0; round < MaxSettleRounds; ++round) {
        if (fence_limit) {
            bool done = true;
            split.Run([&system, &done, limit = *fence_limit] {
                if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer()) {
                    done = rasterizer->WaitFenceWork(limit);
                }
            });
            if (!done) {
                return false;
            }
        }
        if (!gpu.HasSyncRequests()) {
            return !fence_limit || (gpu.Renderer().WaitPresent(PresentWaitLimit) &&
                                    !system.Host1x().GetSyncpointManager().HasPendingActions());
        }
        split.Run([&gpu] {
            gpu.TickWork();
            GpuSplit::Get().WaitRender();
        });
        split.WaitRenderIdle();
    }
    LOG_WARNING(HW_GPU, "Save state: GPU sync requests still queued after {} rounds",
                MaxSettleRounds);
    return false;
}

/// The native order runs of the last Load (StateKind::NativeOrderPages), which ReloadImages puts
/// back after the images. A state without the record has none. GPU thread only.
std::vector<std::pair<DAddr, u64>> g_loaded_native_order;

/// The record of the native order runs: their count, then each address and size.
void WriteNativeOrder(VideoCommon::GpuTrace::Writer& writer,
                      std::span<const std::pair<DAddr, u64>> runs) {
    std::vector<u8> bytes(sizeof(StateRecord) + sizeof(u64) * (1 + 2 * runs.size()));
    const StateRecord header{static_cast<u32>(VideoCommon::GpuTrace::StateKind::NativeOrderPages),
                             -1};
    u8* out = bytes.data();
    std::memcpy(out, &header, sizeof(header));
    out += sizeof(header);
    const u64 count = runs.size();
    std::memcpy(out, &count, sizeof(count));
    out += sizeof(count);
    for (const auto& [addr, size] : runs) {
        const u64 pair[2]{addr, size};
        std::memcpy(out, pair, sizeof(pair));
        out += sizeof(pair);
    }
    writer.Write(RecordType::State, std::span<const u8>{bytes});
}

/// The runs of a NativeOrderPages record, or nothing when it is damaged.
std::optional<std::vector<std::pair<DAddr, u64>>> ReadNativeOrder(const Record& record) {
    const std::span<const u8> payload =
        std::span<const u8>{record.payload}.subspan(sizeof(StateRecord));
    u64 count{};
    if (payload.size() < sizeof(count)) {
        return std::nullopt;
    }
    std::memcpy(&count, payload.data(), sizeof(count));
    if (count > (payload.size() - sizeof(count)) / (2 * sizeof(u64)) ||
        payload.size() != sizeof(count) + count * 2 * sizeof(u64)) {
        return std::nullopt;
    }
    std::vector<std::pair<DAddr, u64>> runs(static_cast<size_t>(count));
    const u8* in = payload.data() + sizeof(count);
    for (auto& [addr, size] : runs) {
        u64 pair[2];
        std::memcpy(pair, in, sizeof(pair));
        in += sizeof(pair);
        addr = pair[0];
        size = pair[1];
    }
    return runs;
}

/// Every channel drops what it waits for, and the GPU thread forgets its suspended channels.
void DropChannelWaits(Tegra::GPU& gpu) {
    for (const auto& channel : LiveChannels(gpu)) {
        channel->payload->dma_pusher.DropWaitingState();
    }
    gpu.ForgetSuspendedChannels();
}

} // Anonymous namespace

bool WaitFenceWork(Core::System& system, std::chrono::milliseconds limit) {
    return SettleGpu(system, limit);
}

VideoCore::SamplesCounterState SamplesCounter(Core::System& system) {
    VideoCore::SamplesCounterState state;
    GpuSplit::Get().Run([&system, &state] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            state = rasterizer->SamplesCounter();
        }
    });
    return state;
}

ParkedSplits ParkedSplitsNow(Core::System& system) {
    ParkedSplits splits;
    for (const auto& channel : LiveChannels(system.GPU())) {
        const auto& pusher = channel->payload->dma_pusher;
        splits.parked_methods += pusher.parked_methods.size();
        splits.split_method_end |=
            pusher.split_method_end != 0 && pusher.dma_state.method_count != 0;
    }
    return splits;
}

VideoCore::GuestImageStats FlushImages(Core::System& system) {
    VideoCore::GuestImageStats stats;
    GpuSplit::Get().Run([&system, &stats] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            stats = rasterizer->FlushGuestImages();
        }
    });
    return stats;
}

VideoCore::GuestImageStats ReloadImages(Core::System& system) {
    VideoCore::GuestImageStats stats;
    const auto native_order = std::exchange(g_loaded_native_order, {});
    GpuSplit::Get().Run([&system, &stats, &native_order] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            stats = rasterizer->ReloadGuestImages();
            // Guest memory holds the save's bytes: those in the native GOB order with no image
            // over them are those of the save.
            rasterizer->RestoreNativeOrderRuns(native_order);
        }
    });
    return stats;
}

void DropWaits(Core::System& system) {
    DropChannelWaits(system.GPU());
}

std::vector<Tegra::SuspendedChannelView> SuspendedChannelsNow(Core::System& system) {
    return system.GPU().SuspendedChannelsNow();
}

void RunAtBoundary(Core::System& system, std::function<void()> func) {
    system.GPU().RunAtBoundary([&system, func = std::move(func)] {
        // What does not settle here the stop sees: a syncpoint action at its check, and queued
        // sync requests at its fence work (WaitFenceWork).
        (void)SettleGpu(system, std::nullopt);
        func();
    });
}

bool Save(Core::System& system, const std::filesystem::path& file, std::string& error) {
    auto& gpu = system.GPU();
    // A channel that waits goes into the state only when the game alone can end its wait
    // (Tegra::IsCarriedWait).
    const bool carry = gpu.HasSuspendedChannels();
    if (carry) {
        const auto waits = gpu.SuspendedChannelsNow();
        if (waits.empty() || !std::ranges::all_of(waits, [](const auto& view) {
                return Tegra::IsCarriedWait(view);
            })) {
            error = "a GPU channel waits on a semaphore";
            return false;
        }
        // Every wait must fit the state: one left out would be lost at the load.
        for (const auto& channel : LiveChannels(gpu)) {
            const auto& pusher = channel->payload->dma_pusher;
            if (pusher.puller.HasPendingAcquire() && !pusher.SaveWaitingState()) {
                error = fmt::format("the wait of GPU channel {} does not fit a state",
                                    channel->bind_id);
                return false;
            }
        }
    }
    // Register writes that an engine keeps for its next execution method are applied now, so
    // the registers hold them.
    for (const auto& channel : LiveChannels(gpu)) {
        ForEachEngine(*channel, [&system](auto& engine) { engine.ConsumeSink(system); });
    }
    Settle(gpu);
    VideoCommon::GpuTrace::Writer writer{file};
    if (!writer.IsOpen()) {
        error = fmt::format("cannot create {}", file.generic_string());
        return false;
    }
    if (carry) {
        // The order in which the GPU thread runs the suspended channels, kept by a load.
        const auto order = gpu.SuspendedChannelOrder();
        for (const auto& channel : LiveChannels(gpu)) {
            const auto it = std::ranges::find(order, channel->bind_id);
            channel->payload->dma_pusher.waiting_rank =
                static_cast<u32>(std::distance(order.begin(), it));
        }
    }
    Tegra::Control::ChannelState* any_channel = nullptr;
    for (const auto& channel : LiveChannels(gpu)) {
        writer.WritePod(RecordType::Channel,
                        ChannelRecord{channel->bind_id,
                                      AddressSpaceId(system, *channel->memory_manager),
                                      channel->program_id});
        StateAccess::CaptureChannel(writer, *channel, carry);
        any_channel = channel.get();
    }
    StateAccess::CaptureGlobals(writer, any_channel, system.Host1x().GetSyncpointManager());
    std::vector<std::pair<DAddr, u64>> native_order;
    GpuSplit::Get().Run([&system, &native_order] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            native_order = rasterizer->NativeOrderRuns();
        }
    });
    WriteNativeOrder(writer, native_order);
    writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});
    if (!writer.Finish()) {
        error = fmt::format("cannot write {}", file.generic_string());
        return false;
    }
    return true;
}

std::string CheckLoad(Core::System& system, const std::filesystem::path& file) {
    VideoCommon::GpuTrace::Reader reader{file};
    if (!reader.Error().empty()) {
        return reader.Error();
    }
    // Each channel with the address space it is bound to.
    std::map<s32, u32> saved;
    bool complete = false;
    while (auto record = reader.Next()) {
        if (record->type == RecordType::Channel &&
            VideoCommon::GpuTrace::HasPayload(*record, sizeof(ChannelRecord))) {
            const auto& channel = record->As<ChannelRecord>();
            saved.emplace(channel.bind_id, channel.address_space);
        } else if (record->type == RecordType::SnapshotEnd) {
            complete = true;
            break;
        }
    }
    if (!complete) {
        return fmt::format("{} is cut short: {}", file.generic_string(), reader.Error());
    }
    std::map<s32, u32> live;
    for (const auto& channel : LiveChannels(system.GPU())) {
        live.emplace(channel->bind_id, AddressSpaceId(system, *channel->memory_manager));
    }
    if (live != saved) {
        return "the GPU channels or their address spaces are not those of the save";
    }
    return {};
}

bool Load(Core::System& system, const std::filesystem::path& file, std::string& error) {
    auto& gpu = system.GPU();
    VideoCommon::GpuTrace::Reader reader{file};
    if (!reader.Error().empty()) {
        error = reader.Error();
        return false;
    }
    std::vector<Record> states;
    std::set<s32> saved_channels;
    bool complete = false;
    while (auto record = reader.Next()) {
        if (record->type == RecordType::Channel &&
            VideoCommon::GpuTrace::HasPayload(*record, sizeof(ChannelRecord))) {
            saved_channels.insert(record->As<ChannelRecord>().bind_id);
        } else if (record->type == RecordType::State) {
            states.push_back(std::move(*record));
        } else if (record->type == RecordType::SnapshotEnd) {
            complete = true;
            break;
        }
    }
    if (!complete) {
        error = fmt::format("{} is cut short: {}", file.generic_string(), reader.Error());
        return false;
    }

    std::map<s32, Tegra::Control::ChannelState*> channels;
    Tegra::Control::ChannelState* any_channel = nullptr;
    const auto live = LiveChannels(gpu);
    for (const auto& channel : live) {
        channels.emplace(channel->bind_id, channel.get());
        any_channel = channel.get();
    }
    for (const s32 id : saved_channels) {
        if (!channels.contains(id)) {
            error = fmt::format("GPU channel {} of the state does not exist now", id);
            return false;
        }
    }

    // Presents of the time before the load that wait for the renderer's owner do not show.
    gpu.DropDueComposites();
    // The front gives its copy of the state back first, so it cannot write it over what follows.
    // Register writes that an engine kept for later are of the time of the load: they go. What
    // the compute engine read from program code may differ at the same address now.
    Settle(gpu);
    for (const auto& channel : live) {
        ForEachEngine(*channel, [](auto& engine) { engine.method_sink.clear(); });
        channel->payload->kepler_compute.DropProgramCaches();
    }
    // The state's Pusher records put back the waits that it carries.
    DropChannelWaits(gpu);
    auto& syncpoints = system.Host1x().GetSyncpointManager();
    // Without a NativeOrderPages record, the list of native order runs stays empty.
    std::vector<std::pair<DAddr, u64>> native_order;
    g_loaded_native_order.clear();
    for (const Record& state : states) {
        if (!VideoCommon::GpuTrace::HasPayload(state, sizeof(StateRecord))) {
            error = "a GPU state record is damaged";
            return false;
        }
        const auto& header = state.As<StateRecord>();
        if (header.kind ==
            static_cast<u32>(VideoCommon::GpuTrace::StateKind::NativeOrderPages)) {
            auto runs = ReadNativeOrder(state);
            if (!runs) {
                error = "the native order record of the GPU state is damaged";
                return false;
            }
            native_order = std::move(*runs);
            continue;
        }
        const auto it = channels.find(header.channel);
        auto* const channel = it != channels.end() ? it->second : nullptr;
        if (!StateAccess::Restore(state, reader.Version(), channel, any_channel, syncpoints)) {
            error = fmt::format("the GPU state record of kind {} for channel {} does not fit",
                                header.kind, header.channel);
            return false;
        }
    }
    // Suspended again in the order of the save (DmaPusher::waiting_rank).
    std::vector<Tegra::Control::ChannelState*> waiting;
    for (const auto& channel : live) {
        if (channel->payload->dma_pusher.puller.HasPendingAcquire()) {
            waiting.push_back(channel.get());
        }
    }
    std::ranges::stable_sort(waiting, {}, [](const Tegra::Control::ChannelState* channel) {
        return channel->payload->dma_pusher.waiting_rank;
    });
    for (Tegra::Control::ChannelState* channel : waiting) {
        gpu.MarkSuspendedChannel(channel->bind_id);
    }
    g_loaded_native_order = std::move(native_order);
    // The rasterizer gets the constant buffer bindings of the restored state, every dirty flag
    // is set, and GPURender's copy of the registers starts over, so the next draw takes all its
    // state from the registers.
    GpuSplit::Get().Run([&] {
        for (const s32 id : saved_channels) {
            gpu.BindChannel(id);
            StateAccess::Rebind(*channels.at(id));
        }
    });
    return true;
}

} // namespace VideoCore::SaveState
