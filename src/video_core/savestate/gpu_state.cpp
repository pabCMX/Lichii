// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU engine side of a save state: the engines and channels, the images, the render thread.
// The memory side (maps, buffers, fence work) is in gpu_memory.cpp.

#include <algorithm>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/memory_detect.h"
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
using VideoCommon::GpuTrace::StateKind;
using VideoCommon::GpuTrace::StateRecord;

struct SamplesRecord {
    StateRecord header{static_cast<u32>(StateKind::SamplesCounter), -1};
    u64 active{};
    u64 total{};
};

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

/// A channel that has the shared Switch 2 macros, if there is one. That of a Switch 1 applet over
/// a Switch 2 game has its own.
Tegra::Control::ChannelState* GlobalsChannel(
    std::span<const std::shared_ptr<Tegra::Control::ChannelState>> channels) {
    const auto it = std::ranges::find_if(
        channels, [](const auto& channel) { return StateAccess::HasSharedMacros(*channel); });
    return it != channels.end() ? it->get() : nullptr;
}

using Clock = std::chrono::steady_clock;
constexpr std::chrono::milliseconds PresentWaitLimit{2000};

/// Leave sync requests to their queued GPU ticks. A request can start a composite that
/// waits for a free frame and posts work beyond the stop deadline.
bool WaitIdle(Tegra::GPU& gpu, Clock::time_point deadline) {
    if (!GpuSplit::Get().WaitRenderIdle(deadline) || gpu.HasSyncRequests()) {
        return false;
    }
    const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    return remaining.count() > 0 &&
           gpu.Renderer().WaitPresent((std::min)(PresentWaitLimit, remaining)) &&
           Clock::now() < deadline && !gpu.HasSyncRequests();
}

/// The native order runs of the last Load (StateKind::NativeOrderPages), which RestoreNativeOrder
/// installs after the map changes. A state without the record has none. GPU thread only.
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
        constexpr u64 limit = u64{1} << Tegra::MaxwellDeviceTraits::device_virtual_bits;
        if (pair[0] >= limit || !pair[1] || pair[1] > limit - pair[0]) {
            return std::nullopt;
        }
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

void RunOnGpuBack(const std::function<void()>& step) {
    std::exception_ptr failure;
    GpuSplit::Get().Run([&] {
        try {
            step();
        } catch (...) {
            failure = std::current_exception();
        }
    });
    if (failure) {
        std::rethrow_exception(failure);
    }
}

bool WaitFenceWork(Core::System& system, std::chrono::milliseconds limit) {
    auto& gpu = system.GPU();
    const auto deadline = Clock::now() + limit;
    if (!WaitIdle(gpu, deadline)) {
        return false;
    }
    bool done = true;
    RunOnGpuBack([&] {
        if (auto* rasterizer = gpu.Renderer().ReadRasterizer()) {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            done = left.count() > 0 && rasterizer->WaitFenceWork(left);
        }
    });
    return done && WaitIdle(gpu, deadline) &&
           !system.Host1x().GetSyncpointManager().HasPendingActions();
}

VideoCore::SamplesCounterState SamplesCounter(Core::System& system) {
    VideoCore::SamplesCounterState state;
    RunOnGpuBack([&system, &state] {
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
    RunOnGpuBack([&] {
        GpuSplit::Get().LendRender([&] {
            if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer()) {
                stats = rasterizer->FlushGuestImages();
            }
        });
    });
    return stats;
}

void RestoreNativeOrder(Core::System& system) {
    const auto native_order = std::exchange(g_loaded_native_order, {});
    RunOnGpuBack([&system, &native_order] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            // Guest memory holds the save's bytes: those in the native GOB order with no image
            // over them are those of the save.
            rasterizer->RestoreNativeOrderRuns(native_order);
        }
    });
}

void DropWaits(Core::System& system) {
    DropChannelWaits(system.GPU());
}

std::vector<Tegra::SuspendedChannelView> SuspendedChannelsNow(Core::System& system) {
    return system.GPU().SuspendedChannelsNow();
}

