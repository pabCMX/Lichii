// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <vector>

#include <fmt/format.h>

#include "core/core.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/savestate/service_gate.h"

namespace Core::SaveState {

ServiceGate::ServiceGate(System& system_) : system{system_} {}

struct ServiceGate::Relinked {
    /// What every wait is on: the queues keep a pointer to this place.
    Kernel::KSynchronizationObject* object{};
    std::vector<Kernel::KSynchronizationObject::RebuiltWait> waits;
};

ServiceGate::~ServiceGate() = default;

bool ServiceGate::Start() {
    std::scoped_lock lock{mutex};
    if (started) {
        return true;
    }
    auto& kernel = system.Kernel();
    open_event = Kernel::KEvent::Create(kernel);
    if (!open_event) {
        return false;
    }
    open_event->Initialize(kernel, nullptr);
    Kernel::KEvent::Register(kernel, open_event);
    Service::KernelHelpers::SetDebugEventName(std::addressof(open_event->GetReadableEvent()),
                                              "save state gate");
    open_event->Signal(kernel);
    started = true;
    closed.store(false, std::memory_order_release);
    return true;
}

void ServiceGate::Stop() {
    Open();
    std::unique_lock lock{mutex};
    if (!started) {
        return;
    }
    Finish(lock);
}

void ServiceGate::Reset() {
    std::scoped_lock lock{mutex};
    // A suspended guest thread can be destroyed without returning through LeaveLoop.
    loops.clear();
    held.clear();
    relinked.reset();
    closed.store(false, std::memory_order_release);
}

void ServiceGate::Finish(std::unique_lock<std::mutex>& lock) {
    started = false;
    // A guest-core thread that holds takes the event under this lock and waits on it after
    // (Hold). It leaves the held set under the lock when it finds the gate open. So the event
    // is freed only when no thread holds. A thread that cannot run any more keeps the event:
    // the kernel frees it with its other objects.
    const bool none_holds = held_changed.wait_for(lock, std::chrono::milliseconds{500},
                                                  [this] { return held.empty(); });
    auto& kernel = system.Kernel();
    if (none_holds) {
        open_event->GetReadableEvent().Close(kernel);
        open_event->Close(kernel);
    }
    open_event = nullptr;
}

void ServiceGate::EnterLoop(const char* loop_name) {
    auto& kernel = system.Kernel();
    Kernel::KThread* const thread = Kernel::GetCurrentThreadPointer(kernel);
    const Kernel::KProcess* const process = thread->GetOwnerProcess();
    std::string name = fmt::format(
        "{} (thread {}{})",
        loop_name != nullptr ? loop_name : process != nullptr ? process->GetName() : "?",
        thread->GetThreadId(), thread->IsDummyThread() ? ", host" : "");
    std::scoped_lock lock{mutex};
    loops.insert_or_assign(thread, std::move(name));
}

void ServiceGate::LeaveLoop() {
    Kernel::KThread* const thread = Kernel::GetCurrentThreadPointer(system.Kernel());
    {
        std::scoped_lock lock{mutex};
        loops.erase(thread);
        held.erase(thread);
    }
    held_changed.notify_all();
}

u64 ServiceGate::AddWaker(std::function<void()> waker) {
    std::scoped_lock lock{mutex};
    const u64 token = next_token++;
    wakers.emplace(token, std::move(waker));
    return token;
}

void ServiceGate::RemoveWaker(u64 token) {
    std::scoped_lock lock{mutex};
    wakers.erase(token);
}

void ServiceGate::Hold() {
    auto& kernel = system.Kernel();
    Kernel::KThread* const thread = Kernel::GetCurrentThreadPointer(kernel);
    {
        std::scoped_lock lock{mutex};
        if (!loops.contains(thread)) {
            // Not a loop thread that EnterLoop registered: it must not block here.
            return;
        }
        held.insert(thread);
    }
    held_changed.notify_all();

    // The thread leaves the held set under the same lock as its test of an open gate. So a
    // close that comes after that test never counts the thread as held while it runs on.
    if (thread->IsDummyThread()) {
        // A host thread. It blocks in the host, so no kernel wait list points to its stack.
        std::unique_lock lock{mutex};
        opened.wait(lock, [this] { return !closed.load(std::memory_order_acquire); });
        held.erase(thread);
    } else {
        // A guest-core thread on a fiber. A kernel wait lets the core run other threads.
        while (true) {
            Kernel::KSynchronizationObject* object = nullptr;
            {
                std::scoped_lock lock{mutex};
                if (!closed.load(std::memory_order_acquire) || open_event == nullptr) {
                    held.erase(thread);
                    break;
                }
                // Stop frees the event only when no thread holds, so it lives over the wait.
                object = std::addressof(open_event->GetReadableEvent());
            }
            s32 index = -1;
            Kernel::KSynchronizationObject::Wait(kernel, std::addressof(index),
                                                 std::addressof(object), 1, -1);
        }
    }
    held_changed.notify_all();
}

void ServiceGate::BeginWork() {
    std::unique_lock lock{mutex};
    opened.wait(lock, [this] { return !closed.load(std::memory_order_acquire); });
    ++working;
}

void ServiceGate::EndWork() {
    {
        std::scoped_lock lock{mutex};
        --working;
    }
    held_changed.notify_all();
}

bool ServiceGate::Close(std::chrono::milliseconds timeout, std::vector<std::string>& missing) {
    auto& kernel = system.Kernel();
    std::unique_lock lock{mutex};
    if (!started) {
        missing.emplace_back("the gate is not started");
        return false;
    }
    open_event->Clear(kernel);
    closed.store(true, std::memory_order_release);
    // Under the lock: RemoveWaker takes it too, so the owner of a waker cannot go away while
    // its waker is called. A waker must not take a lock that a caller of the gate holds.
    for (const auto& [token, waker] : wakers) {
        waker();
    }
    const bool all = held_changed.wait_for(lock, timeout, [this] {
        return held.size() == loops.size() && working == 0;
    });
    if (!all) {
        if (working != 0) {
            missing.emplace_back("a host thread that changes kernel state");
        }
        for (const auto& [thread, name] : loops) {
            if (!held.contains(thread)) {
                missing.push_back(name);
            }
        }
    }
    return all;
}

void ServiceGate::Open() {
    {
        std::scoped_lock lock{mutex};
        if (!closed.load(std::memory_order_acquire)) {
            return;
        }
        closed.store(false, std::memory_order_release);
        if (open_event != nullptr) {
            open_event->Signal(system.Kernel());
        }
    }
    opened.notify_all();
}

size_t ServiceGate::RelinkHeldAfterLoad() {
    std::scoped_lock lock{mutex};
    if (open_event == nullptr) {
        return 0;
    }
    auto& kernel = system.Kernel();
    auto next = std::make_unique<Relinked>();
    next->object = std::addressof(open_event->GetReadableEvent());
    std::vector<Kernel::KSynchronizationObject::ThreadListNode*> nodes;
    for (Kernel::KThread* const thread : held) {
        if (thread->IsDummyThread()) {
            // A host thread blocks in the host: no kernel wait list names it.
            continue;
        }
        auto wait = Kernel::KSynchronizationObject::MakeWait(kernel, thread,
                                                             std::addressof(next->object), 1);
        nodes.push_back(wait.nodes.get());
        next->waits.push_back(std::move(wait));
    }
    // Every queue and node has an owner before the first thread sees its new queue.
    for (const auto& wait : next->waits) {
        wait.nodes[0].thread->SetWaitQueueAfterLoad(wait.queue.get());
    }
    // Only threads that hold here wait on this event.
    next->object->LinkWaiters(nodes);
    relinked = std::move(next);
    return nodes.size();
}

size_t ServiceGate::LoopThreads() const {
    std::scoped_lock lock{mutex};
    return loops.size();
}

size_t ServiceGate::HeldThreads() const {
    std::scoped_lock lock{mutex};
    return held.size();
}

} // namespace Core::SaveState
