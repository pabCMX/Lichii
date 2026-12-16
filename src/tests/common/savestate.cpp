// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/savestate/serializer.h"
#include "common/savestate/state_file.h"
#include "tests/common/temp_file.h"

namespace Common::SaveState {

namespace {

struct Inner {
    u32 id{};
    std::string name;

    void SaveState(Serializer& s) {
        s.Marker(Tag("INNR"));
        s.Do(id);
        s.Do(name);
    }
    bool operator==(const Inner&) const = default;
};

struct Outer {
    u64 value{};
    f32 ratio{};
    std::array<u16, 3> plain_array{};
    std::array<Inner, 2> inner_array{};
    std::vector<u32> plain_vector;
    std::vector<Inner> inner_vector;
    std::vector<bool> bits;
    std::deque<s16> queue;
    std::optional<Inner> maybe;
    std::optional<u8> empty;
    std::map<u32, std::string> by_id;
    std::pair<u32, std::string> pair;
    std::atomic<u32> counter{};

    void SaveState(Serializer& s) {
        s.Marker(Tag("OUTR"));
        s.Do(value);
        s.Do(ratio);
        s.Do(plain_array);
        s.Do(inner_array);
        s.Do(plain_vector);
        s.Do(inner_vector);
        s.Do(bits);
        s.Do(queue);
        s.Do(maybe);
        s.Do(empty);
        s.Do(by_id);
        s.Do(pair);
        s.Do(counter);
    }
};

void FillOuter(Outer& outer) {
    outer.value = 0x1122334455667788ULL;
    outer.ratio = 1.5f;
    outer.plain_array = {1, 2, 3};
    outer.inner_array = {Inner{7, "seven"}, Inner{8, "eight"}};
    outer.plain_vector = {10, 20, 30, 40};
    outer.inner_vector = {Inner{1, "a"}, Inner{2, ""}, Inner{3, "ccc"}};
    outer.bits = {true, false, true};
    outer.queue = {-1, 2, -3};
    outer.maybe = Inner{9, "nine"};
    outer.by_id = {{5, "five"}, {6, "six"}};
    outer.pair = {4, "four"};
    outer.counter = 77;
}

Identity MakeIdentity() {
    return Identity{.program_id = 0x0000000000001234ULL, .emulator_build = "test-build"};
}

} // Anonymous namespace

TEST_CASE("Save state serializer: a round trip keeps every field", "[common][savestate]") {
    Outer saved;
    FillOuter(saved);
    const std::vector<u8> bytes = ToBytes(saved);

    Serializer measure = Serializer::Measure();
    measure.Do(saved);
    REQUIRE(measure.Position() == bytes.size());

    Outer loaded;
    loaded.empty = 3;
    Serializer read = Serializer::Read(bytes);
    read.Do(loaded);
    REQUIRE(read.Ok());
    REQUIRE(read.Position() == bytes.size());
    REQUIRE(loaded.value == saved.value);
    REQUIRE(loaded.ratio == saved.ratio);
    REQUIRE(loaded.plain_array == saved.plain_array);
    REQUIRE(loaded.inner_array == saved.inner_array);
    REQUIRE(loaded.plain_vector == saved.plain_vector);
    REQUIRE(loaded.inner_vector == saved.inner_vector);
    REQUIRE(loaded.bits == saved.bits);
    REQUIRE(loaded.queue == saved.queue);
    REQUIRE(loaded.maybe == saved.maybe);
    REQUIRE(!loaded.empty.has_value());
    REQUIRE(loaded.by_id == saved.by_id);
    REQUIRE(loaded.pair == saved.pair);
    REQUIRE(loaded.counter.load() == 77);

    // The same state gives the same bytes: the stop point check depends on it.
    REQUIRE(ToBytes(loaded) == bytes);
}

TEST_CASE("Save state serializer: short data is an error, not a crash", "[common][savestate]") {
    Outer saved;
    FillOuter(saved);
    const std::vector<u8> bytes = ToBytes(saved);
    for (const size_t size : {size_t{0}, size_t{3}, bytes.size() / 2, bytes.size() - 1}) {
        Outer loaded;
        Serializer read = Serializer::Read(std::span{bytes.data(), size});
        read.Do(loaded);
        REQUIRE(!read.Ok());
    }
}

TEST_CASE("Save state serializer: a count larger than the data is refused",
          "[common][savestate]") {
    std::vector<u8> bytes;
    Serializer write = Serializer::Write(bytes);
    u64 huge = 0x7fffffffffffULL;
    write.Do(huge);

    std::vector<u64> loaded;
    Serializer read = Serializer::Read(bytes);
    read.Do(loaded);
    REQUIRE(!read.Ok());
    REQUIRE(loaded.empty());
}

TEST_CASE("Save state serializer: another marker is an error", "[common][savestate]") {
    Inner saved{1, "x"};
    std::vector<u8> bytes = ToBytes(saved);
    bytes[0] ^= 0xff;
    Inner loaded;
    Serializer read = Serializer::Read(bytes);
    read.Do(loaded);
    REQUIRE(!read.Ok());
}

TEST_CASE("An oversized state leaves the previous file in place", "[common][savestate]") {
    StateFile file;
    file.Set("original", 1, {42});
    const TestTempFile path{"oversized-state"};
    std::string error;
    REQUIRE(file.Write(path.path, error));
    // Each chunk borrows the same 4 MiB buffer, so the test needs no large allocation.
    const std::vector<u8> block(4 << 20);
    auto& chunks = const_cast<std::map<std::string, Chunk, std::less<>>&>(file.Chunks());
    for (size_t i = 0; i < 1024; ++i) {
        chunks.emplace(std::to_string(i), Chunk{1, block});
    }
    REQUIRE_FALSE(file.Write(path.path, error));
    const auto saved = StateFile::Read(path.path, error);
    REQUIRE(saved);
    CHECK(saved->Chunks().size() == 1);
    REQUIRE(saved->Find("original"));
    CHECK(saved->Find("original")->bytes.front() == 42);
}

TEST_CASE("Save state file: chunks and identity round trip", "[common][savestate]") {
    StateFile file;
    file.identity = MakeIdentity();
    file.Set("timing", 3, {1, 2, 3, 4});
    file.Set("empty", 1, {});

    const TestTempFile path_file{"lichii-savestate-test-chunks.state"};
    std::string error;
    REQUIRE(file.Write(path_file.path, error));
    const auto loaded = StateFile::Read(path_file.path, error);
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->identity.program_id == file.identity.program_id);
    REQUIRE(loaded->identity.emulator_build == file.identity.emulator_build);
    REQUIRE(loaded->Chunks().size() == 2);
    const Chunk* timing = loaded->Find("timing");
    REQUIRE(timing != nullptr);
    REQUIRE(timing->version == 3);
    REQUIRE(std::ranges::equal(timing->bytes, std::vector<u8>{1, 2, 3, 4}));
    REQUIRE(loaded->Find("empty")->bytes.empty());
    REQUIRE(loaded->Find("none") == nullptr);
}

