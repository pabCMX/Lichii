// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace Common::SaveState {

/// All host threads, at most 32. The game is stopped while a pass runs.
inline size_t WorkerCount() {
    static const size_t count = [] {
        return std::clamp<size_t>(std::thread::hardware_concurrency(), 1, 32);
    }();
    return count;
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
    const auto work = [&](size_t worker) {
        for (size_t i = next.fetch_add(1); i < count; i = next.fetch_add(1)) {
            func(i, worker);
        }
        finish(worker);
    };
    const size_t workers = (std::min)(WorkerCount(), count);
    if (workers <= 1) {
        work(0);
        return;
    }
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t worker = 0; worker < workers; ++worker) {
        try {
            threads.emplace_back(work, worker);
        } catch (const std::system_error&) {
            // No more threads: this thread does the rest as the next worker.
            break;
        }
    }
    const size_t started = threads.size();
    if (started < workers) {
        try {
            work(started);
        } catch (...) {
            for (std::thread& thread : threads) {
                thread.join();
            }
            throw;
        }
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    // A worker that did not start finishes as one that found nothing left.
    for (size_t worker = started + 1; worker < workers; ++worker) {
        finish(worker);
    }
}

template <typename Func>
void ParallelFor(size_t count, Func&& func) {
    ParallelFor(count, std::forward<Func>(func), [](size_t) {});
}

} // namespace Common::SaveState
