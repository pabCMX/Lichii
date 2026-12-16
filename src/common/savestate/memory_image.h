// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "common/common_types.h"

namespace Common::SaveState {

class Progress;

/// A piece of a memory buffer, as an offset from its base.
struct MemoryRange {
    u64 offset{};
    u64 size{};

    bool operator==(const MemoryRange&) const = default;
};

/// Where the time of a write or a restore went, and how the pass ran. `pass_ms` is the wall
/// time of the pass over the blocks. The `work` times are sums over the host threads of the
/// pass.
struct MemoryImageTimes {
    double pass_ms{};
    /// The hash of the pages that are not all zero, with the look-up in the store's index.
    double work_hash_ms{};
    /// The check of each page for zeros, which is the first read of each page.
    double work_zero_ms{};
    /// Write: the packing of the new pages of a block and its copy into the buffer of its
    /// thread. Restore: the unpacking.
    double work_zstd_ms{};
    /// Write: the writes of the new pages to the store's files, one file for each thread.
    /// Restore: the reads from the store.
    double work_file_ms{};
    double work_copy_ms{}; ///< Restore only: the copy into memory
    u64 page_faults{};     ///< Of the whole process meanwhile
    u32 threads{};         ///< Host threads of the pass
    u64 file_writes{};     ///< Write only: the write calls for the new pages
    bool unbuffered{};     ///< Write only: the store's file bypassed the system's file cache
    /// Write: the build of the store's index from the slot tables, in the pass's stop. It is 0
    /// when the index was in RAM from an earlier save.
    double index_ms{};
    /// Write: the commit after the pass: the flush of the new pages to the disk, the store's
    /// frame table and the slot table.
    double commit_ms{};
};

struct MemoryImageStats {
    u64 raw_bytes{};       ///< Bytes of memory that the image holds
    u64 pages{};           ///< 4 KiB pages of memory that the image holds
    u64 zero_pages{};      ///< Of them, all zero: not in the store
    u64 blocks{};          ///< 256 KiB blocks (the last block of a range can be shorter)
    u64 restored_blocks{}; ///< Restore only: blocks with pages written back
    double ms{};
    MemoryImageTimes times;

    u64 available_start_bytes{}; ///< Available physical memory at the start of the pass

    // Write only.
    u64 new_pages{};    ///< Pages that the store did not have: this save added them
    u64 snapshot_blocks{}; ///< Blocks that the pass read from a BlockSnapshot
    u64 shared_pages{}; ///< Pages that the store had, from an earlier save or this one
    u64 shared_in_save_pages{}; ///< Of the shared pages, copies of a page new in this save
    u64 added_bytes{};       ///< Bytes that this save added to the store's files
    u64 table_bytes{};       ///< Bytes of the slot table (the slot's own file)
    u64 store_bytes{};       ///< Bytes of the store's files after the save
    u64 index_bytes{};       ///< Bytes of RAM of the store's index
    u64 index_pages{};       ///< Pages in the store's index

    // Restore only.
    u64 fetched_pages{};         ///< Pages read from the store
    u64 zeroed_pages{};          ///< Pages that the restore made zero
    u64 frames_read{};           ///< Frames of the store that were read and unpacked
    u64 read_bytes{};            ///< Bytes read from the store
};

/// Flush a state file or the entries of a POSIX state directory.
[[nodiscard]] bool SyncStatePath(const std::filesystem::path& path);

/// Windows writes the move through. On POSIX the caller syncs the parent after both moves.
void RenameStateFolder(const std::filesystem::path& from, const std::filesystem::path& to,
                       std::error_code& error);

/// A save's new content: in the store's files, but not yet safe on the disk, and with no slot
/// table. It holds the store's lock from PrepareMemoryImage (or WriteMemoryImage) to Settle(),
/// which tells the store that the caller has put the slot table where it stays: a cleanup can
/// run then.
/// When a write is not committed, the store forgets what it has in RAM and reads its files
/// again at the next use.
class PendingImage {
public:
    PendingImage();
    ~PendingImage();
    PendingImage(const PendingImage&) = delete;
    PendingImage& operator=(const PendingImage&) = delete;

    void Settle();

private:
    friend struct ImageAccess;
    struct State;
    std::unique_ptr<State> state;
};

/// The lock of the store of a slot table, for a load. A load takes it before it stops the game,
/// as a save takes the store's lock in PrepareMemoryImage, so that saves and loads take their
/// locks in one order. ReadMemoryImageRanges and RestoreMemoryImage of the same thread use it.
class MemoryStoreLock {
public:
    explicit MemoryStoreLock(const std::filesystem::path& table);
    ~MemoryStoreLock();

    /// False when the table has no store or its lock could not be taken: the load refuses
    /// then, before it stops the game.
    [[nodiscard]] bool Usable() const;

    /// The first read checks the table against the store and the size of guest memory.
    /// The ranges and the table stay valid for this load while the store is locked.
    [[nodiscard]] std::optional<std::span<const MemoryRange>> ReadRanges(u64 memory_size,
                                                                        std::string& error);
    /// Leave the page-aligned range `keep` untouched when another image restores it.
    [[nodiscard]] bool Restore(u8* base, u64 memory_size, MemoryImageStats& stats,
                               std::string& error, std::vector<MemoryRange>* restored = nullptr,
                               Progress* progress = nullptr, MemoryRange keep = {});

