// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

/// The keys of a profile that a build before the save state slots wrote. QtConfig writes every
/// hotkey as a key that the player chose (KeySeq\default is false, also for a key at its
/// default), so a new default does not reach such a profile by itself. Needs no Qt, so the unit
/// tests use it.
namespace UISettings {

/// One hotkey row as QtConfig::ReadShortcutValues read it.
struct HotkeyRow {
    std::string action;
    /// The profile's key, or the table default when the profile has no row.
    std::string keyseq;
    std::string default_keyseq;
    /// The profile has a key for this action.
    bool stored{};
};

/// A key that MoveKeysForStateSlots changed, for the log.
struct HotkeyMove {
    std::string action;
    std::string from;
    std::string to;
};

/// The defaults that went off F2, F4 and F5 to make room for the slot loads.
struct MovedDefault {
    std::string_view action;
    std::string_view old_default;
};
inline constexpr std::array<MovedDefault, 3> moved_defaults{{
    {"Load/Remove Amiibo", "F2"},
    {"Continue/Pause Emulation", "F4"},
    {"Stop Emulation", "F5"},
}};

/// Gives the keys of the new defaults to a profile, with no key on two rows that was not there
/// before. before_slots: the profile has no row for the slots. In this order:
/// 1. A key that the player has stays. That is every stored key, except the old default of a
///    row in moved_defaults when before_slots is true.
/// 2. Such an old default goes to the row's new default. When a key of step 1 holds the new
///    default, the row keeps its old default.
/// 3. A row that the profile does not have gets its default, or no key when steps 1 and 2 hold
///    that key. In a profile from before the slots, these are the slot rows.
/// Returns the changes from the profile's keys.
inline std::vector<HotkeyMove> MoveKeysForStateSlots(std::vector<HotkeyRow>& rows,
                                                     bool before_slots) {
    const auto is_moved = [&](const HotkeyRow& row) {
        return before_slots && row.stored &&
               std::ranges::any_of(moved_defaults, [&](const MovedDefault& moved) {
                   return moved.action == row.action && moved.old_default == row.keyseq &&
                          moved.old_default != row.default_keyseq;
               });
    };
    std::vector<std::string> taken;
    const auto is_taken = [&](const std::string& keyseq) {
        return !keyseq.empty() && std::ranges::find(taken, keyseq) != taken.end();
    };
    for (const HotkeyRow& row : rows) {
        if (row.stored && !is_moved(row)) {
            taken.push_back(row.keyseq);
        }
    }
    std::vector<HotkeyMove> changes;
    for (HotkeyRow& row : rows) {
        if (is_moved(row) && !is_taken(row.default_keyseq)) {
            changes.push_back({row.action, row.keyseq, row.default_keyseq});
            row.keyseq = row.default_keyseq;
        }
        if (row.stored) {
            taken.push_back(row.keyseq);
        }
    }
    for (HotkeyRow& row : rows) {
        if (!row.stored && is_taken(row.keyseq)) {
            changes.push_back({row.action, row.keyseq, ""});
            row.keyseq.clear();
        }
    }
    return changes;
}

} // namespace UISettings
