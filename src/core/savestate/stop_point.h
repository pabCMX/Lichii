// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace Kernel {
class KernelCore;
class KProcess;
class KThread;
} // namespace Kernel

namespace Core::SaveState {

class ServiceGate;

/// A save or a load that the player starts gets a first try of FirstTryTime and an automatic
/// second try up to PlayerStopTime, in one stop: the stop tries again until it is quiet or the
/// time is over. The stop log line (LogStop) counts each stop by the try that it ended in.
inline constexpr std::chrono::milliseconds FirstTryTime{2000};
inline constexpr std::chrono::milliseconds PlayerStopTime{4000};

struct StopOptions {
    /// How long the stop may take before it gives up.
    std::chrono::milliseconds timeout{2000};
    /// True: when a step of the stop takes too long, or a game thread is parked inside kernel
    /// code and does not wait, let the game run for a moment and stop again, until the timeout.
    /// False: stop once and report it.
    bool retry{true};
    /// The stop is quiet only when no GPU channel waits on a semaphore, or when each waiting
    /// channel waits for a release that only the game owes (Tegra::IsCarriedWait): the state
    /// carries such waits. The GPU state can be saved only then.
    bool gpu_boundary{};
    /// Drain fences and check all game waits while the stop can still retry.
    bool saving{};

    // The file save used to drain after the stop. Keep its full allowance on
    // the first drain. A retry and a carried wait share the stop deadline.
    [[nodiscard]] std::chrono::steady_clock::time_point FenceDeadline(
        std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point stop,
        bool first, bool carried) const;
};

struct AttemptRecord {
    u32 attempt{};
    std::vector<std::string> problems;
};

/// One thread of the game at a stop point.
struct ThreadAtStop {
    u64 id{};
    s32 priority{};
    s32 core{};
    u16 raw_state{};   ///< Kernel::ThreadState with the suspend flags
    u32 wait_reason{}; ///< Kernel::ThreadWaitReasonForDebugging
    bool in_svc{};
    u32 svc{}; ///< The system call number, when in_svc
    u64 pc{};
    /// In guest code, not started, ended, or blocked in a kernel wait: its state is data. False
    /// when it is parked in the middle of kernel code.
    bool at_rest{};
    /// The address of the virtual table of the thread's wait queue object, 0 with no wait. The
    /// build has no type names at run time, and one address is one class of wait.
    u64 wait_queue_class{};
};

struct StopReport {
    bool stopped{}; ///< The machine is held. False when a step timed out
    bool quiet{};   ///< Stopped, and every game thread is at rest
    u32 attempts{};
    double ms{};
    bool paused_at_entry{};
    size_t service_threads{};
    /// Where the time of the stop went, summed over the attempts: the game's threads leave
    /// their cores, the service loops reach the gate, the cores and the kernel's worker go
    /// idle, the GPU thread finishes its queued work, the timing thread stops, and the game
    /// runs on between attempts.
    double suspend_ms{};
    double gate_ms{};
    double rest_ms{};
    double gpu_ms{};
    double pause_ms{}; ///< The timing thread stops (CoreTiming::SyncPause)
    double between_ms{};
    /// The threads that StopPoint::FinishCalls let run and that left
    /// their system call, went into a new wait or ended in time, counted once in each round of
    /// each attempt; the time of that step; and the time the stop waited between attempts for
    /// the GPU channels to leave their semaphore waits.
    u32 finished_threads{};
    double finish_ms{};
    double gpu_wait_ms{};
    /// The waits for the GPU channels between attempts, and those that ended because no
    /// channel waited any more (the others ended at their 50 ms limit or at the deadline).
    u32 gpu_waits{};
    u32 gpu_waits_cleared{};
    /// The GPU channels that waited at the last check, each at an acquire that only the game
    /// can end, which a save carries in its state. 0 for none.
    u32 carried_channels{};
    /// The problems that made the stop try again, and how often each came.
    std::map<std::string, u32> retry_problems;
    std::vector<std::string> problems;
    std::vector<ThreadAtStop> threads;
    /// The attempts, at most MaxAttemptRecords: the first ones, the last one in the last place.
    std::vector<AttemptRecord> attempt_log;
    static constexpr size_t MaxAttemptRecords = 256;
};

/// The GPU thread serves jobs at the stop boundary until the caller releases it.
class GpuHold {
public:
    void Serve(bool ready = true, std::exception_ptr failure = {});
    [[nodiscard]] bool WaitUntil(std::chrono::steady_clock::time_point deadline);
    void Run(std::function<void()> func);
    /// A timed out drain stays with the GPU thread. The callback must own its inputs.
    [[nodiscard]] bool DrainUntil(std::function<bool()> drain,
                                  std::chrono::steady_clock::time_point deadline);
    void Release();

private:
    std::mutex mutex;
    std::condition_variable changed;
    std::exception_ptr arrival_error;
    std::optional<bool> boundary_ready;
    bool release{};
    std::future<bool> Submit(std::function<bool()> job);
    std::deque<std::packaged_task<bool()>> jobs;
};

/// Stops the emulated machine at a stop point:
/// the game's threads are suspended, every service loop holds at the gate, the GPU thread has
/// done all queued work and waits, and core timing is paused. The destructor lets the machine go
/// on in the run state it had before (running or paused).
///
///     StopPoint stop{system, gate, {}};
///     if (!stop.Report().quiet) { ...refuse, with stop.Report().problems... }
///     ...read or write state...
class StopPoint {
public:
    explicit StopPoint(System& system, ServiceGate& gate, const StopOptions& options);
    ~StopPoint();

