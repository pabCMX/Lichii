// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <stdexcept>

#include <fmt/format.h>

#include "core/core.h"
#include "core/savestate/manager.h"
#include "core/savestate/store_prefill.h"
#include "video_core/savestate/gpu_state.h"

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
    bool done = true;
    stop.OnGpuThread([&] { done = VideoCore::SaveState::WaitFenceWork(system, FenceWaitLimit); });
    if (!done) {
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
    gate.Start();
    std::scoped_lock lock{operation};
    started = true;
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

std::unique_lock<std::mutex> Manager::FileSession() {
    std::unique_lock lock{operation};
    if (!started) {
        throw std::runtime_error{"no game is running"};
    }
    if (!system.IsMulticore()) {
        throw std::runtime_error{"save states need multicore CPU emulation"};
    }
    return lock;
}

} // namespace Core::SaveState
