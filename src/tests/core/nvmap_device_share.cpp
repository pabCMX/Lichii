// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nvmap.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvnflinger/ui/graphic_buffer.h"
#include "tests/core/savestate_packed_entries.h"
#include "tests/core/system_test_context.h"
#include "video_core/memory_manager.h"
#include "video_core/savestate/gpu_state.h"

namespace {

class NvMapWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

} // namespace

TEST_CASE("NVMap shares guest pages until the last handle owner releases them",
          "[core][nvdrv][nvmap_device_share]") {
    using namespace Service::Nvidia;
    using Devices::nvmap;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    NvMapWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT { process->Close(kernel); };
    auto& table = process->GetPageTable();
    Kernel::KProcessAddress heap{};
    constexpr u32 size = 0x4000;
    REQUIRE(table.SetMaxHeapSize(size).IsSuccess());
    REQUIRE(table.SetHeapSize(&heap, size).IsSuccess());

    NvCore::Container container{system.Host1x()};
    nvmap device{system, container};
    const auto session = container.OpenSession(process);
    constexpr DeviceFD fd = 1;
    device.OnOpen(session, fd);
    SCOPE_EXIT {
        device.OnClose(fd);
        container.CloseSession(session);
    };
    const auto allocate = [&]() -> u32 {
        nvmap::IocCreateParams create{};
        create.size = size;
        REQUIRE(device.IocCreate(create) == NvResult::Success);
        nvmap::IocAllocParams alloc{};
        alloc.handle = create.handle;
        alloc.address = GetInteger(heap);
        alloc.align = Kernel::PageSize;
        REQUIRE(device.IocAlloc(alloc, fd) == NvResult::Success);
        return create.handle;
    };
    const auto release = [&](u32 id) {
        nvmap::IocFreeParams free{};
        free.handle = id;
        REQUIRE(device.IocFree(free, fd) == NvResult::Success);
        CHECK(free.address == GetInteger(heap));
        CHECK(free.size == size);
    };
    const auto check_shares = [&](u16 count) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page{};
        REQUIRE(table.QueryInfo(&info, &page, heap).IsSuccess());
        CHECK(info.m_device_use_count == count);
        CHECK(info.m_attribute == (count ? Kernel::KMemoryAttribute::DeviceShared
                                         : Kernel::KMemoryAttribute::None));
        CHECK(info.m_permission == Kernel::KMemoryPermission::UserReadWrite);
        Kernel::KPageGroup group{kernel, table.GetBlockInfoManager()};
        constexpr auto owner = Kernel::ConvertToKMemoryPermission(Kernel::Svc::MemoryPermission::None);
        const auto result = table.LockForTransferMemory(&group, heap, size, owner);
        CHECK(result.raw == (count ? Kernel::ResultInvalidCurrentMemory : ResultSuccess).raw);
        if (result.IsSuccess()) {
            REQUIRE(table.UnlockForTransferMemory(heap, size, group).IsSuccess());
            group.Close(kernel);
        }
    };

    auto& file = container.GetNvMapFile();
    const u32 id = allocate();
    auto buffer = std::make_shared<Service::android::NvGraphicBuffer>();
    buffer->buffer_id = id;
    auto graphic = std::make_unique<Service::android::GraphicBuffer>(file, buffer);
    check_shares(1);
    SECTION("the guest releases first") {
        release(id);
        check_shares(1);
        graphic.reset();
    }
    SECTION("the display releases first") {
        graphic.reset();
        check_shares(1);
        release(id);
    }
    SECTION("a forced unmap leaves a display owner with an unbalanced pin") {
        auto other = std::make_unique<Service::android::GraphicBuffer>(file, buffer);
        release(id);
        graphic.reset();
        REQUIRE(file.GetHandle(id));
        Core::SaveState::Test::PackedEntries saved;
        Core::SaveState::HostCapture capture{saved};
        file.CapturePins(capture);
        REQUIRE(saved.ok);
        REQUIRE(file.GetHandle(id)->pins < 0);
        saved.loading = true;
        file.CapturePins(capture);
        REQUIRE(saved.ok);
        CHECK(file.GetHandle(id)->pins == 0);
        CHECK_FALSE(file.GetHandle(id)->unmap_queue_entry);
        CHECK_FALSE(file.GetHandle(id)->d_address);
        other.reset();
    }
    SECTION("a handle lookup outlives both releases") {
        auto held = file.GetHandle(id);
        REQUIRE(held);
        graphic.reset();
        release(id);
        check_shares(1);
        held.reset();
    }
    SECTION("another allocation of the same pages remains live") {
        const u32 other = allocate();
        check_shares(2);
        release(id);
        graphic.reset();
        check_shares(1);
        release(other);
    }
    CHECK_FALSE(file.GetHandle(id));
    check_shares(0);
}

