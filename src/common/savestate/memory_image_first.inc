// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// memory_image.cpp includes this file inside Common::SaveState so that the pre-fill
// can use the store's internal types.

namespace {

/// The threads of a pre-fill: low priority, and on Windows background mode, which also lowers
/// the priority of their disk work and of the pages they bring into memory.
void EnterBackgroundMode() {
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#endif
}

/// Bit k: page k of the `pages` pages of the backing memory at `base + offset` is in the
/// working set through that address. Not Windows, or when the host cannot tell: all of them, so
/// that a pass gives no page back.
u64 InWorkingSet(const u8* base, u64 offset, u64 pages) {
    const u64 all = pages >= 64 ? ~u64{0} : (u64{1} << pages) - 1;
#ifdef _WIN32
    // A page of a buffer that is not page aligned spans two host pages.
    if (reinterpret_cast<uintptr_t>(base) % PageSize != 0) {
        return all;
    }
    return PagesInWorkingSet(base + offset, pages).value_or(all);
#else
    static_cast<void>(base);
    static_cast<void>(offset);
    return all;
#endif
}

/// A word of PrefillOptions::history: bits 32 to 63 are of the page's content (bit 32 always set,
/// so that a word is never 0, the word of a page that no pass saw), bits 1 to 31 the number of the
/// pass that saw it last, bit 0 "changed in that pass".
u64 HistoryMark(const PageHash& hash) {
    return (hash.lo | 1u) << 32;
}
/// The mark of a zero page. A page with data can have it too: then a change goes unseen, and the
/// page is stored as before.
constexpr u64 ZeroMark = u64{1} << 32;

/// Notes the page's content in its word of the history, in pass `pass`. True when the page changed
/// in this pass and in the pass right before it. A pass that a save cut, or that the page was not
/// in, breaks the run.
bool NoteChange(u64& word, u64 mark, u32 pass) {
    constexpr u64 PassMask = 0x7fff'ffff;
    const bool seen = word != 0;
    const bool changed = seen && (word >> 32) != (mark >> 32);
    const bool last_pass = seen && ((word >> 1) & PassMask) == ((u64{pass} - 1) & PassMask);
    const bool churn = changed && last_pass && (word & 1) != 0;
    word = (mark & ~u64{0xffff'ffff}) | ((u64{pass} & PassMask) << 1) | (changed ? 1 : 0);
    return churn;
}

constexpr const char* PrefillFolder = "#prefill";

std::string PrefillPassPrefix(u32 pass) {
    return fmt::format("p{:06}-", pass);
}

/// Waits up to `time`, in short steps. False when `stop()` became true.
template <typename Stop>
bool WaitUnless(Clock::duration time, Stop&& stop) {
    const auto until = Clock::now() + time;
    while (Clock::now() < until) {
        if (stop()) {
            return false;
        }
        std::this_thread::sleep_for(
            (std::min<Clock::duration>)(std::chrono::milliseconds{5}, until - Clock::now()));
    }
    return !stop();
}

/// What the threads of a pass see of the RAM.
struct RamWatch {
    std::atomic<u64> available_min{};
    std::atomic<u64> working_set_max{};
};

struct RoundResult {
    bool ok{};
    size_t taken{};     ///< Blocks that the round did, from the first of its span
    bool committed{};
};

/// One round of a pre-fill over `span`. The caller holds the store's lock and has the store open
/// with its index.
RoundResult PrefillRound(MemoryStore& store, std::span<const Piece> span, const u8* base,
                         const PrefillOptions& options, const std::filesystem::path& table_path,
                         PrefillStats& stats, std::stop_token stop, Clock::time_point pace_start,
                         std::atomic<u64>& paced_bytes, RamWatch& ram, std::string& error) {
    RoundResult result;
    const size_t threads = std::clamp<size_t>(options.threads, 1, 16);
    const u64 first_page = span.front().first_page;
    const u64 page_count = span.back().first_page + span.back().size / PageSize - first_page;
    std::vector<u8> kinds(page_count, ZeroPage);
    std::vector<PageHash> hashes(page_count);
    std::vector<PageRef> refs(page_count);
    if (span.size() > NoFrame - store.frame_limit || threads > ~u32{0} - store.next_pack) {
        error = "the store has no free frame or pack numbers";
        return {};
    }
    const u32 first_pack = store.next_pack;
    store.next_pack += static_cast<u32>(threads);
    FrameWriter writer{threads, [&](size_t worker) {
                           return store.PackPath(first_pack + static_cast<u32>(worker));
                       }};
    const u32 first_new_frame = store.frame_limit;
    std::atomic<u32> next_frame{first_new_frame};
    struct NewFrame {
        u32 frame;
        u16 pages;
        FrameKind kind;
        u32 size;
    };
    struct Worker {
        std::unique_ptr<ZSTD_CCtx, CompressFree> context{ZSTD_createCCtx()};
        std::vector<u8> copy = std::vector<u8>(BlockSize);
        std::vector<u8> staging = std::vector<u8>(BlockSize);
        std::vector<u8> packed = std::vector<u8>(ZSTD_COMPRESSBOUND(BlockSize));
        std::vector<NewFrame> frames;
        u64 pages{}, zero{}, fresh{}, shared{}, resident{}, given_back{}, kept{}, blocks{};
        u64 churn{};
        Clock::duration work{}, pace{};
        /// The last sample had enough free RAM to keep the pages with data that the pass read.
        bool keep_data{true};
    };
    std::vector<Worker> work(threads);
    std::atomic<size_t> next{0};
    std::atomic<bool> low_ram{false};
    const auto EnoughRam = [&](Worker& worker) {
        const u64 available = Common::GetAvailablePhysicalMemory().value_or(0);
        const u64 used = Common::GetProcessMemoryUsage().working_set;
        u64 lowest = ram.available_min.load(std::memory_order_relaxed);
        while ((lowest == 0 || available < lowest) &&
               !ram.available_min.compare_exchange_weak(lowest, available)) {
        }
        u64 highest = ram.working_set_max.load(std::memory_order_relaxed);
        while (used > highest && !ram.working_set_max.compare_exchange_weak(highest, used)) {
        }
        worker.keep_data = available != 0 && available >= options.keep_data_available_bytes;
        return available == 0 || available >= options.min_available_bytes;
    };
    const auto give_way = [&] {
        return stop.stop_requested() || store.waiting.load() > 0 || writer.Failed() ||
               low_ram.load();
    };
    const double rate = static_cast<double>((std::max<u64>)(options.write_bytes_per_s, 1 << 20));
    const auto run = [&](size_t worker_index) {
        EnterBackgroundMode();
        Worker& worker = work[worker_index];
        while (!give_way()) {
            if (worker.blocks % 64 == 0 && !EnoughRam(worker)) {
                low_ram.store(true);
                break;
            }
            const size_t i = next.fetch_add(1);
            if (i >= span.size()) {
                break;
            }
            ++worker.blocks;
            const auto begun = Clock::now();
            const Piece& piece = span[i];
            // One read of the block. The game can write it meanwhile: what follows uses only the
            // copy, so each stored page has the bytes of its hash.
            const u64 resident = InWorkingSet(base, piece.offset, piece.size / PageSize);
            std::memcpy(worker.copy.data(), base + piece.offset, piece.size);
            const u64 all = piece.size / PageSize >= 64 ? ~u64{0}
                                                        : (u64{1} << (piece.size / PageSize)) - 1;
            worker.resident += static_cast<u64>(std::popcount(resident & all));
            u64 zero_bits = 0;
            u32 frame = NoFrame;
            u8 fresh_in_block = 0;
            for (u64 k = 0; k < piece.size / PageSize; ++k) {
                const u8* const page = worker.copy.data() + k * PageSize;
                const u64 number = piece.first_page - first_page + k;
                const u64 backing_page = piece.offset / PageSize + k;
                ++worker.pages;
                if (IsZero(page, PageSize)) {
                    ++worker.zero;
                    zero_bits |= u64{1} << k;
                    if (backing_page < options.history.size()) {
                        static_cast<void>(
                            NoteChange(options.history[backing_page], ZeroMark, options.pass));
                    }
                    continue;
                }
                const PageHash hash = HashPage(page);
                if (backing_page < options.history.size() &&
                    NoteChange(options.history[backing_page], HistoryMark(hash), options.pass)) {
                    // A page that changes each time: a save would not find this content.
                    ++worker.churn;
                    continue;
                }
                const auto found = store.index.FindOrInsert(hash, [&] {
                    if (frame == NoFrame) {
                        frame = next_frame.fetch_add(1);
                    }
                    return PageRef{frame, fresh_in_block};
                });
                kinds[number] = StoredPage;
                hashes[number] = hash;
                if (found) {
                    refs[number] = *found;
                    ++worker.shared;
                } else {
                    refs[number] = {frame, fresh_in_block};
                    std::memcpy(worker.staging.data() + fresh_in_block * PageSize, page, PageSize);
                    ++fresh_in_block;
                    ++worker.fresh;
                }
            }
            // The read brought pages into the working set that were not there. The zero pages
            // among them leave it at once: each took RAM of its own. The pages with data stay, as
            // after a save, so that the first save reads them with no page fault. A page that a
            // view of the game holds shares its RAM with that view. Under the free RAM of
            // keep_data_available_bytes they leave it too.
            const u64 brought = ~resident & all;
            const u64 give_back = brought & (worker.keep_data ? zero_bits : all);
            worker.given_back += LeaveWorkingSet(base + piece.offset, give_back);
            worker.kept += static_cast<u64>(std::popcount(brought & ~give_back));
            if (fresh_in_block != 0) {
                const u64 raw_size = u64{fresh_in_block} * PageSize;
                const u8* data = worker.staging.data();
                u64 data_size = raw_size;
                FrameKind kind = FrameKind::Raw;
                if (worker.context) {
                    const size_t size = ZSTD_compressCCtx(worker.context.get(), worker.packed.data(),
                                                          worker.packed.size(), data, raw_size, 1);
                    if (!ZSTD_isError(size) && size < raw_size) {
                        data = worker.packed.data();
                        data_size = size;
                        kind = FrameKind::Zstd;
                    }
                }
                const FrameHeader header{.magic = FrameMagic,
                                         .frame = frame,
                                         .pages = fresh_in_block,
                                         .kind = static_cast<u8>(kind),
                                         .reserved = 0,
                                         .data_size = static_cast<u32>(data_size)};
                const u64 size = sizeof(header) + data_size;
                u8* const room = writer.Room(worker_index, size);
                std::memcpy(room, &header, sizeof(header));
                std::memcpy(room + sizeof(header), data, data_size);
                writer.Add(worker_index, frame, size);
                worker.frames.push_back({frame, fresh_in_block, kind, static_cast<u32>(size)});
                worker.work += Clock::now() - begun;
                // The pace of the writes over the whole pass.
                const u64 total = paced_bytes.fetch_add(size) + size;
                const auto due = pace_start + std::chrono::duration_cast<Clock::duration>(
                                                  std::chrono::duration<double>(
                                                      static_cast<double>(total) / rate));
                const auto waiting = Clock::now();
                if (due > waiting) {
                    WaitUnless(due - waiting, give_way);
                    worker.pace += Clock::now() - waiting;
                }
            } else {
                worker.work += Clock::now() - begun;
            }
        }
        const auto finishing = Clock::now();
        writer.Finish(worker_index);
        worker.work += Clock::now() - finishing;
    };
    RunWorkers(threads, run);
    result.taken = (std::min)(next.load(), span.size());

    // The commit: the new pages are safe on the disk before the frame table names them, and the
    // frame table before the round's table uses it.
    const auto commit_start = Clock::now();
    const auto fail = [&](std::string text) {
        error = std::move(text);
        // The index has the pages of this round: it is built again from the tables.
        store.Forget();
        result.ok = false;
        return result;
    };
    const bool closed = writer.Close();
    for (const Worker& worker : work) {
        stats.pages += worker.pages;
        stats.zero_pages += worker.zero;
        stats.new_pages += worker.fresh;
        stats.shared_pages += worker.shared;
        stats.work_ms += Ms(worker.work);
        stats.pace_ms += Ms(worker.pace);
        stats.resident_pages += worker.resident;
        stats.given_back_pages += worker.given_back;
        stats.kept_pages += worker.kept;
        stats.churn_pages += worker.churn;
    }
    stats.low_ram = stats.low_ram || low_ram.load();
    stats.added_bytes += writer.Bytes();
    if (!closed) {
        return fail(fmt::format("cannot write to {} (disk full?)", store.folder.generic_string()));
    }
    for (const auto& path : writer.Paths()) {
        if (!SyncFile(path)) {
            return fail(fmt::format("cannot flush {}", path.generic_string()));
        }
    }
    const u32 frame_end = next_frame.load();
    if (frame_end != first_new_frame) {
        store.frame_limit = frame_end;
        for (size_t index = 0; index < work.size(); ++index) {
            std::unordered_map<u32, u64> place;
            for (const auto& [frame, offset] : writer.Placed(index)) {
                place.emplace(frame, offset);
            }
            for (const NewFrame& made : work[index].frames) {
                const auto it = place.find(made.frame);
                if (it == place.end()) {
                    return fail("a frame of the pre-fill has no place in the store");
                }
                store.frames[made.frame] = {.offset = it->second,
                                            .pack = first_pack + static_cast<u32>(index),
                                            .size = made.size,
                                            .pages = made.pages,
                                            .kind = made.kind};
            }
        }
        for (u32 frame = first_new_frame; frame < frame_end; ++frame) {
            if (!store.frames.contains(frame)) {
                return fail("a frame of the pre-fill was not written");
            }
        }
    }
    // The round's table: the blocks that it did.
    Table table;
    table.store = store.id;
    u64 table_pages = 0;
    for (size_t i = 0; i < result.taken; ++i) {
        const Piece& piece = span[i];
        if (!table.ranges.empty() &&
            table.ranges.back().offset + table.ranges.back().size == piece.offset) {
            table.ranges.back().size += piece.size;
        } else {
            table.ranges.push_back({piece.offset, piece.size});
        }
        table_pages += piece.size / PageSize;
    }
    table.kinds.assign(kinds.begin(), kinds.begin() + static_cast<std::ptrdiff_t>(table_pages));
    for (u64 page = 0; page < table_pages; ++page) {
        if (kinds[page] == StoredPage) {
            table.hashes.push_back(hashes[page]);
            table.frames.push_back(refs[page].frame);
            table.indexes.push_back(refs[page].index);
        }
    }
    if (frame_end != first_new_frame) {
        const Written written = store.SaveFrames(&table, 0, stop);
        if (written != Written::No) {
            writer.ReleaseFiles();
        }
        if (written != Written::Durable) {
            return fail(fmt::format("cannot write the frame table of {}",
                                    store.folder.generic_string()));
        }
    } else if (!store.CheckReferences(table, stop)) {
        return fail("the pre-fill refers to a damaged pack");
    }
    if (!table.hashes.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(table_path.parent_path(), ec);
        const std::vector<u8> bytes = EncodeTable(table);
        if (bytes.empty() || WriteDurably(table_path, bytes) != Written::Durable) {
            return fail(fmt::format("cannot write {}", table_path.generic_string()));
        }
        result.committed = true;
    }
    stats.commit_ms += MsSince(commit_start);
    result.ok = true;
    return result;
}

} // Anonymous namespace

StoreWaiter::StoreWaiter(const std::filesystem::path& store_root) : store{StoreAt(store_root)} {
    ++store->waiting;
}

StoreWaiter::~StoreWaiter() {
    --store->waiting;
}

bool RestoreMemoryImage(const std::filesystem::path& table, u8* base, u64 memory_size,
                        MemoryImageStats& stats, std::string& error,
                        std::vector<MemoryRange>* restored, Progress* progress) {
    return MemoryStoreLock{table}.Restore(base, memory_size, stats, error, restored, progress);
}

bool PrefillMemoryStore(const std::filesystem::path& store_root, const u8* base,
                        std::span<const MemoryRange> ranges, const PrefillOptions& options,
                        PrefillStats& stats, std::stop_token stop, std::string& error) {
    const auto start = Clock::now();
    const u64 faults_before = GetProcessPageFaults();
    stats = {};
    stats.threads = std::clamp<u32>(options.threads, 1, 16);
    stats.available_start_bytes = Common::GetAvailablePhysicalMemory().value_or(0);
    stats.working_set_start_bytes = Common::GetProcessMemoryUsage().working_set;
    for (const MemoryRange& range : ranges) {
        if (range.offset % PageSize != 0 || range.size % PageSize != 0) {
            error = "a range of memory is not made of whole pages";
            return false;
        }
    }
    const auto store_pointer = StoreAt(store_root);
    MemoryStore& store = *store_pointer;
    const std::vector<Piece> pieces = PiecesOf(ranges);
    const size_t round_blocks =
        static_cast<size_t>((std::max<u64>)(1, options.round_bytes / BlockSize));
    const std::filesystem::path folder = store_root / PrefillFolder;
    const std::string prefix = PrefillPassPrefix(options.pass);
    std::atomic<u64> paced_bytes{0};
    RamWatch ram;
    bool ok = true;
    size_t cursor = 0;
    u32 round = 0;
    while (cursor < pieces.size() && !stop.stop_requested()) {
        // A save or a restore of this process that waits for the store goes first.
        if (store.waiting.load() > 0) {
            stats.gave_way = true;
            WaitUnless(std::chrono::milliseconds{50}, [&] { return stop.stop_requested(); });
            continue;
        }
        std::error_code ec;
        // A game with no slot yet has no folder for them.
        std::filesystem::create_directories(store_root, ec);
        const std::filesystem::space_info space = std::filesystem::space(store_root, ec);
        if (ec || space.available < options.min_free_bytes) {
            stats.no_disk = true;
            break;
        }
        const auto wait = stop.stop_possible() ? StoreGuard::Wait::UntilStop
                                               : StoreGuard::Wait::Bounded;
        StoreGuard guard{store, true, wait, stop};
        if (stop.stop_requested()) {
            break;
        }
        if (!guard.Locked()) {
            error = fmt::format("cannot lock the store {}", store.folder.generic_string());
            ok = false;
            break;
        }
        if (!store.Open(error)) {
            ok = false;
            break;
        }
        if (!store.BuildIndex()) {
            error = fmt::format("cannot list the slot tables in {}", store_root.generic_string());
            ok = false;
            break;
        }
        const size_t end = (std::min)(pieces.size(), cursor + round_blocks);
        const std::filesystem::path table_path =
            folder / fmt::format("{}r{:06}", prefix, round) / TableName;
        RoundResult result;
        try {
            result = PrefillRound(store, std::span{pieces}.subspan(cursor, end - cursor), base,
                                  options, table_path, stats, stop, start, paced_bytes, ram, error);
        } catch (...) {
            store.Forget();
            error = "a pre-fill worker failed";
            return false;
        }
        if (!result.ok) {
            if (stop.stop_requested()) {
                error.clear();
                break;
            }
            ok = false;
            break;
        }
        stats.rounds += result.committed ? 1 : 0;
        cursor += result.taken;
        ++round;
        if (stats.low_ram) {
            break;
        }
        stats.gave_way = stats.gave_way || cursor < end;
    }
    stats.whole = ok && cursor >= pieces.size();
    if (stats.whole) {
        // The tables of the passes before go, and a cleanup takes out what only they used. The
        // store's lock keeps the scan of the tables in another process out of the deletion.
        // When the lock cannot be taken, the tables stay for the next pass or the next drop.
        const StoreGuard guard{store, true, StoreGuard::Wait::Once, stop};
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
            if (guard.Locked() && !entry.path().filename().string().starts_with(prefix)) {
                std::filesystem::remove_all(entry.path(), ec);
            }
        }
        store.CleanUpLater();
    }
    stats.available_min_bytes = ram.available_min.load();
    stats.working_set_max_bytes = ram.working_set_max.load();
    stats.page_faults = GetProcessPageFaults() - faults_before;
    stats.ms = MsSince(start);
    return ok;
}

void DropPrefill(const std::filesystem::path& store_root) {
    std::error_code ec;
    if (!std::filesystem::exists(store_root / PrefillFolder, ec)) {
        return;
    }
    {
        // As at the end of a pass: no scan of the tables runs in the deletion.
        const auto store = StoreAt(store_root);
        const StoreGuard guard{*store, true, StoreGuard::Wait::Once};
        if (!guard.Locked()) {
            return;
        }
        std::filesystem::remove_all(store_root / PrefillFolder, ec);
    }
    CleanUpMemoryStoreLater(store_root);
}
