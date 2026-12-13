// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace Common::SaveState {

/// One mapped range of an address table: the game's page table, the device maps or a GPU address
/// space. [address, address + size) shows `target`.
struct MapRun {
    u64 address{};
    u64 size{};
    u64 target{};
    /// What else must be equal for two runs to be the same mapping: a permission, a kind.
    u64 tag{};
    /// The target goes up with the address (a mapping of memory). When false, the whole run has
    /// the one target (a sparse range).
    bool linear{true};

    bool operator==(const MapRun&) const = default;
};

/// What turns one table into another.
struct MapChange {
    std::vector<MapRun> unmap; ///< Ranges of the present table that the other table does not have
    std::vector<MapRun> map;   ///< Ranges of the other table that the present table does not have

    [[nodiscard]] bool Empty() const {
        return unmap.empty() && map.empty();
    }
};

/// The change from the table `now` to the table `saved`. Each table is in address order with no
/// overlap. A range that both tables map the same way is in neither list, so a load leaves it
/// alone. A range that they map in different ways is in both lists.
[[nodiscard]] MapChange DiffMaps(std::span<const MapRun> now, std::span<const MapRun> saved);

/// True when [address, address + size) overlaps a run of `runs` (in address order, no overlap).
[[nodiscard]] bool Overlaps(std::span<const MapRun> runs, u64 address, u64 size);

/// A mapping that is still there where a change is about to map, after the unmap step of the
/// change. The table that the change was made from did not agree with what is mapped.
struct LeftView {
    u64 address{};
    u64 size{};
    bool unmapped{};  ///< The unmap step covered the place, and the mapping stayed
    bool has_entry{}; ///< The table has an entry for the place, and the change did not list it

    bool operator==(const LeftView&) const = default;
};

/// The mappings that are in the way of the map runs of `change`. `views(address, size)` gives
/// the mapped ranges in address order. Adjacent pages form one range when the unmap step
/// covered both or neither and both have the same page table status.
template <typename Views, typename HasEntry>
[[nodiscard]] std::vector<LeftView> ViewsInTheWay(const MapChange& change, u64 page_size,
                                                  Views&& views, HasEntry&& has_entry) {
    std::vector<LeftView> left;
    for (const MapRun& run : change.map) {
        for (const auto& view : views(run.address, run.size)) {
            for (u64 offset = 0; offset < view.size; offset += page_size) {
                const u64 address = view.address + offset;
                const LeftView page{.address = address,
                                    .size = page_size,
                                    .unmapped = Overlaps(change.unmap, address, page_size),
                                    .has_entry = has_entry(address)};
                if (!left.empty() && left.back().address + left.back().size == address &&
                    left.back().unmapped == page.unmapped &&
                    left.back().has_entry == page.has_entry) {
                    left.back().size += page_size;
                } else {
                    left.push_back(page);
                }
            }
        }
    }
    return left;
}

} // namespace Common::SaveState