TEST_CASE("An NV address space restores allocations and the next free address",
          "[core][nvdrv][savestate]") {
    using namespace Service::Nvidia;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    NvMapWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    SCOPE_EXIT { process->Close(kernel); };
    auto& table = process->GetPageTable();
    Kernel::KProcessAddress heap{};
    REQUIRE(table.SetMaxHeapSize(Kernel::PageSize).IsSuccess());
    REQUIRE(table.SetHeapSize(&heap, Kernel::PageSize).IsSuccess());

    Module module{system};
    auto& container = module.GetContainer();
    const auto session = container.OpenSession(process);
    SCOPE_EXIT { container.CloseSession(session); };
    const auto map_fd = module.Open("/dev/nvmap", session);
    const auto map = module.GetDevice<Devices::nvmap>(map_fd);
    REQUIRE(map);
    Devices::nvmap::IocCreateParams create{};
    create.size = Kernel::PageSize;
    REQUIRE(map->IocCreate(create) == NvResult::Success);
    Devices::nvmap::IocAllocParams alloc{};
    alloc.handle = create.handle;
    alloc.address = GetInteger(heap);
    alloc.align = Kernel::PageSize;
    REQUIRE(map->IocAlloc(alloc, map_fd) == NvResult::Success);
    const auto handle = container.GetNvMapFile().GetHandle(create.handle);
    REQUIRE(handle);
    const auto fd = module.Open("/dev/nvhost-as-gpu", session);
    REQUIRE(module.VerifyFD(fd) == NvResult::Success);
    const auto ioctl = [&](u32 cmd, auto& args) {
        Ioctl op{};
        op.group.Assign('A');
        op.cmd.Assign(cmd);
        std::span<u8> bytes{reinterpret_cast<u8*>(&args), sizeof(args)};
        return module.Ioctl1(fd, op, bytes, bytes);
    };
    std::array<u8, 40> init{};
    REQUIRE(ioctl(9, init) == NvResult::Success);
    const auto allocate = [&] {
        std::array<u32, 6> args{1, 4096};
        REQUIRE(ioctl(2, args) == NvResult::Success);
        u64 address{};
        std::memcpy(&address, args.data() + 4, sizeof(address));
        return address;
    };
    const auto release = [&](u64 address) {
        std::array<u32, 4> args{0, 0, 1, 4096};
        std::memcpy(args.data(), &address, sizeof(address));
        return ioctl(3, args);
    };
    std::array<u32, 10> mapping{0, 0, create.handle};
    REQUIRE(ioctl(6, mapping) == NvResult::Success);
    u64 mapped{};
    std::memcpy(&mapped, mapping.data() + 8, sizeof(mapped));
    REQUIRE(mapped != 0);
    REQUIRE(handle->pins == 1);
    SECTION("A state includes a mapped address space before its first channel bind") {
        Core::SaveState::Test::PackedEntries unbound;
        Core::SaveState::HostCapture capture{unbound};
        module.CaptureHostState(capture);
        REQUIRE(unbound.ok);
        kernel.SetApplicationProcess(process);
        SCOPE_EXIT { kernel.SetApplicationProcess(nullptr); };
        const auto spaces = module.AddressSpacesAtStop();
        REQUIRE(spaces.size() == 1);
        const auto saved = VideoCore::SaveState::CurrentMaps(system, spaces);
        REQUIRE(saved.spaces.size() == 1);
        const auto& maps = saved.spaces.front().maps;
        REQUIRE(maps.size() == 1);
        CHECK(maps.front().address == mapped);
        CHECK(maps.front().size == Kernel::PageSize);
        CHECK(maps.front().linear);
        auto& memory = *spaces.front();
        const auto before = memory.GpuToCpuAddress(mapped);
        REQUIRE(before.has_value());
        memory.Unmap(mapped, Kernel::PageSize);
        REQUIRE_FALSE(memory.GpuToCpuAddress(mapped));
        const auto plan = VideoCore::SaveState::PlanMapRestore(
            system, saved, {}, module.AddressSpacesAtStop());
        REQUIRE(plan.refusal.empty());
        VideoCore::SaveState::UnmapForRestore(system, plan);
        VideoCore::SaveState::MapForRestore(system, plan);
        CHECK(memory.GpuToCpuAddress(mapped) == before);
        return;
    }
    SECTION("An unallocated handle must still exist") {
        Devices::nvmap::IocCreateParams other{};
        other.size = Kernel::PageSize;
        REQUIRE(map->IocCreate(other) == NvResult::Success);
        Core::SaveState::Test::PackedEntries created;
        Core::SaveState::HostCapture capture{created};
        container.GetNvMapFile().CapturePins(capture);
        REQUIRE(created.ok);
        REQUIRE(container.GetNvMapFile().FreeHandle(other.handle, false));
        created.loading = true;
        container.GetNvMapFile().CapturePins(capture);
        CHECK_FALSE(created.ok);
        return;
    }
    SECTION("A live channel owns the GPU mapping") {
        auto channel = module.Open("/dev/nvhost-gpu", session);
        REQUIRE(ioctl(1, channel) == NvResult::Success);
        Ioctl setup{};
        setup.group.Assign('H');
        setup.cmd.Assign(0x18);
        std::array<u8, 32> fifo{};
        REQUIRE(module.Ioctl1(channel, setup, fifo, fifo) == NvResult::Success);
        container.GetNvMapFile().DuplicateHandle(create.handle);
        REQUIRE(handle->dupes == 2);
        const auto first = allocate();
        Core::SaveState::Test::PackedEntries saved;
        Core::SaveState::HostCapture capture{saved};
        module.CaptureHostState(capture);
        REQUIRE(saved.no_file_form == 0);
        REQUIRE(container.GetNvMapFile().FreeHandle(create.handle, false));
        REQUIRE(handle->dupes == 1);
        REQUIRE(ioctl(5, mapped) == NvResult::Success);
        REQUIRE(handle->pins == 0);
        REQUIRE(handle->unmap_queue_entry.has_value());
        const auto second = allocate();
        REQUIRE(second != first);
        REQUIRE(release(first) == NvResult::Success);
        const auto later = module.Open("/dev/nvhost-nvjpg", {});
        REQUIRE(module.Close(later) == NvResult::Success);
        saved.loading = true;
        module.CaptureHostState(capture);
        REQUIRE(saved.ok);
        REQUIRE(container.GetNvMapFile().FreeHandle(create.handle, false));
        REQUIRE(container.GetNvMapFile().GetHandle(create.handle) == handle);
        REQUIRE(handle->dupes == 1);
        REQUIRE(handle->pins == 1);
        REQUIRE_FALSE(handle->unmap_queue_entry.has_value());
        CHECK(allocate() == second);
        REQUIRE(ioctl(5, mapped) == NvResult::Success);
        CHECK(handle->pins == 0);
        CHECK(handle->unmap_queue_entry.has_value());
        CHECK(release(first) == NvResult::Success);
        CHECK(module.Open("/dev/nvhost-nvjpg", {}) == later);
        saved.next = 0;
        module.CaptureHostState(capture);
        CHECK_FALSE(saved.ok);
    }
}
