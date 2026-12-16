// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/savestate/memory_image.h"
#include "common/scope_exit.h"
#include "core/savestate/store_prefill.h"
#include "tests/common/temp_file.h"

namespace Core::SaveState {

namespace {

using namespace std::chrono_literals;
using Common::SaveState::MemoryRange;

constexpr size_t Page = 4096;

std::vector<u8> DataPages(size_t pages, u64 seed) {
    std::vector<u8> memory(pages * Page);
    std::mt19937_64 rng{seed};
    for (size_t at = 0; at < memory.size(); at += 8) {
        const u64 word = rng();
        std::memcpy(&memory[at], &word, 8);
    }
    return memory;
}

/// A slot folder with a whole state: a slot table of `memory` and the other three files.
void MakeState(const std::filesystem::path& root, const std::vector<u8>& memory) {
    const std::filesystem::path folder = root / "slot-1" / "state";
    std::filesystem::create_directories(folder);
    Common::SaveState::MemoryImageStats stats;
    std::string error;
    Common::SaveState::PendingImage pending;
    const std::vector<MemoryRange> ranges{{0, memory.size()}};
    REQUIRE(Common::SaveState::WriteMemoryImage(root, memory.data(), ranges, pending, stats,
                                                error));
    REQUIRE(Common::SaveState::CommitMemoryImage(pending, folder / "memory.bin", stats, error));
    pending.Settle();
    for (const char* name : {"kernel.lxstate", "gpu.lxstate", "gpu-maps.json"}) {
        std::ofstream{folder / name} << "x";
    }
}

StorePrefill::Timing TestTiming(std::chrono::milliseconds interval) {
    StorePrefill::Timing timing;
    timing.first_delay = 50ms;
    timing.interval = interval;
    timing.options.write_bytes_per_s = u64{1} << 40;
    timing.options.min_free_bytes = 0;
    timing.options.min_available_bytes = 0;
    return timing;
}

/// Waits up to 5 s for `count` passes.
bool WaitForPasses(StorePrefill& prefill, u32 count) {
    for (int i = 0; i < 500 && prefill.PassCount() < count; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    return prefill.PassCount() >= count;
}

} // Anonymous namespace

TEST_CASE("Save state pre-fill policy: no pass for a game with no state, then passes once it has one",
          "[core][savestate]") {
    const TestTempFolder root{"prefill-policy-state"};
    const std::vector<u8> memory = DataPages(64, 71);
    StorePrefill prefill{[&] { return StorePrefill::Memory{memory.data(), {{0, memory.size()}},
                                                           memory.size()}; },
                         TestTiming(200ms)};
    prefill.Start(root.path);
    // The first pass would come at 50 ms, and two more by now.
    std::this_thread::sleep_for(700ms);
    CHECK(prefill.PassCount() == 0);
    MakeState(root.path, memory);
    REQUIRE(WaitForPasses(prefill, 1));
    const auto passes = prefill.Passes();
    REQUIRE_FALSE(passes.empty());
    CHECK(passes[0]["whole"] == true);
    CHECK(passes[0]["pages"] == 64);
    prefill.Stop();
    Common::SaveState::ForgetMemoryStores();
}

TEST_CASE("Save state pre-fill policy: a pass comes one interval after the last pass or save",
          "[core][savestate]") {
    const TestTempFolder root{"prefill-policy-interval"};
    std::vector<u8> memory = DataPages(64, 72);
    MakeState(root.path, memory);
    using Clock = std::chrono::steady_clock;
    StorePrefill prefill{[&] { return StorePrefill::Memory{memory.data(), {{0, memory.size()}},
                                                           memory.size()}; },
                         TestTiming(300ms)};
    prefill.Start(root.path);
    const auto started = Clock::now();
    REQUIRE(WaitForPasses(prefill, 2));
    // A save: the next pass is one interval after it.
    std::this_thread::sleep_for(100ms);
    const auto asked = Clock::now();
    const nlohmann::json report = prefill.End("a save");
    CHECK(report["state"] == "policy");
    const u32 before = report.at("pass_count").get<u32>();
    REQUIRE(WaitForPasses(prefill, before + 1));
    const auto completed = Clock::now();
    const nlohmann::json passes = prefill.Passes();
    REQUIRE(passes.size() > before);
    CHECK(passes[1]["since_last_s"].get<double>() >= 0.3);
    prefill.Stop();
    CHECK(completed - asked >= 300ms);
    // at_s counts from Start, independently of the worker's last save or pass.
    const auto at = std::chrono::duration<double>{passes[before]["at_s"].get<double>()};
    CHECK(started + at - asked >= 300ms);
    Common::SaveState::ForgetMemoryStores();
}

TEST_CASE("Pre-fill retries after a scan exception and a failed pass", "[core][savestate]") {
    const TestTempFolder root{"prefill-retry"};
    const auto memory = DataPages(4, 87);
    MakeState(root.path, memory);
    std::atomic<u32> calls{};
    StorePrefill prefill{[&] {
        const auto call = ++calls;
        if (call == 1) {
            throw std::runtime_error{"no memory ranges"};
        }
        const auto size = call == 2 ? memory.size() - 1 : memory.size();
        return StorePrefill::Memory{memory.data(), {{0, size}}, memory.size()};
    }, TestTiming(100ms)};
    prefill.Start(root.path);
    REQUIRE(WaitForPasses(prefill, 2));
    const auto report = prefill.End("test");
    CHECK(report.at("passes").at(0).at("whole") == false);
    CHECK(report.at("passes").at(1).at("whole") == true);
    CHECK_FALSE(report.contains("error"));
    prefill.Stop();
    Common::SaveState::ForgetMemoryStores();
}

TEST_CASE("A load holds pre-fill until the session can resume", "[core][savestate]") {
    const TestTempFolder root{"prefill-held"};
    const auto memory = DataPages(4, 88);
    MakeState(root.path, memory);
    std::binary_semaphore running{0};
    std::atomic<u32> reads{};
    StorePrefill prefill{[&] {
        if (++reads == 1) {
            running.release();
            std::this_thread::sleep_for(100ms);
        }
        return StorePrefill::Memory{memory.data(), {{0, memory.size()}}, memory.size()};
    }, TestTiming(50ms)};
    prefill.Start(root.path);
    REQUIRE(running.try_acquire_for(5s));
    prefill.End("a load", true);
    const auto before = prefill.PassCount();
    const auto held_reads = reads.load();
    CHECK(held_reads == 1);
    std::this_thread::sleep_for(200ms);
    CHECK(reads.load() == held_reads);
    CHECK(prefill.PassCount() == before);
    prefill.Resume();
    CHECK(WaitForPasses(prefill, before + 1));
    prefill.End("failed load", true);
    prefill.Stop();
    Common::SaveState::ForgetMemoryStores();
}

TEST_CASE("A save cancels a pre-fill pass during its first round", "[.prefill-cancel]") {
    const TestTempFolder root{"prefill-policy-cancel"};
    MakeState(root.path, DataPages(1, 73));
    const auto memory = DataPages(1024, 74);
    auto timing = TestTiming(300ms);
    timing.options.round_bytes = 64 * Page;
    timing.options.write_bytes_per_s = 1 << 20;
    std::binary_semaphore writing{0};
    bool first = true;
    Common::SaveState::SetPackWriteFailuresForTests([&] {
        if (first) {
            first = false;
            writing.release();
        }
        return 0U;
    });
    SCOPE_EXIT {
        Common::SaveState::SetPackWriteFailuresForTests({});
        Common::SaveState::ForgetMemoryStores();
    };
    StorePrefill prefill{[&] { return StorePrefill::Memory{memory.data(), {{0, memory.size()}},
                                                           memory.size()}; },
                         timing};
    prefill.Start(root.path);
    REQUIRE(writing.try_acquire_for(5s));
    const auto report = prefill.End("a save");
    CHECK(report.at("pass_count") == 1);
    const auto& pass = report.at("passes").at(0);
    CHECK(pass.at("whole") == false);
    CHECK(pass.at("pages").get<u64>() < 1024);
}

} // namespace Core::SaveState
