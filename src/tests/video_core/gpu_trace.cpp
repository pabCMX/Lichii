// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "tests/common/temp_dir.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu_trace/recorder.h"
#include "video_core/gpu_trace/sample.h"
#include "video_core/gpu_trace/state.h"
#include "video_core/gpu_trace/trace_file.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/native_qmd.h"
#include "video_core/nx2.h"

namespace {
using namespace VideoCommon::GpuTrace;

/// Rewrites the format version in a trace's header.
void SetVersion(const std::filesystem::path& path, u32 version) {
    std::FILE* const file = std::fopen(path.string().c_str(), "r+b");
    REQUIRE(file != nullptr);
    std::fseek(file, offsetof(FileHeader, version), SEEK_SET);
    std::fwrite(&version, sizeof(version), 1, file);
    std::fclose(file);
}

/// A State record: its header, then `bytes`.
Record StateOf(StateKind kind, s32 channel, std::span<const u8> bytes) {
    Record record{RecordType::State, std::vector<u8>(sizeof(StateRecord))};
    const StateRecord header{static_cast<u32>(kind), channel};
    std::memcpy(record.payload.data(), &header, sizeof(header));
    record.payload.insert(record.payload.end(), bytes.begin(), bytes.end());
    return record;
}

template <typename T>
void Append(std::vector<u8>& bytes, const T& value) {
    const auto* const data = reinterpret_cast<const u8*>(&value);
    bytes.insert(bytes.end(), data, data + sizeof(T));
}
} // Anonymous namespace

TEST_CASE("GPU trace records read back in order, blobs stored once", "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-roundtrip"};
    const auto path = directory / "trace.lxtrace";
    const std::vector<u8> page(PageSize, 0x5a);
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        writer.WritePod(RecordType::SmmuMap, SmmuMapRecord{0x1000, 0x2000, 0x3000});
        writer.WriteMemory(0x2000, page);
        writer.WriteMemory(0x3000, page);
        writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});
        REQUIRE(writer.Finish());
    }
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        std::vector<RecordType> types;
        while (const auto record = reader.Next()) {
            types.push_back(record->type);
            if (record->type == RecordType::Memory) {
                CHECK(record->As<MemoryRecord>().hash == HashBytes(page));
            }
            if (record->type == RecordType::Blob) {
                CHECK(record->payload.size() == sizeof(BlobRecord) + PageSize);
            }
        }
        CHECK(reader.Error().empty());
        CHECK(types == std::vector{RecordType::SmmuMap, RecordType::Blob, RecordType::Memory,
                                   RecordType::Memory, RecordType::SnapshotEnd, RecordType::End});
    }
}

TEST_CASE("GPU trace reader rejects a truncated file", "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-truncated"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteSampleTrace(path));
    const auto size = std::filesystem::file_size(path);
    std::filesystem::resize_file(path, size / 2);
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        bool ended = false;
        while (const auto record = reader.Next()) {
            ended = record->type == RecordType::End;
        }
        CHECK(!ended);
        CHECK(!reader.Error().empty());
    }
}

TEST_CASE("The sample GPU trace has a snapshot, submits and presents", "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-sample"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteSampleTrace(path));
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        size_t submits = 0;
        size_t presents = 0;
        bool snapshot_end = false;
        bool end = false;
        while (const auto record = reader.Next()) {
            switch (record->type) {
            case RecordType::SnapshotEnd:
                snapshot_end = true;
                break;
            case RecordType::Submit:
                CHECK(snapshot_end);
                ++submits;
                break;
            case RecordType::Present:
                CHECK(snapshot_end);
                ++presents;
                break;
            case RecordType::End:
                end = true;
                break;
            default:
                break;
            }
        }
        CHECK(reader.Error().empty());
        CHECK(end);
        CHECK(submits == 2);
        CHECK(presents == 4);
    }
}

