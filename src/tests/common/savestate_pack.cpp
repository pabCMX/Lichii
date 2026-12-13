// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <deque>
#include <map>
#include <random>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/savestate/plain_pack.h"

namespace {

using namespace Common::SaveState;

struct Range {
    static constexpr bool plain_data = true;
    u64 address;
    u32 handle;
    bool heap;
    auto operator<=>(const Range&) const = default;
};

/// A struct with containers: its own pair of functions.
struct Region {
    u64 size{};
    std::vector<u8> blocks;
    std::vector<bool> pages;
    bool operator==(const Region&) const = default;

    friend void Pack(Packer& out, const Region& region) {
        Pack(out, region.size);
        Pack(out, region.blocks);
        Pack(out, region.pages);
    }
    friend bool Unpack(Unpacker& in, Region& region) {
        return Unpack(in, region.size) && Unpack(in, region.blocks) && Unpack(in, region.pages);
    }
};

struct NotMarked {
    u64 value;
};

static_assert(Packable<u32>);
static_assert(Packable<Range>);
static_assert(Packable<Region>);
static_assert((Packable<std::map<std::pair<u32, u64>, std::pair<u64, u64>>>));
static_assert((Packable<std::map<u64, Region>>));
static_assert((Packable<std::array<bool, 64>>));
// A struct that nobody marked, and a pointer, have no file form.
static_assert(!Packable<NotMarked>);
static_assert(!Packable<std::vector<NotMarked>>);
static_assert(!Packable<int*>);
static_assert(!Packable<const int>);
static_assert((!Packable<std::map<u64, const void*>>));

template <typename T>
T RoundTrip(const T& value) {
    Packer out;
    Pack(out, value);
    Unpacker in{out.bytes};
    T read{};
    REQUIRE(Unpack(in, read));
    REQUIRE(in.Done());
    return read;
}

} // Anonymous namespace

TEST_CASE("Plain data packs to bytes and back", "[savestate]") {
    const std::map<std::pair<u32, u64>, std::pair<u64, u64>> pairs{{{1, 2}, {3, 4}},
                                                                  {{5, 6}, {7, 8}}};
    CHECK(RoundTrip(pairs) == pairs);
    const std::map<u64, Region> regions{{0x1000, {0x2000, {1, 0, 4}, {true, false, true}}},
                                        {0x9000, {0x40, {}, {}}}};
    CHECK(RoundTrip(regions) == regions);
    const std::vector<Range> ranges{{0x10, 7, true}, {0x20, 8, false}};
    CHECK(RoundTrip(ranges) == ranges);
    const std::set<u32> ids{4, 9, 1};
    CHECK(RoundTrip(ids) == ids);
    const std::deque<std::pair<u64, u64>> queue{{1, 2}, {3, 4}};
    CHECK(RoundTrip(queue) == queue);
    std::array<bool, 64> flags{};
    flags[3] = flags[63] = true;
    CHECK(RoundTrip(flags) == flags);
    CHECK(RoundTrip(std::vector<bool>{true, false, false, true}) ==
          std::vector<bool>{true, false, false, true});
}

TEST_CASE("Packed bytes that are cut short or too long are refused", "[savestate]") {
    const std::map<u64, Region> regions{{0x1000, {0x2000, {1, 0, 4}, {true, false, true}}}};
    Packer out;
    Pack(out, regions);
    for (size_t size = 0; size < out.bytes.size(); ++size) {
        Unpacker in{std::span{out.bytes}.first(size)};
        std::map<u64, Region> read;
        CHECK_FALSE((Unpack(in, read) && in.Done()));
    }
    // A count far over what the bytes can hold does not allocate.
    Packer huge;
    huge.Count(~u64{0});
    Unpacker in{huge.bytes};
    std::vector<u64> read;
    CHECK_FALSE(Unpack(in, read));
    // Bytes after the value: not a whole value of this type.
    out.bytes.push_back(0);
    Unpacker longer{out.bytes};
    std::map<u64, Region> read_longer;
    CHECK(Unpack(longer, read_longer));
    CHECK_FALSE(longer.Done());
}

TEST_CASE("Bits pack as words and back", "[savestate]") {
    std::mt19937 rng{5};
    for (const size_t count : {0, 1, 7, 8, 9, 63, 64, 65, 200, 100'001}) {
        std::vector<bool> bits(count);
        for (size_t index = 0; index < count; ++index) {
            bits[index] = (rng() & 3) == 0;
        }
        INFO(count);
        CHECK(RoundTrip(bits) == bits);
        Packer out;
        Pack(out, bits);
        // One bit for each element, in words of 64, after the count.
        CHECK(out.bytes.size() == sizeof(u64) + (count + 63) / 64 * 8);
    }
}

TEST_CASE("Packed bits with a bit after the last element, or too few words, are refused",
          "[savestate]") {
    std::vector<bool> bits(70, true);
    Packer out;
    Pack(out, bits);
    // Bit 70 is in the second word, after the last element.
    std::vector<u8> extra = out.bytes;
    extra[sizeof(u64) + 70 / 8] |= static_cast<u8>(1U << (70 % 8));
    Unpacker in{extra};
    std::vector<bool> read;
    CHECK_FALSE(Unpack(in, read));
    // A count of more bits than the words hold.
    Packer huge;
    huge.Count(~u64{0});
    huge.Count(0);
    Unpacker in_huge{huge.bytes};
    CHECK_FALSE(Unpack(in_huge, read));
    Unpacker cut{std::span{out.bytes}.first(out.bytes.size() - 1)};
    CHECK_FALSE(Unpack(cut, read));
}

// The check of packed bytes (HostCapture's Fits) walks them with Skip, so Skip must take
// exactly the bytes that Unpack takes, at every place where the bytes can end.
TEST_CASE("Skip takes the packed bytes that Unpack takes, and no others", "[savestate]") {
    // A marked struct can have an Unpack of its own that refuses bytes: Skip leaves it out.
    static_assert(!IsSkippable<Range>);
    static_assert(!IsSkippable<std::vector<Range>>);
    using Page = std::array<u8, 64>;
    using Kept = std::pair<std::vector<u64>, std::vector<std::pair<u64, Page>>>;
    Kept value;
    std::mt19937_64 rng{7};
    for (int i = 0; i < 3; ++i) {
        value.first.push_back(rng());
    }
    for (int i = 0; i < 5; ++i) {
        Page page{};
        for (u8& byte : page) {
            byte = static_cast<u8>(rng());
        }
        value.second.emplace_back(rng(), page);
    }
    Packer out;
    Pack(out, value);
    const std::span<const u8> bytes{out.bytes};
    for (size_t size = 0; size <= bytes.size(); ++size) {
        Unpacker skip_in{bytes.first(size)};
        Unpacker unpack_in{bytes.first(size)};
        Kept read;
        const bool skipped = Skip<Kept>(skip_in) && skip_in.Done();
        const bool unpacked = Unpack(unpack_in, read) && unpack_in.Done();
        CHECK(skipped == unpacked);
        CHECK(skipped == (size == bytes.size()));
    }
    // A count of pages that the bytes cannot hold.
    std::vector<u8> wrong{out.bytes};
    const u64 too_many = 1000;
    std::memcpy(wrong.data() + sizeof(u64) + 3 * sizeof(u64), &too_many, sizeof(too_many));
    Unpacker skip_in{wrong};
    Unpacker unpack_in{wrong};
    Kept read;
    CHECK_FALSE(Skip<Kept>(skip_in));
    CHECK_FALSE(Unpack(unpack_in, read));
}
