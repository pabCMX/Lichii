// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/savestate/memory_image.h"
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
    CHECK(WaitForPasses(prefill, 1));
    prefill.Stop();
    Common::SaveState::ForgetMemoryStores();
}

TEST_CASE("Save state pre-fill policy: a pass comes one interval after the last pass or save",
          "[core][savestate]") {
    const TestTempFolder root{"prefill-policy-interval"};
    std::vector<u8> memory = DataPages(64, 72);
    MakeState(root.path, memory);
    StorePrefill prefill{[&] { return StorePrefill::Memory{memory.data(), {{0, memory.size()}},
                                                           memory.size()}; },
                         TestTiming(300ms)};
    prefill.Start(root.path);
    REQUIRE(WaitForPasses(prefill, 2));
    // A save: the next pass is one interval after it.
    const nlohmann::json report = prefill.End("a save");
    CHECK(report["state"] == "policy");
    const u32 before = prefill.PassCount();
    REQUIRE(WaitForPasses(prefill, before + 1));
    const nlohmann::json passes = prefill.Passes();
    REQUIRE(passes.size() >= 3);
    CHECK(passes[1]["since_last_s"].get<double>() >= 0.3);
    CHECK(passes[passes.size() - 1]["since_last_s"].get<double>() >= 0.3);
    prefill.Stop();
    Common::SaveState::ForgetMemoryStores();
}

} // namespace Core::SaveState
