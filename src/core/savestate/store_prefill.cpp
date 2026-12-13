// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <system_error>

#include "common/logging.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/savestate/file_state.h"
#include "core/savestate/guest_memory.h"
#include "core/savestate/store_prefill.h"

namespace Core::SaveState {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr u64 PageSize = 4096;
/// The report keeps the last passes.
constexpr size_t ReportedPasses = 8;

double Seconds(Clock::duration time) {
    return std::chrono::duration<double>(time).count();
}

nlohmann::json PassJson(u32 pass, const Common::SaveState::PrefillStats& stats, double at_s,
                        double since_last_s) {
    const auto mib = [](u64 bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
    return {{"pass", pass},
            {"at_s", at_s},
            {"since_last_s", since_last_s},
            {"whole", stats.whole},
            {"ms", stats.ms},
            {"work_ms", stats.work_ms},
            {"pace_ms", stats.pace_ms},
            {"commit_ms", stats.commit_ms},
            {"threads", stats.threads},
            {"pages", stats.pages},
            {"zero_pages", stats.zero_pages},
            {"new_pages", stats.new_pages},
            {"shared_pages", stats.shared_pages},
            {"churn_pages", stats.churn_pages},
            {"added_bytes", stats.added_bytes},
            {"added_mib", mib(stats.added_bytes)},
            {"page_faults", stats.page_faults},
            {"rounds", stats.rounds},
            {"resident_pages", stats.resident_pages},
            {"given_back_pages", stats.given_back_pages},
            {"kept_pages", stats.kept_pages},
            {"available_mib_start", mib(stats.available_start_bytes)},
            {"available_mib_min", mib(stats.available_min_bytes)},
            {"working_set_mib_start", mib(stats.working_set_start_bytes)},
            {"working_set_mib_max", mib(stats.working_set_max_bytes)},
            {"gave_way", stats.gave_way},
            {"no_disk", stats.no_disk},
            {"low_ram", stats.low_ram}};
}

} // Anonymous namespace

bool StoreRootHasState(const std::filesystem::path& store_root) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{store_root, ec}) {
        if (!entry.path().filename().string().starts_with('#') && entry.is_directory(ec) &&
            HasStateFiles(entry.path())) {
            return true;
        }
    }
    return false;
}

StorePrefill::Timing StorePrefill::Timing::Default() {
    Timing timing;
    timing.first_delay = 5min;
    timing.interval = 10min;
    return timing;
}

StorePrefill::StorePrefill(System& system_)
    : StorePrefill{[&system = system_] {
                       auto& buffer = system.DeviceMemory().buffer;
                       return Memory{buffer.BackingBasePointer(), GuestMemoryRanges(system),
                                     buffer.BackingSize()};
                   },
                   Timing::Default()} {}

StorePrefill::StorePrefill(std::function<Memory()> memory_, Timing timing_)
    : memory{std::move(memory_)}, timing{std::move(timing_)} {}

StorePrefill::~StorePrefill() {
    Stop();
}

void StorePrefill::Start(const std::filesystem::path& store_root) {
    std::scoped_lock lock{mutex};
    if (started) {
        return;
    }
    started = true;
    ended = false;
    running_pass = false;
    history.clear();
    ends = 0;
    root = store_root;
    start_time = Clock::now();
    last_end = start_time;
    passes = nlohmann::json::array();
    pass_count = 0;
    whole_passes = 0;
    added_bytes = 0;
    error.clear();
    thread = std::jthread{[this, store_root](std::stop_token stop) { Run(stop, store_root); }};
}

bool StorePrefill::WaitUntil(std::stop_token stop, Clock::time_point until, u64 seen_ends) {
    std::unique_lock lock{mutex};
    wake.wait_until(lock, stop, until, [&] { return ends != seen_ends; });
    return !stop.stop_requested() && ends == seen_ends && Clock::now() >= until;
}