bool ReadyAtBoundary(Core::System& system, Clock::time_point deadline) {
    if (!WaitIdle(system.GPU(), deadline)) {
        return false;
    }
    bool ready{};
    RunOnGpuBack([&] {
        // A state does not hold deferred launches, and after a load they would write the old
        // results. The stop tries again once the game's next launches settled them.
        if (std::ranges::any_of(LiveChannels(system.GPU()), [](const auto& channel) {
                return channel->payload->kepler_compute.HasDeferredLaunches();
            })) {
            return;
        }
        GpuSplit::Get().LendRender([&] {
            auto* rasterizer = system.GPU().Renderer().ReadRasterizer();
            ready = !rasterizer || rasterizer->CanAdvanceState(false);
        });
    });
    return ready && Clock::now() < deadline;
}

bool RunAtBoundary(Core::System& system, std::chrono::steady_clock::time_point deadline,
                   std::function<void(bool, std::exception_ptr)> func) {
    return system.GPU().RunAtBoundary([&system, deadline, func = std::move(func)] {
        bool ready = false;
        std::exception_ptr failure;
        try {
            ready = ReadyAtBoundary(system, deadline);
        } catch (...) {
            failure = std::current_exception();
        }
        func(ready, failure);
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
    const auto live = LiveChannels(gpu);
    for (const auto& channel : live) {
        writer.WritePod(RecordType::Channel,
                        ChannelRecord{channel->bind_id,
                                      AddressSpaceId(system, *channel->memory_manager),
                                      channel->program_id});
        StateAccess::CaptureChannel(writer, *channel, carry);
    }
    StateAccess::CaptureGlobals(writer, GlobalsChannel(live), system.Host1x().GetSyncpointManager());
    std::vector<std::pair<DAddr, u64>> native_order;
    SamplesRecord samples;
    RunOnGpuBack([&system, &native_order, &samples] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            native_order = rasterizer->NativeOrderRuns();
            if (const auto count = rasterizer->SaveSamplesCounter()) {
                samples.active = 1;
                samples.total = *count;
            }
        }
    });
    writer.WritePod(RecordType::State, samples);
    WriteNativeOrder(writer, native_order);
    writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});
    if (!writer.Finish()) {
        error = fmt::format("cannot write {}", file.generic_string());
        return false;
    }
    return true;
}

struct GpuSnapshot {
    std::vector<Record> states;
    std::map<s32, StateAccess::PreparedChannel> prepared;
    std::vector<std::pair<DAddr, u64>> native_order;
    std::optional<u64> samples;
};

