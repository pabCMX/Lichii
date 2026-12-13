// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "common/savestate/serializer.h"

namespace Common::SaveState {

/// Raised when the header or the chunk table changes. A file with another value is refused.
constexpr u32 FormatVersion = 3;

/// What a state belongs to. A load refuses a state of another game or of another emulator
/// build (LoadKernelImageAtStop).
struct Identity {
    u64 program_id{};
    std::string emulator_build; ///< Common::g_scm_rev of the emulator that made the state

    void SaveState(Serializer& s);
};

/// One subsystem's state, with the version of its own layout. The bytes belong to the file
/// that holds the chunk.
struct Chunk {
    u32 version{};
    std::span<const u8> bytes;
};

/// Where the time of a Write or a Read went, in ms.
struct FileTimes {
    double pack_ms{}; ///< Zstandard, on several threads
    double disk_ms{}; ///< The file on disk, and the checks of its table
};

/// The state file: an identity and a set of named chunks. The memory image is a file of its own
/// next to it, because it is too large to hold in memory.
///
/// On disk: a table (the identity, and the name, version and size of each chunk, with a hash),
/// then the bytes of all chunks one after the other, cut into blocks of FileBlockSize. Each
/// block is one Zstandard frame with a checksum, so several threads pack and unpack the blocks.
class StateFile {
public:
    Identity identity;

    void Set(std::string name, u32 version, std::vector<u8> bytes);
    /// The chunk with this name, or null.
    [[nodiscard]] const Chunk* Find(std::string_view name) const;
    [[nodiscard]] const std::map<std::string, Chunk, std::less<>>& Chunks() const {
        return chunks;
    }

    /// Writes the file to a temporary file and renames it, so a stop in the middle leaves no
    /// half file.
    [[nodiscard]] bool Write(const std::filesystem::path& path, std::string& error,
                             FileTimes* times = nullptr) const;
    /// Fails with a reason when the file is not a state file of this format version, or when a
    /// part of it is damaged.
    [[nodiscard]] static std::optional<StateFile> Read(const std::filesystem::path& path,
                                                       std::string& error,
                                                       FileTimes* times = nullptr);

private:
    std::map<std::string, Chunk, std::less<>> chunks;
    /// The bytes of the chunks that Set took, by name.
    std::map<std::string, std::vector<u8>, std::less<>> owned;
    /// The bytes of all chunks of a file that Read read.
    std::unique_ptr<u8[]> storage;
};

} // namespace Common::SaveState
