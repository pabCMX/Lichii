// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <cstring>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "tests/video_core/load_gpu.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/query_cache/query_cache.h"

namespace Vulkan {

struct SamplesCounterTestAccess {
    static void EmptySlot(RasterizerVulkan& renderer) {
        renderer.query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64, true);
        renderer.query_cache.CounterEnable(VideoCommon::QueryType::ZPassPixelCount64, false);
    }

    /// Read the GPU copy without uploading the CPU report over it.
    static u64 ReadReport(RasterizerVulkan& renderer, DAddr address) {
        auto& cache = renderer.buffer_cache;
        auto& runtime = renderer.buffer_cache_runtime;
        u64 value{};
        std::scoped_lock lock{cache.mutex};
        cache.BufferOperations([&] {
            const auto [buffer, offset] = cache.ObtainCPUBuffer(
                address, sizeof(value), VideoCommon::ObtainBufferSynchronize::NoSynchronize,
                VideoCommon::ObtainBufferOperation::DoNothing);
            const auto dst = runtime.DownloadStagingBuffer(sizeof(value));
            const std::array copy{VideoCommon::BufferCopy{
                .src_offset = offset, .dst_offset = dst.offset, .size = sizeof(value)}};
            runtime.CopyBuffer(dst.buffer, buffer->Handle(), copy, true);
            renderer.scheduler.Finish();
            std::memcpy(&value, dst.mapped_span.data(), sizeof(value));
        });
        return value;
    }
};

TEST_CASE("A Vulkan samples report after a load uses the saved count until reset",
          "[video_core][query_cache][savestate]") {
    using namespace std::chrono_literals;
    VideoCore::Tests::VulkanTestDevice test;
    Tests::WithLoadGpu([&](Tests::LoadGpu& load) {
        constexpr DAddr Address = 0x10000;
        constexpr GPUVAddr GpuAddress = 0x100000;
        auto& gpu = load.system.GPU();
        auto& device = load.system.Host1x().MemoryManager();
        auto memory = std::make_shared<Tegra::MemoryManager>(load.system, device, 32, 1ULL << 31, 16);
        gpu.InitAddressSpace(*memory);
        auto channel = gpu.AllocateChannel();
        channel->memory_manager = memory.get();
        gpu.InitChannel(*channel, 0);
        SCOPE_EXIT { gpu.ReleaseChannel(*channel); };
        memory->Map(GpuAddress, Address, 0x4000, Tegra::PTEKind::PITCH, false);
        MemoryAllocator allocator{*test.device};
        StateTracker tracker;
        Scheduler scheduler{*test.device, tracker};
        auto renderer = std::make_unique<RasterizerVulkan>(gpu.Renderer().GetRenderWindow(), gpu,
                                                           device, *test.device, allocator, tracker,
                                                           scheduler);
        renderer->InitializeChannel(*channel);
        SCOPE_EXIT { renderer->ReleaseChannel(channel->bind_id); };
        renderer->BindChannel(*channel);

        // The submission at the stop drops a window larger than four banks.
        for (size_t i = 0; i < 1025; ++i) {
            SamplesCounterTestAccess::EmptySlot(*renderer);
        }
        REQUIRE(renderer->SamplesCounter().window_slots == 1025);
        REQUIRE(renderer->WaitFenceWork(5s));
        REQUIRE(renderer->SamplesCounter().window_slots == 0);

        constexpr auto Type = VideoCommon::QueryType::ZPassPixelCount64;
        const auto driver = test.device->GetDriverID();
        const bool tiler = driver == VK_DRIVER_ID_QUALCOMM_PROPRIETARY ||
                           driver == VK_DRIVER_ID_ARM_PROPRIETARY ||
                           driver == VK_DRIVER_ID_MESA_TURNIP || driver == VK_DRIVER_ID_MOLTENVK;
        const auto report = [&](u64 offset, u64 expected) {
            auto* bytes = device.GetPointer<u8>(Address + offset);
            std::memset(bytes, 0xAA, sizeof(u64));
            renderer->Query(GpuAddress + offset, Type, VideoCommon::QueryPropertiesFlags::HasTimeout,
                            0, 0);
            REQUIRE(renderer->WaitFenceWork(5s));
            u64 guest{};
            std::memcpy(&guest, bytes, sizeof(guest));
            CHECK(guest == expected);
            // Tilers keep the slots and only write the CPU report.
            if (!tiler) {
                CHECK(SamplesCounterTestAccess::ReadReport(*renderer, Address + offset) == expected);
            }
        };
        constexpr u64 Count = 0x10000005BULL;
        renderer->RestoreSamplesCounter(Count);
        report(0, Count);
        renderer->ResetCounter(Type);
        SamplesCounterTestAccess::EmptySlot(*renderer);
        report(16, 0);
    });
}

} // namespace Vulkan
