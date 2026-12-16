// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <map>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lichii/save_state_actions.h"
#include "qt_common/config/hotkey_migration.h"
#include "qt_common/config/uisettings.h"

TEST_CASE("A fresh Qt profile gives every state slot a distinct shortcut", "[lichii][save_state]") {
    std::vector<UISettings::HotkeyRow> rows;
    for (const auto& [name, group, shortcut] : UISettings::default_hotkeys) {
        rows.push_back({name, shortcut.keyseq, shortcut.keyseq, false});
    }
    CHECK(UISettings::MoveKeysForStateSlots(rows, true).empty());

    std::map<std::string, std::string> actions;
    for (const auto& row : rows) {
        if (!row.keyseq.empty()) {
            CAPTURE(row.action, row.keyseq);
            CHECK(actions.emplace(row.keyseq, row.action).second);
        }
    }
    for (int slot = 1; slot <= SaveStateActions::SLOT_COUNT; ++slot) {
        const auto number = std::to_string(slot);
        CHECK(actions["F" + number] == "Load State Slot " + number);
        CHECK(actions["Shift+F" + number] == "Save State Slot " + number);
    }
    CHECK(actions["F7"] == "Continue/Pause Emulation");
    CHECK(actions["Shift+F6"] == "Stop Emulation");
    CHECK(actions["Ctrl+F2"] == "Load/Remove Amiibo");
}
