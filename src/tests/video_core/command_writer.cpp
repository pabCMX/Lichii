// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/null_rasterizer.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu_split.h"
#include "video_core/macro.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/rasterizer_interface.h"

namespace Tegra {

struct DmaPusherTestAccess {
    static bool IsMemoryWriter(const Engines::EngineInterface& engine, Engines::EngineTypes type,
                               u32 method) {
        return DmaPusher::IsMemoryWriter(engine, type, method);
    }

    static size_t Process(DmaPusher& pusher, std::span<const CommandHeader> words) {
        return pusher.ProcessCommands(words);
    }

    static bool Step(DmaPusher& pusher) {
        return pusher.Step();
    }

    static void CheckParkedResumeWhileMacroBusy(DmaPusher& pusher) {
        // The register write was parked for a later entry at 0x1008.
        pusher.parked_methods.push_back({
            .method = 0x4c7,
            .subchannel = 0,
            .method_count = 2,
            .non_incrementing = false,
            .increment_once = false,
            .resume_address = 0x1008,
        });
        // A macro currently owns the parser's remaining words. A matching address
        // cannot restore the parked register method until the macro finishes.
        pusher.dma_state.method = 0xe00;
        pusher.dma_state.method_count = 2;
        pusher.split_method_end = 0x3000;
        pusher.ResolveSplitMethod(0x1008, false);
        CHECK(pusher.dma_state.method == 0xe00);
        CHECK(pusher.dma_state.method_count == 2);
        REQUIRE(pusher.parked_methods.size() == 1);
        CHECK(pusher.parked_methods.front().resume_address == 0x1008);

        // A later entry can revisit the address after the macro has finished.
        pusher.dma_state.method_count = 0;
        pusher.ResolveSplitMethod(0x1008, false);
        CHECK(pusher.dma_state.method == 0x4c7);
        CHECK(pusher.dma_state.method_count == 2);
        CHECK(pusher.parked_methods.empty());
    }

    static size_t ResumeOffset(const DmaPusher& pusher) {
        return pusher.command_resume_offset;
    }
};

} // namespace Tegra

TEST_CASE("Command writer classification excludes only plain compute and DMA state",
          "[video_core][command_writer]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::Engines::KeplerCompute compute{memory};
    Tegra::Engines::MaxwellDMA dma{memory};
    Tegra::MacroEngine macros{true};
    using Access = Tegra::DmaPusherTestAccess;
    using Type = Tegra::Engines::EngineTypes;
    for (const bool native : {false, true}) {
        CAPTURE(native);
        compute.SetNativeMacroMode(native ? &macros : nullptr, {});
        for (u32 method = 0; method < 0xe00; ++method) {
            CAPTURE(method);
            const bool writer = Access::IsMemoryWriter(compute, Type::KeplerCompute, method);
            if (!native) {
                REQUIRE(writer == compute.execution_mask[method]);
            } else {
                const bool traced = std::getenv("EDEN_NATIVE_DRAW_DIAGNOSTICS") != nullptr &&
                                    (method == 0x5a || (method >= 0xc6 && method <= 0x108));
                const bool effect = traced || method == 0x45 || method == 0x46 || method == 0x47 ||
                                    method == 0x48 || method == 0xae || method == 0xaf ||
                                    method == 0xb0 || method == 0x107 || method == 0x6c3 ||
                                    method == KEPLER_COMPUTE_REG_INDEX(exec_upload) ||
                                    method == KEPLER_COMPUTE_REG_INDEX(data_upload);
                REQUIRE(writer == effect);
            }
        }
    }
    for (u32 method = 0; method < 0xe00; ++method) {
        CAPTURE(method);
        REQUIRE(Access::IsMemoryWriter(dma, Type::MaxwellDMA, method) ==
                dma.execution_mask[method]);
    }
    for (const u32 method : {0xe00U, 0xfffU, 0xffffU, std::numeric_limits<u32>::max()}) {
        CAPTURE(method);
        REQUIRE(Access::IsMemoryWriter(compute, Type::KeplerCompute, method));
        REQUIRE(Access::IsMemoryWriter(dma, Type::MaxwellDMA, method));
    }
}