    StopPoint(const StopPoint&) = delete;
    StopPoint& operator=(const StopPoint&) = delete;

    [[nodiscard]] const StopReport& Report() const {
        return report;
    }

    /// Runs func on the GPU thread, which is held at the stop point, and waits for it. With the
    /// GPU split that is the front thread, and the back is drained: func reaches the rasterizer
    /// through GpuSplit::Run. Returns false when the machine is not stopped.
    bool OnGpuThread(std::function<void()> func);
    [[nodiscard]] bool DrainFences(std::chrono::steady_clock::time_point deadline);

    /// Guest time (CoreTiming::GetGlobalTimeNs) at which the machine stopped. When the stop
    /// ends, guest time goes on from this value, so the game does not see the stop. Valid when
    /// the stop point paused core timing itself (the machine was not paused before).
    [[nodiscard]] s64 GuestTimeNs() const {
        return guest_time_ns;
    }
    [[nodiscard]] bool OwnsGuestTime() const {
        return timing_paused;
    }
    /// True once, for the first caller after the stop finished the fence thread's work before
    /// its check (ConfirmCarried): that caller needs no drain of its own. A later
    /// operation in the same stop can queue new fence work, and drains it.
    [[nodiscard]] bool TakeFencesDrained() {
        return std::exchange(fences_drained, false);
    }
    /// The game's threads stay suspended when the stop ends, and the scheduled timer events
    /// are dropped. For a load that failed part way: the game's state is damaged then. A
    /// later load of a whole state lets the game run again.
    void KeepGameSuspended() {
        keep_game_suspended = true;
    }

    /// A save state load: guest time goes on from this value when the stop ends.
    void SetGuestTimeNs(s64 time_ns) {
        guest_time_ns = time_ns;
    }

private:
    /// The attempts of the constructor, until a quiet stop, the timeout, or one attempt without
    /// retry.
    void Attempts(std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] bool TryStop(std::chrono::steady_clock::time_point deadline);
    void Release();
    [[nodiscard]] bool SuspendGame(std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] bool HoldGpu(std::chrono::steady_clock::time_point deadline);
    [[nodiscard]] bool FinishCalls(std::chrono::steady_clock::time_point deadline);
    /// WaitIsRebuilt for every thread that FinishCalls ran in this stop. With add_problems
    /// it adds a problem for each one that fails.
    [[nodiscard]] bool RanWaitsRebuilt(bool add_problems);
    void ListThreads();
    /// For a check that carries waiting GPU channels: runs the fence thread's work with the
    /// machine held, and checks the waits, the threads and the syncpoint actions again. False
    /// adds a problem.
    [[nodiscard]] bool ConfirmCarried();
    void KeepRecord();

public:
    /// True for a thread outside a wait, or a wait that a load can rebuild.
    [[nodiscard]] static bool WaitIsRebuilt(Kernel::KernelCore& kernel, Kernel::KProcess& game,
                                            Kernel::KThread& thread);
    static void CheckSaveWaits(Kernel::KernelCore& kernel, Kernel::KProcess& game,
                               std::vector<std::string>& problems);
    /// True while the game has a play report request open (prepo's IAsyncContext) or holds its
    /// event. The game closes both a moment later. A state holds no such request, so a file saved
    /// with the event does not load, and no file loads while the event exists.
    [[nodiscard]] static bool PlayReportRequestOpen(Kernel::KernelCore& kernel);
    /// The threads of a process as they are now. The machine must be stopped.
    [[nodiscard]] static std::vector<ThreadAtStop> ThreadsOf(Kernel::KProcess& process);

