// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/six_axis/six_axis.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/savestate_packed_entries.h"
#include "tests/core/system_test_context.h"

TEST_CASE("Newly added Joy-Cons replace the previous Npad assignment mode", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 aruid = 1;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad.Activate(aruid).IsSuccess());
    REQUIRE(npad.SetSupportedNpadStyleSet(
                    kernel, aruid,
                    NpadStyleSet::JoyDual | NpadStyleSet::JoyLeft | NpadStyleSet::JoyRight)
                .IsSuccess());

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;
    const auto add_controller = [&](NpadStyleIndex style, NpadStyleSet style_tag,
                                    NpadJoyAssignmentMode mode) {
        CAPTURE(style);
        npad.AddNewControllerAt(kernel, aruid, style, player);
        REQUIRE(state.style_tag.raw == style_tag);
        CHECK(state.assignment_mode == mode);
    };

    state.assignment_mode = NpadJoyAssignmentMode::Single;
    add_controller(NpadStyleIndex::JoyconDual, NpadStyleSet::JoyDual, NpadJoyAssignmentMode::Dual);
    add_controller(NpadStyleIndex::JoyconLeft, NpadStyleSet::JoyLeft, NpadJoyAssignmentMode::Single);
    add_controller(NpadStyleIndex::JoyconDual, NpadStyleSet::JoyDual, NpadJoyAssignmentMode::Dual);
    add_controller(NpadStyleIndex::JoyconRight, NpadStyleSet::JoyRight, NpadJoyAssignmentMode::Single);
}

TEST_CASE("An applet's supported styles don't outlive it for the application", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 application = 1;
    constexpr u64 applet = 2;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(npad.Activate().IsSuccess());
    for (const u64 aruid : {application, applet}) {
        REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
        REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
        REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
        REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
        REQUIRE(npad.Activate(aruid).IsSuccess());
        applet_resource->EnablePadInput(aruid, true);
    }

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, application).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;

    auto* controller = system.HIDCore().GetEmulatedController(player);
    controller->EnableConfiguration();
    controller->SetNpadStyleIndex(NpadStyleIndex::Fullkey);
    controller->Connect(true);
    controller->DisableConfiguration();
    REQUIRE(controller->IsConnected());

    REQUIRE(npad.SetSupportedNpadStyleSet(kernel, application, NpadStyleSet::JoyDual).IsSuccess());
    REQUIRE(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyDual);

    REQUIRE(npad.SetSupportedNpadStyleSet(kernel, applet,
                                          NpadStyleSet::Fullkey | NpadStyleSet::Handheld |
                                              NpadStyleSet::JoyDual)
                .IsSuccess());
    applet_resource->UnregisterAppletResourceUserId(applet);
    npad.UnregisterAppletResourceUserId(applet);
    npad.ReleaseSupportedNpadStyleSet(applet);

    CHECK(controller->IsConnected());
    CHECK(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
    CHECK(state.style_tag.raw == NpadStyleSet::JoyDual);
}

TEST_CASE("Newly added Joy-Cons populate their side's battery level", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadBatteryLevel;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 aruid = 1;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad.Activate(aruid).IsSuccess());
    REQUIRE(npad.SetSupportedNpadStyleSet(
                    kernel, aruid,
                    NpadStyleSet::JoyDual | NpadStyleSet::JoyLeft | NpadStyleSet::JoyRight)
                .IsSuccess());

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    const auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;

    npad.AddNewControllerAt(kernel, aruid, NpadStyleIndex::JoyconLeft, player);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyLeft);
    CHECK(state.battery_level_left == NpadBatteryLevel::Full);
    CHECK(state.battery_level_dual == NpadBatteryLevel::Empty);
    CHECK(state.battery_level_right == NpadBatteryLevel::Empty);

    npad.AddNewControllerAt(kernel, aruid, NpadStyleIndex::JoyconRight, player);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyRight);
    CHECK(state.battery_level_right == NpadBatteryLevel::Full);
    CHECK(state.battery_level_dual == NpadBatteryLevel::Empty);
    CHECK(state.battery_level_left == NpadBatteryLevel::Empty);

    npad.AddNewControllerAt(kernel, aruid, NpadStyleIndex::JoyconDual, player);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyDual);
    CHECK(state.battery_level_dual == NpadBatteryLevel::Full);
    CHECK(state.battery_level_left == NpadBatteryLevel::Full);
    CHECK(state.battery_level_right == NpadBatteryLevel::Full);
}

