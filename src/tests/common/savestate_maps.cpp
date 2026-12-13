// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <set>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/savestate/map_diff.h"

using Common::SaveState::DiffMaps;
using Common::SaveState::LeftView;
using Common::SaveState::MapChange;
using Common::SaveState::MapRun;

namespace {

std::vector<MapRun> Runs(std::initializer_list<MapRun> runs) {
    return runs;
}

} // Anonymous namespace

TEST_CASE("Save state map diff leaves equal mappings alone", "[common][savestate]") {
    // The same memory, cut into runs at other places.
    const auto now = Runs({{0x1000, 0x3000, 0x80000, 3}, {0x8000, 0x1000, 0x10000, 1}});
    const auto saved = Runs({{0x1000, 0x1000, 0x80000, 3},
                             {0x2000, 0x2000, 0x81000, 3},
                             {0x8000, 0x1000, 0x10000, 1}});
    CHECK(DiffMaps(now, saved).Empty());
    CHECK(DiffMaps({}, {}).Empty());
}

TEST_CASE("Save state map diff unmaps what is new and maps what is gone", "[common][savestate]") {
    // Now: A at 0x1000 (3 pages), B at 0x6000. Saved: A had only 2 pages, C was at 0x9000.
    const auto now = Runs({{0x1000, 0x3000, 0x80000, 3}, {0x6000, 0x2000, 0x20000, 3}});
    const auto saved = Runs({{0x1000, 0x2000, 0x80000, 3}, {0x9000, 0x1000, 0x30000, 1}});
    const auto change = DiffMaps(now, saved);
    CHECK((change.unmap == Runs({{0x3000, 0x1000, 0x82000, 3}, {0x6000, 0x2000, 0x20000, 3}})));
    CHECK((change.map == Runs({{0x9000, 0x1000, 0x30000, 1}})));

    // The other direction is the mirror image.
    const auto back = DiffMaps(saved, now);
    CHECK((back.unmap == change.map));
    CHECK((back.map == change.unmap));
}

TEST_CASE("Save state map diff maps a range again when its memory or tag differs",
          "[common][savestate]") {
    // The middle page shows other memory, and the last page has another permission.
    const auto now = Runs({{0x1000, 0x1000, 0x80000, 3},
                           {0x2000, 0x1000, 0x55000, 3},
                           {0x3000, 0x1000, 0x82000, 1}});
    const auto saved = Runs({{0x1000, 0x3000, 0x80000, 3}});
    const auto change = DiffMaps(now, saved);
    CHECK((change.unmap ==
           Runs({{0x2000, 0x1000, 0x55000, 3}, {0x3000, 0x1000, 0x82000, 1}})));
    CHECK((change.map == Runs({{0x2000, 0x2000, 0x81000, 3}})));
}

TEST_CASE("Save state map diff compares a sparse range by its one target", "[common][savestate]") {
    const MapRun sparse{.address = 0x10000, .size = 0x8000, .target = 0, .tag = 7, .linear = false};
    MapRun shorter = sparse;
    shorter.size = 0x4000;
    CHECK(DiffMaps(Runs({sparse}), Runs({sparse})).Empty());
    const auto change = DiffMaps(Runs({sparse}), Runs({shorter}));
    CHECK(change.map.empty());
    CHECK((change.unmap == Runs({{0x14000, 0x4000, 0, 7, false}})));

    CHECK(Common::SaveState::Overlaps(Runs({sparse}), 0x17fff, 1));
    CHECK_FALSE(Common::SaveState::Overlaps(Runs({sparse}), 0x18000, 0x1000));
    CHECK_FALSE(Common::SaveState::Overlaps(Runs({sparse}), 0x8000, 0x8000));
    CHECK(Common::SaveState::Overlaps(Runs({sparse}), 0x8000, 0x8001));
}

// On Windows, a view missing from the page table can block a new mapping even after
// the load unmaps every listed view.
TEST_CASE("Save state map change finds the mappings that are in the way of its map runs",
          "[common][savestate]") {
    const MapChange change{.unmap = Runs({{0x1000, 0x2000, 0x40000, 3}}),
                           .map = Runs({{0x2000, 0x4000, 0x80000, 3}, {0x9000, 0x1000, 0x90000, 3}})};
    const std::set<u64> arena{0x2000, 0x3000, 0x4000, 0x5000, 0x7000};
    const auto views = [&arena](u64 address, u64 size) {
        std::vector<MapRun> found;
        for (auto it = arena.lower_bound(address); it != arena.end() && *it < address + size; ++it) {
            found.push_back({*it, 0x1000});
        }
        return found;
    };
    // The table has an entry for one of the pages.
    const auto has_entry = [](u64 address) { return address == 0x5000; };
    const auto left = Common::SaveState::ViewsInTheWay(change, 0x1000, views, has_entry);
    // 0x2000 is inside the unmap run, so it is a view of its own. 0x3000 and 0x4000 are one
    // view. 0x7000 is outside every map run.
    CHECK(left == std::vector<LeftView>{{0x2000, 0x1000, true, false},
                                        {0x3000, 0x2000, false, false},
                                        {0x5000, 0x1000, false, true}});
    CHECK(Common::SaveState::ViewsInTheWay(
              change, 0x1000, [](u64, u64) { return std::vector<MapRun>{}; }, has_entry)
              .empty());
}
