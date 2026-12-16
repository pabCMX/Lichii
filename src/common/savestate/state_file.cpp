// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <system_error>

#include <fmt/format.h>
#include <zstd.h>

#include "common/cityhash.h"
#include "common/savestate/parallel.h"
#include "common/savestate/state_file.h"

namespace Common::SaveState {

namespace {

constexpr u32 FileMagic = Tag("LXSS");
constexpr u32 ChunkMagic = Tag("CHNK");
/// Each block of chunk data forms one Zstandard frame.
constexpr u64 FileBlockSize = u64{4} << 20;
constexpr s32 FileZstdLevel = 1;
/// No state file unpacks to more than this.
constexpr u64 MaxFileBytes = u64{4} << 30;

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct CompressFree {
    void operator()(ZSTD_CCtx* context) const {
        ZSTD_freeCCtx(context);
    }
};
struct DecompressFree {
    void operator()(ZSTD_DCtx* context) const {
        ZSTD_freeDCtx(context);
    }
};

u64 HashOf(std::span<const u8> bytes) {
    return CityHash64(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

/// `size` bytes at `begin` of the chunks one after the other: a part of one chunk, or a copy
/// into `gather` when the range covers more than one.
std::span<const u8> BodyRange(std::span<const std::span<const u8>> pieces, u64 begin, u64 size,
                              std::vector<u8>& gather) {
    u64 piece_start = 0;
    size_t index = 0;
    while (index < pieces.size() && begin >= piece_start + pieces[index].size()) {
        piece_start += pieces[index].size();
        ++index;
    }
    if (index < pieces.size() && begin + size <= piece_start + pieces[index].size()) {
        return pieces[index].subspan(begin - piece_start, size);
    }
    gather.clear();
    for (u64 at = begin; at < begin + size && index < pieces.size(); ++index) {
        const std::span<const u8> piece = pieces[index];
        const u64 from = at - piece_start;
        const u64 take = (std::min)(piece.size() - from, begin + size - at);
        gather.insert(gather.end(), piece.begin() + from, piece.begin() + from + take);
        at += take;
        piece_start += piece.size();
    }
    return gather;
}

} // Anonymous namespace

void Identity::SaveState(Serializer& s) {
    s.Do(program_id);
    s.Do(emulator_build);
}

void StateFile::Set(std::string name, u32 version, std::vector<u8> bytes) {
    std::vector<u8>& kept = owned.insert_or_assign(name, std::move(bytes)).first->second;
    chunks.insert_or_assign(std::move(name), Chunk{.version = version, .bytes = kept});
}

const Chunk* StateFile::Find(std::string_view name) const {
    const auto it = chunks.find(name);
    return it == chunks.end() ? nullptr : &it->second;
}

bool StateFile::Write(const std::filesystem::path& path, std::string& error,
                      FileTimes* times) const {
    auto start = Clock::now();
    std::vector<u8> table;
    {
        Serializer s = Serializer::Write(table);
        Identity copy = identity;
        s.Do(copy);
        s.Count(chunks.size(), 1);
        for (const auto& [name, chunk] : chunks) {
            s.Marker(ChunkMagic);
            std::string chunk_name = name;
            s.Do(chunk_name);
            u32 version = chunk.version;
            s.Do(version);
            u64 size = chunk.bytes.size();
            s.Do(size);
        }
    }
    std::vector<std::span<const u8>> pieces;
    u64 total = 0;
    for (const auto& [name, chunk] : chunks) {
        if (chunk.bytes.size() > MaxFileBytes - total) {
            error = "the chunks of the file are too large";
            return false;
        }
        pieces.push_back(chunk.bytes);
        total += chunk.bytes.size();
    }
    const size_t frames = static_cast<size_t>((total + FileBlockSize - 1) / FileBlockSize);
    std::vector<std::vector<u8>> packed(frames);
    std::vector<std::unique_ptr<ZSTD_CCtx, CompressFree>> contexts(WorkerCount());
    std::vector<std::vector<u8>> gathers(WorkerCount());
    std::atomic<bool> failed{false};
    ParallelFor(frames, [&](size_t frame, size_t worker) {
        const u64 begin = frame * FileBlockSize;
        const u64 size = (std::min)(FileBlockSize, total - begin);
        const std::span<const u8> input = BodyRange(pieces, begin, size, gathers[worker]);
        auto& context = contexts[worker];
        if (!context) {
            context.reset(ZSTD_createCCtx());
            if (!context) {
                failed = true;
                return;
            }
            ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, FileZstdLevel);
            ZSTD_CCtx_setParameter(context.get(), ZSTD_c_checksumFlag, 1);
        }
        std::vector<u8>& out = packed[frame];
        out.resize(ZSTD_compressBound(input.size()));
        const size_t written = ZSTD_compress2(context.get(), out.data(), out.size(),
                                              input.data(), input.size());
        if (ZSTD_isError(written)) {
            failed = true;
            return;
        }
        out.resize(written);
    });
    if (failed) {
        error = fmt::format("cannot pack {}", path.generic_string());
        return false;
    }
    std::vector<u8> head;
    {
        Serializer s = Serializer::Write(head);
        s.Marker(FileMagic);
        u32 format = FormatVersion;
        s.Do(format);
        s.Do(table);
        u64 hash = HashOf(table);
        s.Do(hash);
        std::vector<u64> frame_sizes;
        for (const std::vector<u8>& frame : packed) {
            frame_sizes.push_back(frame.size());
        }
        s.Do(frame_sizes);
    }
    if (times != nullptr) {
        times->pack_ms = MsSince(start);
    }
    start = Clock::now();
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
        file.write(reinterpret_cast<const char*>(head.data()),
                   static_cast<std::streamsize>(head.size()));
        for (const std::vector<u8>& frame : packed) {
            file.write(reinterpret_cast<const char*>(frame.data()),
                       static_cast<std::streamsize>(frame.size()));
        }
        file.close();
        if (!file) {
            error = fmt::format("cannot write {}", temporary.generic_string());
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        error = fmt::format("cannot rename {} to {}: {}", temporary.generic_string(),
                            path.generic_string(), ec.message());
        return false;
    }
    if (times != nullptr) {
        times->disk_ms = MsSince(start);
    }
    return true;
}

std::optional<StateFile> StateFile::Read(const std::filesystem::path& path, std::string& error,
                                         FileTimes* times) {
    auto start = Clock::now();
    std::ifstream in{path, std::ios::binary | std::ios::ate};
    if (!in) {
        error = fmt::format("cannot open {}", path.generic_string());
        return std::nullopt;
    }
    const std::streamsize file_size = in.tellg();
    std::vector<u8> bytes(static_cast<size_t>((std::max<std::streamsize>)(file_size, 0)));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!in) {
        error = fmt::format("cannot read {}", path.generic_string());
        return std::nullopt;
    }
    Serializer s = Serializer::Read(bytes);
    s.Marker(FileMagic);
    if (!s.Ok()) {
        error = "not a save state file";
        return std::nullopt;
    }
    u32 format{};
    s.Do(format);
    if (!s.Ok() || format != FormatVersion) {
        error = fmt::format("the file has format version {}, this build reads version {}", format,
                            FormatVersion);
        return std::nullopt;
    }
    std::vector<u8> table;
    s.Do(table);
    u64 hash{};
    s.Do(hash);
    std::vector<u64> frame_sizes;
    if (s.Ok() && hash != HashOf(table)) {
        s.Fail("the table of the file is damaged");
    }
    s.Do(frame_sizes);
    if (!s.Ok()) {
        error = s.Error();
        return std::nullopt;
    }

