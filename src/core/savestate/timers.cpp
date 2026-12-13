// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>

#include "core/savestate/timers.h"

namespace Core::SaveState {

namespace {

using json = nlohmann::json;
using PendingEvent = Timing::CoreTiming::PendingEvent;

} // Anonymous namespace

json SetLoadedTimers(Timing::CoreTiming& timing, std::vector<PendingEvent> loaded,
                     std::span<const std::shared_ptr<Timing::EventType>> types, s64 own_stop_ns,
                     s64 file_stop_ns) {
    const size_t from_the_file = loaded.size();
    json stayed = json::array();
    for (PendingEvent& event : timing.ListPendingEvents()) {
        if (std::ranges::find(types, event.type) != types.end()) {
            continue;
        }
        event.time_ns += file_stop_ns - own_stop_ns;
        stayed.push_back(event.name);
        loaded.push_back(std::move(event));
    }
    timing.SetPendingEvents(loaded);
    return {{"guest_time_ns", file_stop_ns},
            {"types_in_the_list", types.size()},
            {"events_from_the_file", from_the_file},
            {"events_of_this_machine_that_stayed", std::move(stayed)}};
}

} // namespace Core::SaveState