std::string CheckLoad(Core::System& system, const std::filesystem::path& file,
                      std::shared_ptr<GpuSnapshot>* result) {
    VideoCommon::GpuTrace::Reader reader{file};
    if (!reader.Error().empty()) {
        return reader.Error();
    }
    if (reader.Version() != VideoCommon::GpuTrace::FormatVersion) {
        return "the GPU state format has changed";
    }
    auto snapshot = std::make_shared<GpuSnapshot>();
    // All three engines of every channel keep their buffers until the load commits.
    u64 upload_budget = Common::GetMemInfo().TotalPhysicalMemory;
    if (!upload_budget) {
        upload_budget = u64{1} << 32;
    }
    const auto live = LiveChannels(system.GPU());
    auto* const any_channel = GlobalsChannel(live);
    auto& syncpoints = system.Host1x().GetSyncpointManager();
    // Read in CaptureChannel and CaptureGlobals order. Every record must occur exactly once.
    const auto read_state = [&](StateKind kind, Tegra::Control::ChannelState* channel = nullptr) {
        auto record = reader.Next();
        if (!record || record->type != RecordType::State ||
            !VideoCommon::GpuTrace::HasPayload(*record, sizeof(StateRecord))) {
            return false;
        }
        const auto& header = record->As<StateRecord>();
        if (header.kind != static_cast<u32>(kind) ||
            header.channel != (channel ? channel->bind_id : -1)) {
            return false;
        }
        if (kind == StateKind::SamplesCounter) {
            if (record->payload.size() != sizeof(SamplesRecord)) {
                return false;
            }
            const auto& samples = record->As<SamplesRecord>();
            if (samples.active) {
                snapshot->samples = samples.total;
            }
            return samples.active <= 1;
        }
        if (kind == StateKind::NativeOrderPages) {
            auto runs = ReadNativeOrder(*record);
            if (!runs) {
                return false;
            }
            snapshot->native_order = std::move(*runs);
            return true;
        }
        auto* prepared = channel ? &snapshot->prepared[header.channel] : nullptr;
        if (!StateAccess::Restore(*record, reader.Version(), channel, any_channel, syncpoints,
                                  false, prepared, &upload_budget)) {
            return false;
        }
        snapshot->states.push_back(std::move(*record));
        return true;
    };
    for (const auto& channel : live) {
        const auto record = reader.Next();
        if (!record || record->type != RecordType::Channel ||
            record->payload.size() != sizeof(ChannelRecord)) {
            return "a GPU channel record is missing or damaged";
        }
        const auto& saved = record->As<ChannelRecord>();
        if (saved.bind_id != channel->bind_id ||
            saved.address_space != AddressSpaceId(system, *channel->memory_manager)) {
            return "the GPU channels or their address spaces are not those of the save";
        }
        if (!read_state(StateKind::Pusher, channel.get()) ||
            !read_state(StateKind::Gates, channel.get()) ||
            !read_state(StateKind::Maxwell3D, channel.get()) ||
            !read_state(StateKind::KeplerCompute, channel.get()) ||
            (!StateAccess::HasSharedMacros(*channel) &&
             !read_state(StateKind::Macros, channel.get())) ||
            !read_state(StateKind::Uploads, channel.get()) ||
            !read_state(StateKind::Fermi2D, channel.get()) ||
            !read_state(StateKind::MaxwellDMA, channel.get()) ||
            !read_state(StateKind::KeplerMemory, channel.get())) {
            return fmt::format("missing or damaged state for GPU channel {}", channel->bind_id);
        }
    }
    if ((any_channel && !read_state(StateKind::MacroContext)) ||
        !read_state(StateKind::QmdStates) || !read_state(StateKind::Syncpoints) ||
        !read_state(StateKind::SemaphoreRegions) || !read_state(StateKind::DirectReleaseWords) ||
        !read_state(StateKind::AcquiredWords) || !read_state(StateKind::WrittenPages) ||
        !read_state(StateKind::SamplesCounter) || !read_state(StateKind::NativeOrderPages)) {
        return "a global GPU state record is missing or damaged";
    }
    for (const auto type : {RecordType::SnapshotEnd, RecordType::End}) {
        const auto end = reader.Next();
        if (!end || end->type != type || !end->payload.empty()) {
            return "the GPU state has no valid end marker";
        }
    }
    if (result) {
        // No engine allocation until every channel fits the shared budget.
        for (auto& [id, channel] : snapshot->prepared) {
            channel.PrepareUploads();
        }
        *result = std::move(snapshot);
    }
    return {};
}

bool Load(Core::System& system, const std::filesystem::path& file, std::string& error) {
    std::shared_ptr<GpuSnapshot> snapshot;
    error = CheckLoad(system, file, &snapshot);
    return error.empty() && Load(system, *snapshot, error);
}

bool Load(Core::System& system, GpuSnapshot& snapshot, std::string& error) {
    auto& gpu = system.GPU();
    const auto live = LiveChannels(gpu);
    std::map<s32, Tegra::Control::ChannelState*> channels;
    for (const auto& channel : live) {
        channels.emplace(channel->bind_id, channel.get());
    }
    auto* const any_channel = GlobalsChannel(live);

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
    for (const Record& state : snapshot.states) {
        const auto& header = state.As<StateRecord>();
        const auto it = channels.find(header.channel);
        auto* const channel = it != channels.end() ? it->second : nullptr;
        auto* prepared = channel ? &snapshot.prepared.at(header.channel) : nullptr;
        if (!StateAccess::Restore(state, VideoCommon::GpuTrace::FormatVersion, channel, any_channel,
                                  syncpoints, true, prepared)) {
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
    g_loaded_native_order = std::move(snapshot.native_order);
    // The rasterizer gets the constant buffer bindings of the restored state, every dirty flag
    // is set, and GPURender's copy of the registers starts over, so the next draw takes all its
    // state from the registers.
    RunOnGpuBack([&] {
        if (auto* rasterizer = gpu.Renderer().ReadRasterizer()) {
            rasterizer->RestoreSamplesCounter(snapshot.samples);
        }
        for (const auto& channel : live) {
            gpu.BindChannel(channel->bind_id);
            StateAccess::Rebind(*channel);
        }
    });
    return true;
}

} // namespace VideoCore::SaveState
