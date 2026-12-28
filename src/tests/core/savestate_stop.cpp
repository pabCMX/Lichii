// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <optional>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/savestate/host_only.h"
#include "core/savestate/manager.h"
#include "core/savestate/stop_point.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu_split.h"
#include "video_core/gpu_thread.h"
#include "video_core/nx2.h"
#include "video_core/savestate/gpu_state.h"

namespace {

using Core::SaveState::StopPoint;
using Core::SaveState::ThreadAtStop;
using Kernel::ThreadState;

constexpr u32 SvcWaitSynchronization = 0x18;

template <typename Condition>
bool WaitFor(Condition&& condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (!condition()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

ThreadAtStop AtStop(Kernel::KProcess& process, const Kernel::KThread* thread) {
    for (const ThreadAtStop& entry : StopPoint::ThreadsOf(process)) {
        if (entry.id == thread->GetThreadId()) {
            return entry;
        }
    }
    FAIL("the thread is not in the list of its process");
    return {};
}

} // Anonymous namespace

// The stop suspends a game thread that waits in a system call. When the wait ends while the stop
// holds the thread, the thread is runnable inside the call, and its host stack holds the rest of
// the call: the stop cannot save it. The stop (FinishCalls) arms it and resumes
// it: the thread runs to the end of the call and suspends itself there.
TEST_CASE("A thread whose wait ends at the stop leaves its call and suspends there",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    auto* process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    Kernel::KScopedResourceReservation reservation(kernel, process,
                                                   Kernel::LimitableResource::ThreadCountMax);
    REQUIRE(reservation.Succeeded());
    auto* thread = Kernel::KThread::Create(kernel);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
    reservation.Commit();
    Kernel::KThread::Register(kernel, thread);

    auto* event = Kernel::KEvent::Create(kernel);
    REQUIRE(event != nullptr);
    event->Initialize(kernel, nullptr);
    Kernel::KEvent::Register(kernel, event);

    {
        // The thread does what PhysicalCore::RunThread does around Svc::WaitSynchronization.
        std::atomic<bool> left_call{false};
        Result wait_result = ResultSuccess;
        std::thread game{[&] {
            kernel.SetCurrentEmuThread(thread);
            thread->SetCurrentSvcPlusOne(SvcWaitSynchronization + 1);
            Kernel::KSynchronizationObject* objects[1]{&event->GetReadableEvent()};
            s32 index = -1;
            wait_result = Kernel::KSynchronizationObject::Wait(kernel, &index, objects, 1, -1);
            thread->SetCurrentSvcPlusOne(0);
            thread->OnSvcExit(kernel);
            left_call = true;
            kernel.SetCurrentEmuThread(nullptr);
        }};
        // Also after a failed REQUIRE: the thread ends before the objects that it uses.
        struct JoinAtEnd {
            std::thread& worker;
            Kernel::KernelCore& kernel;
            Kernel::KThread* thread;
            Kernel::KEvent* event;
            ~JoinAtEnd() {
                thread->SetSuspendAtSvcExit(kernel, false);
                thread->Resume(kernel, Kernel::SuspendType::System);
                static_cast<void>(event->Signal(kernel));
                worker.join();
            }
        } join_at_end{game, kernel, thread, event};

        REQUIRE(WaitFor([&] {
            return (thread->GetRawState() & ThreadState::Mask) == ThreadState::Waiting;
        }));
        thread->RequestSuspend(kernel, Kernel::SuspendType::System);
        const ThreadAtStop waiting = AtStop(*process, thread);
        const auto can_save = [&] {
            std::vector<std::string> problems;
            StopPoint::CheckSaveWaits(kernel, *process, problems);
            return problems.empty();
        };
        thread->SetCurrentSvcPlusOne(0x22 + 1);
        CHECK_FALSE(can_save());
        CHECK_FALSE(StopPoint::WaitIsRebuilt(kernel, *process, *thread));
        thread->SetCurrentSvcPlusOne(SvcWaitSynchronization + 1);
        CHECK(StopPoint::WaitIsRebuilt(kernel, *process, *thread));
        CHECK(can_save());
        CHECK(waiting.at_rest);
        CHECK_FALSE(StopPoint::LeavesCallAtStop(waiting));
        CHECK(StopPoint::ThreadsInCall(kernel, *process) == 0);

        REQUIRE(event->Signal(kernel).IsSuccess());
        const ThreadAtStop woken = AtStop(*process, thread);
        CHECK_FALSE(can_save());
        CHECK_FALSE(woken.at_rest);
        CHECK_FALSE(StopPoint::WaitIsRebuilt(kernel, *process, *thread));
        CHECK(woken.svc == SvcWaitSynchronization);
        CHECK(StopPoint::LeavesCallAtStop(woken));
        // A save now holds a thread that a load cannot rebuild (stop.in_call_after_capture).
        CHECK(StopPoint::ThreadsInCall(kernel, *process) == 1);
        // The suspend holds it inside the call.
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
        CHECK_FALSE(left_call);

        SECTION("armed, it suspends itself at the end of the call") {
            thread->SetSuspendAtSvcExit(kernel, true);
            thread->Resume(kernel, Kernel::SuspendType::System);
            REQUIRE(WaitFor([&] { return left_call.load(); }));
            const ThreadAtStop left = AtStop(*process, thread);
            CHECK(can_save());
            CHECK(left.at_rest);
            CHECK_FALSE(left.in_svc);
            CHECK(True(thread->GetRawState() & ThreadState::SystemSuspended));
            CHECK_FALSE(thread->IsSuspendAtSvcExitArmed());
            CHECK(StopPoint::ThreadsInCall(kernel, *process) == 0);
        }

        SECTION("disarmed before the resume, it runs on") {
            thread->SetSuspendAtSvcExit(kernel, true);
            thread->SetSuspendAtSvcExit(kernel, false);
            thread->Resume(kernel, Kernel::SuspendType::System);
            REQUIRE(WaitFor([&] { return left_call.load(); }));
            CHECK(False(thread->GetRawState() & ThreadState::SystemSuspended));
        }

        CHECK(wait_result == ResultSuccess);
    }

    event->GetReadableEvent().Close(kernel);
    event->Close(kernel);
    thread->Close(kernel);
    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("The stop sees a play report request until its event is gone", "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    const auto make_event = [&](Kernel::Svc::CreateProcessParameter parameter) {
        auto* const process = Kernel::KProcess::Create(kernel);
        REQUIRE(process->Initialize(kernel, parameter, kernel.GetSystemResourceLimit(), false)
                    .IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        Kernel::KScopedResourceReservation reservation(kernel, process,
                                                       Kernel::LimitableResource::EventCountMax);
        REQUIRE(reservation.Succeeded());
        auto* const event = Kernel::KEvent::Create(kernel);
        event->Initialize(kernel, process);
        reservation.Commit();
        Kernel::KEvent::Register(kernel, event);
        process->Close(kernel);
        return event;
    };

    auto* const other = make_event({.name = {"psc"}});
    CHECK_FALSE(StopPoint::PlayReportRequestOpen(kernel));
    auto* const event = make_event({.name = {"prepo"}});
    CHECK(StopPoint::PlayReportRequestOpen(kernel));
    // The service closes its request, and the game still has its handle to the event.
    auto& handle = event->GetReadableEvent();
    REQUIRE(handle.Open(kernel));
    handle.Close(kernel);
    event->Close(kernel);
    CHECK(StopPoint::PlayReportRequestOpen(kernel));
    handle.Close(kernel);
    CHECK_FALSE(StopPoint::PlayReportRequestOpen(kernel));

    other->GetReadableEvent().Close(kernel);
    other->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

// Resume(SuspendType::System) runs only a thread that no other suspend holds. A thread that the
// debugger holds too would not leave its call, and the stop would wait for it in vain.
TEST_CASE("The stop lets only a thread that the system suspend alone holds leave its call",
          "[core][savestate]") {
    ThreadAtStop thread{.raw_state = static_cast<u16>(ThreadState::Runnable |
                                                      ThreadState::SystemSuspended),
                        .in_svc = true,
                        .svc = 0x1c,
                        .at_rest = false};
    CHECK(StopPoint::LeavesCallAtStop(thread));

    thread.raw_state = static_cast<u16>(ThreadState::Runnable | ThreadState::SystemSuspended |
                                        ThreadState::DebugSuspended);
    CHECK_FALSE(StopPoint::LeavesCallAtStop(thread));
}

// FinishCalls handles only the listed calls. ReplyAndReceive copies a message through
// guest memory, so it requires another stop attempt.
TEST_CASE("The stop lets a thread leave only a call that it knows", "[core][savestate]") {
    ThreadAtStop thread{.raw_state = static_cast<u16>(ThreadState::Runnable |
                                                      ThreadState::SystemSuspended),
                        .in_svc = true,
                        .svc = 0x35,
                        .at_rest = false};
    CHECK(StopPoint::LeavesCallAtStop(thread));
    thread.svc = 0x43;
    CHECK_FALSE(StopPoint::LeavesCallAtStop(thread));
}

// A thread that FinishCalls let run can enter a wait that a load cannot rebuild: a kernel lock
// inside the call (its reason is None), or the resource limit wait of CreateThread.
TEST_CASE("A new wait at the stop counts only as the wait of its call", "[core][savestate]") {
    using Reason = Kernel::ThreadWaitReasonForDebugging;
    const auto counts = [](u32 svc, Reason reason) {
        return StopPoint::NewWaitIsRebuilt(svc, static_cast<u32>(reason));
    };
    CHECK(counts(0x1c, Reason::ConditionVar));
    CHECK(counts(0x0b, Reason::Sleep));
    CHECK(counts(0x18, Reason::Synchronization));
    CHECK_FALSE(counts(0x1c, Reason::None));
    CHECK_FALSE(counts(0x1c, Reason::Sleep));
    // CreateThread, a call that the load does not rebuild.
    CHECK_FALSE(counts(0x08, Reason::None));
    // SendSyncRequest sets its reason before BeginWait clears it.
    CHECK_FALSE(counts(0x21, Reason::None));
}

TEST_CASE("A save refuses with the reason of a service that holds host-only state",
          "[core][savestate]") {
    std::optional<std::string> reason;
    Core::SaveState::HostOnlyCheck check{[&reason] { return reason; }};
    CHECK_NOTHROW(Core::SaveState::RequireNoHostOnlyState());
    reason = "a movie plays";
    try {
        Core::SaveState::RequireNoHostOnlyState();
        FAIL("no refusal");
    } catch (const Core::SaveState::Refusal& refusal) {
        CHECK(refusal.kind == Core::SaveState::Refusal::Kind::Moment);
        CHECK(std::string{refusal.what()}.ends_with("a movie plays"));
    }
}

TEST_CASE("A load ends the host-only state it can end and refuses the rest",
          "[core][savestate]") {
    std::optional<std::string> movie{"a movie plays"};
    int ended = 0;
    Core::SaveState::HostOnlyCheck movie_check{[&movie] { return movie; },
                                               [&movie, &ended] {
                                                   ++ended;
                                                   movie.reset();
                                                   return true;
                                               }};
    // The machine that the load replaces plays a movie: the load ends it.
    CHECK_NOTHROW(Core::SaveState::EndHostOnlyStateForLoad());
    CHECK(ended == 1);
    CHECK_FALSE(movie.has_value());

    // A state that cannot be ended refuses the load, and the load ends nothing then.
    movie = "a movie plays";
    std::optional<std::string> mouse{"a mouse session is open"};
    Core::SaveState::HostOnlyCheck mouse_check{[&mouse] { return mouse; }};
    try {
        Core::SaveState::EndHostOnlyStateForLoad();
        FAIL("no refusal");
    } catch (const Core::SaveState::Refusal& refusal) {
        CHECK(refusal.kind == Core::SaveState::Refusal::Kind::Moment);
        CHECK(std::string{refusal.what()}.ends_with("a mouse session is open"));
    }
    CHECK(ended == 1);
    CHECK(movie.has_value());

    // An end that fails refuses too.
    mouse.reset();
    movie = "a movie plays";
    Core::SaveState::HostOnlyCheck stuck_check{[] { return std::optional<std::string>{"stuck"}; },
                                               [] { return false; }};
    CHECK_THROWS_AS(Core::SaveState::EndHostOnlyStateForLoad(), Core::SaveState::Refusal);
}

TEST_CASE("A file save keeps its first fence wait after reaching a quiet stop", "[core][savestate]") {
    using namespace std::chrono_literals;
    const Core::SaveState::StopOptions save{.gpu_boundary = true, .saving = true};
    const auto now = std::chrono::steady_clock::now();
    const auto stop = now + 10ms;
    CHECK(save.FenceDeadline(now, stop, true, false) == now + 5s);
    CHECK(save.FenceDeadline(now, stop, true, true) == stop);
    CHECK(save.FenceDeadline(now, stop, false, false) == stop);
}

TEST_CASE("A held GPU job returns its exception and leaves the worker available", "[core][savestate]") {
    Core::SaveState::GpuHold hold;
    std::jthread worker{[&] { hold.Serve(); }};
    SCOPE_EXIT {
        hold.Release();
    };
    REQUIRE(hold.WaitUntil(std::chrono::steady_clock::now() + std::chrono::seconds{5}));
    CHECK_THROWS_AS(hold.Run([] { throw std::runtime_error{"fence"}; }), std::runtime_error);
    std::thread::id ran;
    hold.Run([&] { ran = std::this_thread::get_id(); });
    CHECK(ran == worker.get_id());
}

TEST_CASE("A failed GPU drain reaches the stop before it submits jobs", "[core][savestate]") {
    Core::SaveState::GpuHold hold;
    std::jthread worker{
        [&] { hold.Serve(false, std::make_exception_ptr(std::runtime_error{"drain"})); }};
    SCOPE_EXIT {
        hold.Release();
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    CHECK_THROWS_AS(hold.WaitUntil(deadline), std::runtime_error);
}

TEST_CASE("A busy GPU boundary leaves queued work for the next tick", "[core][savestate]") {
    Core::SaveState::GpuHold hold;
    std::jthread worker{[&] { hold.Serve(false); }};
    SCOPE_EXIT {
        hold.Release();
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    CHECK_FALSE(hold.WaitUntil(deadline));
    CHECK(std::chrono::steady_clock::now() < deadline);
}

TEST_CASE("A timed out fence drain stays with the GPU worker", "[core][savestate]") {
    using namespace std::chrono_literals;
    Core::SaveState::GpuHold hold;
    std::promise<void> present;
    auto frame = present.get_future().share();
    std::atomic<bool> completed{};
    std::jthread worker{[&] { hold.Serve(); }};
    SCOPE_EXIT {
        hold.Release();
    };
    const auto deadline = std::chrono::steady_clock::now() + 20ms;
    const bool done = hold.DrainUntil([frame, &completed] {
        completed = frame.wait_for(5s) == std::future_status::ready;
        return true;
    }, deadline);
    CHECK_FALSE(done);
    CHECK_FALSE(completed.load());
    present.set_value();
    hold.Release();
    worker.join();
    CHECK(completed.load());
}

TEST_CASE("A save state returns GPUBack and lent render exceptions to the caller",
          "[core][savestate][gpu_split]") {
    using VideoCore::SaveState::RunOnGpuBack;
    auto& split = VideoCommon::GpuSplit::Get();
    REQUIRE_FALSE(split.Active());
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    const bool ampere = Tegra::g_nx2_ampere.exchange(true);
    const auto backend = Settings::values.renderer_backend.GetValue();
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
    SCOPE_EXIT {
        split.Stop();
        split.ConfigureRenderFollower(false, false, false);
        Settings::values.renderer_backend.SetValue(backend);
        Tegra::g_nx2_ampere.store(ampere);
    };
    split.ConfigureRenderFollower(true, true, true);
    split.MaybeStart(system);
    REQUIRE(split.Active());
    REQUIRE(split.RenderFollowerRunning());
    std::thread::id back;
    std::thread::id render;
    CHECK_THROWS_AS(RunOnGpuBack([&] {
        back = std::this_thread::get_id();
        throw std::runtime_error{"back"};
    }), std::runtime_error);
    CHECK_THROWS_AS(RunOnGpuBack([&] {
        split.LendRender([&] {
            render = std::this_thread::get_id();
            throw std::bad_alloc{};
        });
    }), std::bad_alloc);
    CHECK(back != std::this_thread::get_id());
    CHECK(render != back);
    CHECK(render != std::this_thread::get_id());
}

TEST_CASE("A full GPU queue refuses a stop without waiting for a consumer", "[core][savestate]") {
    ScopedSystemTestContext context;
    Core::System system;
    auto gpu = std::make_unique<VideoCommon::GPUThread::ThreadManager>(system);
    size_t queued = 0;
    while (queued <= Common::detail::DefaultCapacity && gpu->TryRunAtBoundary([] {})) {
        ++queued;
    }
    CHECK(queued == Common::detail::DefaultCapacity);
}
