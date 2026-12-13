// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <stop_token>
#include <string>

#include "common/common_types.h"
#include "common/savestate/memory_image.h"

namespace Common::SaveState {

class MemoryStore;

/// While it lives, the store in `store_root` counts one more save or restore of this process
/// that waits for its lock: a cleanup and a pre-fill round give the lock up at their next step.
/// StorePrefill::End holds one while it waits for the pre-fill to end.
class StoreWaiter {
public:
    explicit StoreWaiter(const std::filesystem::path& store_root);
    ~StoreWaiter();
    StoreWaiter(const StoreWaiter&) = delete;
    StoreWaiter& operator=(const StoreWaiter&) = delete;

private:
    std::shared_ptr<MemoryStore> store;
};

struct PrefillOptions {
    u32 threads{2};
    /// The pace of the writes to the store's files.
    u64 write_bytes_per_s{u64{128} << 20};
    /// Guest memory of one round. A round ends with a commit, which makes its pages safe and
    /// gives them a table that a cleanup sees.
    u64 round_bytes{u64{1} << 30};
    /// The pass does not start a round when the disk of the store has less free space.
    u64 min_free_bytes{u64{12} << 30};
    /// The pass stops when the system has less free RAM (it looks every 64 blocks).
    u64 min_available_bytes{u64{1} << 30};
    /// Under this free RAM the pages with data that the pass brought into the working set leave
    /// it again, as the zero pages always do.
    u64 keep_data_available_bytes{u64{2} << 30};
    /// Names the tables of the pass. The tables of other passes go at the end of a whole pass.
    u32 pass{1};
    /// When not empty: one word for each 4 KiB page of the backing memory (index offset / 4096),
    /// kept from one pass to the next: a part of the page's hash, the pass that saw it last and
    /// whether it changed in that pass. A page that changed in this pass and in the pass right
    /// before (`pass` - 1) is not stored. The passes that use it count up from 1.
    std::span<u64> history;
};

struct PrefillStats {
    double ms{};       ///< Wall time of the pass
    double work_ms{};  ///< Thread time of the work, the pace waits left out
    double pace_ms{};  ///< Thread time of the pace waits
    double commit_ms{}; ///< Wall time of the commits of the rounds
    u64 pages{};       ///< Pages that the pass looked at
    u64 zero_pages{};
    u64 new_pages{};   ///< Pages that the store did not have: the pass added them
    u64 shared_pages{}; ///< Pages that the store had
    u64 added_bytes{}; ///< Bytes added to the store's files
    /// Pages with data that changed in this pass and in the pass before (options.history): not
    /// stored, and not looked up in the store.
    u64 churn_pages{};
    u64 page_faults{}; ///< Of the whole process meanwhile
    /// Pages that were in the working set through the backing memory before the read (Windows).
    /// Of the others, the pass gave the zero pages back and kept the pages with data, unless the
    /// free RAM was low.
    u64 resident_pages{};
    u64 given_back_pages{};
    u64 kept_pages{};
    u64 available_start_bytes{};   ///< Free RAM of the system at the start
    u64 working_set_start_bytes{}; ///< Working set of the process at the start
    /// The lowest free RAM and the highest working set that the pass saw.
    u64 available_min_bytes{};
    u64 working_set_max_bytes{};
    u32 rounds{};      ///< Rounds that committed
    u32 threads{};
    bool whole{};      ///< The pass came to the end of the memory
    bool gave_way{};   ///< A save or a restore of this process asked for the store meanwhile
    bool no_disk{};    ///< A round did not start: too little free space
    bool low_ram{};    ///< The pass stopped: too little free RAM
};

/// Puts the pages of `ranges` that the store in `store_root` does not have into it, while the
/// game runs. The game can write a page while the pass reads it. The pass copies each block
/// first and then checks, hashes and stores the copy, so the stored bytes are always the bytes
/// of the hash. A page that the game changed in the read is an entry that no save uses: a save
/// finds a page in the store only by the hash of what memory holds in its stop.
///
/// The pass runs in rounds. Each round holds the store's lock, ends with a commit (the pages are
/// safe on the disk, and a table in "#prefill" next to the slot folders keeps them for a cleanup
/// of any process), and gives the lock to a save or a restore of this process that waits for
/// it, at the next block. The threads of the pass have a low priority (Windows: background
/// mode, for the disk and memory too). False on an error, which leaves the store whole.
[[nodiscard]] bool PrefillMemoryStore(const std::filesystem::path& store_root, const u8* base,
                                      std::span<const MemoryRange> ranges,
                                      const PrefillOptions& options, PrefillStats& stats,
                                      std::stop_token stop, std::string& error);

/// Deletes the tables of the pre-fill in `store_root` and starts a cleanup, which takes out the
/// pages that no slot table uses.
void DropPrefill(const std::filesystem::path& store_root);

} // namespace Common::SaveState