namespace {

/// Writes a semaphore release's payload to memory at once, and does nothing else.
class ReleaseRasterizer final : public VideoCore::RasterizerInterface {
public:
    explicit ReleaseRasterizer(Tegra::MemoryManager*& memory_) : memory{memory_} {}

    void Draw(bool, u32) override {}
    void DrawTexture() override {}
    void Clear(u32) override {}
    void DispatchCompute() override {}
    void ResetCounter(VideoCommon::QueryType) override {}
    void Query(GPUVAddr address, VideoCommon::QueryType, VideoCommon::QueryPropertiesFlags,
               u32 payload, u32) override {
        memory->Write<u32>(address, payload);
    }
    void BindGraphicsUniformBuffer(size_t, u32, GPUVAddr, u32) override {}
    void DisableGraphicsUniformBuffer(size_t, u32) override {}
    void SignalFence(std::function<void()>&& func) override {
        func();
    }
    void SyncOperation(std::function<void()>&& func) override {
        func();
    }
    void SignalSyncPoint(u32) override {}
    void SignalReference() override {}
    void ReleaseFences(bool) override {}
    void FlushAll() override {}
    void FlushRegion(DAddr, u64, VideoCommon::CacheType) override {}
    bool MustFlushRegion(DAddr, u64, VideoCommon::CacheType) override {
        return false;
    }
    VideoCore::RasterizerDownloadArea GetFlushArea(DAddr addr, u64 size) override {
        return {addr, addr + size, false};
    }
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void OnCacheInvalidation(DAddr, u64) override {}
    bool OnCPUWrite(DAddr, u64) override {
        return false;
    }
    void InvalidateGPUCache() override {}
    void UnmapMemory(DAddr, u64) override {}
    void ModifyGPUMemory(size_t, GPUVAddr, u64) override {}
    void FlushAndInvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {}
    void WaitForIdle() override {}
    void FragmentBarrier() override {}
    void TiledCacheBarrier() override {}
    void FlushCommands() override {}
    void TickFrame() override {}
    Tegra::Engines::AccelerateDMAInterface& AccessAccelerateDMA() override {
        std::terminate();
    }
    void AccelerateInlineToMemory(GPUVAddr, size_t, std::span<const u8>) override {}

private:
    Tegra::MemoryManager*& memory;
};

class SerialEngine final : public Tegra::Engines::EngineInterface {
public:
    std::vector<std::pair<u32, u32>> received;
    std::vector<u64> serials;

    void CallMethod(Core::System&, u32 method, u32 value, bool) override {
        received.emplace_back(method, value);
        serials.push_back(VideoCommon::Nx2FastDraw::Serial());
    }
    void CallMultiMethod(Core::System& system, u32 method, const u32* words, u32 amount,
                         u32) override {
        for (u32 i = 0; i < amount; ++i) {
            CallMethod(system, method, words[i], true);
        }
    }
};

} // namespace

TEST_CASE("GPFIFO retains a parked register write while a macro owns pending words",
          "[video_core][dma_pusher]") {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::Control::ChannelState channel{0};
    Tegra::DmaPusher pusher{system, memory, channel};
    Tegra::DmaPusherTestAccess::CheckParkedResumeWhileMacroBusy(pusher);
}

