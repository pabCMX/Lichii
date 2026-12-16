// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#ifdef __linux__
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "common/cityhash.h"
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

/// A save of `memory` to the store in `root`, with the slot table of `slot`.
MemoryImageStats Save(const std::filesystem::path& root, const std::string& slot,
                      const std::vector<u8>& memory, std::vector<MemoryRange> ranges = {}) {
    if (ranges.empty()) {
        ranges = {{0, memory.size()}};
    }
    std::filesystem::create_directories(root / slot);
    MemoryImageStats stats;
    std::string error;
    PendingImage pending;
    REQUIRE(WriteMemoryImage(root, memory.data(), ranges, pending, stats, error));
    REQUIRE(CommitMemoryImage(pending, TableOf(root, slot), stats, error));
    pending.Settle();
    return stats;
}

MemoryImageStats Restore(const std::filesystem::path& root, const std::string& slot,
                         std::vector<u8>& memory, std::vector<MemoryRange>* restored = nullptr) {
    MemoryImageStats stats;
    std::string error;
    REQUIRE(RestoreMemoryImage(TableOf(root, slot), memory.data(), memory.size(), stats, error,
                               restored));
    return stats;
}

/// Pages of random data, which does not pack, with every 4th page zero.
std::vector<u8> RandomPages(size_t pages, u64 seed) {
    std::vector<u8> memory(pages * Page);
    std::mt19937_64 rng{seed};
    for (size_t page = 0; page < pages; ++page) {
        if (page % 4 == 3) {
            continue;
        }
        for (size_t at = page * Page; at < (page + 1) * Page; at += 8) {
            const u64 word = rng();
            std::memcpy(&memory[at], &word, 8);
        }
    }
    return memory;
}

/// Gives the page new random content.
void ChangePage(std::vector<u8>& memory, size_t page, u64 seed) {
    std::mt19937_64 rng{seed};
    for (size_t at = page * Page; at < (page + 1) * Page; at += 8) {
        const u64 word = rng();
        std::memcpy(&memory[at], &word, 8);
    }
}

u64 StoreBytes(const std::filesystem::path& root) {
    u64 bytes = 0;
    for (const auto& entry : std::filesystem::directory_iterator{root / "#store"}) {
        bytes += entry.file_size();
    }
    return bytes;
}

std::vector<std::filesystem::path> Packs(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> packs;
    for (const auto& entry : std::filesystem::directory_iterator{root / "#store"}) {
        if (entry.path().filename().string().starts_with("pack-")) {
            packs.push_back(entry.path());
        }
    }
    std::sort(packs.begin(), packs.end());
    return packs;
}

/// Fails pack writes by `fail` while it lives (SetPackWriteFailuresForTests).
struct PackWriteFailures {
    explicit PackWriteFailures(std::function<u32()> fail) {
        SetPackWriteFailuresForTests(std::move(fail));
    }
    ~PackWriteFailures() {
        SetPackWriteFailuresForTests({});
    }
    PackWriteFailures(const PackWriteFailures&) = delete;
    PackWriteFailures& operator=(const PackWriteFailures&) = delete;
};

} // Anonymous namespace

TEST_CASE("Parallel work reports callback and finish errors on the caller", "[common][savestate]") {
    std::atomic<size_t> finished{};
    CHECK_THROWS_AS(ParallelFor(8, [](size_t, size_t) { throw 11; }), int);
    CHECK_THROWS_AS(ParallelFor(8, [](size_t, size_t) {}, [&](size_t worker) {
        ++finished;
        if (worker == (std::min)(WorkerCount(), size_t{8}) - 1) {
            throw 12;
        }
    }), int);
    CHECK(finished == (std::min)(WorkerCount(), size_t{8}));
}

TEST_CASE("A serial memory pass runs both callbacks and gives the caller priority",
          "[common][savestate]") {
    bool called = false;
    starts_before_failure = 0;
    CHECK_THROWS_AS(RunWithMemoryPass([] { throw 1; }, [&] {
        called = true;
        throw std::runtime_error{"here"};
    }), std::runtime_error);
    CHECK(called);
    starts_before_failure = 0;
    CHECK_THROWS_AS(RunWithMemoryPass([] { throw 2; }, [] {}), int);
}

TEST_CASE("A failed cleaner start leaves published pages and a retryable job",
          "[common][savestate]") {
    const TestTempFolder root{"store-cleaner-retry"};
    const auto memory = RandomPages(64, 44);
    std::filesystem::create_directories(root.path / "slot-1");
    {
        PendingImage pending;
        MemoryImageStats stats;
        std::string error;
        const std::vector<MemoryRange> ranges{{0, memory.size()}};
        REQUIRE(WriteMemoryImage(root.path, memory.data(), ranges, pending, stats, error));
        REQUIRE(CommitMemoryImage(pending, TableOf(root.path, "slot-1"), stats, error));
        starts_before_failure = 0;
        pending.Settle();
        REQUIRE(starts_before_failure == -1);
    }
    auto check = RandomPages(64, 45);
    Restore(root.path, "slot-1", check);
    CHECK((check == memory));
    std::filesystem::remove(TableOf(root.path, "slot-1"));
    starts_before_failure = 0;
    PrepareMemoryStoreLater(root.path);
    REQUIRE(starts_before_failure == -1);
    PrepareMemoryStoreLater(root.path);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds{6};
    while (!Packs(root.path).empty() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    CHECK(Packs(root.path).empty());
    ForgetMemoryStores();
}

TEST_CASE("A warm empty store refuses an unreadable frame table", "[common][savestate]") {
    const TestTempFolder root{"store-empty-revision"};
    std::string error;
    {
        PendingImage pending;
        REQUIRE(PrepareMemoryImage(root.path, pending, error));
    }
    const auto path = root.path / "#store" / "frames.bin";
    REQUIRE(std::filesystem::create_directory(path));
    PendingImage pending;
    CHECK_FALSE(PrepareMemoryImage(root.path, pending, error));
}

TEST_CASE("A warm store reloads a changed frame table at the same revision",
          "[common][savestate]") {
    const TestTempFolder root{"store-same-revision"};
    const auto image = RandomPages(64, 76);
    Save(root.path, "slot-1", image);
    const auto folder = root.path / "#store";
    std::filesystem::rename(Packs(root.path).at(0), folder / "pack-00000100.bin");
    {
        std::fstream file{folder / "frames.bin", std::ios::binary | std::ios::in | std::ios::out};
        std::array<char, 49> records{};
        file.seekg(40);
        file.read(records.data(), records.size());
        REQUIRE(file.good());
        const u32 pack = 100;
        const u32 next_pack = pack + 1;
        std::memcpy(records.data() + 8, &next_pack, sizeof(next_pack));
        std::memcpy(records.data() + 16, &pack, sizeof(pack));
        std::memcpy(records.data() + 36, &pack, sizeof(pack));
        const u64 checksum = CityHash64(records.data(), records.size());
        file.seekp(32);
        file.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
        file.write(records.data(), records.size());
        REQUIRE(file.good());
    }
    std::vector<u8> bytes(image.size());
    Restore(root.path, "slot-1", bytes);
    CHECK((bytes == image));
    ForgetMemoryStores();
}

TEST_CASE("A store replacement with the same revision cancels stale cleanup",
          "[common][savestate]") {
    const TestTempFolder temp{"store-replacement"};
    const auto root = temp.path / "title";
    const auto incoming = temp.path / "incoming";
    const auto first = RandomPages(64, 4);
    const auto second = RandomPages(64, 23);
    Save(incoming, "slot-1", second);
    ForgetMemoryStores();
    Save(root, "slot-1", first);
    std::filesystem::rename(root, temp.path / "previous");
    std::filesystem::rename(incoming, root);
    CHECK_FALSE(CleanUpMemoryStoreNow(root));
    CHECK(Save(root, "slot-2", first).shared_pages == 0);
    ForgetMemoryStores();
    std::vector<u8> bytes(first.size());
    Restore(root, "slot-1", bytes);
    CHECK((bytes == second));
    Restore(root, "slot-2", bytes);
    CHECK((bytes == first));
}

TEST_CASE("A damaged pack refuses reuse and leaves unrelated slots readable",
          "[common][savestate]") {
    const TestTempFolder root{"store-pack-preflight"};
    const auto a = RandomPages(64, 4);
    const auto b = RandomPages(64, 5);
    Save(root.path, "slot-1", a);
    const auto pack = Packs(root.path).at(0);
    Save(root.path, "slot-2", b);
    auto memory = a;
    REQUIRE(Restore(root.path, "slot-1", memory).fetched_pages == 0);
    SECTION("missing after reopen") {
        ForgetMemoryStores();
        REQUIRE(std::filesystem::remove(pack));
    }
    SECTION("truncated after reopen") {
        ForgetMemoryStores();
        std::filesystem::resize_file(pack, 16);
    }
    SECTION("same size with changed modification time") {
        const auto time = std::filesystem::last_write_time(pack);
        std::fstream file{pack, std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(100);
        file.put(static_cast<char>(a[84] ^ 1));
        file.close();
        std::filesystem::last_write_time(pack, time + std::chrono::seconds{2});
    }
    std::string error;
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), memory.size(), error));
    CHECK(Save(root.path, "slot-3", b).new_pages == 0);
    Restore(root.path, "slot-2", memory);
    CHECK((memory == b));
}

