// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <nlohmann/json.hpp>

namespace Core {
class System;
}

namespace Core::SaveState {

/// The part of a census that reads only the kernel: the game's threads, its handles, the
/// kernel objects with their places, and the game's memory map. It makes no stop of its own:
/// the machine must be stopped. The kernel image test uses it to show that a kernel loaded
/// from another boot can be walked from end to end.
[[nodiscard]] nlohmann::json KernelCensusAtStop(System& system);

} // namespace Core::SaveState
