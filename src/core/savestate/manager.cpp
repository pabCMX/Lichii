// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <stdexcept>

#include <fmt/format.h>

#include "core/core.h"
#include "core/savestate/manager.h"
#include "core/savestate/store_prefill.h"

namespace Core::SaveState {

namespace {

using Clock = std::chrono::steady_clock;

/// The fence thread's work follows the host GPU, which is a few frames behind at most.
constexpr std::chrono::seconds FenceWaitLimit{5};

} // Anonymous namespace

double WaitFenceWork(System& system, StopPoint& stop) {
    if (stop.TakeFencesDrained()) {
        return 0.0;
    }
    const auto start = Clock::now();
    if (!stop.DrainFences(start + FenceWaitLimit)) {
        throw Refusal{Refusal::Kind::Busy,
                      fmt::format("the GPU did not come to rest: its fence work took over {} s, or "
                                  "it still had work queued or a syncpoint action waiting",
                                  FenceWaitLimit.count())};
    }
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

Manager::Manager(System& system_)
    : system{system_}, gate{system_}, prefill{std::make_unique<StorePrefill>(system_)} {}

Manager::~Manager() = default;

void Manager::Start() {
    std::scoped_lock lock{operation};
    started = gate.Start();
}

void Manager::Stop() {
    // The pre-fill reads guest memory: it ends before the game's memory goes.
    prefill->Stop();
    {
        std::scoped_lock lock{operation};
        started = false;
    }
    gate.Stop();
}

void Manager::AfterShutdown() {
    gate.Reset();
}

std::pair<std::unique_lock<std::mutex>, std::unique_lock<std::mutex>> Manager::FileSession() {
    std::unique_lock lock{operation};
    if (!started) {
        throw std::runtime_error{"the save state service gate is not available"};
    }
    if (!system.IsMulticore()) {
        throw std::runtime_error{"save states need multicore CPU emulation"};
    }
    std::unique_lock threads_lock{threads, std::try_to_lock};
    if (!threads_lock) {
        throw Refusal{Refusal::Kind::Busy, "a bug report reads the game's threads"};
    }
    return {std::move(lock), std::move(threads_lock)};
}

} // namespace Core::SaveState