TEST_CASE("GPFIFO returns to a parked register write even when word counts match",
          "[video_core][dma_pusher]") {
    REQUIRE_FALSE(VideoCommon::GpuSplit::Get().Active());
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::Control::ChannelState channel{0};
    Tegra::DmaPusher pusher{system, memory, channel};
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    SCOPE_EXIT { Tegra::g_nx2_ampere.store(ampere); };
    SerialEngine engine;
    engine.execution_mask.set();
    // The methods below are Maxwell3D-scale; a Fermi2D binding would drop >= 0x258.
    pusher.BindSubchannel(&engine, 0, Tegra::Engines::EngineTypes::Maxwell3D);

    const auto write = [](u32 method, u32 count) {
        return Tegra::BuildCommandHeader(static_cast<Tegra::BufferMethods>(method), count,
                                         Tegra::SubmissionMode::Increasing);
    };
    const auto data = [](u32 value) { return Tegra::CommandHeader{.argument = value}; };
    Tegra::CommandList list{4};
    list.submitted_words = {write(0x4c7, 2), write(0x5c7, 4), data(21), data(22),
                            data(11), data(12), data(23), data(24)};
    const std::array<GPUVAddr, 4> addresses{0x1004, 0x2000, 0x1008, 0x200c};
    const std::array<u32, 5> offsets{0, 1, 4, 6, 8};
    for (size_t i = 0; i < addresses.size(); ++i) {
        list.command_lists[i].addr.Assign(addresses[i]);
        list.command_lists[i].size.Assign(offsets[i + 1] - offsets[i]);
        list.submitted_offsets.push_back(offsets[i]);
    }
    pusher.Push(std::move(list));

    for (size_t i = 0; i < addresses.size(); ++i) {
        REQUIRE(Tegra::DmaPusherTestAccess::Step(pusher));
    }
    CHECK(engine.received == std::vector<std::pair<u32, u32>>{
                                 {0x5c7, 21}, {0x5c8, 22}, {0x4c7, 11},
                                 {0x4c8, 12}, {0x5c9, 23}, {0x5ca, 24}});
    CHECK(pusher.parked_methods.empty());
    CHECK(pusher.dma_state.method_count == 0);
}