TEST_CASE("The draw sample GPU trace writes its programs and data, then draws",
          "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-draw-sample"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteDrawSampleTrace(path));
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        size_t writes = 0;
        size_t submits = 0;
        size_t presents = 0;
        bool snapshot_end = false;
        bool end = false;
        while (const auto record = reader.Next()) {
            switch (record->type) {
            case RecordType::SnapshotEnd:
                snapshot_end = true;
                break;
            case RecordType::Memory:
                CHECK(snapshot_end);
                ++writes;
                break;
            case RecordType::Submit:
                CHECK(snapshot_end);
                ++submits;
                break;
            case RecordType::Present:
                CHECK(snapshot_end);
                CHECK(submits == presents + 1);
                ++presents;
                break;
            case RecordType::End:
                end = true;
                break;
            default:
                break;
            }
        }
        CHECK(reader.Error().empty());
        CHECK(end);
        // Two programs, the vertices and the indices, then each frame's commands.
        CHECK(writes == 4 + 4);
        CHECK(submits == 4);
        CHECK(presents == 4);
    }
}

TEST_CASE("The upload sample GPU trace writes new buffer data before every part of a frame",
          "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-upload-sample"};
    const auto path = directory / "trace.lxtrace";
    REQUIRE(WriteUploadSampleTrace(path));
    Reader reader{path};
    REQUIRE(reader.Error().empty());
    size_t writes = 0;
    size_t submits = 0;
    size_t presents = 0;
    bool snapshot_end = false;
    while (const auto record = reader.Next()) {
        if (record->type == RecordType::SnapshotEnd) {
            snapshot_end = true;
        } else if (record->type == RecordType::Memory && snapshot_end) {
            ++writes;
        } else if (record->type == RecordType::Submit) {
            ++submits;
        } else if (record->type == RecordType::Present) {
            CHECK(submits == (presents + 1) * 8);
            ++presents;
        }
    }
    CHECK(reader.Error().empty());
    // Two programs, then vertices, indices and the commands of each of the 8 parts of 4 frames.
    CHECK(writes == 2 + 4 * 8 * 3);
    CHECK(submits == 4 * 8);
    CHECK(presents == 4);
}

TEST_CASE("GPU trace reader reads format 1 traces, not newer ones than its own",
          "[video_core][gpu_trace]") {
    const Tests::TempDir directory{"lichii-gpu-trace-version"};
    const auto path = directory / "trace.lxtrace";
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        writer.Write(RecordType::SnapshotEnd, std::span<const u8>{});
        REQUIRE(writer.Finish());
    }
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        CHECK(reader.Version() == FormatVersion);
    }
    SetVersion(path, 1);
    {
        Reader reader{path};
        REQUIRE(reader.Error().empty());
        CHECK(reader.Version() == 1);
        const auto record = reader.Next();
        REQUIRE(record.has_value());
        CHECK(record->type == RecordType::SnapshotEnd);
    }
    SetVersion(path, FormatVersion + 1);
    {
        Reader reader{path};
        CHECK_FALSE(reader.Error().empty());
    }
}