void StorePrefill::Run(std::stop_token stop, std::filesystem::path store_root) {
    Common::SetCurrentThreadName("SsPrefill");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    // Tables that an earlier session left (a crash) go: the passes of this one make new ones.
    Common::SaveState::DropPrefill(store_root);
    Clock::time_point next = start_time + timing.first_delay;
    // The End calls that `next` counts with.
    u64 handled_ends = 0;
    for (u32 pass = 1; !stop.stop_requested();) {
        u64 seen_ends = 0;
        {
            std::scoped_lock lock{mutex};
            if (ended) {
                return;
            }
            if (ends != handled_ends) {
                // A save or a load: the store has the pages of the game as it is now.
                next = last_end + timing.interval;
                handled_ends = ends;
            }
            seen_ends = ends;
        }
        if (!WaitUntil(stop, next, seen_ends)) {
            continue;
        }
        // Only a game that has a state. A save makes one.
        if (!StoreRootHasState(store_root)) {
            next = Clock::now() + timing.interval;
            continue;
        }
        const Memory guest = memory();
        Common::SaveState::PrefillOptions options = timing.options;
        options.pass = pass;
        history.resize(guest.backing_size / PageSize);
        options.history = history;
        std::stop_token pass_token;
        double since_last_s = 0.0;
        {
            std::scoped_lock lock{mutex};
            if (ended) {
                return;
            }
            if (ends != seen_ends) {
                // A save or a load came meanwhile: the loop's head moves `next`.
                continue;
            }
            pass_stop = std::stop_source{};
            pass_token = pass_stop.get_token();
            running_pass = true;
            since_last_s = Seconds(Clock::now() - last_end);
        }
        // The end of the session ends the pass too.
        const std::stop_callback end_pass{stop, [this] { pass_stop.request_stop(); }};
        Common::SaveState::PrefillStats stats;
        std::string pass_error;
        const double at_s = Seconds(Clock::now() - start_time);
        const bool ok = Common::SaveState::PrefillMemoryStore(store_root, guest.base, guest.ranges,
                                                              options, stats, pass_token,
                                                              pass_error);
        nlohmann::json report = PassJson(pass, stats, at_s, since_last_s);
        LOG_INFO(Core, "Save state pre-fill of {}: {}", store_root.generic_string(), report.dump());
        {
            std::scoped_lock lock{mutex};
            running_pass = false;
            passes.push_back(std::move(report));
            if (passes.size() > ReportedPasses) {
                passes.erase(passes.begin());
            }
            ++pass_count;
            added_bytes += stats.added_bytes;
            if (stats.whole) {
                ++whole_passes;
                last_whole_end = Clock::now();
            }
            if (ends == seen_ends) {
                last_end = Clock::now();
            }
            if (!ok) {
                error = pass_error;
            } else if (stats.no_disk) {
                error = "too little free disk space";
            } else if (stats.whole) {
                error.clear();
            }
        }
        wake.notify_all();
        ++pass;
        if (!ok) {
            LOG_WARNING(Core, "Save state pre-fill of {} stops: {}", store_root.generic_string(),
                        pass_error);
            return;
        }
        // After too little free disk space, the next pass looks again.
        next = Clock::now() + timing.interval;
    }
}

nlohmann::json StorePrefill::Report(const char* why, Clock::time_point asked) {
    const auto now = Clock::now();
    nlohmann::json report{
        {"state", "policy"},
        {"why", why},
        {"end_wait_ms", std::chrono::duration<double, std::milli>(now - asked).count()},
        {"since_start_s", Seconds(now - start_time)},
        {"pass_count", pass_count},
        {"whole_passes", whole_passes},
        {"since_whole_pass_s",
         whole_passes != 0 ? nlohmann::json(Seconds(now - last_whole_end)) : nullptr},
        {"added_bytes", added_bytes},
        {"added_mib", static_cast<double>(added_bytes) / (1024.0 * 1024.0)},
        {"passes", passes}};
    if (!error.empty()) {
        report["error"] = error;
    }
    return report;
}

nlohmann::json StorePrefill::End(const char* why) {
    const auto asked = Clock::now();
    // A second caller waits for the end that the first one runs.
    const std::scoped_lock one_end{ending};
    std::unique_lock lock{mutex};
    if (!started) {
        return {{"state", "not started"}};
    }
    if (ended) {
        return {{"state", "ended before"}};
    }
    ++ends;
    last_end = asked;
    const std::filesystem::path store_root = root;
    // As a waiter of the store, End also makes a cleanup of this process give the lock up. The
    // pass ends at its next block, after the commit of its round.
    const Common::SaveState::StoreWaiter waiter{store_root};
    pass_stop.request_stop();
    wake.notify_all();
    wake.wait(lock, [&] { return !running_pass; });
    return Report(why, asked);
}

void StorePrefill::Drop() {
    std::filesystem::path store_root;
    {
        std::scoped_lock lock{mutex};
        if (!started || root.empty()) {
            return;
        }
        store_root = root;
    }
    Common::SaveState::DropPrefill(store_root);
}

void StorePrefill::Stop() {
    // An End that runs ends first.
    const std::scoped_lock one_end{ending};
    std::jthread running;
    {
        std::scoped_lock lock{mutex};
        running = std::move(thread);
        ended = true;
    }
    running.request_stop();
    wake.notify_all();
    if (running.joinable()) {
        running.join();
    }
    std::filesystem::path store_root;
    {
        std::scoped_lock lock{mutex};
        store_root = std::exchange(root, {});
        started = false;
        ended = false;
    }
    if (!store_root.empty()) {
        Common::SaveState::DropPrefill(store_root);
    }
}

u32 StorePrefill::PassCount() {
    std::scoped_lock lock{mutex};
    return pass_count;
}

nlohmann::json StorePrefill::Passes() {
    std::scoped_lock lock{mutex};
    return passes;
}

} // namespace Core::SaveState
