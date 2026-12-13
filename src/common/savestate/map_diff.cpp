// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <limits>

#include "common/savestate/map_diff.h"

namespace Common::SaveState {

namespace {

/// The part [begin, end) of a run.
MapRun Part(const MapRun& run, u64 begin, u64 end) {
    return {.address = begin,
            .size = end - begin,
            .target = run.linear ? run.target + (begin - run.address) : run.target,
            .tag = run.tag,
            .linear = run.linear};
}

/// Adds a part to a list. A part that goes on where the last one ended is joined to it.
void Add(std::vector<MapRun>& list, const MapRun& part) {
    if (!list.empty()) {
        MapRun& last = list.back();
        const bool follows = last.address + last.size == part.address && last.tag == part.tag &&
                             last.linear == part.linear &&
                             (part.linear ? last.target + last.size == part.target
                                          : last.target == part.target);
        if (follows) {
            last.size += part.size;
            return;
        }
    }
    list.push_back(part);
}

} // Anonymous namespace

MapChange DiffMaps(std::span<const MapRun> now, std::span<const MapRun> saved) {
    constexpr u64 End = (std::numeric_limits<u64>::max)();
    MapChange change;
    size_t a = 0;
    size_t b = 0;
    u64 at = 0;
    while (a < now.size() || b < saved.size()) {
        // Skip the runs that end at or before `at`.
        if (a < now.size() && now[a].address + now[a].size <= at) {
            ++a;
            continue;
        }
        if (b < saved.size() && saved[b].address + saved[b].size <= at) {
            ++b;
            continue;
        }
        const MapRun* const run_a = a < now.size() ? &now[a] : nullptr;
        const MapRun* const run_b = b < saved.size() ? &saved[b] : nullptr;
        const bool in_a = run_a != nullptr && run_a->address <= at;
        const bool in_b = run_b != nullptr && run_b->address <= at;
        // The piece [at, next) is inside or outside each run as a whole.
        u64 next = End;
        if (run_a != nullptr) {
            next = (std::min)(next, in_a ? run_a->address + run_a->size : run_a->address);
        }
        if (run_b != nullptr) {
            next = (std::min)(next, in_b ? run_b->address + run_b->size : run_b->address);
        }
        if (in_a || in_b) {
            const MapRun part_a = in_a ? Part(*run_a, at, next) : MapRun{};
            const MapRun part_b = in_b ? Part(*run_b, at, next) : MapRun{};
            if (!(in_a && in_b && part_a == part_b)) {
                if (in_a) {
                    Add(change.unmap, part_a);
                }
                if (in_b) {
                    Add(change.map, part_b);
                }
            }
        }
        at = next;
    }
    return change;
}

bool Overlaps(std::span<const MapRun> runs, u64 address, u64 size) {
    const auto it = std::ranges::upper_bound(runs, address, {},
                                             [](const MapRun& run) { return run.address + run.size; });
    return it != runs.end() && it->address < address + size;
}

} // namespace Common::SaveState