TEST_CASE("An overwrite cannot reuse a pack that the store can no longer read",
          "[common][savestate]") {
    const TestTempFolder root{"store-unreadable-reuse"};
    const auto first = RandomPages(64, 15);
    const auto second = RandomPages(64, 16);
    Save(root.path, "slot-1", first);
    const auto pack = Packs(root.path).at(0);
    Save(root.path, "slot-2", second);
    SECTION("missing") {
        REQUIRE(std::filesystem::remove(pack));
    }
    SECTION("changed contents and time") {
        const auto time = std::filesystem::last_write_time(pack);
        std::fstream file{pack, std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(100);
        file.put(static_cast<char>(first[84] ^ 1));
        file.close();
        std::filesystem::last_write_time(pack, time + std::chrono::seconds{2});
        SECTION("while cached") {}
        SECTION("after a restart") {
            ForgetMemoryStores();
        }
    }
    SECTION("short") {
        std::filesystem::resize_file(pack, 10);
    }
    {
        PendingImage pending;
        MemoryImageStats stats;
        std::string error;
        const std::vector<MemoryRange> ranges{{0, first.size()}};
        REQUIRE(WriteMemoryImage(root.path, first.data(), ranges, pending, stats, error));
        CHECK_FALSE(CommitMemoryImage(pending, TableOf(root.path, "slot-2"), stats, error));
    }
    auto restored = first;
    Restore(root.path, "slot-2", restored);
    CHECK((restored == second));
    std::string error;
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), first.size(), error));
    CHECK(Save(root.path, "slot-3", first).new_pages == 48);
    ForgetMemoryStores();
    Restore(root.path, "slot-3", restored);
    CHECK((restored == first));
    ForgetMemoryStores();
}

TEST_CASE("A frame count must match the records before the store opens", "[common][savestate]") {
    const TestTempFolder root{"store-frame-count"};
    const auto image = RandomPages(64, 20);
    Save(root.path, "slot-1", image);
    ForgetMemoryStores();
    const auto path = root.path / "#store" / "frames.bin";
    {
        std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
        // The first word after the store id used to set the allocation size unchecked.
        std::streamoff offset = 32;
        SECTION("changed header") {}
        SECTION("more records than fit in the file") {
            offset += sizeof(u64);
        }
        file.seekp(offset);
        const u32 count = 4096;
        file.write(reinterpret_cast<const char*>(&count), sizeof(count));
        REQUIRE(file.good());
    }
    std::string error;
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), image.size(), error));
    ForgetMemoryStores();
}

