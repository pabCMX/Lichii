// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/memory_detect.h"
#include "common/savestate/memory_image.h"
#include "common/savestate/parallel.h"
#include "common/savestate/store_prefill.h"
#include "tests/common/temp_file.h"

namespace Common::SaveState {

namespace {

constexpr size_t Page = 4096;

std::filesystem::path TableOf(const std::filesystem::path& root, const std::string& slot) {
    return root / slot / "memory.bin";
}

MemoryImageStats Save(const std::filesystem::path& root, const std::string& slot,
                      const std::vector<u8>& memory) {
    const std::vector<MemoryRange> ranges{{0, memory.size()}};
    std::filesystem::create_directories(root / slot);
    MemoryImageStats stats;
    std::string error;
    PendingImage pending;
    REQUIRE(WriteMemoryImage(root, memory.data(), ranges, pending, stats, error));
    REQUIRE(CommitMemoryImage(pending, TableOf(root, slot), stats, error));
    pending.Settle();
    return stats;
}

PrefillStats Prefill(const std::filesystem::path& root, const std::vector<u8>& memory, u32 pass,
                     u64 round_bytes = 512 * 1024) {
    const std::vector<MemoryRange> ranges{{0, memory.size()}};
    PrefillOptions options;
    options.pass = pass;
    options.round_bytes = round_bytes;
    options.write_bytes_per_s = u64{1} << 40;
    options.min_free_bytes = 0;
    options.min_available_bytes = 0;
    PrefillStats stats;
    std::string error;
    REQUIRE(PrefillMemoryStore(root, memory.data(), ranges, options, stats, {}, error));
    return stats;
}

void FillPage(std::vector<u8>& memory, size_t page, std::mt19937_64& rng) {
    for (size_t at = page * Page; at < (page + 1) * Page; at += 8) {
        const u64 word = rng();
        std::memcpy(&memory[at], &word, 8);
    }
}

/// Pages of random data, with every 4th page zero.
std::vector<u8> RandomPages(size_t pages, u64 seed) {
    std::vector<u8> memory(pages * Page);
    std::mt19937_64 rng{seed};
    for (size_t page = 0; page < pages; ++page) {
        if (page % 4 != 3) {
            FillPage(memory, page, rng);
        }
    }
    return memory;
}

/// Pages of random data, none of them zero.
std::vector<u8> DataPages(size_t pages, u64 seed) {
    std::vector<u8> memory(pages * Page);
    std::mt19937_64 rng{seed};
    for (size_t page = 0; page < pages; ++page) {
        FillPage(memory, page, rng);
    }
    return memory;
}

} // Anonymous namespace

TEST_CASE("Low RAM before the only block keeps the preceding pre-fill", "[common][savestate]") {
    if (!Common::GetAvailablePhysicalMemory().value_or(0)) {
        SKIP("The host does not report free RAM");
    }
    const TestTempFolder root{"prefill-low-ram"};
    const auto memory = RandomPages(64, 23);
    REQUIRE(Prefill(root.path, memory, 1).whole);
    PrefillOptions options;
    options.threads = 1;
    options.pass = 2;
    options.min_free_bytes = 0;
    options.min_available_bytes = ~u64{0};
    PrefillStats stats;
    std::string error;
    REQUIRE(PrefillMemoryStore(root.path, memory.data(), {{MemoryRange{0, memory.size()}}},
                               options, stats, {}, error));
    CHECK(stats.low_ram);
    CHECK_FALSE(stats.whole);
    CHECK(stats.pages == 0);
    ForgetMemoryStores();
    CHECK(Save(root.path, "slot-1", memory).new_pages == 0);
    ForgetMemoryStores();
}

TEST_CASE("A pre-fill can finish after only one helper starts", "[common][savestate]") {
    const TestTempFolder root{"prefill-start"};
    const auto memory = RandomPages(256, 67);
    PrefillOptions options;
    options.threads = 4;
    options.min_free_bytes = 0;
    options.min_available_bytes = 0;
    PrefillStats stats;
    std::string error;
    starts_before_failure = 1;
    REQUIRE(PrefillMemoryStore(root.path, memory.data(), {{MemoryRange{0, memory.size()}}},
                               options, stats, {}, error));
    CHECK(starts_before_failure == -1);
    CHECK(stats.whole);
    CHECK(stats.pages == 256);
    CHECK(Save(root.path, "slot-1", memory).new_pages == 0);
    ForgetMemoryStores();
}

TEST_CASE("Save state pre-fill: a save after it writes only the pages that changed",
          "[common][savestate]") {
    const TestTempFolder root{"prefill-save"};
    std::vector<u8> memory = RandomPages(512, 11);
    const PrefillStats prefill = Prefill(root.path, memory, 1);
    CHECK(prefill.whole);
    CHECK(prefill.pages == 512);
    CHECK(prefill.zero_pages == 128);
    CHECK(prefill.new_pages == 384);
    CHECK(prefill.rounds == 4);

    std::mt19937_64 rng{12};
    for (const size_t page : {0, 100, 200, 300, 400}) {
        FillPage(memory, page, rng);
    }
    const MemoryImageStats save = Save(root.path, "slot-1", memory);
    CHECK(save.new_pages == 5);
    CHECK(save.shared_pages == 379);

    const std::vector<u8> saved = memory;
    std::fill(memory.begin(), memory.end(), u8{0x5a});
    MemoryImageStats load;
    std::string error;
    REQUIRE(RestoreMemoryImage(TableOf(root.path, "slot-1"), memory.data(), memory.size(), load,
                               error));
    CHECK((memory == saved));
    ForgetMemoryStores();
}

TEST_CASE("Save state pre-fill: a page that changed in each of the last two passes is not stored",
          "[common][savestate]") {
    const TestTempFolder root{"prefill-churn"};
    std::vector<u8> memory = DataPages(8, 61);
    std::vector<u64> history(8);
    std::mt19937_64 rng{62};
    const auto pass = [&](u32 number) {
        PrefillOptions options;
        options.pass = number;
        options.write_bytes_per_s = u64{1} << 40;
        options.min_free_bytes = 0;
        options.min_available_bytes = 0;
        options.history = history;
        PrefillStats stats;
        std::string error;
        REQUIRE(PrefillMemoryStore(root.path, memory.data(), {{MemoryRange{0, memory.size()}}},
                                   options, stats, {}, error));
        return stats;
    };
    auto stats = pass(1);
    CHECK(stats.new_pages == 8);
    CHECK(stats.churn_pages == 0);
    // Pages 0 and 1 change once: a page that changes once is stored.
    FillPage(memory, 0, rng);
    FillPage(memory, 1, rng);
    stats = pass(2);
    CHECK(stats.new_pages == 2);
    CHECK(stats.churn_pages == 0);
    // Page 0 changes again: it changed in this pass and in the pass before.
    FillPage(memory, 0, rng);
    stats = pass(3);
    CHECK(stats.new_pages == 0);
    CHECK(stats.churn_pages == 1);
    // Page 1 changes after a pass with no change: it is stored. Page 0 still changes each time.
    FillPage(memory, 0, rng);
    FillPage(memory, 1, rng);
    stats = pass(4);
    CHECK(stats.new_pages == 1);
    CHECK(stats.churn_pages == 1);
    // A pass that did not see the page (cut by a save) breaks the run: pass 6 sees changes in
    // passes 4 and 6, which are not one after the other.
    FillPage(memory, 0, rng);
    stats = pass(6);
    CHECK(stats.churn_pages == 0);
    CHECK(stats.new_pages == 1);
    // Page 0 changed in pass 6. Passes 7 to 10 do not see it: pass 11 is not the pass after 6.
    FillPage(memory, 0, rng);
    stats = pass(11);
    CHECK(stats.churn_pages == 0);
    CHECK(stats.new_pages == 1);
    ForgetMemoryStores();
}

TEST_CASE("Save state pre-fill: its tables keep its pages for a cleanup until they go",
          "[common][savestate]") {
    const TestTempFolder root{"prefill-cleanup"};
    const std::vector<u8> first = RandomPages(256, 21);
    const std::vector<u8> second = RandomPages(256, 22);
    Prefill(root.path, first, 1);
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    // As a new process: the index comes from the tables on the disk.
    ForgetMemoryStores();
    // A second pass over the same memory adds no pages.
    CHECK(Prefill(root.path, first, 1).new_pages == 0);

    // A whole pass takes the place of the passes before it.
    CHECK(Prefill(root.path, second, 2).new_pages == 192);
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    ForgetMemoryStores();
    CHECK(Save(root.path, "slot-1", second).new_pages == 0);
    CHECK(Save(root.path, "slot-2", first).new_pages == 192);

    // Without its tables, what only the pre-fill had goes. The slots keep theirs.
    const std::vector<u8> third = RandomPages(256, 23);
    Prefill(root.path, third, 3);
    DropPrefill(root.path);
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    ForgetMemoryStores();
    CHECK(Save(root.path, "slot-3", third).new_pages == 192);
    CHECK(Save(root.path, "slot-4", first).new_pages == 0);
    ForgetMemoryStores();
}

TEST_CASE("Save state pre-fill: a page that changes while the pass reads it does not reach a state",
          "[common][savestate]") {
    const TestTempFolder root{"prefill-torn"};
    std::vector<u8> memory = RandomPages(4096, 31);
    // Another thread flips the bytes of 64 pages back and forth while the pass runs, as the
    // game writes memory while a pre-fill reads it. Each of those pages has two contents, A and
    // A with the flip, and the pass reads both and pages that are part one and part the other.
    std::atomic<bool> writing{true};
    std::thread writer{[&] {
        u64 round = 0;
        while (writing.load(std::memory_order_relaxed)) {
            const size_t page = (round++ * 61) % 4096;
            if (page % 4 == 3) {
                continue;
            }
            for (size_t at = page * Page; at < (page + 1) * Page; at += 8) {
                std::atomic_ref<u64>{*reinterpret_cast<u64*>(&memory[at])}.fetch_xor(
                    0x9e3779b97f4a7c15ULL, std::memory_order_relaxed);
            }
        }
    }};
    for (u32 pass = 1; pass <= 3; ++pass) {
        Prefill(root.path, memory, pass, 64 * 1024);
    }
    writing.store(false);
    writer.join();

    // The restored bytes must match the memory after the writer stopped.
    Save(root.path, "slot-1", memory);
    const std::vector<u8> saved = memory;
    std::fill(memory.begin(), memory.end(), u8{0});
    MemoryImageStats load;
    std::string error;
    REQUIRE(RestoreMemoryImage(TableOf(root.path, "slot-1"), memory.data(), memory.size(), load,
                               error));
    CHECK((memory == saved));
    ForgetMemoryStores();
}

} // namespace Common::SaveState
