// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_thread_queue.h"
#include "core/hle/kernel/kernel.h"
#include "tests/core/system_test_context.h"

// A thread that waits on objects has one list node for each object on its host stack. A thread
// that gets a new stack needs new nodes in the same places.
TEST_CASE("Save state thread rebuild gives a wait from another boot its own nodes",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    // The lists only compare thread addresses.
    Kernel::KThread other_thread{kernel};
    Kernel::KThread* const thread = &bootstrap;
    Kernel::KThread* const other = &other_thread;

    Kernel::KEvent* events[2];
    for (auto*& event : events) {
        event = Kernel::KEvent::Create(kernel);
        REQUIRE(event != nullptr);
        event->Initialize(kernel, nullptr);
        Kernel::KEvent::Register(kernel, event);
    }
    Kernel::KSynchronizationObject* const a = &events[0]->GetReadableEvent();
    Kernel::KSynchronizationObject* const b = &events[1]->GetReadableEvent();
    using Node = Kernel::KSynchronizationObject::ThreadListNode;
    using Threads = std::vector<Kernel::KThread*>;

    // The thread waits on a, b and a again. Another thread waits on a between the two.
    std::array<Kernel::KSynchronizationObject*, 3> objects{a, b, a};
    std::array<Node, 3> old_nodes;
    for (auto& node : old_nodes) {
        node.thread = thread;
    }
    Node other_node{.thread = other};
    a->LinkNode(&old_nodes[0]);
    a->LinkNode(&other_node);
    a->LinkNode(&old_nodes[2]);

    // The lists hold nodes of the saving process: nothing may follow them.
    const u64 poison = 1;
    std::memcpy(&old_nodes[0].next, &poison, sizeof(poison));
    auto wait = Kernel::KSynchronizationObject::MakeWait(kernel, thread, objects.data(), 3);
    REQUIRE(wait.queue != nullptr);
    Node other_new{.thread = other};
    // The order of the file: the thread, the other thread, the thread again.
    const std::array<Node*, 3> a_list{&wait.nodes[0], &other_new, &wait.nodes[2]};
    a->LinkWaiters(a_list);
    const std::array<Node*, 1> b_list{&wait.nodes[1]};
    b->LinkWaiters(b_list);
    CHECK(a->GetWaitingThreadsForDebugging(kernel) == Threads{thread, other, thread});
    CHECK(b->GetWaitingThreadsForDebugging(kernel) == Threads{thread});
    for (size_t i = 0; i < objects.size(); ++i) {
        objects[i]->UnlinkNode(&wait.nodes[i]);
    }
    CHECK(a->GetWaitingThreadsForDebugging(kernel) == Threads{other});
    CHECK(b->GetWaitingThreadsForDebugging(kernel).empty());
    a->UnlinkNode(&other_new);

    for (auto* event : events) {
        event->GetReadableEvent().Close(kernel);
        event->Close(kernel);
    }
    system.CoreTiming().ClearPendingEvents();
    kernel.Shutdown();
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&other_thread);
    kernel.UnregisterKernelObject(&bootstrap);
}
