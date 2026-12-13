// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/logging.h"
#include "core/core_timing.h"
#include "video_core/host1x/syncpoint_manager.h"

namespace Service {

/// A session's release queue as a save state holds it (Nx2PresentReleases::Saved).
struct Nx2PresentReleaseState {
    struct Pending {
        static constexpr bool plain_data = true;
        s64 deadline_ns; ///< CoreTiming global time
        u32 value;
        u32 reserved;
    };
    struct Queue {
        static constexpr bool plain_data = true;
        u32 id;
        u32 next_value;
        u32 target;
        u32 drained;
        u32 timer_armed;
        u32 reserved;
        s64 last_deadline_ns;
    };
    /// Empty while the session has queued no release.
    std::optional<std::pair<Queue, std::vector<Pending>>> queue;
};

/**
 * Release fences for presented native buffers. A buffer is released, in present order, once its
 * display deadline has passed and the renderer has composited it: a reached GPU fence only says
 * the game's rendering finished, while the composite request is still queued and reads the image
 * later on the GPU thread.
 */
class Nx2PresentReleaseQueue : public std::enable_shared_from_this<Nx2PresentReleaseQueue> {
public:
    // The service advertises fifteen buffer slots.
    static constexpr size_t Capacity = 15;

    /// Starts an empty queue on an already allocated, session-owned release syncpoint. `timer_`
    /// is the session's event, whose callback calls OnTimer of the session's queue.
    Nx2PresentReleaseQueue(Core::Timing::CoreTiming& timing_,
                           Tegra::Host1x::SyncpointManager& syncpoints_, u32 release_id_,
                           std::shared_ptr<Core::Timing::EventType> timer_)
        : timing{timing_}, syncpoints{syncpoints_}, release_id{release_id_},
          next_value{syncpoints.GetGuestSyncpointValue(release_id)}, target{next_value},
          drained{next_value}, timer{std::move(timer_)} {}

    /// The queue of a save state, on its syncpoint. A save state stop waits until the GPU
    /// thread has run every queued composite, so its pending releases are composited; their
    /// composite requests are gone after a load in any case. The timer event, when armed, comes
    /// back with the state's core timing events.
    Nx2PresentReleaseQueue(Core::Timing::CoreTiming& timing_,
                           Tegra::Host1x::SyncpointManager& syncpoints_,
                           std::shared_ptr<Core::Timing::EventType> timer_,
                           const Nx2PresentReleaseState::Queue& state,
                           std::span<const Nx2PresentReleaseState::Pending> saved)
        : timing{timing_}, syncpoints{syncpoints_}, release_id{state.id},
          next_value{state.next_value}, target{state.target}, drained{state.drained},
          timer_armed{state.timer_armed != 0}, timer{std::move(timer_)} {
        for (const auto& entry : saved) {
            pending.push_back({std::chrono::nanoseconds{entry.deadline_ns}, entry.value, true});
        }
    }

    ~Nx2PresentReleaseQueue() {
        Stop();
    }

    /// Stops the timer before waiting for its callback, then wakes outstanding release waits.
    /// Nothing signals the syncpoint after this returns, so its owner may free it.
    void Stop() {
        {
            std::scoped_lock lock{mutex};
            if (std::exchange(stopped, true)) {
                return;
            }
        }
        timing.UnscheduleEvent(timer);
        std::unique_lock lock{mutex};
        if (!pending.empty()) {
            target = pending.back().value;
            pending.clear();
        }
        if (draining) {
            drain_done.wait(lock, [this] { return !draining; });
        } else {
            Drain(lock);
        }
    }

    /// The session's timer event is due.
    void OnTimer() {
        std::unique_lock lock{mutex};
        timer_armed = false;
        ReleaseReady();
        Drain(lock);
    }

    /// For a save state load, which brings the queue of the state instead: ends this queue with
    /// no signal and no timer change. The syncpoint and the core timing events are the state's
    /// after the load.
    void Drop() {
        std::unique_lock lock{mutex};
        stopped = true;
        pending.clear();
        drain_done.wait(lock, [this] { return !draining; });
    }

