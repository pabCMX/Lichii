// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

#include <fmt/format.h>

#include "common/common_types.h"

/// Save State and Load State in the main window's Emulation menu. Each game has five slots. A
/// save replaces the state of its slot. A state stays on disk, and it loads in a later run of
/// the same game with the same build of Lichii (Core::SaveState::LoadStateFiles).
namespace SaveStateActions {

inline constexpr int SLOT_COUNT = 5;

/// A save writes the new state beside the old one of its slot and then drops the old one, so it
/// needs room for a whole state, which can be several GB, with some to spare.
inline constexpr u64 SAVE_FREE_BYTES = u64{5} << 30;

enum class Start {
    Off,    ///< No running game, a paused one, or a save or a load is in work: nothing happens
    Run,    ///< The save or the load starts
    Empty,  ///< A load of an empty slot: the player is told, and nothing else happens
    NoDisk, ///< A save with too little free disk: refused before the game is stopped
};

/// running: a game runs and is not paused. busy: a save or a load of a slot is in work. The
/// actions of every slot are on when this is true, so that each key gives an answer.
[[nodiscard]] constexpr bool Ready(bool running, bool busy) {
    return running && !busy;
}

struct WakeAction {
    bool queued;
    bool resume;
};

[[nodiscard]] constexpr WakeAction AfterWake(bool queued, bool auto_paused, bool in_background,
                                             bool pause_background) {
    const bool keep_paused = in_background && pause_background;
    return {queued && keep_paused, auto_paused && !keep_paused};
}

/// What a load of a slot does. has_state: the slot has a state on disk.
[[nodiscard]] constexpr Start ForLoad(bool running, bool busy, bool has_state) {
    if (!Ready(running, busy)) {
        return Start::Off;
    }
    return has_state ? Start::Run : Start::Empty;
}

/// What a save into a slot does. free_bytes: the free space on the disk of the slot's folder.
[[nodiscard]] constexpr Start ForSave(bool running, bool busy, u64 free_bytes) {
    if (!Ready(running, busy)) {
        return Start::Off;
    }
    return free_bytes >= SAVE_FREE_BYTES ? Start::Run : Start::NoDisk;
}

/// The folder of a slot (1 to SLOT_COUNT) of a game, under `root`.
[[nodiscard]] inline std::filesystem::path SlotFolder(const std::filesystem::path& root,
                                                      u64 program_id, int slot) {
    return root / fmt::format("{:016X}", program_id) / fmt::format("slot-{}", slot);
}

} // namespace SaveStateActions