TEST_CASE("A new save can reuse an older sparse frame table", "[common][savestate]") {
    const TestTempFolder root{"store-sparse-upgrade"};
    const auto image = RandomPages(64, 19);
    Save(root.path, "slot-1", image);
    ForgetMemoryStores();
    const auto path = root.path / "#store" / "frames.bin";
    // Version 1 had an unchecked upper bound, followed by the record count and checksum.
    {
        std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
        std::array<char, 24> record{};
        file.seekg(52);
        file.read(record.data(), record.size());
        REQUIRE(file.good());
        const u32 version = 1;
        const u32 limit = 100'000;
        const u32 used = 1;
        const u64 checksum = CityHash64(record.data(), record.size());
        file.seekp(4);
        file.write(reinterpret_cast<const char*>(&version), sizeof(version));
        file.seekp(32);
        file.write(reinterpret_cast<const char*>(&limit), sizeof(limit));
        file.write(reinterpret_cast<const char*>(&used), sizeof(used));
        file.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
        file.write(record.data(), record.size());
        REQUIRE(file.good());
    }
    std::filesystem::resize_file(path, 72);
    SECTION("a changed legacy pack cannot back a new save") {
        std::fstream file{Packs(root.path).at(0), std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(100);
        file.put(static_cast<char>(image[84] ^ 1));
        file.close();
        PendingImage pending;
        MemoryImageStats stats;
        std::string error;
        const std::vector<MemoryRange> ranges{{0, image.size()}};
        REQUIRE(WriteMemoryImage(root.path, image.data(), ranges, pending, stats, error));
        CHECK_FALSE(CommitMemoryImage(pending, TableOf(root.path, "slot-1"), stats, error));
    }
    SECTION("the legacy pack is intact") {
        CHECK(Save(root.path, "slot-2", image).new_pages == 0);
        ForgetMemoryStores();
        auto check = RandomPages(64, 20);
        Restore(root.path, "slot-2", check);
        CHECK((check == image));
    }
    ForgetMemoryStores();
}

TEST_CASE("A cleanup and reopen keep the next frame and pack numbers", "[common][savestate]") {
    const TestTempFolder root{"store-pack-numbers"};
    Save(root.path, "slot-1", RandomPages(64, 53));
    const auto first = Packs(root.path).at(0);
    REQUIRE(std::filesystem::remove(TableOf(root.path, "slot-1")));
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    REQUIRE(Packs(root.path).empty());
    ForgetMemoryStores();
    Save(root.path, "slot-2", RandomPages(64, 54));
    const auto second = Packs(root.path).at(0);
    CHECK(second != first);
    std::ifstream pack{second, std::ios::binary};
    pack.seekg(4);
    u32 frame = 0;
    pack.read(reinterpret_cast<char*>(&frame), sizeof(frame));
    REQUIRE(pack.good());
    CHECK(frame != 0);
    ForgetMemoryStores();
}

TEST_CASE("A revision change does not clear a cached pack timestamp", "[common][savestate]") {
    const TestTempFolder root{"store-pack-revision"};
    const auto image = RandomPages(64, 78);
    Save(root.path, "slot-1", image);
    const auto pack = Packs(root.path).at(0);
    const auto time = std::filesystem::last_write_time(pack);
    {
        std::fstream file{pack, std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(100);
        file.put(static_cast<char>(image[84] ^ 1));
    }
    std::filesystem::last_write_time(pack, time + std::chrono::seconds{2});
    {
        const auto path = root.path / "#store" / "frames.bin";
        std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(8);
        const u64 revision = 2;
        file.write(reinterpret_cast<const char*>(&revision), sizeof(revision));
        REQUIRE(file.good());
    }
    std::string error;
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), image.size(), error));
    CHECK(Save(root.path, "slot-2", image).new_pages == 48);
    ForgetMemoryStores();
}

TEST_CASE("Changed timestamps require checks only for the referenced pages",
          "[common][savestate]") {
    const TestTempFolder root{"store-changed-time"};
    const auto image = RandomPages(64, 61);
    Save(root.path, "slot-1", image);
    const auto pack = Packs(root.path).at(0);
    auto other = image;
    ChangePage(other, 0, 84);
    Save(root.path, "slot-2", other);
    const auto time = std::filesystem::last_write_time(pack);
    SECTION("only the timestamp changed") {
        std::filesystem::last_write_time(pack, time + std::chrono::seconds{2});
        CHECK(Save(root.path, "slot-3", image).new_pages == 0);
        Restore(root.path, "slot-1", other);
        CHECK((other == image));
    }
    SECTION("the second slot does not use the changed page") {
        std::fstream file{pack, std::ios::binary | std::ios::in | std::ios::out};
        file.seekp(100);
        file.put(static_cast<char>(image[84] ^ 1));
        file.close();
        std::filesystem::last_write_time(pack, time + std::chrono::seconds{2});
        std::string error;
        CHECK(ReadMemoryImageRanges(TableOf(root.path, "slot-2"), image.size(), error));
        CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), image.size(), error));
        CHECK(ReadMemoryImageRanges(TableOf(root.path, "slot-2"), image.size(), error));
        file.open(pack, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(100);
        file.put(static_cast<char>(image[84]));
        file.close();
        std::filesystem::last_write_time(pack, time + std::chrono::seconds{4});
        REQUIRE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), image.size(), error));
        CHECK(Save(root.path, "slot-3", image).new_pages == 0);
    }
    ForgetMemoryStores();
}

TEST_CASE("A failed page hash during restore leaves the other pages available",
          "[common][savestate]") {
    const TestTempFolder root{"store-restore-page"};
    const auto image = RandomPages(64, 44);
    Save(root.path, "slot-1", image);
    const auto pack = Packs(root.path).at(0);
    auto other = image;
    ChangePage(other, 0, 43);
    Save(root.path, "slot-2", other);
    const auto time = std::filesystem::last_write_time(pack);
    std::fstream file{pack, std::ios::binary | std::ios::in | std::ios::out};
    file.seekp(100);
    file.put(static_cast<char>(image[84] ^ 1));
    file.close();
    std::filesystem::last_write_time(pack, time);
    MemoryImageStats stats;
    std::string error;
    std::vector<u8> bytes(image.size());
    CHECK_FALSE(RestoreMemoryImage(TableOf(root.path, "slot-1"), bytes.data(), bytes.size(),
                                   stats, error));
    Restore(root.path, "slot-2", bytes);
    CHECK((bytes == other));
    ForgetMemoryStores();
}

TEST_CASE("Cleanup can compact a touched pack after the unchecked frames go",
          "[common][savestate]") {
    const TestTempFolder root{"store-verified-cleanup"};
    auto image = RandomPages(256, 63);
    starts_before_failure = 0;
    Save(root.path, "slot-1", image);
    const auto packs = Packs(root.path);
    REQUIRE(packs.size() == 1);
    const auto time = std::filesystem::last_write_time(packs.front());
    std::filesystem::last_write_time(packs.front(), time + std::chrono::seconds{2});
    image.resize(64 * Page);
    CHECK(Save(root.path, "slot-2", image).new_pages == 0);
    REQUIRE(std::filesystem::remove(TableOf(root.path, "slot-1")));
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    CHECK_FALSE(std::filesystem::exists(packs.front()));
    ForgetMemoryStores();
    std::vector<u8> bytes(image.size());
    Restore(root.path, "slot-2", bytes);
    CHECK((bytes == image));
    ForgetMemoryStores();
}

TEST_CASE("An intact frame before a truncated frame can still load and back a save",
          "[common][savestate]") {
    const TestTempFolder root{"store-short-pack"};
    auto image = RandomPages(128, 92);
    starts_before_failure = 0;
    Save(root.path, "slot-1", image);
    const auto packs = Packs(root.path);
    REQUIRE(packs.size() == 1);
    image.resize(64 * Page);
    Save(root.path, "slot-2", image);
    std::filesystem::resize_file(packs.front(), 64 * Page);
    ForgetMemoryStores();
    std::string error;
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), 128 * Page, error));
    std::vector<u8> bytes(image.size());
    Restore(root.path, "slot-2", bytes);
    CHECK((bytes == image));
    CHECK(Save(root.path, "slot-3", image).new_pages == 0);
    ForgetMemoryStores();
}

