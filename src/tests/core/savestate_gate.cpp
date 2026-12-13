// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/savestate/manager.h"
#include "core/savestate/service_gate.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace std::chrono_literals;

// The gate holds host service threads at the top of their loop and lets them go again. The
// guest-core path needs running cores, so only a live test covers it.
TEST_CASE("Save state gate holds host service loop threads and lets them go",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();

    auto& gate = system.SaveStates().Gate();
    std::vector<std::string> missing;
    REQUIRE_FALSE(gate.Close(10ms, missing)); // Not started yet.
    REQUIRE(missing.size() == 1);
    gate.Open();
    system.SaveStates().Start();

    std::atomic<bool> stop{};
    std::atomic<u64> turns{};
    std::atomic<int> wakes{};
    const u64 waker = gate.AddWaker([&] { ++wakes; });
    const auto loop = [&] {
        gate.EnterLoop();
        while (!stop) {
            gate.Pass();
            ++turns;
            std::this_thread::sleep_for(1ms);
        }
        gate.LeaveLoop();
    };
    {
        std::jthread first = kernel.RunOnHostCoreProcess("gate-one", loop);
        std::jthread second = kernel.RunOnHostCoreProcess("gate-two", loop);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (gate.LoopThreads() != 2 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(gate.LoopThreads() == 2);

        missing.clear();
        REQUIRE(gate.Close(5s, missing));
        CHECK(missing.empty());
        CHECK(wakes == 1);
        CHECK(gate.HeldThreads() == 2);
        const u64 held_at = turns;
        std::this_thread::sleep_for(30ms);
        CHECK(turns == held_at); // No loop turn while the gate is closed.

        gate.Open();
        // Each of the two threads leaves the gate at its own time.
        const auto resume_deadline = std::chrono::steady_clock::now() + 5s;
        while ((turns == held_at || gate.HeldThreads() != 0) &&
               std::chrono::steady_clock::now() < resume_deadline) {
            std::this_thread::sleep_for(1ms);
        }
        CHECK(turns > held_at);
        CHECK(gate.HeldThreads() == 0);

        // A second close works the same, and a stop of the module opens the gate.
        missing.clear();
        REQUIRE(gate.Close(5s, missing));
        system.SaveStates().Stop();
        stop = true;
    }
    CHECK(gate.LoopThreads() == 0);
    gate.RemoveWaker(waker);

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

TEST_CASE("Save state gate names a loop thread that does not arrive", "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    system.SaveStates().Start();
    auto& gate = system.SaveStates().Gate();

    std::atomic<bool> stop{};
    std::atomic<bool> entered{};
    {
        // This loop thread is busy and never comes to the gate.
        std::jthread busy = kernel.RunOnHostCoreProcess("gate-busy", [&] {
            gate.EnterLoop();
            entered = true;
            while (!stop) {
                std::this_thread::sleep_for(1ms);
            }
            gate.LeaveLoop();
        });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!entered && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(entered);

        std::vector<std::string> missing;
        CHECK_FALSE(gate.Close(50ms, missing));
        REQUIRE(missing.size() == 1);
        CHECK(missing[0].find("gate-busy") != std::string::npos);
        gate.Open();
        stop = true;
    }
    system.SaveStates().Stop();

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

// A loop thread that found the gate open and runs on is not held. A close that comes at that
// moment waits until the thread is back at the gate.
TEST_CASE("Save state gate does not count a loop thread that leaves it as held",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    system.SaveStates().Start();
    auto& gate = system.SaveStates().Gate();

    std::atomic<bool> stop{};
    std::atomic<int> in_a_turn{};
    const auto loop = [&] {
        gate.EnterLoop();
        while (!stop) {
            gate.Pass();
            ++in_a_turn;
            std::this_thread::yield();
            --in_a_turn;
        }
        gate.LeaveLoop();
    };
    int closes_with_a_running_loop = 0;
    {
        std::vector<std::jthread> threads;
        // A failed REQUIRE leaves this scope: the loops must end before the threads join.
        SCOPE_EXIT {
            stop = true;
            gate.Open();
        };
        for (const char* name : {"gate-one", "gate-two", "gate-three", "gate-four"}) {
            threads.push_back(kernel.RunOnHostCoreProcess(name, loop));
        }
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (gate.LoopThreads() != 4 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        REQUIRE(gate.LoopThreads() == 4);

        std::vector<std::string> missing;
        for (int cycle = 0; cycle < 6000; ++cycle) {
            missing.clear();
            REQUIRE(gate.Close(5s, missing));
            // Every loop thread holds now. A thread that the close counted as held while it
            // left the gate starts a turn in the next moments.
            bool running = false;
            for (int look = 0; look < 64 && !running; ++look) {
                running = in_a_turn.load() != 0;
                std::this_thread::yield();
            }
            closes_with_a_running_loop += running ? 1 : 0;
            gate.Open();
        }
        stop = true;
    }
    CHECK(closes_with_a_running_loop == 0);
    system.SaveStates().Stop();

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

// The owner of a waker removes it and goes away while a close calls the wakers. Its waker is
// not called after RemoveWaker returned.
TEST_CASE("Save state gate calls no waker after its owner removed it", "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    system.SaveStates().Start();
    auto& gate = system.SaveStates().Gate();

    std::atomic<bool> first_runs{};
    std::atomic<bool> owner_is_gone{};
    std::atomic<bool> called_after_removal{};
    std::atomic<u64> second{};
    {
        // The owner of the second waker goes away as soon as the first waker runs.
        std::jthread owner{[&] {
            while (!first_runs) {
                std::this_thread::yield();
            }
            gate.RemoveWaker(second);
            owner_is_gone = true;
        }};
        const u64 first = gate.AddWaker([&] {
            first_runs = true;
            std::this_thread::sleep_for(50ms);
        });
        second = gate.AddWaker([&] {
            if (owner_is_gone) {
                called_after_removal = true;
            }
        });
        std::vector<std::string> missing;
        REQUIRE(gate.Close(1s, missing));
        gate.Open();
        gate.RemoveWaker(first);
    }
    CHECK(owner_is_gone);
    CHECK_FALSE(called_after_removal);
    system.SaveStates().Stop();

    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&bootstrap);
}

} // Anonymous namespace
