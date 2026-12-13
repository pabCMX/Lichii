// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <span>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/common_types.h"
#include "core/core_timing.h"

namespace Core::SaveState {

/// The end of the timer part of a load from another boot. An event type is a callback of an
/// object of this process, so only its owner can say which type of this machine an event of
/// the file belongs to: the owner names the type in its host state list (HostCapture::Timer).
///
/// `types` are the types that the list named, and `loaded` the events that the file has for
/// them, with the file's due times. Every other scheduled event of this machine stays, like
/// the state of its owner, at its distance from the stop: guest time goes on from
/// `file_stop_ns` (the stop of the saving boot) and not from `own_stop_ns`.
///
/// Core timing must be paused. The caller sets guest time to `file_stop_ns`
/// (StopPoint::SetGuestTimeNs). The report has the counts and the names of the events that
/// stayed.
[[nodiscard]] nlohmann::json SetLoadedTimers(
    Timing::CoreTiming& timing, std::vector<Timing::CoreTiming::PendingEvent> loaded,
    std::span<const std::shared_ptr<Timing::EventType>> types, s64 own_stop_ns,
    s64 file_stop_ns);

} // namespace Core::SaveState