TEST_CASE("A stopped pre-fill drops its round before checking the changed pack",
          "[common][savestate]") {
    const TestTempFolder root{"store-verify-stop"};
    auto image = RandomPages(64, 72);
    Save(root.path, "slot-1", image);
    const auto before = Packs(root.path);
    const auto time = std::filesystem::last_write_time(before.front());
    std::filesystem::last_write_time(before.front(), time + std::chrono::seconds{2});
    ChangePage(image, 1, 13);
    PrefillOptions options;
    options.threads = 1;
    options.min_free_bytes = 0;
    options.min_available_bytes = 0;
    std::stop_source stop;
    const PackWriteFailures cancel{[&] {
        stop.request_stop();
        return 0u;
    }};
    PrefillStats stats;
    std::string error;
    REQUIRE(PrefillMemoryStore(root.path, image.data(), {{MemoryRange{0, image.size()}}},
                               options, stats, stop.get_token(), error));
    REQUIRE(stop.stop_requested());
    CHECK_FALSE(stats.whole);
    CHECK(Packs(root.path) == before);
    CHECK_FALSE(std::filesystem::exists(root.path / "#prefill"));
    ForgetMemoryStores();
}

TEST_CASE("A temporary pack error ends when the file comes back", "[common][savestate]") {
    const TestTempFolder root{"store-temporary-error"};
    const auto image = RandomPages(64, 34);
    Save(root.path, "slot-1", image);
    const auto pack = Packs(root.path).at(0);
    std::filesystem::rename(pack, root.path / "aside");
    std::string error;
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), image.size(), error));
    std::filesystem::rename(root.path / "aside", pack);
    CHECK(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), image.size(), error));
    CHECK(Save(root.path, "slot-2", image).new_pages == 0);
    ForgetMemoryStores();
}

TEST_CASE("A damaged local slot does not keep obsolete packs of another slot",
          "[common][savestate]") {
    const TestTempFolder root{"store-damaged-cleanup"};
    Save(root.path, "slot-1", RandomPages(64, 1));
    const auto bad = Packs(root.path).at(0);
    Save(root.path, "slot-2", RandomPages(64, 2));
    std::filesystem::resize_file(bad, 10);
    const auto image = RandomPages(64, 3);
    Save(root.path, "slot-2", image);
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    CHECK(Packs(root.path).size() == 2);
    CHECK(std::filesystem::exists(bad));
    ForgetMemoryStores();
    std::vector<u8> bytes(image.size());
    Restore(root.path, "slot-2", bytes);
    CHECK((bytes == image));
}

TEST_CASE("A foreign slot does not keep unused local packs", "[common][savestate]") {
    const TestTempFolder root{"store-foreign"};
    const TestTempFolder other{"store-other"};
    const auto image = RandomPages(64, 35);
    Save(root.path, "slot-1", image);
    Save(other.path, "slot-2", image);
    std::filesystem::rename(other.path / "slot-2", root.path / "slot-2");
    std::filesystem::remove(TableOf(root.path, "slot-1"));
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    CHECK(Packs(root.path).empty());
    ForgetMemoryStores();
}

TEST_CASE("A disk read failure allows a retry but excludes the frame from new saves",
          "[common][savestate]") {
    const TestTempFolder root{"store-read-error"};
    const auto image = RandomPages(64, 52);
    Save(root.path, "slot-1", image);
    const auto pack = Packs(root.path).at(0);
    std::vector<u8> bytes(image.size());
    {
        MemoryStoreLock lock{TableOf(root.path, "slot-1")};
        MemoryImageStats stats;
        std::string error;
        REQUIRE(lock.ReadRanges(bytes.size(), error));
        std::filesystem::rename(pack, root.path / "aside");
        CHECK_FALSE(lock.Restore(bytes.data(), bytes.size(), stats, error));
        std::filesystem::rename(root.path / "aside", pack);
    }
    CHECK(Save(root.path, "slot-2", image).new_pages == 48);
    Restore(root.path, "slot-1", bytes);
    CHECK((bytes == image));
    ForgetMemoryStores();
}

TEST_CASE("A restore uses the table it checked for this load only", "[common][savestate]") {
    const TestTempFolder root{"store-checked-table"};
    const auto saved = RandomPages(8, 42);
    Save(root.path, "slot-1", saved);
    const auto path = TableOf(root.path, "slot-1");
    std::vector<u8> memory(saved.size(), 0xff);
    MemoryImageStats stats;
    std::string error;
    {
        MemoryStoreLock lock{path};
        REQUIRE(lock.ReadRanges(memory.size(), error));
        // A second read of the slot would now fail. The checked table still names the same packs.
        REQUIRE(std::filesystem::remove(path));
        CHECK_FALSE(lock.Restore(memory.data(), memory.size() - Page, stats, error));
        CHECK(memory.front() == 0xff);
        REQUIRE(lock.Restore(memory.data(), memory.size(), stats, error));
        CHECK(memory == saved);
    }
    CHECK_FALSE(ReadMemoryImageRanges(path, memory.size(), error));
}

TEST_CASE("A restore can leave kernel pages in place without shifting later pages",
          "[common][savestate]") {
    const TestTempFolder root{"store-keep-pages"};
    auto saved = RandomPages(80, 42);
    Save(root.path, "slot-1", saved, {{0, 8 * Page}, {10 * Page, 70 * Page}});
    std::vector<u8> memory(saved.size(), 0xff);
    MemoryImageStats stats;
    std::string error;
    MemoryStoreLock lock{TableOf(root.path, "slot-1")};
    REQUIRE_FALSE(lock.Restore(memory.data(), memory.size(), stats, error, nullptr, nullptr,
                               {Page + 1, Page}));
    REQUIRE(lock.Restore(memory.data(), memory.size(), stats, error, nullptr, nullptr,
                         {2 * Page, 12 * Page}));
    // The kept interval crosses the hole in the table and includes stored and zero pages.
    std::fill(saved.begin() + 2 * Page, saved.begin() + 14 * Page, 0xff);
    CHECK(memory == saved);
}

TEST_CASE("A restore rejects a table checked before a nested store commit", "[common][savestate]") {
    const TestTempFolder root{"store-revision"};
    const auto saved = RandomPages(8, 42);
    Save(root.path, "slot-1", saved);
    std::vector<u8> memory(saved.size(), 0xff);
    MemoryImageStats stats;
    std::string error;
    {
        MemoryStoreLock lock{TableOf(root.path, "slot-1")};
        REQUIRE(lock.ReadRanges(memory.size(), error));
        // This thread can commit a second slot under the same store lock.
        Save(root.path, "slot-2", RandomPages(8, 43));
        CHECK_FALSE(lock.Restore(memory.data(), memory.size(), stats, error));
        CHECK(memory.front() == 0xff);
    }
    Restore(root.path, "slot-1", memory);
    CHECK(memory == saved);
}