TEST_CASE("GPFIFO runs lists the game writes after it submits them",
          "[video_core][dma_pusher]") {
    REQUIRE_FALSE(VideoCommon::GpuSplit::Get().Active());
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    NullRasterizer rasterizer;
    auto process = std::make_unique<Kernel::KProcess>(system.Kernel());
    auto& table = process->GetPageTable().GetImpl();
    table.Resize(24, 12);
    u8* const backing = physical.GetPointerFromRaw<u8>(0x10000);
    std::memset(backing, 0, 0x4000);
    for (u64 page = 0; page < 4; ++page) {
        table.entries.GetAndFault(0x10 + page)
            .Store(false, Common::PageType::Memory, 1,
                   reinterpret_cast<uintptr_t>(backing) - 0x10000);
    }
    process->GetMemory().SetCurrentPageTable(*process);
    const Core::Asid asid = device_memory.RegisterProcess(&process->GetMemory());
    device_memory.BindInterface(&rasterizer);
    device_memory.Map(0x10000, 0x10000, 0x4000, asid);
    SCOPE_EXIT {
        device_memory.Unmap(0x10000, 0x4000);
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    };
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    memory.BindRasterizer(&rasterizer);
    memory.Map(0x100000, 0x10000, 0x4000, Tegra::PTEKind::PITCH, false);
    Tegra::Control::ChannelState channel{0};
    Tegra::DmaPusher pusher{system, memory, channel};
    pusher.BindRasterizer(&rasterizer);
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    SCOPE_EXIT { Tegra::g_nx2_ampere.store(ampere); };
    Tegra::Nx2AcquiredWords::Get().Clear();
    SCOPE_EXIT { Tegra::Nx2AcquiredWords::Get().Clear(); };
    SerialEngine engine;
    engine.execution_mask.set();
    pusher.BindSubchannel(&engine, 0, Tegra::Engines::EngineTypes::Maxwell3D);

    constexpr GPUVAddr gate = 0x100000;
    constexpr GPUVAddr commands = 0x101000;
    constexpr GPUVAddr semaphore = 0x102000;
    constexpr u32 acquire_gequal = 4;
    const auto cpu_write = [&](GPUVAddr address, u32 value) {
        std::memcpy(backing + (address - gate), &value, sizeof(value));
    };
    const auto write_words = [&](GPUVAddr address, std::span<const u32> words) {
        for (size_t i = 0; i < words.size(); ++i) {
            cpu_write(address + i * sizeof(u32), words[i]);
        }
    };
    const auto header = [](u32 method, u32 count) {
        return Tegra::BuildCommandHeader(static_cast<Tegra::BufferMethods>(method), count,
                                         Tegra::SubmissionMode::Increasing)
            .argument;
    };
    // As nvhost_gpu::SubmitGPFIFOImpl: the entry with a copy of its words.
    const auto submit = [&](GPUVAddr address, u32 size) {
        Tegra::CommandList list{1};
        list.command_lists[0].addr.Assign(address);
        list.command_lists[0].size.Assign(size);
        list.snapshot_suspensions = pusher.suspensions.load();
        pusher.SampleGates(list);
        list.submitted_offsets.push_back(0);
        list.submitted_words.resize(size);
        memory.ReadBlockUnsafe(address, list.submitted_words.data(), size * sizeof(u32));
        return list;
    };
    const auto run = [&] {
        while (Tegra::DmaPusherTestAccess::Step(pusher)) {
        }
    };
    const auto check_ran_new_words = [&] {
        REQUIRE(engine.received.size() == 1);
        CHECK(engine.received[0].first == 0x4c8);
        CHECK(engine.received[0].second == 7);
    };

    write_words(gate, std::array{header(0x4, 4), u32{0}, static_cast<u32>(semaphore), u32{1},
                                 acquire_gequal});
    write_words(commands, std::array{header(0x4c7, 1), u32{0xdead}});

    SECTION("released while the channel waits") {
        pusher.Push(submit(gate, 5));
        pusher.Push(submit(commands, 2));
        run();
        REQUIRE(pusher.HasPendingAcquire());
        write_words(commands, std::array{header(0x4c8, 1), u32{7}});
        cpu_write(semaphore, 1);
        run();
        check_ran_new_words();
    }
    // The channel knows the semaphore from an earlier acquire.
    const auto acquire_once = [&] {
        pusher.Push(submit(gate, 5));
        cpu_write(semaphore, 1);
        run();
        cpu_write(gate + 3 * sizeof(u32), 2);
    };
    SECTION("released before the GPU thread reaches the acquire") {
        acquire_once();
        SECTION("in the boot that learned the semaphore") {}
        SECTION("after a save state load in another boot") {
            const auto gates = pusher.SaveGates();
            const auto acquired = Tegra::Nx2AcquiredWords::Get().Save();
            pusher.RestoreGates({});
            Tegra::Nx2AcquiredWords::Get().Clear();
            pusher.RestoreGates(gates);
            Tegra::Nx2AcquiredWords::Get().Load(acquired);
        }
        auto gate_list = submit(gate, 5);
        auto command_list = submit(commands, 2);
        write_words(commands, std::array{header(0x4c8, 1), u32{7}});
        cpu_write(semaphore, 2);
        pusher.Push(std::move(gate_list));
        SECTION("with the list queued behind it") {}
        SECTION("with the list still on its way") {
            run();
        }
        pusher.Push(std::move(command_list));
        run();
        check_ran_new_words();
    }
    // The lists below were finished when submitted, and their memory is reused before they run.
    SECTION("released before they were submitted") {
        write_words(commands, std::array{header(0x4c8, 1), u32{7}});
        SECTION("on a semaphore the channel knows") {
            acquire_once();
        }
        SECTION("on a semaphore it acquires for the first time") {}
        cpu_write(semaphore, 2);
        auto gate_list = submit(gate, 5);
        auto command_list = submit(commands, 2);
        write_words(commands, std::array{header(0x4c7, 1), u32{0xbeef}});
        pusher.Push(std::move(gate_list));
        pusher.Push(std::move(command_list));
        run();
        check_ran_new_words();
    }
    SECTION("released by the GPU after they were submitted") {
        write_words(commands, std::array{header(0x4c8, 1), u32{7}});
        acquire_once();
        auto gate_list = submit(gate, 5);
        auto command_list = submit(commands, 2);
        SECTION("with a semaphore release") {
            memory.Write<u32>(semaphore, 2);
        }
        SECTION("with a block of data") {
            const std::array<u32, 3> block{0, 2, 0};
            memory.WriteBlockUnsafe(semaphore - sizeof(u32), block.data(), sizeof(block));
        }
        write_words(commands, std::array{header(0x4c7, 1), u32{0xbeef}});
        pusher.Push(std::move(gate_list));
        pusher.Push(std::move(command_list));
        run();
        check_ran_new_words();
    }
}

