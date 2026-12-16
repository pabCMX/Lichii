// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <new>
#include <system_error>
#include <thread>
#include <utility>

namespace Common::SaveState {

/// All host threads, at most 32. The game is stopped while a pass runs.
inline size_t WorkerCount() {
    static const size_t count = [] {
        return std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 32);
    }();
    return count;
}

/// Tests can make the next launch fail after this many successful starts on this thread.
inline thread_local int starts_before_failure = -1;

template <typename Thread, typename Func>
bool TryStart(Thread& thread, Func&& func) noexcept {
    try {
        if (starts_before_failure == 0) {
            starts_before_failure = -1;
            return false;
        }
        if (starts_before_failure > 0) {
            --starts_before_failure;
        }
        thread = Thread{std::forward<Func>(func)};
        return true;
    } catch (const std::system_error&) {
        return false;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

/// The caller and the threads that started drain the same queue.
template <typename Func>
size_t RunWorkers(size_t count, Func&& func) {
    count = (std::min)(count, size_t{32});
    std::array<std::thread, 31> threads;
    std::exception_ptr failure;
    std::atomic_flag failed{};
    const auto run = [&](size_t worker) {
        try {
            func(worker);
        } catch (...) {
            if (!failed.test_and_set()) {
                failure = std::current_exception();
            }
        }
    };
    size_t started = 1;
    for (; started < count; ++started) {
        if (!TryStart(threads[started - 1], [&, started] { run(started); })) {
            break;
        }
    }
    run(0);
    for (size_t i = 1; i < started; ++i) {
        threads[i - 1].join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    return started;
}

/// Calls func(i, worker) for i in [0, count) on several host threads, in no order, and waits
/// for all of them. A thread takes the next i when it is done with one, and calls
/// finish(worker) when no i is left. `worker` is below WorkerCount(), and one worker is one
/// thread.
template <typename Func, typename Finish>
void ParallelFor(size_t count, Func&& func, Finish&& finish) {
    if (count == 0) {
        return;
    }
    std::atomic<size_t> next{0};
    const size_t workers = (std::min)(WorkerCount(), count);
    const size_t started = RunWorkers(workers, [&](size_t worker) {
        try {
            for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
                func(i, worker);
            }
            finish(worker);
        } catch (...) {
            next.store(count);
            throw;
        }
    });
    for (size_t worker = started; worker < workers; ++worker) {
        finish(worker);
    }
}

template <typename Func>
void ParallelFor(size_t count, Func&& func) {
    ParallelFor(count, std::forward<Func>(func), [](size_t) {});
}

} // namespace Common::SaveState