TEST_CASE("Save state store: restore gives the saved memory back", "[common][savestate]") {
    const TestTempFolder root{"store-restore"};
    // 3 MiB: random data, text that packs, and zeros. Two ranges with a gap, the second one
    // not a multiple of the block size.
    std::vector<u8> memory(3 * 1024 * 1024);
    std::mt19937 rng{1234};
    for (size_t i = 0; i < 700 * 1024; ++i) {
        memory[i] = static_cast<u8>(rng());
    }
    for (size_t i = 700 * 1024; i < 1500 * 1024; ++i) {
        memory[i] = static_cast<u8>('a' + i % 7);
    }
    const std::vector<MemoryRange> ranges{{0, 1024 * 1024}, {1280 * 1024, 1000 * 1024 + 4096}};
    const std::vector<u8> saved = memory;
    const MemoryImageStats save = Save(root.path, "slot-1", memory, ranges);
    CHECK(save.pages == (1024 + 1004) / 4);
    CHECK(save.zero_pages + save.new_pages + save.shared_pages == save.pages);
    // The text pages are 7 different pages over and over: the store has each of them once.
    CHECK(save.shared_in_save_pages > 100);
    CHECK(save.added_bytes < 800 * 1024);
    std::string error;
    const auto read_ranges = ReadMemoryImageRanges(TableOf(root.path, "slot-1"), memory.size(), error);
    REQUIRE(read_ranges.has_value());
    CHECK(*read_ranges == ranges);

    // Nothing changed: nothing is written back. A load holds the store's lock before its stop,
    // and the restore in the same thread uses that lock.
    {
        const MemoryStoreLock lock{TableOf(root.path, "slot-1")};
        CHECK(Restore(root.path, "slot-1", memory).restored_blocks == 0);
    }
    CHECK((memory == saved));

    // A random page, a text page, a zero page, the last zero page of the second range, and the
    // gap between the ranges change.
    memory[5] ^= 0xff;
    memory[800 * 1024] ^= 0xff;
    memory[2000 * 1024] = 7;
    memory[1280 * 1024 + 1004 * 1024 - 1] = 8;
    memory[1100 * 1024] = 9;
    std::vector<MemoryRange> restored;
    const MemoryImageStats load = Restore(root.path, "slot-1", memory, &restored);
    CHECK(load.fetched_pages == 2);
    CHECK(load.zeroed_pages == 2);
    CHECK((restored == std::vector<MemoryRange>{{0, 4096},
                                                {800 * 1024, 4096},
                                                {2000 * 1024, 4096},
                                                {1280 * 1024 + 1000 * 1024, 4096}}));
    // Memory outside the ranges is not part of the image.
    CHECK(memory[1100 * 1024] == 9);
    memory[1100 * 1024] = saved[1100 * 1024];
    CHECK((memory == saved));

    // The ranges do not fit a smaller memory.
    MemoryImageStats stats;
    CHECK(!ReadMemoryImageRanges(TableOf(root.path, "slot-1"), 2 * 1024 * 1024, error));
    CHECK(!RestoreMemoryImage(TableOf(root.path, "slot-1"), memory.data(), 2 * 1024 * 1024, stats,
                              error));
    ForgetMemoryStores();
}

TEST_CASE("Save state store: content that the store has is not stored again",
          "[common][savestate]") {
    const TestTempFolder root{"store-shared"};
    std::vector<u8> memory = RandomPages(400, 5);
    const MemoryImageStats first = Save(root.path, "slot-1", memory);
    CHECK(first.zero_pages == 100);
    CHECK(first.new_pages == 300);
    const u64 store_after_first = StoreBytes(root.path);

    // The same content in another slot adds nothing to the store.
    const MemoryImageStats second = Save(root.path, "slot-2", memory);
    CHECK(second.new_pages == 0);
    CHECK(second.shared_pages == 300);
    CHECK(second.added_bytes == 0);
    CHECK(StoreBytes(root.path) - store_after_first < 64 * 1024);

    // Only the 30 changed pages need new entries.
    for (size_t page = 0; page < 30; ++page) {
        ChangePage(memory, page * 13, 100 + page);
    }
    const MemoryImageStats third = Save(root.path, "slot-3", memory);
    CHECK(third.new_pages == 30);

    // Each slot gives its own memory back.
    std::vector<u8> check(memory.size(), 0x5a);
    Restore(root.path, "slot-3", check);
    CHECK((check == memory));
    std::vector<u8> first_memory = RandomPages(400, 5);
    Restore(root.path, "slot-1", check);
    CHECK((check == first_memory));
    ForgetMemoryStores();
}

TEST_CASE("Save state store: a cut save keeps the old slot and the store",
          "[common][savestate]") {
    const TestTempFolder root{"store-cut"};
    const std::vector<u8> old_memory = RandomPages(200, 7);
    Save(root.path, "slot-1", old_memory);
    // The files of the save: one for each thread that wrote pages.
    const auto saved_packs = Packs(root.path);
    REQUIRE(!saved_packs.empty());

    // A save that writes its pages and then stops: no commit, as when the commit fails.
    const std::vector<u8> new_memory = RandomPages(200, 8);
    {
        PendingImage pending;
        MemoryImageStats stats;
        std::string error;
        const std::vector<MemoryRange> ranges{{0, new_memory.size()}};
        REQUIRE(WriteMemoryImage(root.path, new_memory.data(), ranges, pending, stats, error));
        CHECK(stats.new_pages == 150);
    }
    // A save that a crash cuts: a pack file of pages that the frame table does not name, a
    // torn tail on the pack that it names, and a frame table that was not put in place.
    REQUIRE(Packs(root.path) == saved_packs);
    {
        std::ofstream torn{saved_packs.front(), std::ios::binary | std::ios::app};
        torn << "a torn tail of a frame that a crash cut";
        std::ofstream lost{root.path / "#store" / "pack-00000099.bin", std::ios::binary};
        lost << "pages of a save that never got to its frame table";
        std::ofstream half{root.path / "#store" / "frames.bin.tmp", std::ios::binary};
        half << "LXMF";
    }
    ForgetMemoryStores();

    // The old slot loads, a cleanup takes out the file that no frame names, and the next save
    // works.
    std::vector<u8> check(old_memory.size(), 0x11);
    const MemoryImageStats load = Restore(root.path, "slot-1", check);
    CHECK(load.fetched_pages == 150);
    CHECK((check == old_memory));
    CHECK(!std::filesystem::exists(root.path / "#store" / "frames.bin.tmp"));
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    CHECK(Packs(root.path) == saved_packs);
    const MemoryImageStats again = Save(root.path, "slot-2", new_memory);
    CHECK(again.new_pages == 150);
    Restore(root.path, "slot-2", check);
    CHECK((check == new_memory));
    ForgetMemoryStores();
}

TEST_CASE("An exception during a pack write removes the unpublished files",
          "[common][savestate]") {
    const TestTempFolder root{"store-worker-throw"};
    const auto image = RandomPages(64, 87);
    {
        const PackWriteFailures failures{[]() -> u32 { throw 42; }};
        PendingImage pending;
        MemoryImageStats stats;
        std::string error;
        const std::vector<MemoryRange> ranges{{0, image.size()}};
        REQUIRE_THROWS_AS(WriteMemoryImage(root.path, image.data(), ranges, pending, stats, error),
                          int);
    }
    CHECK(Packs(root.path).empty());
    CHECK(Save(root.path, "slot-1", image).new_pages != 0);
    ForgetMemoryStores();
}

