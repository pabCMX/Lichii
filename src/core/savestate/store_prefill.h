// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/common_types.h"
#include "common/savestate/memory_image.h"
#include "common/savestate/store_prefill.h"

namespace Core {
class System;
}

namespace Core::SaveState {

/// True when a folder in `store_root` (the folder of a game's slots) has a whole state. The
/// folders whose name starts with '#' (the store, the pre-fill's tables) do not count.
[[nodiscard]] bool StoreRootHasState(const std::filesystem::path& store_root);

/// The pre-fill of the store of the game's slots while the game runs: a host thread puts the
/// pages of guest memory into the store in passes (Common::SaveState::PrefillMemoryStore), so
/// that a save finds most of its pages there and its stop is as short as that of a save right
/// after another. The Manager has one. A pass runs only while a slot folder of the game has a
/// whole state: the first pass 5 min after the game starts, then one each 10 min after the last
/// pass, save or load. A page whose content changed in each of the last two passes is not
/// stored.
class StorePrefill {
public:
    /// Guest memory as a pass reads it.
    struct Memory {
        const u8* base{};
        std::vector<Common::SaveState::MemoryRange> ranges;
        u64 backing_size{};
    };
    /// When the passes run. Default gives the times above.
    struct Timing {
        std::chrono::steady_clock::duration first_delay{};
        /// From the end of a pass, a save or a load to the next pass
        std::chrono::steady_clock::duration interval{};
        Common::SaveState::PrefillOptions options;

        [[nodiscard]] static Timing Default();
    };

    explicit StorePrefill(System& system_);
    /// For tests: `memory` gives guest memory at each pass.
    StorePrefill(std::function<Memory()> memory_, Timing timing_);
    ~StorePrefill();
    StorePrefill(const StorePrefill&) = delete;
    StorePrefill& operator=(const StorePrefill&) = delete;

    /// Starts the passes into the store in `store_root`, once a session.
    void Start(const std::filesystem::path& store_root);

    /// A save or a load of a slot calls it before it takes the store's lock: the pass that runs
    /// ends after the commit of its round, and the next pass comes one interval later. Returns
    /// what the pre-fill did, for the report.
    nlohmann::json End(const char* why, bool hold = false);
    /// End with hold blocks new passes through a load. Only resume a usable session.
    void Resume();

    /// Deletes the tables of the pre-fill and starts a cleanup of the store, which takes out the
    /// pages that no slot uses. A save or a load calls it at its end: after a save, the cleanup
    /// keeps the pages that the save found in the store.
    void Drop();

    /// The end of a session: the passes end, Drop, and a later Start runs again.
    void Stop();

    /// For tests: the passes that ran in this session, and the reports of the last ones.
    [[nodiscard]] u32 PassCount();
    [[nodiscard]] nlohmann::json Passes();

private:
    using Clock = std::chrono::steady_clock;

    void Run(std::stop_token stop, std::filesystem::path root);
    void RunPass(std::stop_token stop, const std::filesystem::path& store_root, u64 seen_ends,
                 u32& pass);
    /// Waits until `until` or a stop, or an End meanwhile. True at `until`.
    bool WaitUntil(std::stop_token stop, Clock::time_point until, u64 seen_ends);
    nlohmann::json Report(const char* why, Clock::time_point asked);

    std::function<Memory()> memory;
    Timing timing;
    std::mutex ending; ///< Held for a whole End
    std::mutex mutex;
    std::condition_variable_any wake;
    std::jthread thread;
    std::filesystem::path root;
    bool started{};
    bool ended{};       ///< Stop ended the passes
    bool running_pass{};
    bool held{};
    u64 ends{};         ///< End calls in this session
    std::stop_source pass_stop;
    Clock::time_point start_time;
    Clock::time_point last_end; ///< Of the last pass, save or load
    /// What the passes did: the report of End. The thread writes it, with `mutex`.
    nlohmann::json passes = nlohmann::json::array();
    u32 pass_count{};
    u32 whole_passes{};
    u64 added_bytes{};
    Clock::time_point last_whole_end;
    std::string error;
    /// PrefillOptions::history
    std::vector<u64> history;
};

} // namespace Core::SaveState