TEST_CASE("A format 1 trace's pusher and QMD state records restore",
          "[video_core][gpu_trace]") {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    const auto channel = std::make_unique<Tegra::Control::ChannelState>(0);
    channel->memory_manager = &memory_manager;
    channel->Init(system, 0);
    auto& pusher = channel->payload->dma_pusher;
    Tegra::Host1x::SyncpointManager syncpoints;

    // A format 1 pusher record is this build's with the DMA semaphore's three words in place of
    // the copy and inline-to-memory registers.
    const Tests::TempDir directory{"lichii-gpu-trace-v1-state"};
    const auto path = directory / "trace.lxtrace";
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        StateAccess::CaptureChannel(writer, *channel);
        REQUIRE(writer.Finish());
    }
    std::vector<u8> current;
    {
        Reader reader{path};
        while (const auto record = reader.Next()) {
            if (record->type == RecordType::State &&
                record->As<StateRecord>().kind == static_cast<u32>(StateKind::Pusher)) {
                current = record->payload;
            }
        }
    }
    std::filesystem::remove(path);
    constexpr size_t Prefix =
        sizeof(StateRecord) + sizeof(Tegra::DmaPusher::DmaState) + sizeof(u32) * (1 + 8);
    constexpr size_t Registers = sizeof(pusher.dma_registers) +
                                 sizeof(pusher.inline_to_memory_registers);
    REQUIRE(current.size() > Prefix + Registers);
    const std::array<u32, 3> semaphore{0x12, 0x34560010, 7};
    std::vector<u8> old_bytes(current.begin() + sizeof(StateRecord), current.begin() + Prefix);
    Append(old_bytes, semaphore);
    old_bytes.insert(old_bytes.end(), current.begin() + Prefix + Registers, current.end());
    const Record old_pusher = StateOf(StateKind::Pusher, 0, old_bytes);
    pusher.dma_registers.fill(~0U);
    pusher.inline_to_memory_registers.fill(~0U);
    CHECK_FALSE(StateAccess::Restore(old_pusher, FormatVersion, channel.get(), channel.get(),
                                     syncpoints));
    REQUIRE(StateAccess::Restore(old_pusher, 1, channel.get(), channel.get(), syncpoints));
    constexpr u32 Semaphore = Tegra::Engines::MaxwellDMA::SemaphoreMethod;
    for (u32 i = 0; i < pusher.dma_registers.size(); ++i) {
        const u32 expected = i >= Semaphore && i < Semaphore + 3 ? semaphore[i - Semaphore] : 0;
        CHECK(pusher.dma_registers[i] == expected);
    }
    CHECK(std::ranges::all_of(pusher.inline_to_memory_registers,
                              [](u32 word) { return word == 0; }));

    // A format 1 QMD state record holds each QMD's descriptor before its state. The scheduler
    // reads descriptors again: this build keeps and captures the state alone.
    Tegra::NativeQmdScheduler shared;
    Tegra::NativeQmdScheduler kept{Tegra::NativeQmdScheduler::OwnTable{}};
    kept.CopyStates(shared);
    constexpr u64 address = 0x1b19635400;
    // NativeQmdScheduler::State as both formats store it: dependencies 2, deferred 1, loaded,
    // neither scheduled nor completed, a padding byte.
    constexpr std::array<u8, 12> state{2, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    std::array<u8, 256> descriptor{};
    descriptor.fill(0xab);
    std::vector<u8> qmd_bytes;
    Append(qmd_bytes, address);
    Append(qmd_bytes, descriptor);
    Append(qmd_bytes, state);
    const Record old_qmds = StateOf(StateKind::QmdStates, -1, qmd_bytes);
    REQUIRE(StateAccess::Restore(old_qmds, 1, nullptr, channel.get(), syncpoints));
    CHECK(shared.StateCount() == 1);
    // The words with direct releases are GPU state outside guest memory.
    constexpr u64 region = 0x2106027000;
    constexpr u64 direct_word = region + 0x10;
    auto& direct_words = Tegra::Nx2DirectReleaseWords::Get();
    Tegra::Nx2ClearSemaphoreRegions();
    Tegra::Nx2AddSemaphoreRegion(region);
    direct_words.Note(direct_word);
    constexpr u64 cpu_released = 0x5000;
    constexpr u64 gpu_released = 0x6000;
    auto& acquired_words = Tegra::Nx2AcquiredWords::Get();
    REQUIRE(acquired_words.Add(cpu_released));
    REQUIRE(acquired_words.Add(gpu_released));
    acquired_words.OnGpuWrite(gpu_released, sizeof(u32));
    // The pages that the GPU wrote before and after the capture.
    constexpr u64 page_before = 0x123456000;
    constexpr u64 page_after = 0x5000;
    Tegra::Nx2ClearGpuWrittenPages();
    SCOPE_EXIT {
        Tegra::Nx2ClearGpuWrittenPages();
    };
    Tegra::Nx2MarkGpuWritten(page_before, 4);
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        StateAccess::CaptureGlobals(writer, channel.get(), syncpoints);
        REQUIRE(writer.Finish());
    }
    Tegra::Nx2ClearSemaphoreRegions();
    REQUIRE_FALSE(direct_words.Contains(direct_word));
    Tegra::Nx2ClearGpuWrittenPages();
    Tegra::Nx2MarkGpuWritten(page_after, 4);
    std::vector<u8> captured;
    {
        Reader reader{path};
        while (const auto record = reader.Next()) {
            if (record->type != RecordType::State) {
                continue;
            }
            const u32 kind = record->As<StateRecord>().kind;
            if (kind == static_cast<u32>(StateKind::QmdStates)) {
                captured.assign(record->payload.begin() + sizeof(StateRecord),
                                record->payload.end());
            }
            // In the order of the file: the restore of the regions clears the words, so their
            // record comes after.
            if (kind == static_cast<u32>(StateKind::SemaphoreRegions) ||
                kind == static_cast<u32>(StateKind::DirectReleaseWords) ||
                kind == static_cast<u32>(StateKind::AcquiredWords) ||
                kind == static_cast<u32>(StateKind::WrittenPages)) {
                REQUIRE(StateAccess::Restore(*record, FormatVersion, nullptr, channel.get(),
                                             syncpoints));
            }
        }
    }
    CHECK(Tegra::Nx2IsSemaphoreRegion(region));
    CHECK(direct_words.Contains(direct_word));
    CHECK_FALSE(acquired_words.GpuWritten(cpu_released));
    CHECK(acquired_words.GpuWritten(gpu_released));
    CHECK(acquired_words.Save().size() == 2);
    CHECK(Tegra::Nx2MayBeGpuWritten(page_before, 4));
    CHECK_FALSE(Tegra::Nx2MayBeGpuWritten(page_after, 4));
    Tegra::Nx2ClearSemaphoreRegions();
    REQUIRE(captured.size() == sizeof(address) + state.size());
    CHECK(std::memcmp(captured.data(), &address, sizeof(address)) == 0);
    // The padding byte is the compiler's.
    CHECK(std::memcmp(captured.data() + sizeof(address), state.data(), state.size() - 1) == 0);
    CHECK_FALSE(StateAccess::Restore(old_qmds, FormatVersion, nullptr, channel.get(), syncpoints));
    shared.CopyStates(kept);
}