TEST_CASE("A load restores the applet's input permissions, NPad styles and motion samples",
          "[hid][savestate]") {
    using namespace Service::HID;
    using Core::HID::NpadStyleSet;
    SysmixTests::Context context;
    auto& system = context.system;
    auto& kernel = system.Kernel();
    Service::KernelHelpers::ServiceContext service{system, "hid-state"};
    auto applets = std::make_shared<AppletResource>(system);
    std::recursive_mutex mutex;
    auto pad = std::make_shared<NPad>(system.HIDCore(), service);
    pad->SetNpadExternals(applets, &mutex, std::make_shared<HandheldConfig>(), nullptr, nullptr,
                          nullptr);
    SixAxis motion{system.HIDCore(), pad};
    motion.SetAppletResource(applets, &mutex);
    REQUIRE(motion.Activate().IsSuccess());
    constexpr u64 game = 1, applet = 2;
    for (const u64 id : {game, applet}) {
        REQUIRE(applets->RegisterAppletResourceUserId(id, true).IsSuccess());
        REQUIRE(applets->CreateAppletResource(id).IsSuccess());
        REQUIRE(pad->RegisterAppletResourceUserId(id).IsSuccess());
        REQUIRE(pad->ActivateNpadResource(id).IsSuccess());
    }
    auto* controller = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
    controller->EnableConfiguration();
    controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    controller->Connect(true);
    controller->DisableConfiguration();
    REQUIRE(pad->SetSupportedNpadStyleSet(kernel, game, NpadStyleSet::Fullkey).IsSuccess());
    applets->EnableTouchScreen(game, false);
    const auto previous = Settings::values.motion_enabled.GetValue();
    SCOPE_EXIT {
        Settings::values.motion_enabled.SetValue(previous);
    };
    Settings::values.motion_enabled.SetValue(true);
    const auto sample = [&] {
        motion.OnUpdate(system.CoreTiming());
        const auto& state = applets->GetAruidData(game)->shared_memory_format->npad.npad_entry[0];
        return state.internal_state.sixaxis_fullkey_lifo.lifo.ReadCurrentEntry().state.accel[2];
    };
    const auto z = sample();
    REQUIRE(z != -1.0f);
    auto& manager = system.GetAppletManager();
    manager.OperationModeChanged();
    Core::SaveState::Test::PackedEntries saved;
    Core::SaveState::HostCapture capture{saved};
    const auto visit = [&] {
        applets->CaptureInputPermissions(capture);
        motion.CaptureHostState(capture);
        pad->CaptureStyles(capture);
    };
    visit();
    REQUIRE(motion.SetSixAxisEnabled({Core::HID::NpadStyleIndex::Fullkey, 0}, false).IsSuccess());
    REQUIRE(sample() == -1.0f);
    applets->EnableTouchScreen(game, true);
    applets->EnablePadInput(game, false);
    applets->EnableSixAxisSensor(game, false);
    REQUIRE(pad->SetSupportedNpadStyleSet(kernel, game, NpadStyleSet::All).IsSuccess());
    int callbacks{};
    const int key = controller->SetCallback({.on_change = [&](auto) { ++callbacks; },
                                             .is_npad_service = true});
    SCOPE_EXIT {
        controller->DeleteCallback(key);
    };
    REQUIRE(pad->SetSupportedNpadStyleSet(kernel, applet, NpadStyleSet::JoyDual).IsSuccess());
    REQUIRE(controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::JoyconDual);
    REQUIRE(callbacks > 0);
    callbacks = 0;
    saved.loading = true;
    visit();
    REQUIRE(saved.ok);
    CHECK(callbacks == 0);
    CHECK(controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::Fullkey);
    CHECK(controller->IsConnected());
    const auto& flag = applets->GetAruidData(game)->flag;
    CHECK(flag.enable_pad_input.Value() == 1);
    CHECK(flag.enable_six_axis_sensor.Value() == 1);
    CHECK(flag.enable_touchscreen.Value() == 0);
    CHECK(applets->GetAruidData(applet)->flag.enable_touchscreen.Value() == 1);
    NpadStyleSet styles{};
    REQUIRE(pad->GetSupportedNpadStyleSet(kernel, game, styles).IsSuccess());
    CHECK(styles == NpadStyleSet::Fullkey);
    REQUIRE(pad->GetSupportedNpadStyleSet(kernel, applet, styles).IsSuccess());
    CHECK(styles == NpadStyleSet::None);
    CHECK(system.HIDCore().GetSupportedStyleTag().raw == NpadStyleSet::Fullkey);
    CHECK(sample() == z);

    // The player changed the dock mode after the save. The load restores what the game set
    // and keeps the controllers of this machine.
    {
        const auto mode = Settings::values.use_docked_mode.GetValue();
        SCOPE_EXIT {
            Settings::values.use_docked_mode.SetValue(mode);
            manager.OperationModeChanged();
        };
        Settings::values.use_docked_mode.SetValue(Settings::IsDockedMode()
                                                      ? Settings::ConsoleMode::Handheld
                                                      : Settings::ConsoleMode::Docked);
        manager.OperationModeChanged();
        REQUIRE(pad->SetSupportedNpadStyleSet(kernel, game, NpadStyleSet::All).IsSuccess());
        REQUIRE(pad->SetSupportedNpadStyleSet(kernel, applet, NpadStyleSet::JoyDual).IsSuccess());
        REQUIRE(controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::JoyconDual);
        saved.next = 0;
        visit();
        CHECK(saved.ok);
        CHECK(controller->GetNpadStyleIndex() == Core::HID::NpadStyleIndex::JoyconDual);
        REQUIRE(pad->GetSupportedNpadStyleSet(kernel, game, styles).IsSuccess());
        CHECK(styles == NpadStyleSet::Fullkey);
    }

    // The player connected a second controller after the save. It stays connected.
    auto* second = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player2);
    REQUIRE_FALSE(second->IsConnected());
    second->EnableConfiguration();
    second->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    second->Connect(true);
    second->DisableConfiguration();
    REQUIRE(second->IsConnected());
    saved.next = 0;
    visit();
    CHECK(saved.ok);
    CHECK(second->IsConnected());
}

