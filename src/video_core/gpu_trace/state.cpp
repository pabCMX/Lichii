// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include "common/logging.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/kepler_memory.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/engines/puller.h"
#include "video_core/gpu_trace/state.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/macro.h"
#include "video_core/memory_manager.h"
#include "video_core/native_qmd.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_render_view.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon::GpuTrace {
namespace {
using Tegra::Control::ChannelState;
using Tegra::Engines::EngineTypes;
using Tegra::Engines::Maxwell3D;

/// Appends trivially copyable values to a byte buffer, and reads them back in the same order.
class Bytes {
public:
    template <typename T>
    void Put(const T& value) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* begin = reinterpret_cast<const u8*>(&value);
        data.insert(data.end(), begin, begin + sizeof(T));
    }

    std::vector<u8> data;
};

class Cursor {
public:
    explicit Cursor(std::span<const u8> bytes_) : bytes{bytes_} {}

    template <typename T>
    bool Get(T& value, bool copy = true) {
        static_assert(std::is_trivially_copyable_v<T>);
        if (bytes.size() - offset < sizeof(T)) {
            return false;
        }
        if (copy) {
            std::memcpy(&value, bytes.data() + offset, sizeof(T));
        }
        offset += sizeof(T);
        return true;
    }

    std::span<const u8> Take(size_t size) {
        const auto result = bytes.subspan(offset, size);
        offset += size;
        return result;
    }

    [[nodiscard]] bool Done() const {
        return offset == bytes.size();
    }

    [[nodiscard]] size_t Remaining() const {
        return bytes.size() - offset;
    }

private:
    std::span<const u8> bytes;
    size_t offset = 0;
};

void Emit(Writer& writer, StateKind kind, s32 channel, const Bytes& bytes) {
    const StateRecord header{static_cast<u32>(kind), channel};
    const std::array<std::span<const u8>, 2> parts{
        std::span<const u8>{reinterpret_cast<const u8*>(&header), sizeof(header)}, bytes.data};
    writer.Write(RecordType::State, parts);
}

// As many pending bytes per engine as one channel can keep in command list copies.
constexpr u32 MaxUploadBytes = 16U << 20;

struct UploadHeader {
    u32 size;
    u32 written;
    u32 flushed;
    u32 received;
    u32 linear;
};

struct MacroEngineState {
    std::array<u32, 0x8000> code;
    u32 write_offset;
    u32 execution_failed;
};

void PutMacroEngine(Bytes& bytes, const Tegra::MacroEngine& engine) {
    MacroEngineState state{};
    state.code = engine.native_code;
    state.write_offset = engine.native_write_offset;
    state.execution_failed = engine.native_execution_failed ? 1 : 0;
    bytes.Put(state);
}

bool GetMacroEngine(Cursor& cursor, Tegra::MacroEngine& engine, bool apply) {
    MacroEngineState state{};
    if (!cursor.Get(state)) {
        return false;
    }
    if (!apply) {
        return true;
    }
    engine.native_code = state.code;
    engine.native_write_offset = state.write_offset;
    engine.native_execution_failed = state.execution_failed != 0;
    // Compiled, memoized and JIT code key on the generation.
    ++engine.native_code_generation;
    return true;
}

Tegra::Engines::EngineInterface* EngineOfType(ChannelState::Payload& payload, EngineTypes type) {
    switch (type) {
    case EngineTypes::Nv01Timer:
        return &payload.nv01_timer;
    case EngineTypes::KeplerCompute:
        return &payload.kepler_compute;
    case EngineTypes::Maxwell3D:
        return &payload.maxwell_3d;
    case EngineTypes::Fermi2D:
        return &payload.fermi_2d;
    case EngineTypes::MaxwellDMA:
        return &payload.maxwell_dma;
    case EngineTypes::KeplerMemory:
        return &payload.kepler_memory;
    }
    return nullptr;
}

template <typename Regs>
void PutRegs(Writer& writer, StateKind kind, s32 channel, const Regs& regs) {
    Bytes bytes;
    bytes.Put(regs);
    Emit(writer, kind, channel, bytes);
}

template <typename Regs>
bool GetRegs(Cursor& cursor, Regs& regs, bool apply) {
    return cursor.Get(regs, apply) && cursor.Done();
}
} // Anonymous namespace