TEST_CASE("The GPU trace file trigger follows a switch set after static initialization",
          "[video_core][gpu_trace]") {
    if (std::getenv("EDEN_NX2_GPU_TRACE") != nullptr) {
        SKIP("EDEN_NX2_GPU_TRACE is set in this environment");
    }
    const auto set_switch = [](const char* value) {
#ifdef _WIN32
        REQUIRE(_putenv_s("EDEN_NX2_GPU_TRACE", value) == 0);
#else
        if (value[0] == '\0') {
            REQUIRE(unsetenv("EDEN_NX2_GPU_TRACE") == 0);
        } else {
            REQUIRE(setenv("EDEN_NX2_GPU_TRACE", value, 1) == 0);
        }
#endif
    };
    // nx2_switches.txt reaches the environment in main(), after static initialization.
    set_switch("trace-dir");
    VideoCommon::GpuTrace::ReadSwitch();
    CHECK(VideoCommon::GpuTrace::g_file_trigger);
    set_switch("");
    VideoCommon::GpuTrace::ReadSwitch();
    CHECK_FALSE(VideoCommon::GpuTrace::g_file_trigger);
}

// A save state's Pusher record ends with the state of a channel that waits at an acquire
// (StateAccess::CaptureChannel with `waiting`), and a restore puts the wait back. A GPU trace
// records no wait: its replay starts from a channel that waits for nothing.
TEST_CASE("A save state's pusher record carries a channel's wait, a trace's does not",
          "[video_core][gpu_trace][savestate]") {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    Tegra::Host1x::SyncpointManager syncpoints;
    const auto make_channel = [&] {
        auto channel = std::make_unique<Tegra::Control::ChannelState>(0);
        channel->memory_manager = &memory_manager;
        channel->Init(system, 0);
        return channel;
    };
    const auto waiting = make_channel();
    auto& pusher = waiting->payload->dma_pusher;
    Tegra::CommandList list{1};
    list.command_lists[0].addr.Assign(0x1000);
    list.command_lists[0].size.Assign(4);
    pusher.Push(std::move(list));
    pusher.puller.RestoreAcquire(pusher, {.address = 0x2000, .value = 3, .operation = 1});

    const Tests::TempDir directory{"lichii-gpu-trace-waiting"};
    std::array<GPUVAddr, Tegra::MaxGateWords + 1> gates{0x2000, 0x3000};
    gates.back() = 2;
    pusher.RestoreGates(gates);
    // The Pusher record of a capture, with or without the wait, or another record.
    const auto pusher_record = [&](bool with_wait, StateKind kind = StateKind::Pusher) {
        const auto path = directory / (with_wait ? "state.lxtrace" : "trace.lxtrace");
        {
            Writer writer{path};
            REQUIRE(writer.IsOpen());
            StateAccess::CaptureChannel(writer, *waiting, with_wait);
            REQUIRE(writer.Finish());
        }
        Reader reader{path};
        while (auto record = reader.Next()) {
            if (record->type == RecordType::State &&
                record->As<StateRecord>().kind == static_cast<u32>(kind)) {
                return std::move(*record);
            }
        }
        FAIL("no such record");
        return Record{};
    };

    const auto restored = make_channel();
    auto& restored_pusher = restored->payload->dma_pusher;
    REQUIRE(StateAccess::Restore(pusher_record(true), FormatVersion, restored.get(),
                                 restored.get(), syncpoints));
    REQUIRE(restored_pusher.puller.HasPendingAcquire());
    const auto wait = restored_pusher.puller.PendingAcquireWait();
    REQUIRE(wait.has_value());
    CHECK(wait->address == 0x2000);
    CHECK(wait->value == 3);
    CHECK(wait->operation == 1);
    REQUIRE(restored_pusher.dma_pushbuffer.size() == 1);
    CHECK(restored_pusher.dma_pushbuffer.front().command_lists[0].addr == 0x1000);
    // A list with no submit-time copies (EDEN_NX2_PB_SNAPSHOT=0, or a channel before Switch 2
    // mode) reads its words from memory when parsed, and so does the restored one.
    CHECK(restored_pusher.dma_pushbuffer.front().submitted_offsets.empty());

    REQUIRE(StateAccess::Restore(pusher_record(true, StateKind::Gates), FormatVersion,
                                 restored.get(), restored.get(), syncpoints));
    CHECK(restored_pusher.SaveGates() == gates);

    const auto replayed = make_channel();
    REQUIRE(StateAccess::Restore(pusher_record(false), FormatVersion, replayed.get(),
                                 replayed.get(), syncpoints));
    CHECK_FALSE(replayed->payload->dma_pusher.puller.HasPendingAcquire());
    CHECK(replayed->payload->dma_pusher.dma_pushbuffer.empty());
}