TEST_CASE("Save state store: a failed pack write is tried again", "[common][savestate]") {
    const TestTempFolder root{"store-write-retry"};
    const std::vector<u8> memory = RandomPages(200, 12);
    // The first try to write a buffer fails, the next ones write.
    std::atomic<u32> tries{0};
    {
        const PackWriteFailures failures{
            [&tries]() -> u32 { return tries.fetch_add(1) == 0 ? 1450 : 0; }};
        Save(root.path, "slot-1", memory);
    }
    CHECK(tries.load() >= 2);
    std::vector<u8> check(memory.size(), 0x22);
    Restore(root.path, "slot-1", check);
    CHECK((check == memory));
    ForgetMemoryStores();
}

TEST_CASE("Save state store: a pack write that fails every try keeps the old slot",
          "[common][savestate]") {
    const TestTempFolder root{"store-write-fails"};
    const std::vector<u8> old_memory = RandomPages(200, 13);
    Save(root.path, "slot-1", old_memory);

    auto other = old_memory;
    ChangePage(other, 1, 99);
    REQUIRE(Save(root.path, "slot-2", other).new_pages == 1);

    // Every try fails: the first try and its 3 retries, then the save fails with the pack
    // file and the code in its error.
    const std::vector<u8> new_memory = RandomPages(200, 14);
    std::atomic<u32> tries{0};
    {
        const PackWriteFailures failures{[&tries]() -> u32 {
            tries.fetch_add(1);
            return 1453;
        }};
        PendingImage pending;
        MemoryImageStats stats;
        std::string error;
        const std::vector<MemoryRange> ranges{{0, new_memory.size()}};
        CHECK(!WriteMemoryImage(root.path, new_memory.data(), ranges, pending, stats, error));
        CHECK(error.find("pack-") != std::string::npos);
        CHECK(error.find("error 1453 in 4 tries") != std::string::npos);
    }
    CHECK(tries.load() >= 4);
    auto check = other;
    for (int pass = 0; pass < 2; ++pass) {
        CHECK(Restore(root.path, "slot-1", check).fetched_pages == 1);
        CHECK((check == old_memory));
        CHECK(Restore(root.path, "slot-2", check).fetched_pages == 1);
        CHECK((check == other));
        ForgetMemoryStores();
    }
}

TEST_CASE("Save state store: a cleanup keeps every used page and takes out the others",
          "[common][savestate]") {
    const TestTempFolder root{"store-cleanup"};
    const std::vector<u8> a = RandomPages(256, 1);
    std::vector<u8> b = RandomPages(256, 2);
    Save(root.path, "slot-1", a);
    Save(root.path, "slot-2", b);
    // slot-2 gets content that shares 32 pages with its old content. Most of the old content
    // of slot-2 is used by no slot then.
    std::vector<u8> c = RandomPages(256, 3);
    std::memcpy(c.data(), b.data(), 32 * Page);
    Save(root.path, "slot-2", c);
    const u64 before = StoreBytes(root.path);
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    const u64 after = StoreBytes(root.path);
    CHECK(after < before);
    // A store of the content of a and c, with less than one pack of pages that no slot uses.
    CHECK(after < before - 100 * Page);

    // The slots give their memory back after the cleanup, also when the store reads its files
    // again.
    ForgetMemoryStores();
    std::vector<u8> check(a.size(), 0x22);
    Restore(root.path, "slot-1", check);
    CHECK((check == a));
    Restore(root.path, "slot-2", check);
    CHECK((check == c));

    // A deleted slot: its pages go, the other slot stays whole.
    std::filesystem::remove_all(root.path / "slot-1");
    const u64 with_both = StoreBytes(root.path);
    REQUIRE(CleanUpMemoryStoreNow(root.path));
    CHECK(StoreBytes(root.path) < with_both - 150 * Page);
    ForgetMemoryStores();
    std::fill(check.begin(), check.end(), u8{0x33});
    Restore(root.path, "slot-2", check);
    CHECK((check == c));
    // A save after the cleanup finds the pages that slot-2 still uses.
    CHECK(Save(root.path, "slot-3", c).new_pages == 0);
    ForgetMemoryStores();
}

TEST_CASE("Save state store: a frame table that cannot be read takes no file away",
          "[common][savestate]") {
    const TestTempFolder root{"store-unreadable"};
    const std::vector<u8> memory = RandomPages(64, 21);
    Save(root.path, "slot-1", memory);
    ForgetMemoryStores();
    const auto frames = root.path / "#store" / "frames.bin";
    std::filesystem::permissions(frames, std::filesystem::perms::none);
    if (std::ifstream{frames}.good()) {
        std::filesystem::permissions(frames, std::filesystem::perms::owner_all);
        SKIP("the test runs as a user that reads every file");
    }
    std::vector<u8> check(memory.size(), 0x77);
    MemoryImageStats stats;
    std::string error;
    CHECK(!RestoreMemoryImage(TableOf(root.path, "slot-1"), check.data(), check.size(), stats,
                              error));
    CHECK(!CleanUpMemoryStoreNow(root.path));
    CHECK(Packs(root.path).size() == 1);
    std::filesystem::permissions(frames, std::filesystem::perms::owner_all);
    ForgetMemoryStores();
    Restore(root.path, "slot-1", check);
    CHECK((check == memory));

    // With no frame table, the slot table names frames that the store lacks: a cleanup takes
    // nothing out.
    ForgetMemoryStores();
    const auto kept = root.path / "frames.bin.kept";
    std::filesystem::rename(frames, kept);
    CHECK(!CleanUpMemoryStoreNow(root.path));
    CHECK(Packs(root.path).size() == 1);
    ForgetMemoryStores();
    std::filesystem::rename(kept, frames);
    Restore(root.path, "slot-1", check);
    CHECK((check == memory));
    ForgetMemoryStores();
}

TEST_CASE("Save state store: missing stores and invalid slot tables", "[common][savestate]") {
    const TestTempFolder root{"store-invalid-table"};
    const auto table = TableOf(root.path, "slot-1");
    CHECK_FALSE(MemoryStoreLock{table}.Usable());

    std::vector<u8> memory = RandomPages(64, 22);
    Save(root.path, "slot-1", memory);
    CHECK(MemoryStoreLock{table}.Usable());

    // A damaged slot table may still refer to pages in the store.
    const auto invalid = TableOf(root.path, "slot-2");
    std::filesystem::create_directories(invalid.parent_path());
    std::ofstream{invalid, std::ios::binary} << "unknown format";
    MemoryImageStats stats;
    std::string error;
    CHECK_FALSE(RestoreMemoryImage(invalid, memory.data(), memory.size(), stats, error));
    CHECK(error.find("not a slot table of this build") != std::string::npos);
    CHECK_FALSE(CleanUpMemoryStoreNow(root.path));

    std::ofstream{invalid, std::ios::binary} << "LX";
    CHECK_FALSE(CleanUpMemoryStoreNow(root.path));
    ForgetMemoryStores();
}

