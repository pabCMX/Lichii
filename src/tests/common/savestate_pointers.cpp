// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/savestate/pointer_table.h"

using Common::SaveState::FieldTally;
using Common::SaveState::FixWord;
using Common::SaveState::GuestRanges;
using Common::SaveState::KindByRange;
using Common::SaveState::ProcessBases;
using Common::SaveState::SavedKind;
using Common::SaveState::WordKind;
using Verdict = FieldTally::Verdict;

namespace {

FieldTally Tally(std::initializer_list<WordKind> words) {
    FieldTally tally;
    for (const WordKind word : words) {
        tally.Add(word);
    }
    return tally;
}

} // Anonymous namespace

TEST_CASE("Save state pointer table: the two mappings of guest memory are known by their range",
          "[common][savestate]") {
    const GuestRanges ranges{0x1E5'0000'0000, 0x3'8000'0000, 0x200'0000'0000, 0x80'0000'0000};
    CHECK(KindByRange(0, ranges) == WordKind::Null);
    CHECK(KindByRange(0x1E5'0000'0000, ranges) == WordKind::Guest);
    CHECK(KindByRange(0x1E8'7FFF'FFF8, ranges) == WordKind::Guest);
    CHECK(KindByRange(0x1E8'8000'0000, ranges) == std::nullopt); // one past guest memory
    // The base of the arena is reserved address space with nothing mapped at it, and it is a
    // pointer all the same.
    CHECK(KindByRange(0x200'0000'0000, ranges) == WordKind::Arena);
    CHECK(KindByRange(0x1234, ranges) == WordKind::Number);
    CHECK(KindByRange(0xFFFF'8000'0000'0000, ranges) == WordKind::Number);
    CHECK(KindByRange(0x7FF6'1234'5678, ranges) == std::nullopt);

    // No address space for the second mapping: its base is null, and no value is in it.
    const GuestRanges no_arena{0x1E5'0000'0000, 0x3'8000'0000, 0, 0x80'0000'0000};
    CHECK(KindByRange(1, no_arena) == WordKind::Number);
    CHECK(KindByRange(0x20'0000'0000, no_arena) == std::nullopt);
}

TEST_CASE("Save state pointer table: a pointer of one process is the same place in another",
          "[common][savestate]") {
    const ProcessBases saved{{0x1E5'0000'0000, 0x3'8000'0000, 0x200'0000'0000, 0x80'0000'0000},
                             0x7FF6'9000'0000, 0x400'0000};
    const ProcessBases now{{0x174'9B30'0000, 0x3'8000'0000, 0x1F5'DB60'0000, 0x80'0000'0000},
                           0x7FF7'1000'0000, 0x400'0000};
    // A kernel object 0x1234'5678 bytes into guest memory.
    CHECK(SavedKind(0x1E5'1234'5678, saved) == WordKind::Guest);
    CHECK(FixWord(WordKind::Guest, 0x1E5'1234'5678, saved, now) == 0x174'AD64'5678);
    // A virtual table 0x12'3450 bytes into the module.
    CHECK(SavedKind(0x7FF6'9012'3450, saved) == WordKind::Exe);
    CHECK(FixWord(WordKind::Exe, 0x7FF6'9012'3450, saved, now) == 0x7FF7'1012'3450);
    CHECK(SavedKind(0x200'0000'1000, saved) == WordKind::Arena);
    CHECK(FixWord(WordKind::Arena, 0x200'0000'1000, saved, now) == 0x1F5'DB60'1000);
    // Host memory and numbers are not told apart by the value, and they have no place to go.
    CHECK(SavedKind(0x1A2'B3C4'D5E0, saved) == std::nullopt);
    CHECK(SavedKind(0x8c, saved) == std::nullopt);
    CHECK(SavedKind(0, saved) == WordKind::Null);
    CHECK(FixWord(WordKind::Host, 0x1A2'B3C4'D5E0, saved, now) == std::nullopt);
}

TEST_CASE("Save state pointer table: two boots together refuse a field of packed numbers",
          "[common][savestate]") {
    // Two 32-bit numbers side by side, the same in 85 objects and 0 in the others. In one boot
    // an address range lies over the value, and the field looks like a pointer.
    FieldTally first;
    FieldTally second;
    for (int i = 0; i < 85; ++i) {
        first.Add(WordKind::Arena);
        second.Add(WordKind::Number);
    }
    for (int i = 0; i < 84; ++i) {
        first.Add(WordKind::Null);
        second.Add(WordKind::Null);
    }
    CHECK(first.GetVerdict() == Verdict::Pointer);
    CHECK(second.GetVerdict() == Verdict::NotPointer);
    CHECK(FieldTally::VerdictOf(first.KindMask() | second.KindMask()) == Verdict::Unclear);

    // A real pointer field that is null in every object of the second boot stays a pointer.
    FieldTally all_null;
    all_null.Add(WordKind::Null);
    FieldTally linked;
    linked.Add(WordKind::Guest);
    CHECK(FieldTally::VerdictOf(linked.KindMask() | all_null.KindMask()) == Verdict::Pointer);
}

TEST_CASE("Save state pointer table: an offset is a pointer only when no object has a number there",
          "[common][savestate]") {
    // A list link: some objects are linked and the others have null.
    CHECK(Tally({WordKind::Guest, WordKind::Null, WordKind::Guest}).GetVerdict() ==
          Verdict::Pointer);
    // A counter or a time. One value is in the address range by chance.
    CHECK(Tally({WordKind::Number, WordKind::Guest, WordKind::Number}).GetVerdict() ==
          Verdict::Unclear);
    CHECK(Tally({WordKind::Number, WordKind::Null}).GetVerdict() == Verdict::NotPointer);
    CHECK(Tally({}).GetVerdict() == Verdict::NotPointer);
    // A pointer to a kernel object in some objects and to host memory in others.
    CHECK(Tally({WordKind::Guest, WordKind::Host, WordKind::Null}).GetVerdict() ==
          Verdict::Pointers);
}

TEST_CASE("Save state pointer table: a host pointer moves with the block that has it",
          "[common][savestate]") {
    using Common::SaveState::FixByAnchor;
    using Common::SaveState::HostAnchor;
    // An object that is pointed at as a whole, and two blocks side by side.
    const std::array<HostAnchor, 3> saved{{{0x1000, 0}, {0x2000, 0x100}, {0x2100, 0x80}}};
    const std::array<HostAnchor, 3> now{{{0x9000, 0}, {0x5000, 0x100}, {0x7000, 0x80}}};

    CHECK(FixByAnchor(0x1000, saved, now)->value == 0x9000);
    CHECK(!FixByAnchor(0x1008, saved, now));
    CHECK(FixByAnchor(0x2000, saved, now)->value == 0x5000);
    CHECK(FixByAnchor(0x20f8, saved, now)->value == 0x50f8);
    // The end of the first block is the start of the second one.
    CHECK(FixByAnchor(0x2100, saved, now)->anchor == 2);
    CHECK(FixByAnchor(0x2100, saved, now)->value == 0x7000);
    // The end of the last block is a place in it, as the end pointer of a vector is.
    CHECK(FixByAnchor(0x2180, saved, now)->value == 0x7080);
    CHECK(!FixByAnchor(0x2188, saved, now));
    CHECK(!FixByAnchor(0x0ff8, saved, now));

    // A block of another size in this boot is not the same thing.
    const std::array<HostAnchor, 3> grown{{{0x9000, 0}, {0x5000, 0x200}, {0x7000, 0x80}}};
    CHECK(!FixByAnchor(0x2010, saved, grown));
    CHECK(FixByAnchor(0x2110, saved, grown)->value == 0x7010);
    // A boot with fewer anchors has no place for the others.
    CHECK(!FixByAnchor(0x2110, saved, std::span{now}.first(2)));
}

TEST_CASE("Save state pointer table: a range of the memory map is asked for one time",
          "[common][savestate]") {
    Common::SaveState::SeenRanges seen;
    CHECK(!seen.Find(0x5000));
    seen.Add(0x4000, 0x6000, WordKind::Host);
    CHECK(seen.Find(0x4000) == WordKind::Host);
    CHECK(seen.Find(0x5ff8) == WordKind::Host);
    CHECK(!seen.Find(0x3ff8));
    CHECK(!seen.Find(0x6000));
    // A free range starts at the page that was asked for. A later question below it gives a
    // range with the same end.
    seen.Add(0x9000, 0x20000, WordKind::Number);
    seen.Add(0x7000, 0x20000, WordKind::Number);
    CHECK(seen.Find(0x8000) == WordKind::Number);
    CHECK(seen.Find(0x1fff8) == WordKind::Number);
    CHECK(seen.Find(0x5000) == WordKind::Host);
    CHECK(!seen.Find(0x6800));
}