AddressSpaceRecord StateAccess::AddressSpace(const Tegra::MemoryManager& memory_manager) {
    return {static_cast<u32>(memory_manager.GetID()),
            static_cast<u32>(memory_manager.address_space_bits), memory_manager.split_address,
            static_cast<u32>(memory_manager.big_page_bits),
            static_cast<u32>(memory_manager.page_bits)};
}

bool StateAccess::HasOtherPageSize(const Tegra::MemoryManager& memory, const MapLog::Entry& entry) {
    // A small map can hide the middle of a big map in the log. Unmap clears both page tables.
    if (entry.end > memory.address_space_size || entry.gpu_address >= entry.end) {
        return true;
    }
    if (entry.big_pages && ((entry.gpu_address | entry.end) & memory.big_page_mask) != 0) {
        return true;
    }
    const auto& table = entry.big_pages ? memory.entries : memory.big_entries;
    const auto bits = entry.big_pages ? memory.page_bits : memory.big_page_bits;
    const u64 first = entry.gpu_address >> bits;
    const u64 last = (entry.end - 1) >> bits;
    // Each word has 32 two-bit entries. A free entry is zero.
    for (u64 word = first / 32; word <= last / 32; ++word) {
        u64 mask = ~u64{};
        if (word == first / 32) {
            mask &= ~u64{} << (2 * (first % 32));
        }
        if (word == last / 32) {
            mask &= ~u64{} >> (2 * (31 - last % 32));
        }
        if (table[word] & mask) {
            return true;
        }
    }
    return false;
}

std::vector<MapLog::Entry> StateAccess::Maps(const Tegra::MemoryManager& memory_manager) {
    return memory_manager.trace_maps.Entries();
}

void StateAccess::Settle(ChannelState& channel) {
    auto& payload = *channel.payload;
    if (payload.maxwell_3d.front_macros) {
        payload.maxwell_3d.ReleaseFront();
    }
    if (payload.kepler_compute.front_macros) {
        payload.kepler_compute.ReleaseFront();
    }
}

