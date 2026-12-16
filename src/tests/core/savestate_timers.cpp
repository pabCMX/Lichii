// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core_timing.h"
#include "core/savestate/timers.h"

namespace {

using namespace std::chrono_literals;
using Core::Timing::CoreTiming;
using Core::Timing::EventType;

std::shared_ptr<EventType> Type(std::string name) {
    return Core::Timing::CreateEvent(std::move(name),
                                     [](s64, std::chrono::nanoseconds)
                                         -> std::optional<std::chrono::nanoseconds> {
                                         return std::nullopt;
                                     });
}

} // Anonymous namespace

TEST_CASE("A load sets the timers that the list names and keeps the others at their distance",
          "[savestate]") {
    CoreTiming timing;
    const auto listed = Type("listed");
    const auto listed_idle = Type("listed, no event in the file");
    const auto other = Type("other");
    timing.ScheduleLoopingEvent(70000ns, 16ms, listed, true);
    timing.ScheduleEvent(71000ns, listed_idle, true);
    timing.ScheduleLoopingEvent(72000ns, 5ms, other, true);

    // The file has two events for the first type, both due 100 ns after its stop at 1000.
    std::vector<CoreTiming::PendingEvent> loaded{
        {.name = "listed", .time_ns = 1100, .reschedule_ns = 4000, .fifo_order = 9,
         .type = listed},
        {.name = "listed", .time_ns = 1100, .reschedule_ns = 0, .fifo_order = 7, .type = listed}};
    const std::array types{listed, listed_idle};
    // This machine stopped at 60000: the other event was due 12000 ns after that.
    const nlohmann::json report =
        Core::SaveState::SetLoadedTimers(timing, std::move(loaded), types, 60000, 1000);
    INFO(report.dump());
    REQUIRE(report["guest_time_ns"] == 1000);
    REQUIRE(report["events_from_the_file"] == 2);
    REQUIRE(report["events_of_this_machine_that_stayed"] == nlohmann::json::array({"other"}));

    const std::vector<CoreTiming::PendingEvent> now = timing.ListPendingEvents();
    REQUIRE(now.size() == 3);
    REQUIRE(now[0].type == listed);
    REQUIRE(now[0].time_ns == 1100);
    REQUIRE(now[0].reschedule_ns == 0);
    REQUIRE(now[0].fifo_order == 7);
    REQUIRE(now[1].type == listed);
    REQUIRE(now[1].time_ns == 1100);
    REQUIRE(now[1].reschedule_ns == 4000);
    REQUIRE(now[1].fifo_order == 9);
    REQUIRE(now[2].type == other);
    REQUIRE(now[2].time_ns == 13000);
    REQUIRE(now[2].reschedule_ns == std::chrono::nanoseconds{5ms}.count());
}

TEST_CASE("Restored events with the same deadline fire in saved FIFO order", "[savestate]") {
    CoreTiming timing;
    timing.SetMulticore(false);
    std::vector<int> fired;
    const auto event = [&](int id) {
        return Core::Timing::CreateEvent(std::to_string(id), [&, id](s64, std::chrono::nanoseconds)
                                               -> std::optional<std::chrono::nanoseconds> {
            fired.push_back(id);
            return std::nullopt;
        });
    };
    const std::array types{event(9), event(7)};
    std::vector<CoreTiming::PendingEvent> loaded{
        {.name = "9", .time_ns = 0, .fifo_order = 9, .type = types[0]},
        {.name = "7", .time_ns = 0, .fifo_order = 7, .type = types[1]}};
    const auto report = Core::SaveState::SetLoadedTimers(timing, std::move(loaded), types, 0, 0);
    REQUIRE(report["events_from_the_file"] == 2);
    timing.Advance();
    CHECK(fired == std::vector<int>{7, 9});
}