TEST_CASE("Save state file: damage and other formats are refused", "[common][savestate]") {
    StateFile file;
    file.identity = MakeIdentity();
    file.Set("timing", 1, std::vector<u8>(64, 0x5a));
    const TestTempFile path_file{"lichii-savestate-test-damage.state"};
    const auto& path = path_file.path;
    std::string error;
    REQUIRE(file.Write(path, error));
    std::vector<u8> bytes(std::filesystem::file_size(path));
    {
        std::ifstream in{path, std::ios::binary};
        in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    const auto refused = [&](const std::vector<u8>& content) {
        std::ofstream out{path, std::ios::binary | std::ios::trunc};
        out.write(reinterpret_cast<const char*>(content.data()),
                  static_cast<std::streamsize>(content.size()));
        out.close();
        return !StateFile::Read(path, error).has_value();
    };

    // The last bytes are the checksum of the one block.
    std::vector<u8> damaged = bytes;
    damaged[damaged.size() - 2] ^= 1;
    REQUIRE(refused(damaged));
    REQUIRE(error.find("damaged") != std::string::npos);

    // Byte 20 is in the table: the program id.
    std::vector<u8> damaged_table = bytes;
    damaged_table[12 + 8] ^= 1;
    REQUIRE(refused(damaged_table));
    REQUIRE(error.find("damaged") != std::string::npos);

    std::vector<u8> other_format = bytes;
    other_format[4] ^= 0x40;
    REQUIRE(refused(other_format));
    REQUIRE(error.find("format version") != std::string::npos);

    REQUIRE(refused(std::vector<u8>(bytes.begin(), bytes.begin() + bytes.size() / 2)));
    std::vector<u8> longer = bytes;
    longer.push_back(0);
    REQUIRE(refused(longer));
    REQUIRE(refused(std::vector<u8>{'n', 'o', 'p', 'e'}));
    REQUIRE(!refused(bytes));
}

TEST_CASE("Save state file: write and read a file", "[common][savestate]") {
    StateFile file;
    file.identity = MakeIdentity();
    file.Set("gpu", 2, std::vector<u8>(1000, 7));
    const TestTempFile path_file{"lichii-savestate-test.state"};
    const auto& path = path_file.path;
    std::string error;
    REQUIRE(file.Write(path, error));
    const auto loaded = StateFile::Read(path, error);
    REQUIRE(loaded.has_value());
    REQUIRE(std::ranges::equal(loaded->Find("gpu")->bytes, std::vector<u8>(1000, 7)));
    REQUIRE(!std::filesystem::exists(path.string() + ".tmp"));
    // The file on disk is packed: 1000 equal bytes take little room.
    REQUIRE(std::filesystem::file_size(path) < 500);
    std::filesystem::remove(path);
    REQUIRE(!StateFile::Read(path, error).has_value());
}

TEST_CASE("Save state file: chunks over several blocks read back", "[common][savestate]") {
    // Blocks of 4 MiB: one chunk ends inside a block and the next starts there, one chunk is
    // inside a block, and one covers several blocks.
    StateFile file;
    file.identity = MakeIdentity();
    std::mt19937 rng{17};
    const auto make = [&rng](size_t size) {
        std::vector<u8> bytes(size);
        for (size_t i = 0; i < bytes.size(); i += 64) {
            bytes[i] = static_cast<u8>(rng());
        }
        return bytes;
    };
    const std::vector<u8> first = make((size_t{5} << 20) + 3);
    const std::vector<u8> small = make(1);
    const std::vector<u8> large = make((size_t{13} << 20) + 77);
    file.Set("a_first", 1, first);
    file.Set("b_small", 1, small);
    file.Set("c_large", 1, large);
    file.Set("d_empty", 1, {});
    const TestTempFile path_file{"lichii-savestate-test-large.state"};
    std::string error;
    FileTimes times;
    REQUIRE(file.Write(path_file.path, error, &times));
    const auto loaded = StateFile::Read(path_file.path, error, &times);
    REQUIRE(loaded.has_value());
    REQUIRE(std::ranges::equal(loaded->Find("a_first")->bytes, first));
    REQUIRE(std::ranges::equal(loaded->Find("b_small")->bytes, small));
    REQUIRE(std::ranges::equal(loaded->Find("c_large")->bytes, large));
    REQUIRE(loaded->Find("d_empty")->bytes.empty());
}

} // namespace Common::SaveState