void StateAccess::CaptureChannel(Writer& writer, ChannelState& channel, bool waiting) {
    auto& payload = *channel.payload;
    const s32 id = channel.bind_id;
    {
        auto& pusher = payload.dma_pusher;
        Bytes bytes;
        bytes.Put(pusher.dma_state);
        bytes.Put(static_cast<u32>(pusher.dma_increment_once ? 1 : 0));
        std::array<u32, 8> types{};
        for (size_t i = 0; i < types.size(); ++i) {
            types[i] = pusher.subchannels[i] != nullptr
                           ? static_cast<u32>(pusher.subchannel_type[i]) + 1
                           : 0;
        }
        bytes.Put(types);
        bytes.Put(pusher.dma_registers);
        bytes.Put(pusher.inline_to_memory_registers);
        bytes.Put(pusher.puller.regs);
        bytes.Put(pusher.puller.bound_engines);
        if (waiting) {
            if (const auto state = pusher.SaveWaitingState()) {
                bytes.Put(static_cast<u64>(state->size()));
                bytes.data.insert(bytes.data.end(), state->begin(), state->end());
            }
        }
        Emit(writer, StateKind::Pusher, id, bytes);
        Bytes gates;
        gates.Put(pusher.SaveGates());
        Emit(writer, StateKind::Gates, id, gates);
    }
    {
        auto& maxwell = payload.maxwell_3d;
        Bytes bytes;
        bytes.Put(maxwell.regs);
        bytes.Put(maxwell.shadow_state);
        bytes.Put(maxwell.state);
        bytes.Put(maxwell.root_tables);
        bytes.Put(maxwell.native_data_ram);
        bytes.Put(static_cast<u32>(maxwell.execute_on ? 1 : 0));
        Emit(writer, StateKind::Maxwell3D, id, bytes);
    }
    {
        auto& compute = payload.kepler_compute;
        Bytes bytes;
        bytes.Put(compute.regs);
        bytes.Put(compute.launch_description);
        bytes.Put(compute.native_registers);
        // Bit 2 marks split flags: bit 0 = compute code uploaded, bit 1 = compute positions bound.
        const u32 uploaded_flags = 4U | (compute.native_compute_uploaded ? 1U : 0U) |
                                   (compute.native_compute_positions_bound ? 2U : 0U);
        bytes.Put(uploaded_flags);
        bytes.Put(compute.native_bind_pointer);
        Emit(writer, StateKind::KeplerCompute, id, bytes);
    }
    if (!payload.maxwell_3d.native_macro_context) {
        const auto& maxwell = payload.maxwell_3d;
        Bytes bytes;
        bytes.Put(maxwell.macro_positions);
        for (const auto& [method, code] : maxwell.macro_engine.uploaded_macro_code) {
            bytes.Put(method);
            bytes.Put(static_cast<u32>(code.size()));
            for (const u32 word : code) {
                bytes.Put(word);
            }
        }
        Emit(writer, StateKind::Macros, id, bytes);
    }
    {
        Bytes bytes;
        for (const auto* upload :
             {&payload.maxwell_3d.upload_state, &payload.kepler_compute.upload_state,
              &payload.kepler_memory.upload_state}) {
            bytes.Put(UploadHeader{upload->copy_size, upload->write_offset, upload->flushed_offset,
                                   upload->received, upload->is_linear});
            // A large pending upload needs its own allocation on load. Store
            // the actual buffer length separately from the engine's byte count.
            if (upload->flushed_offset < upload->copy_size && upload->copy_size > MaxUploadBytes) {
                bytes.Put(static_cast<u64>(upload->inner_buffer.size()));
            }
            // A complete bulk upload can bypass the buffer. Only an unfinished one reads it again.
            if (upload->flushed_offset < upload->copy_size && upload->write_offset != 0) {
                const auto* data = upload->inner_buffer.data();
                bytes.data.insert(bytes.data.end(), data, data + upload->write_offset);
            }
        }
        Emit(writer, StateKind::Uploads, id, bytes);
    }
    PutRegs(writer, StateKind::Fermi2D, id, payload.fermi_2d.regs);
    PutRegs(writer, StateKind::MaxwellDMA, id, payload.maxwell_dma.regs);
    PutRegs(writer, StateKind::KeplerMemory, id, payload.kepler_memory.regs);
}

void StateAccess::CaptureGlobals(Writer& writer, ChannelState* any_channel,
                                 Tegra::Host1x::SyncpointManager& syncpoints) {
    if (any_channel != nullptr) {
        if (const auto& context = any_channel->payload->maxwell_3d.native_macro_context) {
            Bytes bytes;
            PutMacroEngine(bytes, context->engine);
            bytes.Put(context->positions);
            PutMacroEngine(bytes, context->compute_engine);
            bytes.Put(context->compute_positions);
            Emit(writer, StateKind::MacroContext, -1, bytes);
        }
    }
    {
        Bytes bytes;
        for (const auto& [address, state] : Tegra::NativeQmdScheduler::shared_states) {
            bytes.Put(address);
            bytes.Put(state);
        }
        Emit(writer, StateKind::QmdStates, -1, bytes);
    }
    {
        Bytes bytes;
        for (u32 i = 0; i < Tegra::Host1x::SyncpointManager::NUM_MAX_SYNCPOINTS; ++i) {
            bytes.Put(syncpoints.GetGuestSyncpointValue(i));
            bytes.Put(syncpoints.GetHostSyncpointValue(i));
        }
        Emit(writer, StateKind::Syncpoints, -1, bytes);
    }
    {
        Bytes bytes;
        std::shared_lock lock{Tegra::g_nx2_semaphore_regions_mutex};
        for (const u64 start : Tegra::g_nx2_semaphore_regions) {
            bytes.Put(start);
        }
        Emit(writer, StateKind::SemaphoreRegions, -1, bytes);
    }
    {
        // After SemaphoreRegions: its restore clears the words (Nx2ClearSemaphoreRegions).
        Bytes bytes;
        for (const u64 word : Tegra::Nx2DirectReleaseWords::Get().Save()) {
            bytes.Put(word);
        }
        Emit(writer, StateKind::DirectReleaseWords, -1, bytes);
    }
    {
        Bytes bytes;
        for (const auto& [address, gpu_written] : Tegra::Nx2AcquiredWords::Get().Save()) {
            bytes.Put(address);
            bytes.Put(static_cast<u64>(gpu_written ? 1 : 0));
        }
        Emit(writer, StateKind::AcquiredWords, -1, bytes);
    }
    {
        Bytes bytes;
        for (size_t i = 0; i < Tegra::g_nx2_gpu_written_pages.size(); ++i) {
            if (const u64 word = Tegra::g_nx2_gpu_written_pages[i].load(std::memory_order_relaxed)) {
                bytes.Put(static_cast<u64>(i));
                bytes.Put(word);
            }
        }
        Emit(writer, StateKind::WrittenPages, -1, bytes);
    }
}