    /// The threads of a process that are inside a system call and do not wait: a state that
    /// holds one cannot be loaded right (thread_rebuild.cpp keeps it as it is). Read under the
    /// scheduler lock. The machine must be stopped.
    [[nodiscard]] static u32 ThreadsInCall(Kernel::KernelCore& kernel, Kernel::KProcess& process);

    /// True for a thread that FinishCalls lets leave its system call: it is inside one of the
    /// calls that it knows and runnable, so the wait of the call is over or did not start, and
    /// only the system suspend of the stop holds it.
    [[nodiscard]] static bool LeavesCallAtStop(const ThreadAtStop& thread);

    /// True when a thread that FinishCalls let run, and that now waits in system call svc with
    /// that wait reason (Kernel::ThreadWaitReasonForDebugging), is in the wait that the call is
    /// for, which a load rebuilds.
    [[nodiscard]] static bool NewWaitIsRebuilt(u32 svc, u32 wait_reason);

private:

    System& system;
    ServiceGate& gate;
    StopOptions options;
    StopReport report;
    std::unique_lock<std::mutex> run_lock;
    Kernel::KProcess* game{};
    std::shared_ptr<GpuHold> gpu_hold;
    bool game_suspended{};
    bool gate_closed{};
    bool timing_paused{};
    bool keep_game_suspended{};
    /// The ids of the game threads that FinishCalls armed and did not disarm.
    std::vector<u64> armed;
    /// The references that a failed FinishCalls took on game threads, closed by Release.
    std::vector<Kernel::KThread*> opened;
    /// The ids of the game threads that FinishCalls resumed in this stop.
    std::vector<u64> ran;
    /// FinishCalls runs: with multicore emulation and a game that was not paused at entry.
    bool finish_calls{};
    bool drained_once{};
    bool fences_drained{};
    std::chrono::steady_clock::time_point stop_deadline;
    s64 guest_time_ns{};
};

/// Logs one line "Save state stop: {json}" for the stop of a save or a load, quiet or not: op
/// "save" or "load", path "file" (the slots), the try that the stop ended in
/// (1 within FirstTryTime, 2 within PlayerStopTime, 3 later, 0 not quiet), its parts, the
/// problems of each attempt and the counts by try for this process.
/// If the first attempt failed, a second line lists the attempts with the same stop ID.
void LogStop(const char* op, const char* path, const std::string& name, const StopReport& report);

/// Throws std::runtime_error while the GPU render thread runs and the split's waits leave it
/// out (EDEN_NX2_RENDER_PLAYED=0). The GPU work of a save or a load reaches the renderer only
/// through GpuSplit::Run, whose drain must cover GPURender. Each save and each load calls it at
/// its stop, where the GPU thread cannot start the render thread.
void RequireNoRenderThread();

/// Throws std::runtime_error with the reason when the renderer has no save states (Null, or
/// Vulkan with the VTX-HLE graphics path). The save and the load call it after the stop.
void RequireSaveStateRenderer(System& system);

/// Throws a Refusal (Moment) with the reason while a service holds state that no save state
/// keeps (HostOnlyChecks). A save calls it after its stop.
void RequireNoHostOnlyState();

/// A load, after its stop and before it changes anything: ends the host-only state of the
/// machine that the load replaces where its service can (HostOnlyChecks::End), and throws a
/// Refusal (Moment) with the reason of the state that is left.
void EndHostOnlyStateForLoad();

} // namespace Core::SaveState