TEST_CASE("Save state store: a lock file that cannot be opened fails a load at once",
          "[common][savestate]") {
    const TestTempFolder root{"store-no-lock"};
    const std::vector<u8> memory = RandomPages(64, 31);
    Save(root.path, "slot-1", memory);
    ForgetMemoryStores();
    // A folder where the lock file goes: it cannot be opened as a file.
    std::filesystem::remove(root.path / "#store" / "lock");
    std::filesystem::create_directories(root.path / "#store" / "lock");
    std::vector<u8> check(memory.size());
    MemoryImageStats stats;
    std::string error;
    {
        const MemoryStoreLock lock{TableOf(root.path, "slot-1")};
        CHECK(!lock.Usable());
        CHECK(!RestoreMemoryImage(TableOf(root.path, "slot-1"), check.data(), check.size(),
                                  stats, error));
    }
    std::filesystem::remove(root.path / "#store" / "lock");
    Restore(root.path, "slot-1", check);
    CHECK((check == memory));
    ForgetMemoryStores();
}

// A save whose memory changes while its pass runs (its kernel image runs beside the pass and
// takes light locks in the slab heaps): the save copies those blocks first (BlockSnapshot),
// and the pass reads them from the copy. Here a thread changes block 1 after the snapshot, all
// the time, and each save gives back block 1 as the snapshot has it.
TEST_CASE("Save state store: a pass reads the blocks of a snapshot from it",
          "[common][savestate]") {
    constexpr size_t Pages = 256; // 4 blocks of 64 pages
    std::vector<u8> memory = RandomPages(Pages, 41);
    const std::vector<MemoryRange> ranges{{0, Pages * Page}};
    // Pages 70 to 80: all in block 1.
    const std::vector<MemoryRange> unstable{{70 * Page, 10 * Page}};
    const BlockSnapshot snapshot{memory.data(), ranges, unstable};
    REQUIRE(snapshot.Blocks() == 1);
    const std::vector<u8> expected = memory;
    std::atomic<bool> stop{false};
    std::thread writer{[&] {
        u64 count = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            ++count;
            for (size_t page = 64; page < 128; ++page) {
                std::atomic_ref<u64>{*reinterpret_cast<u64*>(&memory[page * Page])}.store(
                    count, std::memory_order_relaxed);
            }
        }
    }};
    const TestTempFolder root{"store-snapshot"};
    std::vector<MemoryImageStats> saves;
    for (int save = 0; save < 10; ++save) {
        const std::string slot = fmt::format("slot-{}", save);
        std::filesystem::create_directories(root.path / slot);
        MemoryImageStats stats;
        std::string error;
        PendingImage pending;
        const bool ok =
            WriteMemoryImage(root.path, memory.data(), ranges, pending, stats, error, &snapshot) &&
            CommitMemoryImage(pending, TableOf(root.path, slot), stats, error);
        pending.Settle();
        saves.push_back(stats);
        if (!ok) {
            break;
        }
    }
    stop.store(true);
    writer.join();
    REQUIRE(saves.size() == 10);
    for (size_t save = 0; save < saves.size(); ++save) {
        INFO(save);
        CHECK(saves[save].snapshot_blocks == 1);
        std::vector<u8> other(memory.size(), 0xee);
        MemoryImageStats stats;
        std::string error;
        const bool restored = RestoreMemoryImage(TableOf(root.path, fmt::format("slot-{}", save)),
                                                 other.data(), other.size(), stats, error);
        INFO(error);
        REQUIRE(restored);
        CHECK(other == expected);
    }
    ForgetMemoryStores();
}

TEST_CASE("Save state store: a damaged page is found and not written", "[common][savestate]") {
    const TestTempFolder root{"store-damage"};
    std::vector<u8> memory = RandomPages(64, 4);
    Save(root.path, "slot-1", memory);
    const auto packs = Packs(root.path);
    REQUIRE(packs.size() == 1);
    {
        std::fstream pack{packs.front(), std::ios::binary | std::ios::in | std::ios::out};
        // Past the frame header, inside the first page, which is random data and stored raw.
        pack.seekp(100);
        pack.put('\x55');
    }
    ForgetMemoryStores();
    memory[5] ^= 0xff;
    const u8 changed = memory[5];
    MemoryImageStats stats;
    std::string error;
    CHECK(!RestoreMemoryImage(TableOf(root.path, "slot-1"), memory.data(), memory.size(), stats,
                              error));
    CHECK(memory[5] == changed);
    CHECK_FALSE(ReadMemoryImageRanges(TableOf(root.path, "slot-1"), memory.size(), error));
    memory[5] ^= 0xff;
    CHECK(Save(root.path, "slot-2", memory).new_pages == 48);
    ForgetMemoryStores();
    auto check = RandomPages(64, 5);
    Restore(root.path, "slot-2", check);
    CHECK((check == memory));
    ForgetMemoryStores();
}

#ifdef __linux__
TEST_CASE("Store contention does not hold a save or shutdown indefinitely", "[common][savestate]") {
    using namespace std::chrono_literals;
    const TestTempFolder root{"store-contention"};
    const auto memory = RandomPages(64, 47);
    Save(root.path, "slot-1", memory);
    ForgetMemoryStores();
    const auto table = TableOf(root.path, "slot-1");
    SECTION("the local lock has a deadline") {
        std::future<bool> load;
        {
            const MemoryStoreLock held{table};
            REQUIRE(held.Usable());
            load = std::async(std::launch::async, [&] { return MemoryStoreLock{table}.Usable(); });
            CHECK(load.wait_for(2s) == std::future_status::ready);
        }
        CHECK_FALSE(load.get());
    }
    SECTION("another file handle owns the store") {
        const int fd = open((root.path / "#store" / "lock").c_str(), O_RDWR);
        REQUIRE(fd >= 0);
        REQUIRE(flock(fd, LOCK_EX | LOCK_NB) == 0);
        std::filesystem::create_directories(root.path / "#prefill");
        auto saving = std::async(std::launch::async, [&] {
            PendingImage pending;
            std::string error;
            return PrepareMemoryImage(root.path, pending, error);
        });
        CHECK(saving.wait_for(500ms) == std::future_status::ready);
        CHECK_FALSE(MemoryStoreLock{table}.Usable());
        PrepareMemoryStoreLater(root.path);
        std::stop_source stop;
        auto pass = std::async(std::launch::async, [&] {
            PrefillOptions options;
            options.min_free_bytes = 0;
            PrefillStats stats;
            std::string error;
            return PrefillMemoryStore(root.path, memory.data(), {{MemoryRange{0, memory.size()}}},
                                      options, stats, stop.get_token(), error) && !stats.whole;
        });
        std::this_thread::sleep_for(100ms);
        stop.request_stop();
        CHECK(pass.wait_for(1s) == std::future_status::ready);
        auto shutdown = std::async(std::launch::async, [&] {
            DropPrefill(root.path);
            ForgetMemoryStores();
        });
        CHECK(shutdown.wait_for(1s) == std::future_status::ready);
        close(fd);
        CHECK_FALSE(saving.get());
        CHECK(pass.get());
        shutdown.get();
        CHECK(std::filesystem::is_directory(root.path / "#prefill"));
        DropPrefill(root.path);
        CHECK_FALSE(std::filesystem::exists(root.path / "#prefill"));
    }
    ForgetMemoryStores();
}

