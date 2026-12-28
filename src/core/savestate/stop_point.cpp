// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <thread>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/logging.h"

#include "core/core.h"
#include "core/core_timing.h"
#include "core/debugger/nx2_report_parts.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_light_lock.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_worker_task_manager.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc_common.h"
#include "core/savestate/host_only.h"
#include "core/savestate/manager.h"
#include "core/savestate/service_gate.h"
#include "core/savestate/stop_point.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/host1x/host1x.h"
#include "video_core/savestate/gpu_state.h"
#include "video_core/suspended_channel.h"

namespace Core::SaveState {

namespace {

using Clock = std::chrono::steady_clock;

/// The time for one attempt to stop, when the stop may try again.
constexpr std::chrono::milliseconds AttemptTime{400};

/// The longest time that FinishCalls waits for the threads it let run, in one attempt.
constexpr std::chrono::milliseconds FinishTime{20};
/// A thread that leaves its call can end the wait of another one, which then is inside its
/// call too. FinishCalls does that many rounds at most.
constexpr u32 FinishRounds{4};
/// The longest wait between two attempts for the GPU channels to leave their semaphore waits.
constexpr std::chrono::milliseconds GpuWaitTime{50};

constexpr const char* GpuSemaphoreProblem = "a GPU channel waits on a semaphore";

/// The limit of the drain's marker wait, as in the drain after the stop (manager.cpp).
constexpr std::chrono::seconds FenceWaitLimit{5};

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::chrono::milliseconds Remaining(Clock::time_point deadline) {
    const auto now = Clock::now();
    if (now >= deadline) {
        return std::chrono::milliseconds{0};
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now) +
           std::chrono::milliseconds{1};
}

/// Sets or clears the system suspend request of every thread of a process.
void SetSuspended(Kernel::KernelCore& kernel, Kernel::KProcess& process, bool suspended) {
    Kernel::KScopedLightLock list_lock{process.GetListLock()};
    for (auto& thread : process.GetThreadList()) {
        if (suspended) {
            thread.RequestSuspend(kernel, Kernel::SuspendType::System);
        } else {
            thread.Resume(kernel, Kernel::SuspendType::System);
        }
    }
}

/// True when no guest core runs a thread of the process and every thread has the suspend flag.
bool IsOffCores(Kernel::KernelCore& kernel, Kernel::KProcess& process) {
    {
        Kernel::KScopedLightLock list_lock{process.GetListLock()};
        for (auto& thread : process.GetThreadList()) {
            const auto state = thread.GetRawState();
            const bool ended = (state & Kernel::ThreadState::Mask) == Kernel::ThreadState::Terminated;
            if (!ended && False(state & Kernel::ThreadState::SystemSuspended)) {
                // A thread that started after the request, or one that holds a kernel lock that
                // another thread waits for. Ask again.
                thread.RequestSuspend(kernel, Kernel::SuspendType::System);
                return false;
            }
        }
    }
    Kernel::KScopedSchedulerLock scheduler_lock{kernel};
    for (size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
        if (kernel.Scheduler(core).GetSchedulerCurrentThread()->GetOwnerProcess() == &process) {
            return false;
        }
    }
    return true;
}

/// True when every guest core runs its idle thread: no guest thread of any process is on a core.
bool AllCoresIdle(Kernel::KernelCore& kernel) {
    Kernel::KScopedSchedulerLock scheduler_lock{kernel};
    for (size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
        if (!kernel.Scheduler(core).IsIdle()) {
            return false;
        }
    }
    return true;
}

/// A guest service thread counts as held a moment before it has entered its wait at the gate
/// and left its core. The machine is stopped only when every core is idle. A thread or
/// process exit ends on the kernel's worker thread, outside the cores: it frees the object's
/// slot. It must be done too, and with every core idle nothing queues a new one. It can wake
/// a thread, so the cores are looked at again after it.
bool MachineAtRest(Kernel::KernelCore& kernel) {
    return AllCoresIdle(kernel) && kernel.WorkerTaskManager().IsIdle() && AllCoresIdle(kernel);
}

/// The state of a thread for the stop. The scheduler lock must be held, or the machine stopped.
ThreadAtStop AtStop(Kernel::KThread& thread) {
    const auto raw_state = thread.GetRawState();
    const auto state = raw_state & Kernel::ThreadState::Mask;
    const u32 svc_plus_one = thread.GetCurrentSvcPlusOne();
    ThreadAtStop entry{
        .id = thread.GetThreadId(),
        .priority = thread.GetPriority(),
        .core = thread.GetActiveCore(),
        .raw_state = static_cast<u16>(raw_state),
        .wait_reason = static_cast<u32>(thread.GetWaitReasonForDebugging()),
        .in_svc = svc_plus_one != 0,
        .svc = svc_plus_one != 0 ? svc_plus_one - 1 : 0,
        .pc = thread.GetContext().pc,
        .at_rest = svc_plus_one == 0 || state == Kernel::ThreadState::Waiting ||
                   state == Kernel::ThreadState::Terminated,
    };
    if (const Kernel::KThreadQueue* const queue = thread.GetWaitQueue(); queue != nullptr) {
        std::memcpy(std::addressof(entry.wait_queue_class), queue, sizeof(u64));
    }
    return entry;
}

} // Anonymous namespace

StopPoint::StopPoint(System& system_, ServiceGate& gate_, const StopOptions& options_)
    : system{system_}, gate{gate_}, options{options_} {
    const auto start = Clock::now();
    const auto deadline = start + options.timeout;
    stop_deadline = deadline;

    // The run state must not change under the operation.
    run_lock = system.LockRunState();
    report.paused_at_entry = system.IsPaused();
    game = system.Kernel().ApplicationProcess();
    if (!system.IsPoweredOn() || game == nullptr) {
        report.problems.emplace_back("no game runs");
        return;
    }

    // An exception from an attempt leaves the constructor without the destructor.
    try {
        Attempts(deadline);
    } catch (...) {
        Release();
        throw;
    }
    report.service_threads = gate.HeldThreads();
    report.ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void StopPoint::Attempts(Clock::time_point deadline) {
    // On multicore, FinishCalls lets runnable game threads finish their system calls.
    // After a GPU semaphore blocks a stop, wait 2 ms and then up to 50 ms for channels
    // to resume, within the deadline. Otherwise wait 2 ms between attempts. While paused,
    // processes stay suspended and services resume at the start of each attempt.
    const bool finish = system.IsMulticore() && !report.paused_at_entry;
    finish_calls = finish;
    while (true) {
        if (report.attempts != 0 && Clock::now() >= deadline) {
            report.stopped = false;
            report.quiet = false;
            break;
        }
        // The problems of the attempt before: each attempt's problems count once, and those of
        // the last attempt stay in `problems` only.
        for (const std::string& problem : report.problems) {
            ++report.retry_problems[problem];
        }
        ++report.attempts;
        report.problems.clear();
        report.threads.clear();
        // With retry, one attempt gets a short time. A service loop that waits for another one
        // that already holds at the gate can only go on when the gate opens again.
        const auto attempt_deadline =
            options.retry ? (std::min)(deadline, Clock::now() + AttemptTime) : deadline;
        report.stopped = TryStop(attempt_deadline);
        if (!report.stopped) {
            KeepRecord();
            const auto between = Clock::now();
            Release();
            if (!options.retry || Clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
            report.between_ms += MsSince(between);
            continue;
        }
        ListThreads();
        report.quiet = true;
        const bool gpu_waits = options.gpu_boundary && system.GPU().HasSuspendedChannels();
        // Waits that only the game can end go into the state (Tegra::IsCarriedWait).
        u32 carried = 0;
        if (gpu_waits && gpu_hold) {
            gpu_hold->Run([&] {
                const auto views = VideoCore::SaveState::SuspendedChannelsNow(system);
                if (!views.empty() && std::ranges::all_of(views, [](const auto& view) {
                        return Tegra::IsCarriedWait(view);
                    })) {
                    carried = static_cast<u32>(views.size());
                }
            });
        }
        report.carried_channels = carried;
        if (gpu_waits && carried == 0) {
            // Only the game can release the semaphore, so the game must run on.
            report.quiet = false;
            report.problems.emplace_back(GpuSemaphoreProblem);
        }
        if (options.gpu_boundary &&
            system.Host1x().GetSyncpointManager().HasPendingActions()) {
            // A host function waits for a syncpoint value. It is not part of a state.
            report.quiet = false;
            report.problems.emplace_back("an action waits for a syncpoint");
        }
        if (options.gpu_boundary && PlayReportRequestOpen(system.Kernel())) {
            report.quiet = false;
            report.problems.emplace_back("the game has a play report request open");
        }
        for (const ThreadAtStop& thread : report.threads) {
            if (!thread.at_rest) {
                report.quiet = false;
                report.problems.push_back(fmt::format(
                    "thread {} is inside system call {:#x} and does not wait", thread.id,
                    thread.svc));
            }
        }
        if (!options.saving && finish && !ran.empty() && !RanWaitsRebuilt(true)) {
            report.quiet = false;
        }
        if (report.quiet && (options.saving || carried != 0) && !ConfirmCarried()) {
            report.quiet = false;
            report.carried_channels = 0;
        }
        KeepRecord();
        if (report.quiet || !options.retry || Clock::now() >= deadline) {
            break;
        }
        // Let the game run for a moment, so the thread leaves the kernel code.
        const auto between = Clock::now();
        Release();
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        if (finish && gpu_waits) {
            // A stop before the channel's acquire is met finds the same wait again.
            const auto wait_start = Clock::now();
            const auto wait_end = (std::min)(deadline, wait_start + GpuWaitTime);
            // A wait counts when it looked at least once, and a clear when it was seen inside
            // the window.
            bool looked = false;
            bool cleared = false;
            while (Clock::now() < wait_end) {
                looked = true;
                if (!system.GPU().HasSuspendedChannels()) {
                    cleared = Clock::now() < wait_end;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds{250});
            }
            if (looked) {
                report.gpu_wait_ms += MsSince(wait_start);
                ++report.gpu_waits;
                report.gpu_waits_cleared += cleared ? 1 : 0;
            }
        }
        report.between_ms += MsSince(between);
    }
}

Clock::time_point StopOptions::FenceDeadline(Clock::time_point now, Clock::time_point stop,
                                             bool first, bool carried) const {
    const auto limit = now + FenceWaitLimit;
    return saving && first && !carried ? limit : (std::min)(stop, limit);
}

bool StopPoint::ConfirmCarried() {
    // The carry rule reads the front's notes of what the host still owes a word. The fence
    // thread's work is outside them in part (a mirrored release, a report of the query cache):
    // it runs now, with the machine held, and then the waits must still be carried kinds and
    // the check must still pass. Its wakes of game threads show at the second look.
    if (options.saving) {
        RequireNoRenderThread();
        RequireSaveStateRenderer(system);
    }
    const auto deadline = options.FenceDeadline(Clock::now(), stop_deadline, !drained_once,
                                                report.carried_channels != 0);
    drained_once = true;
    if (!DrainFences(deadline)) {
        report.problems.emplace_back(
            "the GPU did not come to rest: its fence work took too long, or work or a syncpoint "
            "action was left");
        return false;
    }
    fences_drained = true;
    bool carried = true;
    if (report.carried_channels || system.GPU().HasSuspendedChannels()) {
        gpu_hold->Run([&] {
            const auto views = VideoCore::SaveState::SuspendedChannelsNow(system);
            carried = std::ranges::all_of(views, [](const auto& view) {
                return Tegra::IsCarriedWait(view);
            });
        });
    }
    auto& kernel = system.Kernel();
    if (options.saving) {
        CheckSaveWaits(kernel, *game, report.problems);
    }
    const bool rest = !system.Host1x().GetSyncpointManager().HasPendingActions() &&
                      (options.saving ? report.problems.empty()
                                      : ThreadsInCall(kernel, *game) == 0 &&
                                            (!finish_calls || ran.empty() || RanWaitsRebuilt(false)));
    if (!carried || !rest) {
        report.problems.emplace_back("the fence work changed what the stop carries");
        return false;
    }
    return true;
}

void StopPoint::KeepRecord() {
    AttemptRecord record{report.attempts, report.problems};
    auto& log = report.attempt_log;
    if (log.size() < StopReport::MaxAttemptRecords) {
        log.push_back(std::move(record));
    } else {
        log.back() = std::move(record);
    }
}

StopPoint::~StopPoint() {
    Release();
}

bool StopPoint::TryStop(Clock::time_point deadline) {
    auto& kernel = system.Kernel();
    if (report.paused_at_entry) {
        // The pause suspended the services too. They must run to reach the gate.
        for (auto& process : kernel.GetProcessList()) {
            if (process.GetPointerUnsafe() != game) {
                SetSuspended(kernel, *process.GetPointerUnsafe(), false);
            }
        }
    }

    auto step = Clock::now();
    const auto step_done = [&step](double& sum) {
        const auto now = Clock::now();
        sum += std::chrono::duration<double, std::milli>(now - step).count();
        step = now;
    };
    const bool suspended = SuspendGame(deadline);
    step_done(report.suspend_ms);
    if (!suspended) {
        report.problems.emplace_back("a game thread did not leave its core in time");
        return false;
    }

    std::vector<std::string> missing;
    gate_closed = true;
    const bool closed = gate.Close(Remaining(deadline), missing);
    step_done(report.gate_ms);
    if (!closed) {
        for (const std::string& name : missing) {
            report.problems.push_back(fmt::format("service loop did not reach the gate: {}", name));
        }
        return false;
    }

    while (!MachineAtRest(kernel)) {
        if (Clock::now() >= deadline) {
            step_done(report.rest_ms);
            report.problems.emplace_back(AllCoresIdle(kernel)
                                             ? "a thread or process exit did not end in time"
                                             : "a guest core still runs a thread");
            return false;
        }
        std::this_thread::yield();
    }
    step_done(report.rest_ms);

    // Before the GPU hold and the timing pause: the rest of a call can read guest memory that
    // the GPU wrote, and the guest time of the stop is taken after it.
    if (finish_calls) {
        const bool finished = FinishCalls(deadline);
        step = Clock::now();
        if (!finished) {
            return false;
        }
    }

    const bool held = HoldGpu(deadline);
    step_done(report.gpu_ms);
    if (!held) {
        report.problems.emplace_back(
            "the GPU still has queued work or did not reach the stop in time");
        return false;
    }

    if (!report.paused_at_entry) {
        system.CoreTiming().SyncPause(true);
        timing_paused = true;
    }
    step_done(report.pause_ms);
    // Before anything that can end the attempt: Release takes the pause's length from it.
    guest_time_ns = system.CoreTiming().GetGlobalTimeNs().count();
    // Once more after the GPU hold and the timing pause: the hold drains the GPU's back
    // thread and core timing runs timers until the pause, and either can end a game thread's
    // wait after the first FinishCalls.
    if (finish_calls) {
        const bool finished = FinishCalls(deadline);
        step = Clock::now();
        if (!finished) {
            return false;
        }
        guest_time_ns = system.CoreTiming().GetGlobalTimeNs().count();
    }

    return true;
}

void StopPoint::Release() {
    if (game == nullptr) {
        return;
    }
    auto& kernel = system.Kernel();
    if (keep_game_suspended) {
        // A partial load leaves the kernel in an invalid state. Clear pending events so
        // thread timers cannot access it when the clock resumes.
        system.CoreTiming().ClearPendingEvents();
    }
    if (timing_paused) {
        // Guest time goes on from where it stopped: the game does not see the stop.
        auto& timing = system.CoreTiming();
        const s64 lost = timing.GetGlobalTimeNs().count() - guest_time_ns;
        timing.SetGuestTimeOffset(timing.GetGuestTimeOffset() + std::chrono::nanoseconds{lost});
        timing.SyncPause(false);
        timing_paused = false;
    }
    fences_drained = false;
    if (gpu_hold) {
        gpu_hold->Release();
        gpu_hold.reset();
    }
    if (gate_closed) {
        gate.Open();
        gate_closed = false;
    }
    if (!armed.empty()) {
        // A thread that did not leave its call in time stays armed after a failed FinishCalls,
        // and the stop releases at once then. Disarmed under the scheduler lock before the
        // resume, it cannot suspend itself after it. With no failed FinishCalls the list is
        // empty, so the release after a failed load reads no thread object.
        Kernel::KScopedLightLock list_lock{game->GetListLock()};
        for (auto& thread : game->GetThreadList()) {
            if (std::ranges::find(armed, thread.GetThreadId()) != armed.end()) {
                thread.SetSuspendAtSvcExit(kernel, false);
            }
        }
        armed.clear();
    }
    if (report.paused_at_entry) {
        // Back to the pause: every process suspended.
        for (auto& process : kernel.GetProcessList()) {
            SetSuspended(kernel, *process.GetPointerUnsafe(), true);
        }
    } else if (game_suspended && !keep_game_suspended) {
        SetSuspended(kernel, *game, false);
    }
    // Only after a failed FinishCalls, which releases at once, before any load.
    for (Kernel::KThread* const thread : opened) {
        thread->Close(kernel);
    }
    opened.clear();
    game_suspended = false;
}

bool StopPoint::SuspendGame(Clock::time_point deadline) {
    auto& kernel = system.Kernel();
    game_suspended = true;
    SetSuspended(kernel, *game, true);
    while (!IsOffCores(kernel, *game)) {
        if (Clock::now() >= deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

bool StopPoint::HoldGpu(Clock::time_point deadline) {
    auto hold = std::make_shared<GpuHold>();
    gpu_hold = hold;
    // The function runs after every command queued before it, on the front GPU thread with the
    // back thread drained. It keeps the GPU thread there until the release.
    const bool queued = VideoCore::SaveState::RunAtBoundary(
        system, deadline,
        [hold](bool ready, std::exception_ptr failure) { hold->Serve(ready, failure); });
    return queued && hold->WaitUntil(deadline);
}

void GpuHold::Serve(bool ready, std::exception_ptr failure) {
    std::unique_lock lock{mutex};
    arrival_error = failure;
    boundary_ready = ready;
    changed.notify_all();
    if (!ready || failure) {
        return;
    }
    while (true) {
        changed.wait(lock, [this] { return release || !jobs.empty(); });
        if (jobs.empty()) {
            return;
        }
        auto job = std::move(jobs.front());
        jobs.pop_front();
        lock.unlock();
        job();
        lock.lock();
    }
}

bool GpuHold::WaitUntil(Clock::time_point deadline) {
    std::unique_lock lock{mutex};
    if (!changed.wait_until(lock, deadline, [this] { return boundary_ready.has_value(); })) {
        return false;
    }
    if (arrival_error) {
        std::rethrow_exception(arrival_error);
    }
    return *boundary_ready;
}

void GpuHold::Release() {
    {
        std::scoped_lock lock{mutex};
        release = true;
    }
    changed.notify_all();
}

bool StopPoint::OnGpuThread(std::function<void()> func) {
    if (!report.stopped || !gpu_hold) {
        return false;
    }
    gpu_hold->Run(std::move(func));
    return true;
}

bool StopPoint::DrainFences(Clock::time_point deadline) {
    // A driver call can outlast the stop. The GPU job owns its inputs until it returns.
    return gpu_hold && gpu_hold->DrainUntil(
        [&system = system, deadline] {
            const auto limit = Remaining(deadline);
            return limit.count() > 0 && VideoCore::SaveState::WaitFenceWork(system, limit);
        },
        deadline);
}

std::future<bool> GpuHold::Submit(std::function<bool()> func) {
    std::packaged_task<bool()> job{std::move(func)};
    auto result = job.get_future();
    {
        std::scoped_lock lock{mutex};
        jobs.push_back(std::move(job));
    }
    changed.notify_all();
    return result;
}

void GpuHold::Run(std::function<void()> func) {
    Submit([&func] {
        func();
        return true;
    }).get();
}

bool GpuHold::DrainUntil(std::function<bool()> drain, Clock::time_point deadline) {
    auto result = Submit(std::move(drain));
    return result.wait_until(deadline) == std::future_status::ready && result.get() &&
           Clock::now() < deadline;
}

bool StopPoint::FinishCalls(Clock::time_point deadline) {
    // A thread that is inside a system call and does not wait is runnable: the wait of the
    // call ended while the stop held the thread (its timeout came, or an event of a service
    // came), or the stop held it at a point of the call before its wait. Its host stack holds
    // the rest of the call, and a state cannot hold a host stack. The other game threads are
    // suspended here and the services hold at the gate. So these threads run only kernel
    // code, to the end of their calls or into new waits, and each suspends itself at the end
    // of its call (KThread::OnSvcExit). At that point the state no longer depends on the
    // host stack. RanWaitsRebuilt checks each new wait at the end of the attempt.
    auto& kernel = system.Kernel();
    const auto start = Clock::now();
    const auto end = (std::min)(deadline, start + FinishTime);
    bool done = true;
    u32 finished = 0;
    for (u32 round = 0; round < FinishRounds && done; ++round) {
        std::vector<Kernel::KThread*> threads;
        {
            Kernel::KScopedLightLock list_lock{game->GetListLock()};
            // No allocation between an Open and its record in `opened`, which Release closes.
            const size_t count = game->GetThreadList().size();
            threads.reserve(count);
            opened.reserve(opened.size() + count);
            Kernel::KScopedSchedulerLock scheduler_lock{kernel};
            for (auto& thread : game->GetThreadList()) {
                // A service call of a thread that started threads ends with their startup
                // grace (KThread::WaitForStartupThreads), a sleep timed on the host clock that
                // needs the started threads to run: the game must run for it.
                if (LeavesCallAtStop(AtStop(thread)) && !thread.HasPendingStartedThreads() &&
                    thread.Open(kernel)) {
                    opened.push_back(std::addressof(thread));
                    threads.push_back(std::addressof(thread));
                }
            }
        }
        if (threads.empty()) {
            break;
        }
        // No allocation between an arm and its record.
        armed.reserve(armed.size() + threads.size());
        this->ran.reserve(this->ran.size() + threads.size());
        for (Kernel::KThread* const thread : threads) {
            thread->SetSuspendAtSvcExit(kernel, true);
            armed.push_back(thread->GetThreadId());
            if (std::ranges::find(this->ran, thread->GetThreadId()) == this->ran.end()) {
                this->ran.push_back(thread->GetThreadId());
            }
            thread->Resume(kernel, Kernel::SuspendType::System);
        }
        // Left: out of the call (it has suspended itself), in a new wait, or ended.
        const auto left = [](const Kernel::KThread* thread) {
            const auto state = thread->GetRawState() & Kernel::ThreadState::Mask;
            return state == Kernel::ThreadState::Waiting ||
                   state == Kernel::ThreadState::Terminated ||
                   (thread->GetCurrentSvcPlusOne() == 0 && !thread->IsSuspendAtSvcExitArmed());
        };
        while (!std::ranges::all_of(threads, left) && Clock::now() < end) {
            std::this_thread::yield();
        }
        for (Kernel::KThread* const thread : threads) {
            // One lock section: the thread cannot leave its call between the look and the
            // suspend. A thread that has not left stays armed, so it suspends itself at the end
            // of its call too. Release disarms it before it resumes the game, and a failed
            // FinishCalls makes the stop release at once.
            Kernel::KScopedSchedulerLock scheduler_lock{kernel};
            const u32 svc = thread->GetCurrentSvcPlusOne() - 1;
            if (!left(thread)) {
                done = false;
                report.problems.push_back(fmt::format(
                    "thread {} did not leave system call {:#x} in time", thread->GetThreadId(),
                    svc));
            } else {
                ++finished;
                thread->SetSuspendAtSvcExit(kernel, false);
                std::erase(armed, thread->GetThreadId());
            }
            thread->RequestSuspend(kernel, Kernel::SuspendType::System);
        }
        // The threads must leave the cores again, and an exit that one started must end.
        while (done && !(IsOffCores(kernel, *game) && MachineAtRest(kernel))) {
            if (Clock::now() >= end) {
                done = false;
                report.problems.emplace_back(
                    "a thread that left its system call did not leave its core in time");
                break;
            }
            std::this_thread::yield();
        }
        for (Kernel::KThread* const thread : threads) {
            if ((thread->GetRawState() & Kernel::ThreadState::Mask) ==
                Kernel::ThreadState::Terminated) {
                // Its reference must be closed before a save reads the reference counts.
                done = false;
                report.problems.push_back(
                    fmt::format("thread {} ended in its system call", thread->GetThreadId()));
            }
        }
        if (done) {
            // The reference of a live thread is not its last one. The close of a last one
            // destroys the thread, and that takes kernel locks that a thread still inside its
            // call can hold: Release closes the references after a failed attempt, after the
            // resume.
            for (Kernel::KThread* const thread : threads) {
                thread->Close(kernel);
                std::erase(opened, thread);
            }
        }
    }
    report.finished_threads += finished;
    report.finish_ms += MsSince(start);
    return done;
}

bool StopPoint::WaitIsRebuilt(Kernel::KernelCore& kernel, Kernel::KProcess& game,
                              Kernel::KThread& thread) {
    u32 svc{};
    bool reason_matches{};
    bool game_lock_wait{};
    {
        Kernel::KScopedSchedulerLock scheduler_lock{kernel};
        const auto state = thread.GetRawState() & Kernel::ThreadState::Mask;
        if (state != Kernel::ThreadState::Waiting) {
            // A fence can end a wait after the stop, before the caller has left its SVC.
            return state != Kernel::ThreadState::Runnable || thread.GetCurrentSvcPlusOne() == 0;
        }
        svc = thread.GetCurrentSvcPlusOne() - 1;
        reason_matches =
            NewWaitIsRebuilt(svc, static_cast<u32>(thread.GetWaitReasonForDebugging()));
        game_lock_wait =
            thread.GetWaitingLockInfo() != nullptr && !thread.GetIsKernelAddressKey();
    }
    if (reason_matches && svc == 0x1a) {
        // ArbitrateLock: the load needs the wait for the game's lock and the owner thread that
        // the handle in x0 names, as thread_rebuild.cpp (PlanLockWait) finds them.
        const auto handle = static_cast<Kernel::Handle>(thread.GetContext().r[0]);
        return game_lock_wait &&
               game.GetHandleTable()
                   .GetObjectWithoutPseudoHandle<Kernel::KThread>(kernel, handle)
                   .IsNotNull();
    }
    if (reason_matches && svc == 0x18) {
        return static_cast<u32>(thread.GetContext().r[2]) <= Kernel::Svc::ArgumentHandleCountMax;
    }
    if (reason_matches) {
        return true;
    }
    if (svc != 0x21) {
        return false;
    }
    // SendSyncRequest: the wait for the reply is the one with the thread's request in the
    // session, as thread_rebuild.cpp (PlanServiceCall) finds it. The services hold at the gate.
    const auto handle = static_cast<Kernel::Handle>(thread.GetContext().r[0]);
    auto session = game.GetHandleTable().GetObject<Kernel::KClientSession>(kernel, handle);
    return session.IsNotNull() &&
           session->GetParent()->GetServerSession().FindSyncRequest(&thread) != nullptr;
}

void StopPoint::CheckSaveWaits(Kernel::KernelCore& kernel, Kernel::KProcess& game,
                               std::vector<std::string>& problems) {
    Kernel::KScopedLightLock lock{game.GetListLock()};
    for (auto& thread : game.GetThreadList()) {
        if (!WaitIsRebuilt(kernel, game, thread)) {
            problems.push_back(fmt::format("cannot restore thread {} in call {:#x}",
                                           thread.GetThreadId(), thread.GetCurrentSvcPlusOne() - 1));
        }
    }
}

bool StopPoint::PlayReportRequestOpen(Kernel::KernelCore& kernel) {
    // The service process prepo owns no other event.
    bool open = false;
    kernel.ObjectListContainer().ForEachObject([&open](Kernel::KAutoObjectWithList& object) {
        if (object.DynamicCast<const Kernel::KEvent*>() != nullptr) {
            const Kernel::KProcess* const owner = object.GetOwner();
            open |= owner != nullptr && std::string_view{owner->GetName()} == "prepo";
        }
    });
    return open;
}

bool StopPoint::RanWaitsRebuilt(bool add_problems) {
    // A thread that FinishCalls ran into a wait that a load cannot rebuild can still be in it at
    // a later attempt, and that attempt finds it waiting.
    bool rebuilt = true;
    Kernel::KScopedLightLock list_lock{game->GetListLock()};
    for (auto& thread : game->GetThreadList()) {
        if (std::ranges::find(ran, thread.GetThreadId()) == ran.end()) {
            continue;
        }
        if (!WaitIsRebuilt(system.Kernel(), *game, thread)) {
            rebuilt = false;
            if (!add_problems) {
                continue;
            }
            report.problems.push_back(fmt::format(
                "thread {} waits in system call {:#x} for something else than the call",
                thread.GetThreadId(), thread.GetCurrentSvcPlusOne() - 1));
        }
    }
    return rebuilt;
}

void StopPoint::ListThreads() {
    report.threads = ThreadsOf(*game);
}

std::vector<ThreadAtStop> StopPoint::ThreadsOf(Kernel::KProcess& process) {
    std::vector<ThreadAtStop> threads;
    Kernel::KScopedLightLock list_lock{process.GetListLock()};
    for (auto& thread : process.GetThreadList()) {
        threads.push_back(AtStop(thread));
    }
    return threads;
}

bool StopPoint::NewWaitIsRebuilt(u32 svc, u32 wait_reason) {
    // The calls whose wait a load rebuilds (thread_rebuild.cpp, PlanThreads), and the reason
    // that each sets after its BeginWait. BeginWait clears the reason (KThread::SetState), so a
    // wait without its own setter after it, such as a kernel lock, has None.
    // SendSyncRequest (0x21) sets its reason before BeginWait, so its wait is not told apart
    // from the others here.
    using Reason = Kernel::ThreadWaitReasonForDebugging;
    Reason expected{};
    switch (svc) {
    case 0x0b: // SleepThread
        expected = Reason::Sleep;
        break;
    case 0x18: // WaitSynchronization
        expected = Reason::Synchronization;
        break;
    case 0x1a: // ArbitrateLock
    case 0x1c: // WaitProcessWideKeyAtomic
        expected = Reason::ConditionVar;
        break;
    case 0x34: // WaitForAddress
        expected = Reason::Arbitration;
        break;
    default:
        return false;
    }
    return wait_reason == static_cast<u32>(expected);
}

u32 StopPoint::ThreadsInCall(Kernel::KernelCore& kernel, Kernel::KProcess& process) {
    u32 count = 0;
    Kernel::KScopedLightLock list_lock{process.GetListLock()};
    Kernel::KScopedSchedulerLock scheduler_lock{kernel};
    for (auto& thread : process.GetThreadList()) {
        count += AtStop(thread).at_rest ? 0 : 1;
    }
    return count;
}

bool StopPoint::LeavesCallAtStop(const ThreadAtStop& thread) {
    // These calls reach KThread::OnSvcExit or enter a wait that WaitIsRebuilt checks.
    // Other calls require another stop attempt. ReplyAndReceive, for example, copies a
    // message through guest memory.
    switch (thread.svc) {
    case 0x0b: // SleepThread
    case 0x18: // WaitSynchronization
    case 0x1a: // ArbitrateLock
    case 0x1b: // ArbitrateUnlock
    case 0x1c: // WaitProcessWideKeyAtomic
    case 0x1d: // SignalProcessWideKey
    case 0x21: // SendSyncRequest
    case 0x34: // WaitForAddress
    case 0x35: // SignalToAddress
        break;
    default:
        return false;
    }
    const auto raw_state = static_cast<Kernel::ThreadState>(thread.raw_state);
    return !thread.at_rest &&
           (raw_state & Kernel::ThreadState::Mask) == Kernel::ThreadState::Runnable &&
           (raw_state & ~Kernel::ThreadState::Mask) == Kernel::ThreadState::SystemSuspended;
}

namespace {

/// The stops of this process by op (save, load) and by the try they ended in (LogStop).
std::array<std::array<std::atomic<u32>, 4>, 2> stop_counts{};
std::atomic<u64> stop_ids{};

} // Anonymous namespace

void LogStop(const char* op, const char* path, const std::string& name, const StopReport& report) {
    const u64 id = stop_ids.fetch_add(1, std::memory_order_relaxed) + 1;
    const bool quiet = report.stopped && report.quiet;
    const double ms = report.ms;
    const u32 tried = !quiet ? 0
                      : ms <= static_cast<double>(FirstTryTime.count()) ? 1
                      : ms <= static_cast<double>(PlayerStopTime.count()) ? 2
                                                                           : 3;
    const size_t op_index = std::strcmp(op, "save") == 0 ? 0 : 1;
    stop_counts[op_index][tried].fetch_add(1, std::memory_order_relaxed);
    const auto counts = [](size_t index) {
        const auto& row = stop_counts[index];
        return nlohmann::json{{"try1", row[1].load(std::memory_order_relaxed)},
                              {"try2", row[2].load(std::memory_order_relaxed)},
                              {"later", row[3].load(std::memory_order_relaxed)},
                              {"refused", row[0].load(std::memory_order_relaxed)}};
    };
    const nlohmann::json line{
        {"stop", id},
        {"op", op},
        {"path", path},
        {"name", name},
        {"quiet", quiet},
        {"try", tried},
        {"ms", ms},
        {"attempts", report.attempts},
        {"paused_at_entry", report.paused_at_entry},
        {"suspend_ms", report.suspend_ms},
        {"gate_ms", report.gate_ms},
        {"rest_ms", report.rest_ms},
        {"finish_ms", report.finish_ms},
        {"gpu_ms", report.gpu_ms},
        {"between_ms", report.between_ms},
        {"gpu_waits", report.gpu_waits},
        {"gpu_waits_cleared", report.gpu_waits_cleared},
        // The problems of the attempts before the last, by text and count, and of the last one.
        {"retry_problems", report.retry_problems},
        {"problems", report.problems},
        {"carried_channels", report.carried_channels},
        {"counts", {{"save", counts(0)}, {"load", counts(1)}}}};
    const std::string text = line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    if (quiet) {
        LOG_INFO(Core, "Save state stop: {}", text);
    } else {
        LOG_WARNING(Core, "Save state stop: {}", text);
    }
    if (quiet && report.attempts <= 1) {
        return;
    }
    nlohmann::json attempts = nlohmann::json::array();
    for (const AttemptRecord& record : report.attempt_log) {
        attempts.push_back({{"n", record.attempt}, {"problems", record.problems}});
    }
    const nlohmann::json detail{
        {"stop", id},
        {"op", op},
        {"name", name},
        {"attempts_total", report.attempts},
        // The attempts after the first MaxAttemptRecords - 1 and before the last one.
        {"omitted", report.attempts - static_cast<u32>(report.attempt_log.size())},
        {"attempts", std::move(attempts)}};
    LOG_INFO(Core, "Save state stop attempts: {}",
             detail.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

void RequireNoRenderThread() {
    const auto& split = VideoCommon::GpuSplit::Get();
    if (split.RenderFollowerRunning() && !split.WaitsForRender()) {
        throw std::runtime_error{
            "EDEN_NX2_RENDER_PLAYED is set to 0. Unset it and restart the game."};
    }
}

void RequireSaveStateRenderer(System& system) {
    if (!VideoCore::SaveState::RendererHasSaveStates(system)) {
        throw std::runtime_error{"save states work only with the Vulkan renderer"};
    }
    if (Nx2Debug::VtxHleActive(system.GPU().Renderer())) {
        // The game's NVN objects are on the host then, and no save holds them.
        throw std::runtime_error{"save states do not work with the NVN (VTX-HLE) graphics path"};
    }
}

void RequireNoHostOnlyState() {
    if (auto reason = HostOnlyChecks::Get().FirstReason()) {
        throw Refusal{Refusal::Kind::Moment, *reason};
    }
}

void EndHostOnlyStateForLoad() {
    if (auto reason = HostOnlyChecks::Get().EndForLoad()) {
        throw Refusal{Refusal::Kind::Moment, *reason};
    }
}

} // namespace Core::SaveState