// The pusher keeps a copy of Fermi2D's destination surface registers for its own checks
// (DmaPusher::ShadowEngineMethod). A restore of the engine's registers sets the copy too.
TEST_CASE("A Fermi2D state record also restores the pusher's copy of the destination",
          "[video_core][gpu_trace][savestate]") {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    Tegra::Host1x::SyncpointManager syncpoints;
    const auto make_channel = [&] {
        auto channel = std::make_unique<Tegra::Control::ChannelState>(0);
        channel->memory_manager = &memory_manager;
        channel->Init(system, 0);
        return channel;
    };
    const auto saved = make_channel();
    auto& dst = saved->payload->fermi_2d.regs.dst;
    dst.width = 640;
    dst.height = 360;
    dst.addr_lower = 0x40000;

    const Tests::TempDir directory{"lichii-gpu-trace-fermi2d"};
    const auto path = directory / "state.lxtrace";
    {
        Writer writer{path};
        REQUIRE(writer.IsOpen());
        StateAccess::CaptureChannel(writer, *saved);
        REQUIRE(writer.Finish());
    }
    const auto restored = make_channel();
    Reader reader{path};
    bool found = false;
    while (const auto record = reader.Next()) {
        if (record->type == RecordType::State &&
            record->As<StateRecord>().kind == static_cast<u32>(StateKind::Fermi2D)) {
            REQUIRE(StateAccess::Restore(*record, FormatVersion, restored.get(), restored.get(),
                                         syncpoints));
            found = true;
        }
    }
    REQUIRE(found);
    const auto& copy = restored->payload->dma_pusher.fermi2d_dst_registers;
    Tegra::Engines::Fermi2D::Surface restored_dst;
    std::memcpy(&restored_dst, copy.data(), sizeof(restored_dst));
    CHECK(restored_dst.width == 640);
    CHECK(restored_dst.height == 360);
    CHECK(restored_dst.Address() == 0x40000);
}