TEST_CASE("Unsplit command parser invalidates reuse before other engine state and execution",
          "[video_core][fast_draw][unsplit_fast_draw]") {
    namespace FastDraw = VideoCommon::Nx2FastDraw;
    const bool previous = FastDraw::Enabled();
    const bool previous_reads_serial = FastDraw::t_reads_serial;
    const bool previous_serial_bumped = FastDraw::t_serial_bumped;
    FastDraw::SetEnabledForTest(true);
    SCOPE_EXIT {
        FastDraw::SetEnabledForTest(previous);
        FastDraw::t_reads_serial = previous_reads_serial;
        FastDraw::t_serial_bumped = previous_serial_bumped;
    };
    REQUIRE_FALSE(VideoCommon::GpuSplit::Get().Active());
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::Control::ChannelState channel{0};
    Tegra::DmaPusher pusher{system, memory, channel};
    SerialEngine engine;
    engine.execution_mask.set(0x50);
    pusher.BindSubchannel(&engine, 0, Tegra::Engines::EngineTypes::Fermi2D);
    const auto header = [](u32 method, u32 count, Tegra::SubmissionMode mode) {
        return Tegra::BuildCommandHeader(static_cast<Tegra::BufferMethods>(method), count, mode);
    };
    const auto process = [&](std::span<const Tegra::CommandHeader> words, bool own_breaks = false) {
        engine.reports_fast_draw_breaks = own_breaks;
        const u64 before = FastDraw::Serial();
        REQUIRE(Tegra::DmaPusherTestAccess::Process(pusher, words) == words.size());
        REQUIRE((FastDraw::Serial() != before) == !own_breaks);
    };
    // A single non-executing method must already break before it is sunk.
    const std::array single{header(0x40, 7, Tegra::SubmissionMode::Inline)};
    process(single);
    REQUIRE(engine.received.empty());
    REQUIRE(engine.method_sink.size() == 1);
    // The increasing parser batches these without passing through CallMethod.
    const std::array increasing{header(0x41, 2, Tegra::SubmissionMode::Increasing),
                                Tegra::CommandHeader{.argument = 8},
                                Tegra::CommandHeader{.argument = 9}};
    process(increasing);
    REQUIRE(engine.method_sink.size() == 3);
    const std::array execute{header(0x50, 10, Tegra::SubmissionMode::Inline)};
    process(execute);
    REQUIRE(engine.method_sink.empty());
    REQUIRE(engine.received.size() == 4);
    REQUIRE(engine.received[0] == std::pair<u32, u32>{0x40, 7});
    REQUIRE(engine.received[1] == std::pair<u32, u32>{0x41, 8});
    REQUIRE(engine.received[2] == std::pair<u32, u32>{0x42, 9});
    REQUIRE(engine.received[3] == std::pair<u32, u32>{0x50, 10});
    for (const u64 serial : engine.serials) {
        REQUIRE(serial == FastDraw::Serial());
    }
    const std::array multi{header(0x50, 2, Tegra::SubmissionMode::NonIncreasing),
                           Tegra::CommandHeader{.argument = 11},
                           Tegra::CommandHeader{.argument = 12}};
    process(multi);
    REQUIRE(engine.received.size() == 6);
    REQUIRE(engine.received[4] == std::pair<u32, u32>{0x50, 11});
    REQUIRE(engine.received[5] == std::pair<u32, u32>{0x50, 12});
    REQUIRE(engine.serials.back() == FastDraw::Serial());
    // Engines such as Maxwell3D report their own breaks; light methods remain reusable.
    process(single, true);
    process(increasing, true);
    process(execute, true);
    process(multi, true);
}


