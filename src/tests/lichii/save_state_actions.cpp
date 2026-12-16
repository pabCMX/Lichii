// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lichii/save_state_actions.h"
#include "qt_common/config/hotkey_migration.h"

using SaveStateActions::ForLoad;
using SaveStateActions::ForSave;
using SaveStateActions::Start;

namespace {

constexpr std::uint64_t GiB = std::uint64_t{1} << 30;

/// The rows of a profile that a build before the slots wrote: every old row stored with the old
/// defaults, the slot rows absent and at their defaults.
std::vector<UISettings::HotkeyRow> ProfileBeforeSlots() {
    std::vector<UISettings::HotkeyRow> rows;
    rows.push_back({"Continue/Pause Emulation", "F4", "F7", true});
    rows.push_back({"Fullscreen", "F11", "F11", true});
    rows.push_back({"Load/Remove Amiibo", "F2", "Ctrl+F2", true});
    rows.push_back({"Restart Emulation", "F6", "F6", true});
    rows.push_back({"Stop Emulation", "F5", "Shift+F6", true});
    for (int slot = 1; slot <= SaveStateActions::SLOT_COUNT; ++slot) {
        const std::string n = std::to_string(slot);
        rows.push_back({"Load State Slot " + n, "F" + n, "F" + n, false});
        rows.push_back({"Save State Slot " + n, "Shift+F" + n, "Shift+F" + n, false});
    }
    return rows;
}

UISettings::HotkeyRow& Row(std::vector<UISettings::HotkeyRow>& rows, const std::string& action) {
    for (auto& row : rows) {
        if (row.action == action) {
            return row;
        }
    }
    FAIL("no row " << action);
    return rows.front();
}

bool NoKeyTwice(const std::vector<UISettings::HotkeyRow>& rows) {
    std::set<std::string> keys;
    for (const auto& row : rows) {
        if (!row.keyseq.empty() && !keys.insert(row.keyseq).second) {
            return false;
        }
    }
    return true;
}

} // namespace

TEST_CASE("Wake clears a sleep pause unless background pause still applies", "[lichii][save_state]") {
    using SaveStateActions::AfterWake;
    CHECK_FALSE(AfterWake(true, false, true, false).queued);
    CHECK_FALSE(AfterWake(true, false, false, true).queued);
    CHECK(AfterWake(true, false, true, true).queued);
    CHECK_FALSE(AfterWake(false, true, true, true).queued);
    CHECK_FALSE(AfterWake(false, true, true, true).resume);
    CHECK(AfterWake(false, true, true, false).resume);
    CHECK(AfterWake(false, true, false, true).resume);
    CHECK_FALSE(AfterWake(false, false, false, false).resume);
}

TEST_CASE("The slots need a running game, and a load of an empty slot gives an answer",
          "[lichii][save_state]") {
    CHECK(ForLoad(true, false, true) == Start::Run);
    CHECK(ForLoad(true, false, false) == Start::Empty);
    CHECK(ForSave(true, false, 100 * GiB) == Start::Run);

    // No game, or a paused one.
    CHECK(ForLoad(false, false, true) == Start::Off);
    CHECK(ForLoad(false, false, false) == Start::Off);
    CHECK(ForSave(false, false, 100 * GiB) == Start::Off);

    // One save or load at a time, also for an empty slot.
    CHECK(ForLoad(true, true, true) == Start::Off);
    CHECK(ForLoad(true, true, false) == Start::Off);
    CHECK(ForSave(true, true, 100 * GiB) == Start::Off);
}

TEST_CASE("A save with less than 5 GiB free is refused before the game stops",
          "[lichii][save_state]") {
    CHECK(ForSave(true, false, 5 * GiB - 1) == Start::NoDisk);
    CHECK(ForSave(true, false, 5 * GiB) == Start::Run);
    // A paused game gives no answer, also with too little disk.
    CHECK(ForSave(false, false, 0) == Start::Off);
}

TEST_CASE("Each slot of each game has its own folder", "[lichii][save_state]") {
    const std::filesystem::path root{"slots"};
    const auto folder = SaveStateActions::SlotFolder(root, 0x000000000000ABCD, 3);
    CHECK(folder == root / "000000000000ABCD" / "slot-3");
    CHECK(folder != SaveStateActions::SlotFolder(root, 0x000000000000ABCD, 4));
    CHECK(folder != SaveStateActions::SlotFolder(root, 0x000000000000DCBA, 3));
    // The slots of a game share one parent folder, which holds the game's store.
    CHECK(folder.parent_path() ==
          SaveStateActions::SlotFolder(root, 0x000000000000ABCD, 1).parent_path());
}

TEST_CASE("A profile from before the slots gets the new keys once", "[lichii][save_state]") {
    auto rows = ProfileBeforeSlots();
    const auto changes = UISettings::MoveKeysForStateSlots(rows, true);
    CHECK(changes.size() == 3);
    CHECK(Row(rows, "Continue/Pause Emulation").keyseq == "F7");
    CHECK(Row(rows, "Stop Emulation").keyseq == "Shift+F6");
    CHECK(Row(rows, "Load/Remove Amiibo").keyseq == "Ctrl+F2");
    CHECK(Row(rows, "Load State Slot 4").keyseq == "F4");
    CHECK(Row(rows, "Save State Slot 1").keyseq == "Shift+F1");
    CHECK(NoKeyTwice(rows));

    // In a profile that has the slot rows, F4 on Pause is a key that the player chose.
    auto after = ProfileBeforeSlots();
    for (auto& row : after) {
        row.stored = true;
    }
    CHECK(UISettings::MoveKeysForStateSlots(after, false).empty());
    CHECK(Row(after, "Continue/Pause Emulation").keyseq == "F4");
}

TEST_CASE("A key that the player chose stays, and no key ends on two actions",
          "[lichii][save_state]") {
    auto rows = ProfileBeforeSlots();
    Row(rows, "Continue/Pause Emulation").keyseq = "F9";
    Row(rows, "Fullscreen").keyseq = "Shift+F6";        // the new default of Stop
    Row(rows, "Restart Emulation").keyseq = "Shift+F2"; // the default of Save State Slot 2
    UISettings::MoveKeysForStateSlots(rows, true);

    CHECK(Row(rows, "Continue/Pause Emulation").keyseq == "F9");
    CHECK(Row(rows, "Fullscreen").keyseq == "Shift+F6");
    CHECK(Row(rows, "Restart Emulation").keyseq == "Shift+F2");
    // Stop cannot go to its new key, so it keeps F5, and slot 5 has no load key.
    CHECK(Row(rows, "Stop Emulation").keyseq == "F5");
    CHECK(Row(rows, "Load State Slot 5").keyseq.empty());
    CHECK(Row(rows, "Save State Slot 2").keyseq.empty());
    // Pause is off F4, so slot 4 gets it.
    CHECK(Row(rows, "Load State Slot 4").keyseq == "F4");
    CHECK(NoKeyTwice(rows));
}