// The record ends with the macro flags word and the bind pointer. Bit 2 marks the split form:
// bit 0 is the uploaded compute code, bit 1 the bound compute positions.
TEST_CASE("A compute state record restores both macro flags, and a check changes neither",
          "[video_core][gpu_trace][savestate]") {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::MemoryManager memory_manager{system};
    Tegra::Host1x::SyncpointManager syncpoints;
    const auto channel = std::make_unique<Tegra::Control::ChannelState>(0);
    channel->memory_manager = &memory_manager;
    channel->Init(system, 0);

    const Tests::TempDir directory{"lichii-gpu-trace-compute-flags"};
    const auto path = directory / "state.lxtrace";
    const auto capture = [&] {
        {
            Writer writer{path};
            REQUIRE(writer.IsOpen());
            StateAccess::CaptureChannel(writer, *channel);
            REQUIRE(writer.Finish());
        }
        Reader reader{path};
        while (auto record = reader.Next()) {
            if (record->type == RecordType::State &&
                record->As<StateRecord>().kind == static_cast<u32>(StateKind::KeplerCompute)) {
                return std::move(*record);
            }
        }
        FAIL("no KeplerCompute record");
        return Record{};
    };
    const auto flags_of = [](Record& record) {
        return record.payload.data() + record.payload.size() - 2 * sizeof(u32);
    };
    const auto live_flags = [&] {
        Record record = capture();
        u32 flags{};
        std::memcpy(&flags, flags_of(record), sizeof(flags));
        return flags;
    };

    // The last one is the form before the split: one flag for both.
    const auto [saved, expected] =
        GENERATE(std::pair<u32, u32>{5, 5}, std::pair<u32, u32>{6, 6}, std::pair<u32, u32>{1, 7});
    CAPTURE(saved);
    Record record = capture();
    std::memcpy(flags_of(record), &saved, sizeof(saved));
    REQUIRE(live_flags() == 4);
    REQUIRE(StateAccess::Restore(record, FormatVersion, channel.get(), channel.get(), syncpoints,
                                 false));
    CHECK(live_flags() == 4);
    REQUIRE(StateAccess::Restore(record, FormatVersion, channel.get(), channel.get(), syncpoints));
    CHECK(live_flags() == expected);
}