TEST_CASE("Fermi2D dispatch drops methods outside the register range",
          "[video_core][command_writer]") {
    REQUIRE_FALSE(VideoCommon::GpuSplit::Get().Active());
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31};
    Tegra::Control::ChannelState channel{0};
    Tegra::DmaPusher pusher{system, memory, channel};
    SerialEngine engine;
    pusher.BindSubchannel(&engine, 0, Tegra::Engines::EngineTypes::Fermi2D);

    constexpr u32 limit = Tegra::Engines::Fermi2D::Regs::NUM_REGS;
    const auto header = [](u32 method, u32 count, Tegra::SubmissionMode mode) {
        return Tegra::BuildCommandHeader(static_cast<Tegra::BufferMethods>(method), count, mode);
    };
    const std::array words{header(limit - 2, 3, Tegra::SubmissionMode::Increasing),
                           Tegra::CommandHeader{.argument = 1},
                           Tegra::CommandHeader{.argument = 2},
                           Tegra::CommandHeader{.argument = 3},
                           header(limit, 4, Tegra::SubmissionMode::Inline),
                           header(limit, 2, Tegra::SubmissionMode::NonIncreasing),
                           Tegra::CommandHeader{.argument = 5},
                           Tegra::CommandHeader{.argument = 6},
                           header(limit - 1, 7, Tegra::SubmissionMode::Inline)};
    REQUIRE(Tegra::DmaPusherTestAccess::Process(pusher, words) == words.size());
    REQUIRE(engine.received.empty());
    REQUIRE(engine.method_sink == std::vector<std::pair<u32, u32>>{
                                      {limit - 2, 1}, {limit - 1, 2}, {limit - 1, 7}});
}