    StateFile file;
    struct Place {
        std::string name;
        u32 version;
        u64 at;
        u64 size;
    };
    std::vector<Place> places;
    u64 total = 0;
    {
        Serializer t = Serializer::Read(table);
        t.Do(file.identity);
        const size_t count = t.Count(0, 1);
        for (size_t i = 0; i < count && t.Ok(); ++i) {
            t.Marker(ChunkMagic);
            Place place{};
            t.Do(place.name);
            t.Do(place.version);
            t.Do(place.size);
            if (t.Ok() && place.size > MaxFileBytes - total) {
                t.Fail("the chunks of the file are too large");
            }
            place.at = total;
            total += place.size;
            places.push_back(std::move(place));
        }
        if (t.Ok() && t.Position() != table.size()) {
            t.Fail("the table of the file has bytes after its end");
        }
        if (!t.Ok()) {
            error = t.Error();
            return std::nullopt;
        }
    }
    // Each block has its frame, and the frames fill the rest of the file.
    const size_t frames = static_cast<size_t>((total + FileBlockSize - 1) / FileBlockSize);
    std::vector<u64> frame_at;
    u64 packed_total = 0;
    const u64 rest = bytes.size() - s.Position();
    for (const u64 size : frame_sizes) {
        if (size > rest - packed_total) {
            packed_total = rest + 1;
            break;
        }
        frame_at.push_back(s.Position() + packed_total);
        packed_total += size;
    }
    if (frame_sizes.size() != frames || packed_total != rest) {
        error = fmt::format("{} is not a whole state file", path.generic_string());
        return std::nullopt;
    }
    if (times != nullptr) {
        times->disk_ms = MsSince(start);
    }
    start = Clock::now();

    if (total > 0) {
        file.storage = std::make_unique_for_overwrite<u8[]>(static_cast<size_t>(total));
    }
    std::vector<std::unique_ptr<ZSTD_DCtx, DecompressFree>> contexts(WorkerCount());
    std::atomic<size_t> damaged{frames};
    ParallelFor(frames, [&](size_t frame, size_t worker) {
        const u64 begin = frame * FileBlockSize;
        const u64 size = (std::min)(FileBlockSize, total - begin);
        auto& context = contexts[worker];
        if (!context) {
            context.reset(ZSTD_createDCtx());
        }
        const size_t written =
            context ? ZSTD_decompressDCtx(context.get(), file.storage.get() + begin, size,
                                          bytes.data() + frame_at[frame], frame_sizes[frame])
                    : 0;
        if (!context || ZSTD_isError(written) || written != size) {
            size_t expected = frames;
            damaged.compare_exchange_strong(expected, frame);
        }
    });
    if (damaged != frames) {
        error = fmt::format("block {} of {} is damaged", damaged.load(), path.generic_string());
        return std::nullopt;
    }
    for (Place& place : places) {
        const std::span<const u8> chunk_bytes =
            place.size == 0 ? std::span<const u8>{}
                            : std::span<const u8>{file.storage.get() + place.at,
                                                  static_cast<size_t>(place.size)};
        file.chunks.insert_or_assign(std::move(place.name),
                                     Chunk{.version = place.version, .bytes = chunk_bytes});
    }
    if (times != nullptr) {
        times->pack_ms = MsSince(start);
    }
    return file;
}

} // namespace Common::SaveState