bool StateAccess::UploadsFit(const ChannelState& channel) {
    const auto& payload = *channel.payload;
    for (const auto* upload :
         {&payload.maxwell_3d.upload_state, &payload.kepler_compute.upload_state,
          &payload.kepler_memory.upload_state}) {
        if (upload->flushed_offset < upload->copy_size && upload->copy_size > MaxUploadBytes) {
            return false;
        }
    }
    return true;
}

bool StateAccess::HasSharedMacros(const ChannelState& channel) {
    return channel.payload->maxwell_3d.native_macro_context != nullptr;
}

void StateAccess::PreparedChannel::PrepareUploads() {
    for (size_t i = 0; i < uploads.size(); ++i) {
        uploads[i].resize_destructive(upload_sizes[i]);
        const auto prefix = upload_prefixes[i];
        if (!prefix.empty()) {
            std::memcpy(uploads[i].data(), prefix.data(), prefix.size());
        }
    }
    upload_prefixes = {};
}

bool StateAccess::Restore(const Record& record, u32 version, ChannelState* channel,
                          ChannelState* any_channel, Tegra::Host1x::SyncpointManager& syncpoints,
                          bool apply, PreparedChannel* prepared, u64* upload_budget) {
    if (!HasPayload(record, sizeof(StateRecord))) {
        return false;
    }
    const auto& header = record.As<StateRecord>();
    Cursor cursor{std::span<const u8>{record.payload}.subspan(sizeof(StateRecord))};
    const auto kind = static_cast<StateKind>(header.kind);
    const bool per_channel = (kind >= StateKind::Pusher && kind <= StateKind::KeplerMemory) ||
                             kind == StateKind::Macros || kind == StateKind::Uploads ||
                             kind == StateKind::Gates;
    if (per_channel && (channel == nullptr || !channel->payload)) {
        LOG_ERROR(HW_GPU, "GPU trace: state for unknown channel {}", header.channel);
        return false;
    }
    switch (kind) {
    case StateKind::Pusher: {
        auto& payload = *channel->payload;
        auto& pusher = payload.dma_pusher;
        u32 increment_once{};
        std::array<u32, 8> types{};
        Tegra::DmaPusher::DmaState dma{};
        const auto* raw = reinterpret_cast<const u8*>(&dma);
        if (!cursor.Get(dma) || dma.subchannel >= types.size() ||
            !Tegra::DmaPusher::FitsCommandHeader(dma.method, dma.method_count) ||
            raw[offsetof(decltype(dma), non_incrementing)] > 1 ||
            raw[offsetof(decltype(dma), is_last_call)] > 1 || !cursor.Get(increment_once) ||
            increment_once > 1 || !cursor.Get(types)) {
            return false;
        }
        if (version == 1) {
            // The copy engine's semaphore address (high, low) and payload, the only engine
            // registers the pusher kept.
            std::array<u32, 3> semaphore{};
            if (!cursor.Get(semaphore)) {
                return false;
            }
            if (apply) {
                pusher.dma_registers.fill(0);
                pusher.inline_to_memory_registers.fill(0);
                std::ranges::copy(semaphore, pusher.dma_registers.begin() +
                                                 Tegra::Engines::MaxwellDMA::SemaphoreMethod);
            }
        } else if (!cursor.Get(pusher.dma_registers, apply) ||
                   !cursor.Get(pusher.inline_to_memory_registers, apply)) {
            return false;
        } else if (apply) {
            Tegra::Engines::MaxwellDMA::SyncLegacyOrigins(pusher.dma_registers);
        }
        if (!cursor.Get(pusher.puller.regs, apply) ||
            !cursor.Get(pusher.puller.bound_engines, apply)) {
            return false;
        }
        // A save state's channel that waits at an acquire (CaptureChannel with `waiting`).
        std::span<const u8> waiting;
        if (!cursor.Done()) {
            u64 size{};
            if (!cursor.Get(size) || !size || size != cursor.Remaining()) {
                return false;
            }
            waiting = cursor.Take(size);
        }
        for (u32 i = 0; i < types.size(); ++i) {
            const auto type = types[i] ? static_cast<EngineTypes>(types[i] - 1) : EngineTypes{};
            auto* engine = types[i] ? EngineOfType(payload, type) : nullptr;
            if (types[i] && !engine) {
                return false;
            }
            if (apply) {
                pusher.BindSubchannel(engine, i, type);
            }
        }
        if (apply) {
            pusher.dma_state = dma;
            pusher.dma_increment_once = increment_once != 0;
        }
        return waiting.empty() ||
               pusher.RestoreWaitingState(waiting, apply, prepared ? &prepared->wait : nullptr);
    }
    case StateKind::Uploads: {
        std::array<UploadHeader, 3> headers{};
        std::array<std::span<const u8>, 3> prefixes;
        u64 total{};
        for (size_t i = 0; i < headers.size(); ++i) {
            auto& saved = headers[i];
            // Trace replay allocates while applying the record. A state prepares the
            // engine's full buffer before the load, and keeps only received bytes on disk.
            if (!cursor.Get(saved) || saved.flushed > saved.written || saved.written > saved.size ||
                saved.linear > 1) {
                return false;
            }
            if (saved.flushed < saved.size && saved.size > MaxUploadBytes) {
                u64 allocation{};
                if (!prepared || !cursor.Get(allocation) || allocation != saved.size) {
                    return false;
                }
            }
            const u32 pending = saved.flushed < saved.size ? saved.written : 0;
            if (pending > cursor.Remaining()) {
                return false;
            }
            prefixes[i] = cursor.Take(pending);
            if (saved.flushed < saved.size) {
                total += saved.size;
            }
        }
        if (!cursor.Done() || (upload_budget && total > *upload_budget)) {
            return false;
        }
        if (upload_budget) {
            *upload_budget -= total;
        }
        auto& payload = *channel->payload;
        const std::array engines{&payload.maxwell_3d.upload_state,
                                 &payload.kepler_compute.upload_state,
                                 &payload.kepler_memory.upload_state};
        for (size_t index = 0; index < engines.size(); ++index) {
            auto* upload = engines[index];
            const auto& saved = headers[index];
            const auto data = prefixes[index];
            const u32 size = saved.flushed < saved.size ? saved.size : 0;
            if (prepared && apply) {
                upload->inner_buffer.swap(prepared->uploads[index]);
            } else if (prepared && upload_budget) {
                prepared->upload_sizes[index] = size;
                prepared->upload_prefixes[index] = data;
            } else if (prepared || apply) {
                auto& buffer = prepared ? prepared->uploads[index] : upload->inner_buffer;
                buffer.resize_destructive(size);
                if (!data.empty()) {
                    std::memcpy(buffer.data(), data.data(), data.size());
                }
            }
            if (!apply) {
                continue;
            }
            upload->copy_size = saved.size;
            upload->write_offset = saved.written;
            upload->flushed_offset = saved.flushed;
            upload->received = saved.received;
            upload->is_linear = saved.linear != 0;
        }
        return true;
    }
    case StateKind::Maxwell3D: {
        auto& maxwell = channel->payload->maxwell_3d;
        u32 execute_on{};
        if (!cursor.Get(maxwell.regs, apply) || !cursor.Get(maxwell.shadow_state, apply) ||
            !cursor.Get(maxwell.state, apply) || !cursor.Get(maxwell.root_tables, apply) ||
            !cursor.Get(maxwell.native_data_ram, apply) || !cursor.Get(execute_on) ||
            !cursor.Done()) {
            return false;
        }
        if (!apply) {
            return true;
        }
        maxwell.execute_on = execute_on != 0;
        maxwell.dirty.flags.set();
        return true;
    }
    case StateKind::KeplerCompute: {
        auto& compute = channel->payload->kepler_compute;
        u32 uploaded{};
        if (!cursor.Get(compute.regs, apply) || !cursor.Get(compute.launch_description, apply) ||
            !cursor.Get(compute.native_registers, apply) || !cursor.Get(uploaded) ||
            !cursor.Get(compute.native_bind_pointer, apply) || !cursor.Done()) {
            return false;
        }
        if (!apply) {
            return true;
        }
        if ((uploaded & 4U) != 0) {
            compute.native_compute_uploaded = (uploaded & 1U) != 0;
            compute.native_compute_positions_bound = (uploaded & 2U) != 0;
        } else {
            // Legacy trace format encoded both states in a single boolean flag.
            compute.native_compute_uploaded = uploaded != 0;
            compute.native_compute_positions_bound = uploaded != 0;
        }
        if (auto* context = compute.native_context) {
            compute.native_macro =
                compute.native_compute_uploaded ? &context->compute_engine : &context->engine;
            compute.native_macro_positions = compute.native_compute_positions_bound
                                                 ? std::span<u32>{context->compute_positions}
                                                 : std::span<u32>{context->positions};
        }
        return true;
    }
    case StateKind::Macros: {
        auto& maxwell = channel->payload->maxwell_3d;
        if (!cursor.Get(maxwell.macro_positions, apply)) {
            return false;
        }
        auto& engine = maxwell.macro_engine;
        if (apply) {
            engine.macro_cache.clear();
            engine.uploaded_macro_code.clear();
        }
        while (!cursor.Done()) {
            u32 method{};
            u32 size{};
            if (!cursor.Get(method) || !cursor.Get(size) ||
                size > cursor.Remaining() / sizeof(u32)) {
                return false;
            }
            if (!apply) {
                cursor.Take(size * sizeof(u32));
                continue;
            }
            auto& code = engine.uploaded_macro_code[method];
            code.resize(size);
            for (u32& word : code) {
                if (!cursor.Get(word)) {
                    return false;
                }
            }
        }
        return true;
    }
    case StateKind::Fermi2D: {
        auto& fermi = channel->payload->fermi_2d;
        if (!GetRegs(cursor, fermi.regs, apply)) {
            return false;
        }
        if (!apply) {
            return true;
        }
        // The pusher's copy of the destination surface registers (DmaPusher::ShadowEngineMethod).
        auto& copy = channel->payload->dma_pusher.fermi2d_dst_registers;
        static_assert(sizeof(fermi.regs.dst) == sizeof(copy));
        std::memcpy(copy.data(), &fermi.regs.dst, sizeof(copy));
        return true;
    }
    case StateKind::MaxwellDMA:
        if (!GetRegs(cursor, channel->payload->maxwell_dma.regs, apply)) {
            return false;
        }
        if (apply) {
            Tegra::Engines::MaxwellDMA::SyncLegacyOrigins(
                channel->payload->maxwell_dma.regs.reg_array);
        }
        return true;
    case StateKind::KeplerMemory:
        return GetRegs(cursor, channel->payload->kepler_memory.regs, apply);
    case StateKind::MacroContext: {
        if (any_channel == nullptr || !any_channel->payload) {
            return false;
        }
        const auto& context = any_channel->payload->maxwell_3d.native_macro_context;
        if (!context) {
            LOG_ERROR(HW_GPU, "GPU trace: the trace has Switch 2 macros, the replay's channels don't");
            return false;
        }
        return GetMacroEngine(cursor, context->engine, apply) &&
               cursor.Get(context->positions, apply) &&
               GetMacroEngine(cursor, context->compute_engine, apply) &&
               cursor.Get(context->compute_positions, apply) && cursor.Done();
    }
    case StateKind::QmdStates: {
        auto& states = Tegra::NativeQmdScheduler::shared_states;
        if (apply) {
            states.clear();
        }
        while (!cursor.Done()) {
            Tegra::NativeQmdScheduler::Address address{};
            Tegra::NativeQmdScheduler::State state{};
            // Format 1 kept each QMD's descriptor before its state: the scheduler reads it again.
            Tegra::NativeQmdScheduler::Descriptor descriptor{};
            if (!cursor.Get(address) || (version == 1 && !cursor.Get(descriptor)) ||
                !cursor.Get(state)) {
                return false;
            }
            if (apply) {
                states.insert_or_assign(address, state);
            }
        }
        return true;
    }
    case StateKind::Syncpoints:
        for (u32 i = 0; i < Tegra::Host1x::SyncpointManager::NUM_MAX_SYNCPOINTS; ++i) {
            u32 guest{};
            u32 host{};
            if (!cursor.Get(guest) || !cursor.Get(host)) {
                return false;
            }
            if (!apply) {
                continue;
            }
            syncpoints.syncpoints_guest[i].store(guest, std::memory_order_release);
            syncpoints.syncpoints_host[i].store(host, std::memory_order_release);
        }
        return cursor.Done();
    case StateKind::SemaphoreRegions:
        if (!apply) {
            return cursor.Remaining() % sizeof(u64) == 0;
        }
        Tegra::Nx2ClearSemaphoreRegions();
        while (!cursor.Done()) {
            u64 start{};
            if (!cursor.Get(start)) {
                return false;
            }
            Tegra::Nx2AddSemaphoreRegion(start);
        }
        return true;
    case StateKind::NativeOrderPages:
    case StateKind::SamplesCounter:
        return true;
    case StateKind::DirectReleaseWords: {
        std::vector<u64> words;
        while (!cursor.Done()) {
            u64 word{};
            if (!cursor.Get(word)) {
                return false;
            }
            words.push_back(word);
        }
        if (apply) {
            Tegra::Nx2DirectReleaseWords::Get().Load(words);
        }
        return true;
    }
    case StateKind::Gates: {
        std::array<GPUVAddr, Tegra::MaxGateWords + 1> gates{};
        if (!cursor.Get(gates) || !cursor.Done() || gates.back() >= Tegra::MaxGateWords) {
            return false;
        }
        if (apply) {
            channel->payload->dma_pusher.RestoreGates(gates);
        }
        return true;
    }
    case StateKind::WrittenPages: {
        std::vector<std::pair<u64, u64>> words;
        while (!cursor.Done()) {
            u64 index{};
            u64 word{};
            if (!cursor.Get(index) || !cursor.Get(word) ||
                index >= Tegra::g_nx2_gpu_written_pages.size() ||
                (!words.empty() && index <= words.back().first)) {
                return false;
            }
            words.emplace_back(index, word);
        }
        if (apply) {
            Tegra::Nx2LoadGpuWrittenPages([next = words.begin(), &words](u64 index) mutable {
                return next != words.end() && next->first == index ? (next++)->second : u64{0};
            });
        }
        return true;
    }
    case StateKind::AcquiredWords: {
        std::vector<std::pair<u64, bool>> words;
        while (!cursor.Done()) {
            u64 address{};
            u64 gpu_written{};
            if (!cursor.Get(address) || !cursor.Get(gpu_written) || gpu_written > 1 ||
                words.size() == Tegra::Nx2AcquiredWords::MaxWords) {
                return false;
            }
            words.emplace_back(address, gpu_written != 0);
        }
        if (apply) {
            Tegra::Nx2AcquiredWords::Get().Load(words);
        }
        return true;
    }
    }
    LOG_WARNING(HW_GPU, "GPU trace: skipping unknown state kind {}", header.kind);
    return true;
}

void StateAccess::Rebind(ChannelState& channel) {
    auto& maxwell = channel.payload->maxwell_3d;
    auto* const rasterizer = maxwell.rasterizer;
    for (size_t stage = 0; stage < maxwell.state.shader_stages.size(); ++stage) {
        const auto& buffers = maxwell.state.shader_stages[stage].const_buffers;
        for (u32 slot = 0; slot < buffers.size(); ++slot) {
            const auto& buffer = buffers[slot];
            if (buffer.enabled) {
                rasterizer->BindGraphicsUniformBuffer(stage, slot, buffer.address, buffer.size);
            } else {
                rasterizer->DisableGraphicsUniformBuffer(stage, slot);
            }
        }
    }
    maxwell.dirty.flags.set();
    // GPURender's copy of the registers (the render view) takes the restored ones whole.
    if (maxwell.render_view_writes) {
        maxwell.render_view_writes->StartOver();
    }
    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::TickWork);
}

} // namespace VideoCommon::GpuTrace