// A save state carries a GPU channel that waits at an acquire that only the game can end
// (Tegra::IsCarriedWait). The channel's state goes to bytes and into a fresh channel, as a load
// puts it into the machine. There it waits as before, and the game's store of the value resumes
// it inside the entry where it stopped: the release after the acquire runs, with its words read
// from guest memory, as for a live channel.
TEST_CASE("A channel waiting at an acquire resumes where it waited after a save state",
          "[video_core][dma_pusher][savestate]") {
    REQUIRE_FALSE(VideoCommon::GpuSplit::Get().Active());
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::MemoryManager* memory_pointer = nullptr;
    ReleaseRasterizer rasterizer{memory_pointer};
    device_memory.BindInterface(&rasterizer);
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    process.GetPageTable().GetImpl().Resize(20, 12);
    u8* const backing = physical.GetPointerFromRaw<u8>(0x10000);
    process.GetPageTable().GetImpl().entries.GetAndFault(8).Store(
        false, Common::PageType::Memory, 1, reinterpret_cast<uintptr_t>(backing) - (8 << 12));
    process.GetMemory().SetCurrentPageTable(process);
    const Core::Asid asid = device_memory.RegisterProcess(&process.GetMemory());
    device_memory.Map(0x10000, 0x8000, 0x1000, asid);
    Tegra::MemoryManager memory{system, device_memory, 40, 1ULL << 34, 16};
    memory_pointer = &memory;
    memory.BindRasterizer(&rasterizer);
    constexpr GPUVAddr commands_address = 0x2000000;
    constexpr GPUVAddr word = commands_address + 0x800;
    constexpr GPUVAddr target = commands_address + 0x810;
    memory.Map(commands_address, 0x10000, 0x1000, Tegra::PTEKind::PITCH, false);
    SCOPE_EXIT {
        memory.Unmap(commands_address, 0x1000);
        device_memory.Unmap(0x10000, 0x1000);
        device_memory.UnregisterProcess(asid);
    };
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    const auto accuracy = Settings::values.current_gpu_accuracy;
    Settings::values.current_gpu_accuracy = Settings::GpuAccuracy::Low;
    SCOPE_EXIT {
        Tegra::g_nx2_ampere = ampere;
        Settings::values.current_gpu_accuracy = accuracy;
    };

    // One entry: an acquire of the word, equal to 6, then a release of 77 to the target.
    constexpr u32 AcquireEqual = 0x1;
    constexpr u32 OneWordRelease = 0x2 | (1U << 24);
    const auto semaphore = [](GPUVAddr address, u32 payload, u32 trigger) {
        return std::array<u32, 5>{
            Tegra::BuildCommandHeader(Tegra::BufferMethods::SemaphoreAddressHigh, 4,
                                      Tegra::SubmissionMode::Increasing)
                .argument,
            static_cast<u32>(address >> 32), static_cast<u32>(address), payload, trigger};
    };
    std::vector<u32> words;
    for (const auto& part : {semaphore(word, 6, AcquireEqual), semaphore(target, 77, OneWordRelease)}) {
        words.insert(words.end(), part.begin(), part.end());
    }
    memory.WriteBlockUnsafe(commands_address, words.data(), words.size() * sizeof(u32));
    memory.Write<u32>(word, 5);

    Tegra::Control::ChannelState channel_a{0};
    Tegra::DmaPusher a{system, memory, channel_a};
    a.BindRasterizer(&rasterizer);
    Tegra::CommandList list{1};
    list.command_lists[0].addr.Assign(commands_address);
    list.command_lists[0].size.Assign(static_cast<u64>(words.size()));
    list.submitted_offsets.push_back(0);
    for (const u32 value : words) {
        list.submitted_words.push_back(Tegra::CommandHeader{.argument = value});
    }
    a.Push(std::move(list));
    CHECK_FALSE(Tegra::DmaPusherTestAccess::Step(a));
    REQUIRE(a.puller.HasPendingAcquire());
    CHECK(memory.Read<u32>(target) == 0);
    // A channel with no wait has nothing to carry.
    Tegra::Control::ChannelState channel_c{2};
    Tegra::DmaPusher idle{system, memory, channel_c};
    CHECK_FALSE(idle.SaveWaitingState().has_value());

    // Its place among the suspended channels comes back with it.
    a.waiting_rank = 3;
    const auto saved = a.SaveWaitingState();
    REQUIRE(saved.has_value());
    a.DropWaitingState();
    CHECK_FALSE(a.puller.HasPendingAcquire());
    CHECK(a.dma_pushbuffer.empty());
    CHECK((a.suspensions.load() & 1) == 0);

    Tegra::Control::ChannelState channel_b{1};
    Tegra::DmaPusher b{system, memory, channel_b};
    b.BindRasterizer(&rasterizer);
    // Bytes cut short do not fit, and leave the channel with no wait.
    CHECK_FALSE(b.RestoreWaitingState(std::span<const u8>{*saved}.first(saved->size() - 1)));
    CHECK_FALSE(b.puller.HasPendingAcquire());
    std::shared_ptr<Tegra::WaitingState> prepared;
    REQUIRE(b.RestoreWaitingState(*saved, false, &prepared));
    CHECK_FALSE(b.puller.HasPendingAcquire());
    CHECK(b.dma_pushbuffer.empty());
    REQUIRE(b.RestoreWaitingState({}, true, &prepared));
    REQUIRE(b.puller.HasPendingAcquire());
    const auto wait = b.puller.PendingAcquireWait();
    REQUIRE(wait.has_value());
    CHECK(wait->address == word);
    CHECK(wait->value == 6);
    CHECK(wait->operation == AcquireEqual);
    CHECK(Tegra::DmaPusherTestAccess::ResumeOffset(b) == 5);
    CHECK(b.waiting_rank == 3);
    // The list had submit-time copies: the restored one has room for them, copied at the resume.
    REQUIRE(b.dma_pushbuffer.size() == 1);
    CHECK(b.dma_pushbuffer.front().submitted_offsets.size() == 1);
    // Not met yet: it keeps waiting.
    CHECK_FALSE(Tegra::DmaPusherTestAccess::Step(b));
    CHECK(memory.Read<u32>(target) == 0);
    // The game rewrites the release before it releases the acquire, and then stores the value.
    memory.Write<u32>(commands_address + 8 * sizeof(u32), 88);
    memory.Write<u32>(word, 6);
    while (Tegra::DmaPusherTestAccess::Step(b)) {
    }
    CHECK_FALSE(b.puller.HasPendingAcquire());
    CHECK(memory.Read<u32>(target) == 88);
    CHECK(b.dma_pushbuffer.empty());
}