    /// Its part of a save state, at a stop.
    std::pair<Nx2PresentReleaseState::Queue, std::vector<Nx2PresentReleaseState::Pending>>
    Saved() {
        std::scoped_lock lock{mutex};
        std::vector<Nx2PresentReleaseState::Pending> saved;
        for (const auto& entry : pending) {
            saved.push_back({entry.deadline.count(), entry.value, 0});
        }
        return {{.id = release_id,
                 .next_value = next_value,
                 .target = target,
                 .drained = drained,
                 .timer_armed = timer_armed ? 1U : 0U},
                std::move(saved)};
    }

    /// How long the newest pending release still waits for its deadline (zero when none does).
    /// A present holds this long before queueing, so the game runs at most one frame ahead of the
    /// display however many buffer slots it cycles through.
    std::chrono::nanoseconds RunAhead() {
        std::scoped_lock lock{mutex};
        if (pending.empty()) {
            return {};
        }
        return (std::max)(std::chrono::nanoseconds{0},
                          pending.back().deadline - timing.GetGlobalTimeNs());
    }

    /// Queues a release at the CoreTiming time `deadline`, without blocking. Returns the fence
    /// value, or nothing when every slot is pending.
    std::optional<u32> Queue(std::chrono::nanoseconds deadline) {
        std::scoped_lock lock{mutex};
        if (stopped || pending.size() == Capacity) {
            return std::nullopt;
        }
        pending.push_back({deadline, ++next_value, false});
        return next_value;
    }

    /// The renderer has composited the buffer released at `value`.
    void Composited(u32 value) {
        std::unique_lock lock{mutex};
        if (stopped) {
            return;
        }
        const auto entry = std::ranges::find(pending, value, &PendingRelease::value);
        if (entry == pending.end()) {
            return;
        }
        entry->composited = true;
        ReleaseReady();
        Drain(lock);
    }

    /// For GPU::RequestComposite, which may run it on the GPU thread after this queue is gone.
    std::function<void()> OnComposited(u32 value) {
        return [queue = weak_from_this(), value] {
            if (const auto shared = queue.lock()) {
                shared->Composited(value);
            }
        };
    }

private:
    struct PendingRelease {
        std::chrono::nanoseconds deadline;
        u32 value;
        bool composited;
    };

    /**
     * Signals dequeued releases up to `target`, in order, from a single thread at a time. The
     * increments run outside the lock: each runs the syncpoint's due guest actions on this thread,
     * and one may composite and call Composited. Any other caller, that re-entrant one included,
     * only advances `target` and leaves the signal to the thread already draining.
     */
    void Drain(std::unique_lock<std::mutex>& lock) {
        if (draining) {
            return;
        }
        draining = true;
        while (drained != target) {
            const u32 last = target;
            lock.unlock();
            for (u32 value = drained + 1; static_cast<s32>(value - last) <= 0; ++value) {
                // Without chasing a counter that has already passed the release.
                if (static_cast<s32>(value - syncpoints.GetGuestSyncpointValue(release_id)) > 0) {
                    syncpoints.IncrementGuest(release_id);
                }
            }
            lock.lock();
            drained = last;
        }
        draining = false;
        drain_done.notify_all();
    }

    /// Under the lock: dequeues ready buffers from the front into `target`, arming the timer for a
    /// deadline.
    void ReleaseReady() {
        if (stopped) {
            return;
        }
        while (!pending.empty()) {
            const auto& entry = pending.front();
            if (!entry.composited) {
                break;
            }
            if (timing.GetGlobalTimeNs() < entry.deadline) {
                if (!timer_armed) {
                    timer_armed = true;
                    timing.ScheduleEvent(entry.deadline, timer, true);
                }
                break;
            }
            target = entry.value;
            pending.pop_front();
        }
    }

    Core::Timing::CoreTiming& timing;
    Tegra::Host1x::SyncpointManager& syncpoints;
    const u32 release_id;
    u32 next_value;
    u32 target;  ///< Newest dequeued release; releases are consecutive and dequeued in order
    u32 drained; ///< Newest release Drain has signalled
    std::mutex mutex;
    std::condition_variable drain_done;
    bool draining{};
    bool stopped{};
    bool timer_armed{};
    std::deque<PendingRelease> pending;
    std::shared_ptr<Core::Timing::EventType> timer;
};

/**
 * A session's release fences: the syncpoint is allocated on the first queued present and freed
 * after the queue has woken its waits. Every failure leaves the caller on its blocking pacing.
 */
class Nx2PresentReleases {
public:
    using Allocate = std::function<std::optional<u32>()>;
    using Free = std::function<void(u32)>;