TEST_CASE("Game switches retain the current index and let busy stores finish cleanup",
          "[common][savestate]") {
    using namespace std::chrono_literals;
    const TestTempFolder old{"store-switch-old"};
    const TestTempFolder current{"store-switch-current"};
    const auto memory = RandomPages(128, 48);
    Save(old.path, "slot-1", memory);
    Save(current.path, "slot-1", memory);
    std::filesystem::remove(TableOf(old.path, "slot-1"));
    const int fd = open((old.path / "#store" / "lock").c_str(), O_RDWR);
    REQUIRE(fd >= 0);
    REQUIRE(flock(fd, LOCK_EX | LOCK_NB) == 0);
    PrepareMemoryStoreLater(current.path);
    PrepareMemoryStoreLater(current.path);
    const auto warm = Save(current.path, "slot-2", memory);
    CHECK(warm.times.index_ms == 0.0);
    CHECK(warm.new_pages == 0);
    auto until = std::chrono::steady_clock::now() + 4s;
    while (HasMemoryStoreForTests(old.path) && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK_FALSE(HasMemoryStoreForTests(old.path));
    CHECK(HasMemoryStoreForTests(current.path));
    CHECK_FALSE(Packs(old.path).empty());
    close(fd);
    PrepareMemoryStoreLater(old.path);
    until = std::chrono::steady_clock::now() + 5s;
    while (!Packs(old.path).empty() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(10ms);
    }
    CHECK(Packs(old.path).empty());
    ForgetMemoryStores();
}

TEST_CASE("Save state store: two processes share a store", "[common][savestate]") {
    // This process has the store in RAM. Another process saves to it meanwhile: this one must
    // see the other's frames, so that its own save neither drops them nor writes over them.
    const TestTempFolder root{"store-processes"};
    const std::vector<u8> mine = RandomPages(128, 11);
    const std::vector<u8> theirs = RandomPages(128, 12);
    Save(root.path, "slot-1", mine);
    // No host thread of the store runs at the fork.
    ForgetMemoryStores();
    std::vector<u8> check(mine.size(), 0x66);
    Restore(root.path, "slot-1", check);
    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        std::filesystem::create_directories(root.path / "slot-2");
        MemoryImageStats stats;
        std::string error;
        PendingImage pending;
        const std::vector<MemoryRange> ranges{{0, theirs.size()}};
        const bool ok =
            WriteMemoryImage(root.path, theirs.data(), ranges, pending, stats, error) &&
            CommitMemoryImage(pending, root.path / "slot-2" / "memory.bin", stats, error);
        pending.Settle();
        std::_Exit(ok ? 0 : 1);
    }
    int status = 0;
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
    std::vector<u8> third = RandomPages(128, 13);
    std::memcpy(third.data(), theirs.data(), 16 * Page);
    const MemoryImageStats save = Save(root.path, "slot-3", third);
    CHECK(save.shared_pages == 12);
    Restore(root.path, "slot-2", check);
    CHECK((check == theirs));
    Restore(root.path, "slot-1", check);
    CHECK((check == mine));
    Restore(root.path, "slot-3", check);
    CHECK((check == third));
    ForgetMemoryStores();
}
#endif

#ifdef __linux__
TEST_CASE("Save state store: a load keeps few files open", "[common][savestate]") {
    // Six saves, each with a file for each of its threads, and a slot whose blocks come from
    // all of them. Its load runs with a limit of 4 open files for each thread and a few more:
    // each thread reads blocks of many of those files.
    const TestTempFolder root{"store-open-files"};
    constexpr size_t Blocks = 96;
    std::vector<std::vector<u8>> saves;
    u32 threads = 0;
    for (u64 seed = 0; seed < 6; ++seed) {
        saves.push_back(RandomPages(Blocks * 64, 40 + seed));
        threads = Save(root.path, fmt::format("slot-{}", seed), saves.back()).times.threads;
    }
    std::vector<u8> mixed(Blocks * 64 * Page);
    for (size_t block = 0; block < Blocks; ++block) {
        const size_t at = block * 64 * Page;
        std::memcpy(&mixed[at], &saves[block % 6][at], 64 * Page);
    }
    CHECK(Save(root.path, "slot-mixed", mixed).new_pages == 0);
    std::vector<u8> check(mixed.size(), 0x11);
    rlimit before{};
    REQUIRE(getrlimit(RLIMIT_NOFILE, &before) == 0);
    size_t open_now = 0;
    for ([[maybe_unused]] const auto& fd : std::filesystem::directory_iterator{"/proc/self/fd"}) {
        ++open_now;
    }
    rlimit low = before;
    low.rlim_cur = open_now + 4 * threads + 16;
    REQUIRE(setrlimit(RLIMIT_NOFILE, &low) == 0);
    MemoryImageStats stats;
    std::string error;
    const bool restored = RestoreMemoryImage(TableOf(root.path, "slot-mixed"), check.data(),
                                             check.size(), stats, error);
    REQUIRE(setrlimit(RLIMIT_NOFILE, &before) == 0);
    CHECK(restored);
    CHECK((check == mixed));
    ForgetMemoryStores();
}
#endif

TEST_CASE("Save state store: each thread writes its buffer more than once",
          "[common][savestate]") {
    // A thread writes its frames to the store when its buffer of 4 MiB is full, which holds
    // 21 frames of 48 random pages. 24 such blocks for each thread fill more than all the
    // buffers, so at least one thread writes its buffer before the pass ends. An image of zero
    // pages first gives the thread count.
    const TestTempFolder root{"store-buffers"};
    u32 threads = 0;
    {
        const std::vector<u8> zeros(64 * 64 * Page);
        threads = Save(root.path, "probe", zeros).times.threads;
    }
    REQUIRE(threads >= 1);
    const std::vector<u8> memory = RandomPages(24 * 64 * size_t{threads}, 9);
    const MemoryImageStats save = Save(root.path, "slot-1", memory);
    CHECK(save.times.file_writes > save.times.threads);
    std::vector<u8> check(memory.size(), 0x44);
    Restore(root.path, "slot-1", check);
    CHECK((check == memory));
    ForgetMemoryStores();
}

} // namespace Common::SaveState
