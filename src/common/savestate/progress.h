// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <atomic>

#include "common/common_types.h"

namespace Common::SaveState {

/// How far a save or a load is, for a progress display. The save or the load moves it through
/// its steps, the memory pass in a step moves it with its pieces, and a frontend reads Percent
/// from any thread (a timer of the window).
class Progress {
public:
    /// From 0 to 100. It never goes down.
    [[nodiscard]] u32 Percent() const {
        return percent.load(std::memory_order_relaxed);
    }

    /// Ends the step before (Percent is at least where it ended) and starts one that ends at
    /// `end` percent. Called by the thread of the save or the load.
    void Step(u32 end) {
        Raise(step_end.load(std::memory_order_relaxed));
        step_begin.store(Percent(), std::memory_order_relaxed);
        step_end.store((std::min)(end, u32{100}), std::memory_order_relaxed);
        pieces_done.store(0, std::memory_order_relaxed);
        pieces_total.store(0, std::memory_order_relaxed);
    }

    /// A memory pass in the current step: the count of its pieces, before the first one.
    void Pieces(u64 total) {
        pieces_done.store(0, std::memory_order_relaxed);
        pieces_total.store(total, std::memory_order_relaxed);
    }

    /// A piece of the pass is done. Called by the threads of the pass.
    void PieceDone() {
        const u64 total = pieces_total.load(std::memory_order_relaxed);
        if (total == 0) {
            return;
        }
        const u64 done = (std::min)(pieces_done.fetch_add(1, std::memory_order_relaxed) + 1, total);
        const u32 begin = step_begin.load(std::memory_order_relaxed);
        const u32 end = step_end.load(std::memory_order_relaxed);
        if (end > begin) {
            Raise(begin + static_cast<u32>(u64{end - begin} * done / total));
        }
    }

    /// The save or the load is at its end.
    void Done() {
        Raise(100);
    }

private:
    void Raise(u32 value) {
        u32 now = percent.load(std::memory_order_relaxed);
        while (now < value && !percent.compare_exchange_weak(now, value, std::memory_order_relaxed)) {
        }
    }

    std::atomic<u32> percent{};
    std::atomic<u32> step_begin{};
    std::atomic<u32> step_end{};
    std::atomic<u64> pieces_done{};
    std::atomic<u64> pieces_total{};
};

} // namespace Common::SaveState