    MemoryStoreLock(const MemoryStoreLock&) = delete;
    MemoryStoreLock& operator=(const MemoryStoreLock&) = delete;

private:
    struct State;
    std::unique_ptr<State> state;
};

/// The memory image of a save state. Memory is cut into 4 KiB pages. A page that is all zero is
/// not stored. Every other page is stored by the hash of its content in the store that all the
/// slots of a folder share: a page that the store has already is not stored again. The slot
/// keeps only its slot table (`table`): the ranges and the hash and place of each page.
///
/// The store is the folder "#store" in `store_root`. Each save thread packs new pages in
/// 256 KiB blocks with Zstandard and adds one file to the store. After Settle(), a background
/// thread removes data that no slot table uses.
///
/// WriteMemoryImage runs in the stop of a save: it finds the new pages and writes them. The
/// commit can come after the stop: it makes the pages safe on the disk and writes the slot
/// table. A save that fails at any step, or that a crash or a power loss cuts, leaves every
/// slot table that exists whole and loadable.
///
/// On Windows the store's files bypass the system's file cache.
/// Takes the store's lock and builds its index in RAM when it is not there. A save calls it
/// before it stops the game, so that the stop does not wait for another process or for the
/// index. WriteMemoryImage calls it when the caller did not.
[[nodiscard]] bool PrepareMemoryImage(const std::filesystem::path& store_root,
                                      PendingImage& pending, std::string& error);

/// Copies of the blocks of a memory pass (WriteMemoryImage over `ranges` at `base`) that have a
/// page in one of `unstable`, taken when it is made. A save makes it before anything can change
/// those pages while its pass runs (a save's kernel image runs beside its pass and takes the
/// light locks of kernel objects in the slab heaps), and gives it to the pass with the same
/// ranges: the pass reads those blocks from it and not from memory.
class BlockSnapshot {
public:
    BlockSnapshot(const u8* base, std::span<const MemoryRange> ranges,
                  std::span<const MemoryRange> unstable);
    /// The copy of the block of the pass at `offset`, or null.
    [[nodiscard]] const u8* Find(u64 offset) const;
    [[nodiscard]] u64 Blocks() const {
        return offsets.size();
    }

private:
    std::vector<u64> offsets; ///< In order
    std::vector<u8> bytes;    ///< 256 KiB for each block, the last of a range can use less
};

/// `snapshot`, when given, was made from the same `base` and `ranges`: the pass reads its blocks
/// from it. `progress`, when given, moves
/// with the blocks of the pass.
[[nodiscard]] bool WriteMemoryImage(const std::filesystem::path& store_root, const u8* base,
                                    std::span<const MemoryRange> ranges, PendingImage& pending,
                                    MemoryImageStats& stats, std::string& error,
                                    const BlockSnapshot* snapshot = nullptr,
                                    Progress* progress = nullptr);

[[nodiscard]] bool CommitMemoryImage(PendingImage& pending, const std::filesystem::path& table,
                                     MemoryImageStats& stats, std::string& error);

/// The ranges that a slot table holds. It fails when the table is not whole, when its store is
/// not there, when the store lacks a page of it, or when a range does not fit in a buffer of
/// `memory_size` bytes. A caller checks an image with it before it starts a restore that cannot
/// be undone. The store is the folder "#store" next to the table's folder or up to two folders
/// above it.
[[nodiscard]] std::optional<std::vector<MemoryRange>> ReadMemoryImageRanges(
    const std::filesystem::path& table, u64 memory_size, std::string& error);

/// Writes the image's memory back to base + offset, in a buffer of `memory_size` bytes. A page
/// whose memory already has the saved content is not touched, so a restore soon after the save
/// is fast. Each page from the store is checked against its hash before it is written.
/// `restored`, when given, gets the pages that were written, joined into pieces inside a block,
/// in the order of the memory. On an error the memory can be partly restored. `progress` is as
/// for WriteMemoryImage.
[[nodiscard]] bool RestoreMemoryImage(const std::filesystem::path& table, u8* base,
                                      u64 memory_size, MemoryImageStats& stats,
                                      std::string& error,
                                      std::vector<MemoryRange>* restored = nullptr,
                                      Progress* progress = nullptr);

/// Builds the index of the store in `store_root` on its own host thread, once, so that the
/// first save of a game does not build it in its stop. Releases idle stores of other games.
void PrepareMemoryStoreLater(const std::filesystem::path& store_root);

/// Starts a cleanup of the store in `store_root` on its own host thread, for example after a
/// slot was deleted. It does nothing when the folder has no store.
void CleanUpMemoryStoreLater(const std::filesystem::path& store_root);

/// For tests. CleanUpMemoryStoreNow runs a cleanup and returns when it is done (false when it
/// did not run). ForgetMemoryStores drops every store that this process has open, as a new
/// process would find the files.
bool CleanUpMemoryStoreNow(const std::filesystem::path& store_root);
void ForgetMemoryStores();
bool HasMemoryStoreForTests(const std::filesystem::path& store_root);

/// Runs `pass` on a separate thread and `here` on this thread. Waits for both before rethrowing
/// any exception, with priority given to `here`. If the thread cannot start, this thread runs
/// `pass` first and then `here`.
void RunWithMemoryPass(const std::function<void()>& pass, const std::function<void()>& here);

/// For tests of a failed pack write. With `fail` set, each try to write a buffer to a pack file
/// calls it first, under a lock: a code other than 0 fails the try with that error code, 0 lets
/// it write. An empty function ends it.
void SetPackWriteFailuresForTests(std::function<u32()> fail);

} // namespace Common::SaveState
