// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "video_core/host1x/host1x.h"
#include "video_core/savestate/gpu_state.h"

namespace Tests {

struct LoadGpu {
    Core::System& system;
    Kernel::KProcess& process;
    Core::Asid asid;
    std::vector<u8> inline_data;
    std::function<void()> drain;
    std::function<bool()> can_tick;
    std::function<VideoCore::GuestImageStats()> flush_images;
    std::function<VideoCore::GuestImageStats()> drop_images;
    std::function<bool(DAddr, u64)> cpu_write;
    std::function<void(DAddr, u64)> gather;
};

/// A stopped GPU with four device pages at 0x10000 mapped to the same CPU addresses.
void WithLoadGpu(const std::function<void(LoadGpu&)>& test);

} // namespace Tests