TEST_CASE("After a load with other controllers the game sees the ones of this machine",
          "[hid][savestate]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;
    SysmixTests::Context context;
    auto& system = context.system;
    auto& kernel = system.Kernel();
    Service::KernelHelpers::ServiceContext service{system, "hid-other-pads"};
    auto applets = std::make_shared<AppletResource>(system);
    std::recursive_mutex mutex;
    NPad pad{system.HIDCore(), service};
    pad.SetNpadExternals(applets, &mutex, std::make_shared<HandheldConfig>(), nullptr, nullptr,
                         nullptr);
    constexpr u64 game = 1;
    REQUIRE(applets->RegisterAppletResourceUserId(game, true).IsSuccess());
    REQUIRE(applets->CreateAppletResource(game).IsSuccess());
    REQUIRE(pad.RegisterAppletResourceUserId(game).IsSuccess());
    REQUIRE(pad.ActivateNpadResource(game).IsSuccess());
    REQUIRE(pad.Activate().IsSuccess());
    REQUIRE(pad.Activate(game).IsSuccess());
    applets->EnablePadInput(game, true);
    SharedMemoryFormat* shared{};
    REQUIRE(applets->GetSharedMemoryFormat(&shared, game).IsSuccess());
    const auto configure = [&](NpadIdType id, NpadStyleIndex type, bool connected) {
        auto* controller = system.HIDCore().GetEmulatedController(id);
        controller->EnableConfiguration();
        controller->SetNpadStyleIndex(type);
        if (connected) {
            controller->Connect(true);
        } else {
            controller->Disconnect();
        }
        controller->DisableConfiguration();
        REQUIRE(controller->IsConnected() == connected);
    };
    const auto& first = shared->npad.npad_entry[0].internal_state;
    const auto& second = shared->npad.npad_entry[1].internal_state;

    const auto both = NpadStyleSet::Fullkey | NpadStyleSet::JoyDual;
    // What the game accepted at the save: the Joy-Cons of this machine too, or not.
    for (const auto accepted : {both, NpadStyleSet::Fullkey}) {
        CAPTURE(accepted);
        REQUIRE(pad.SetSupportedNpadStyleSet(kernel, game, accepted).IsSuccess());
        configure(NpadIdType::Player1, NpadStyleIndex::Fullkey, true);
        configure(NpadIdType::Player2, NpadStyleIndex::Fullkey, true);
        pad.OnUpdate(kernel);
        REQUIRE(first.style_tag.raw == NpadStyleSet::Fullkey);
        REQUIRE(second.style_tag.raw == NpadStyleSet::Fullkey);
        std::vector<u8> memory(sizeof(shared->npad));
        std::memcpy(memory.data(), &shared->npad, memory.size());
        Core::SaveState::Test::PackedEntries saved;
        Core::SaveState::HostCapture capture{saved};
        pad.CaptureStyles(capture);

        REQUIRE(pad.SetSupportedNpadStyleSet(kernel, game, both).IsSuccess());
        configure(NpadIdType::Player1, NpadStyleIndex::JoyconDual, true);
        configure(NpadIdType::Player2, NpadStyleIndex::Fullkey, false);
        pad.OnUpdate(kernel);
        REQUIRE(first.style_tag.raw == NpadStyleSet::JoyDual);
        REQUIRE(second.style_tag.raw == NpadStyleSet::None);

        std::memcpy(static_cast<void*>(&shared->npad), memory.data(), memory.size());
        saved.loading = true;
        pad.CaptureStyles(capture);
        REQUIRE(saved.ok);
        pad.OnUpdate(kernel);
        const bool plays = accepted == both;
        CHECK(first.style_tag.raw == (plays ? NpadStyleSet::JoyDual : NpadStyleSet::None));
        CHECK(first.device_type.fullkey.Value() == 0);
        CHECK(second.style_tag.raw == NpadStyleSet::None);
        CHECK_FALSE(system.HIDCore().GetEmulatedController(NpadIdType::Player2)->IsConnected());
    }
}