    struct Release {
        u32 id;
        u32 value;
        std::function<void()> on_composited;
        /// CoreTiming global time it is due, not before the releases queued ahead of it.
        std::chrono::nanoseconds deadline;
    };

    Nx2PresentReleases(Core::Timing::CoreTiming& timing_,
                       Tegra::Host1x::SyncpointManager& syncpoints_, Allocate allocate_,
                       Free free_)
        : timing{timing_}, syncpoints{syncpoints_}, allocate{std::move(allocate_)},
          free{std::move(free_)} {
        timer = Core::Timing::CreateEvent(
            "nx2:vi2 buffer release",
            [this](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                if (const auto current = Current()) {
                    current->OnTimer();
                }
                return std::nullopt;
            });
    }

    ~Nx2PresentReleases() {
        if (const auto current = Current()) {
            // A composite callback may still hold the queue; it does nothing once stopped.
            current->Stop();
            free(id);
        }
    }

    /// See Nx2PresentReleaseQueue::RunAhead.
    std::chrono::nanoseconds RunAhead() {
        const auto current = Current();
        return current ? current->RunAhead() : std::chrono::nanoseconds{};
    }

    /// The core timing event of the releases, the same for the session's whole life: a save
    /// state keeps when it is due (HostCapture::Timer).
    const std::shared_ptr<Core::Timing::EventType>& Timer() const {
        return timer;
    }

    /// The queue for a save state, at a stop.
    Nx2PresentReleaseState Saved() {
        const auto current = Current();
        if (!current) {
            return {};
        }
        auto saved = current->Saved();
        saved.first.last_deadline_ns = last_deadline.count();
        return {std::move(saved)};
    }

    /// A save state load, at its stop: the queue of the state replaces this one. This one is
    /// dropped and its syncpoint is not freed: nvdrv's syncpoint table is the state's too.
    void Load(const Nx2PresentReleaseState& state) {
        std::shared_ptr<Nx2PresentReleaseQueue> loaded;
        if (state.queue) {
            const auto& [saved, pending] = *state.queue;
            loaded = std::make_shared<Nx2PresentReleaseQueue>(timing, syncpoints, timer, saved,
                                                              pending);
        }
        std::shared_ptr<Nx2PresentReleaseQueue> old;
        {
            std::scoped_lock lock{queue_mutex};
            old = std::exchange(queue, std::move(loaded));
            id = state.queue ? state.queue->first.id : 0;
            last_deadline = std::chrono::nanoseconds{
                state.queue ? state.queue->first.last_deadline_ns : 0};
        }
        if (old) {
            old->Drop();
        }
    }

    /// Queues a release `wait` from now (zero or negative: at once). Returns nothing when no
    /// syncpoint can be allocated or every slot is pending.
    std::optional<Release> Queue(std::chrono::nanoseconds wait) {
        auto current = Current();
        if (!current) {
            const auto allocated = allocate();
            if (!allocated) {
                if (!std::exchange(allocation_logged, true)) {
                    LOG_WARNING(Service, "nx2:vi2 release fences unavailable: no free syncpoint");
                }
                return std::nullopt;
            }
            current = std::make_shared<Nx2PresentReleaseQueue>(timing, syncpoints, *allocated,
                                                               timer);
            std::scoped_lock lock{queue_mutex};
            id = *allocated;
            queue = current;
        }
        const auto deadline =
            timing.GetGlobalTimeNs() + (std::max)(std::chrono::nanoseconds{0}, wait);
        const auto value = current->Queue(deadline);
        if (!value) {
            return std::nullopt;
        }
        last_deadline = (std::max)(last_deadline, deadline);
        return Release{id, *value, current->OnComposited(*value), last_deadline};
    }

private:
    /// The present thread makes the queue, and the core timing thread reads it.
    std::shared_ptr<Nx2PresentReleaseQueue> Current() {
        std::scoped_lock lock{queue_mutex};
        return queue;
    }

    Core::Timing::CoreTiming& timing;
    Tegra::Host1x::SyncpointManager& syncpoints;
    Allocate allocate;
    Free free;
    std::shared_ptr<Core::Timing::EventType> timer;
    std::mutex queue_mutex;
    std::shared_ptr<Nx2PresentReleaseQueue> queue;
    u32 id{};
    bool allocation_logged{};
    std::chrono::nanoseconds last_deadline{};
};

} // namespace Service
