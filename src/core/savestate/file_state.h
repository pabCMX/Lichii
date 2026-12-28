// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

#include <nlohmann/json.hpp>

#include "common/savestate/progress.h"
#include "core/savestate/stop_point.h"
#include "video_core/savestate/gpu_state.h"

namespace Core {
class System;
}

namespace Core::SaveState {

/// A save state that loads in a later boot of the same build: four files. The folder of a
/// state has them in a folder of their own, which a save puts in place with one rename, so a
/// state is whole or not there.
struct StateFilePaths {
    std::filesystem::path kernel;   ///< The kernel's objects and the services' state
    std::filesystem::path memory;   ///< Guest memory
    std::filesystem::path gpu;      ///< The GPU channels' state
    std::filesystem::path gpu_maps; ///< The device and GPU address maps
};
[[nodiscard]] StateFilePaths StateFilesIn(const std::filesystem::path& folder);
/// True when `folder` has the four files. It does not read them.
[[nodiscard]] bool HasStateFiles(const std::filesystem::path& folder);

/// The map tables of the GPU side as JSON, and back. FromJson throws when the JSON is not what
/// ToJson wrote.
[[nodiscard]] nlohmann::json MapTablesToJson(const VideoCore::SaveState::MapTables& tables);
[[nodiscard]] VideoCore::SaveState::MapTables MapTablesFromJson(const nlohmann::json& value);

/// Saves the running game into `folder` (made when it is not there). The game runs on after
/// it. A state that the folder had stays until the new one is whole and in place. Returns a
/// report with "ms" and "files_mib" (the four files on the disk).
///
/// Throws Refusal: Busy when the machine did not reach a quiet stop (a GPU channel waits for
/// something that a state cannot carry, for example), Storage when a file could not be written.
/// The game runs on in both cases.
///
/// `progress`, when given, goes from 0 to 100 while the save runs (for a progress display). A
/// save that throws leaves it where it was.
nlohmann::json SaveStateFiles(System& system, const std::filesystem::path& folder,
                              const StopOptions& stop,
                              Common::SaveState::Progress* progress = nullptr);

/// Puts the machine to the state of `folder`, which this boot or an earlier boot of the same
/// build saved from the same game. The game goes on from that state. Returns a report with
/// "ms".
///
/// Throws Refusal when it refuses: Busy as for a save, Storage when a file is not there or
/// cannot be read, Changed when the state does not fit this machine (another build, another
/// layout, threads or events that cannot be paired), SaveFolder when the state has a save folder
/// open that is not open here and `any_save_folder` is false. Nothing was changed then, and the
/// game runs on. Throws std::runtime_error when the load failed part way: the game's state is
/// damaged, and the game stays stopped.
///
/// `progress` is as for SaveStateFiles.
nlohmann::json LoadStateFiles(System& system, const std::filesystem::path& folder,
                              const StopOptions& stop,
                              Common::SaveState::Progress* progress = nullptr,
                              bool any_save_folder = false);

} // namespace Core::SaveState
