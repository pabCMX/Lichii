// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace Tegra {

/// Conditions that determine whether a save state can carry a suspended GPU channel.
struct SuspendedChannelView {
    bool list_copy{};
    /// A semaphore acquire needs a mapped word that does not yet meet the acquire.
    bool mapped{};
    bool met{};
    /// A release the engines ran latched this channel (Nx2SemaphoreWaiters).
    bool latched{};
    /// The page of the word may hold GPU writes (Nx2MayBeGpuWritten): the buffer cache can hold
    /// a newer copy, and the fence thread can still write the word. The GPU thread's own poll
    /// does not trust the word in memory then: it drains and flushes first.
    bool gpu_written_page{};
    /// The split's front sent a QMD release that it could not value, and it has not landed.
    bool unnoted_releases{};
    /// A release to the word may still be in the queue.
    bool queued{};
    /// Payload releases wait for a fence operation in the caches (delayed fence operations,
    /// High GPU accuracy or the Balanced and Accurate fence settings).
    bool delayed_fences{};
    /// The channel waits in the fence handshake of a list entry (DmaPusher::signal_sync).
    bool sync_pending{};
    /// A method's data continues after the acquire (a method count left, a parked split method),
    /// or an engine's inline upload started and has not received all its data. Neither wait
    /// qualifies as a carried acquire.
    bool mid_command{};
    bool upload_in_flight{};
    /// The GPU thread split runs: only then does the front note the releases sent to a word
    /// (GpuSplit::QueuedSemaphoreWriteAt), which the carry rule needs.
    bool split_active{};
};

/// Whether a save state can carry this wait: an acquire whose release
/// nothing on the host holds, so the game owes it and the game is in the state. A list copy, a
/// release held by the host or one that cannot be told apart is not carried.
[[nodiscard]] inline bool IsCarriedWait(const SuspendedChannelView& view) {
    return !view.list_copy && view.split_active && view.mapped && !view.latched && !view.met &&
           !view.gpu_written_page && !view.queued && !view.unnoted_releases &&
           !view.delayed_fences && !view.sync_pending && !view.mid_command &&
           !view.upload_in_flight;
}

} // namespace Tegra
