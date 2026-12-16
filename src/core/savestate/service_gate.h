// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace Kernel {
class KEvent;
class KThread;
} // namespace Kernel

namespace Core::SaveState {

/// Holds every service loop thread at the top of its loop, outside every kernel wait. A save
/// state operation closes the gate, does its work and opens it again.
///
/// A service loop (Service::ServerManager) uses it like this:
///
///     gate.EnterLoop();
///     while (running) {
///         gate.Pass();          // blocks while the gate is closed
///         WaitForARequest();    // returns early when gate.IsClosed()
///         ...
///     }
///     gate.LeaveLoop();
///
/// and registers a waker that makes its waiting thread leave the wait. A host thread that is not
/// a service loop but writes guest memory or kernel state in a loop (the audio render manager)
/// uses the gate the same way.
class ServiceGate {
public:
    explicit ServiceGate(System& system);
    ~ServiceGate();

    ServiceGate(const ServiceGate&) = delete;
    ServiceGate& operator=(const ServiceGate&) = delete;

    /// Makes the kernel event that guest-core service threads wait on. After the kernel is up.
    bool Start();
    /// Opens the gate and frees the event. Before the services close. If a thread still holds
    /// at the gate after 500 ms, the event stays for the kernel to free with its other objects.
    void Stop();
    /// After the kernel shut down: a guest-core loop thread can end with no LeaveLoop.
    void Reset();

    // Service loop side.

    /// `name` is what a report shows for the thread. Without it, the name of its process.
    void EnterLoop(const char* name = nullptr);
    void LeaveLoop();
    void Pass() {
        if (closed.load(std::memory_order_acquire)) {
            Hold();
        }
    }
    [[nodiscard]] bool IsClosed() const {
        return closed.load(std::memory_order_acquire);
    }
    /// For a host thread that is not a loop, but now and then changes kernel state or guest
    /// memory by itself (it signals an event, it maps memory). The scope waits while the gate is
    /// closed, and the gate does not count as closed while a scope is open:
    ///
    ///     { const auto work = gate.Work(); event->Signal(kernel); }
    ///
    /// Do not open a scope while you hold a lock that a service loop or the GPU thread can need.
    class WorkScope {
    public:
        explicit WorkScope(ServiceGate& gate_) : gate{gate_} {
            gate.BeginWork();
        }
        ~WorkScope() {
            gate.EndWork();
        }
        WorkScope(const WorkScope&) = delete;
        WorkScope& operator=(const WorkScope&) = delete;

    private:
        ServiceGate& gate;
    };
    [[nodiscard]] WorkScope Work() {
        return WorkScope{*this};
    }

    /// The waker runs on the thread that closes the gate. Returns a token for RemoveWaker.
    u64 AddWaker(std::function<void()> waker);
    void RemoveWaker(u64 token);

    // Control side. One caller at a time.

    /// Closes the gate and waits until every service loop thread holds at it. On a timeout the
    /// gate stays closed and `missing` names the threads that did not arrive.
    [[nodiscard]] bool Close(std::chrono::milliseconds timeout, std::vector<std::string>& missing);
    void Open();

    [[nodiscard]] size_t LoopThreads() const;
    [[nodiscard]] size_t HeldThreads() const;

    /// After the kernel of another boot was put into this machine, with the gate closed. A
    /// guest-core thread that holds at the gate is in a kernel wait on the gate's event, on its
    /// own host stack. The wait list of that event and the thread's queue pointer came from
    /// the file, where they named the stacks of the saving boot, so the load made them null.
    /// Each such thread gets a new wait on the event, and Open wakes it as before. Returns how
    /// many threads got one.
    size_t RelinkHeldAfterLoad();

private:
    void Hold();
    void BeginWork();
    void EndWork();
    /// The end of Stop, with the lock held.
    void Finish(std::unique_lock<std::mutex>& lock);

    System& system;
    std::atomic<bool> closed{};
    bool started{};
    Kernel::KEvent* open_event{}; ///< Signaled while the gate is open

    mutable std::mutex mutex;
    std::condition_variable held_changed; ///< For Close
    std::condition_variable opened;       ///< For host service threads in Hold
    std::map<Kernel::KThread*, std::string> loops; ///< Loop threads, with a name for reports
    std::set<Kernel::KThread*> held;
    size_t working{}; ///< Open work scopes
    std::map<u64, std::function<void()>> wakers;
    u64 next_token{1};
    /// The waits of RelinkHeldAfterLoad. They live until the next call or the end.
    struct Relinked;
    std::unique_ptr<Relinked> relinked;
};

} // namespace Core::SaveState
