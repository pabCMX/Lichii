// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <iterator>
#include <map>
#include <optional>
#include <span>
#include <utility>

#include "common/common_types.h"

namespace Common::SaveState {

/// What an 8-byte word of a kernel object is, by its value alone.
enum class WordKind : u8 {
    Null,
    Guest,  ///< An address in the host mapping of guest memory: another kernel object
    Arena,  ///< An address in the second mapping of guest memory, by the game's addresses
    Exe,    ///< An address in the emulator's own module: a virtual table or a function
    Module, ///< An address in another loaded module
    Host,   ///< An address in other committed memory of the process
    Number, ///< Anything else
    Count,
};

/// The two mappings of guest memory in the process.
struct GuestRanges {
    /// arena_base is 0 when the host gave no address space for the second mapping. Its size
    /// is then not a range.
    constexpr GuestRanges(u64 guest_base_, u64 guest_size_, u64 arena_base_, u64 arena_size_)
        : guest_base{guest_base_}, guest_size{guest_size_}, arena_base{arena_base_},
          arena_size{arena_base_ != 0 ? arena_size_ : 0} {}

    u64 guest_base;
    u64 guest_size;
    u64 arena_base; ///< Reserved address space. Only parts of it are mapped
    u64 arena_size;
};

/// The kind that the value alone gives: Null, Guest, Arena, or Number for a value that is no
/// user address. No answer for any other value: the memory map of the process decides.
[[nodiscard]] constexpr std::optional<WordKind> KindByRange(u64 value, const GuestRanges& ranges) {
    if (value == 0) {
        return WordKind::Null;
    }
    if (value - ranges.guest_base < ranges.guest_size) {
        return WordKind::Guest;
    }
    if (value - ranges.arena_base < ranges.arena_size) {
        return WordKind::Arena;
    }
    // Below the first 64 KiB, or above the user half of the address space.
    if (value < 0x10000 || value >= (u64{1} << 47)) {
        return WordKind::Number;
    }
    return std::nullopt;
}

/// What the memory map of a process said about ranges of addresses, kept so that each range
/// is asked for one time. Two ranges can overlap when they have the same kind: the OS gives
/// a free range from the address that was asked for.
class SeenRanges {
public:
    /// The kind of a range that has `address` in it, when one was added.
    [[nodiscard]] std::optional<WordKind> Find(u64 address) const {
        const auto next = ranges.upper_bound(address);
        if (next == ranges.begin()) {
            return std::nullopt;
        }
        const auto& [end, kind] = std::prev(next)->second;
        return address < end ? std::optional{kind} : std::nullopt;
    }

    void Add(u64 begin, u64 end, WordKind kind) {
        ranges.insert_or_assign(begin, std::pair{end, kind});
    }

private:
    std::map<u64, std::pair<u64, WordKind>> ranges; ///< By the first address: the end, the kind
};

/// Where the emulator's module is in a process, with the ranges of guest memory.
struct ProcessBases {
    GuestRanges guest;
    u64 exe_base{};
    u64 exe_size{};
};

/// The kind of a word that a process with the bases `saved` wrote, by its value alone: Null,
/// Guest, Arena or Exe. No answer for any other value: it is a pointer to host memory or a
/// number, and only the table of its class and offset says which.
[[nodiscard]] constexpr std::optional<WordKind> SavedKind(u64 value, const ProcessBases& saved) {
    if (const auto kind = KindByRange(value, saved.guest);
        kind && *kind != WordKind::Number) {
        return kind;
    }
    if (value - saved.exe_base < saved.exe_size) {
        return WordKind::Exe;
    }
    return std::nullopt;
}

/// The same place in a process with the bases `now`, for a word of the kind Guest, Arena or
/// Exe from a process with the bases `saved`. Any other kind has no such place.
[[nodiscard]] constexpr std::optional<u64> FixWord(WordKind kind, u64 value,
                                                   const ProcessBases& saved,
                                                   const ProcessBases& now) {
    switch (kind) {
    case WordKind::Guest:
        return value - saved.guest.guest_base + now.guest.guest_base;
    case WordKind::Arena:
        return value - saved.guest.arena_base + now.guest.arena_base;
    case WordKind::Exe:
        return value - saved.exe_base + now.exe_base;
    default:
        return std::nullopt;
    }
}

/// A host object or a block of host memory that every boot has, at another address in each.
struct HostAnchor {
    u64 base{};
    u64 size{}; ///< 0 for an object that is only pointed at as a whole
};

/// A host pointer of one boot as a place in another boot.
struct AnchoredWord {
    size_t anchor{}; ///< Index in both lists
    u64 value{};
};

/// The same place in a boot with the anchors `now`, for a host pointer of a boot with the
/// anchors `saved`. The two lists name the same things in the same order. A pointer to the end
/// of a block is a place in that block, when no other block starts there. No answer when no
/// anchor has the value, or when the anchor does not have one size in the two boots.
[[nodiscard]] constexpr std::optional<AnchoredWord> FixByAnchor(u64 value,
                                                                std::span<const HostAnchor> saved,
                                                                std::span<const HostAnchor> now) {
    const auto place = [&](size_t index) -> std::optional<AnchoredWord> {
        if (index >= now.size() || now[index].size != saved[index].size) {
            return std::nullopt;
        }
        return AnchoredWord{index, value - saved[index].base + now[index].base};
    };
    for (size_t index = 0; index < saved.size(); ++index) {
        const u64 inside = value - saved[index].base;
        if (inside < saved[index].size || inside == 0) {
            return place(index);
        }
    }
    for (size_t index = 0; index < saved.size(); ++index) {
        if (value - saved[index].base == saved[index].size) {
            return place(index);
        }
    }
    return std::nullopt;
}

/// What the words at one offset of one kernel class are, over the live objects of the class.
/// A load in a later boot changes a word only at an offset that is a pointer in every object:
/// a number can have the value of an address by chance.
struct FieldTally {
    enum class Verdict : u8 {
        NotPointer, ///< No object has a pointer here
        Pointer,    ///< Every object has null or a pointer of one kind
        Pointers,   ///< Every object has null or a pointer, of more than one kind
        Unclear,    ///< Some objects have a pointer here and others have a number
    };

    std::array<u32, static_cast<size_t>(WordKind::Count)> counts{};

    void Add(WordKind kind) {
        ++counts[static_cast<size_t>(kind)];
    }

    [[nodiscard]] u32 Of(WordKind kind) const {
        return counts[static_cast<size_t>(kind)];
    }

    /// One bit for each kind that some object has here, without Null: bit n is the kind n.
    /// The masks of two boots joined by "or" give the verdict of both together. One boot is
    /// not enough: two 32-bit numbers side by side can have the value of an address in every
    /// object of one boot, when an address range lies over that value.
    [[nodiscard]] u8 KindMask() const {
        u8 mask = 0;
        for (size_t kind = 1; kind < counts.size(); ++kind) {
            mask |= static_cast<u8>((counts[kind] != 0) << kind);
        }
        return mask;
    }

    [[nodiscard]] static constexpr Verdict VerdictOf(u8 mask) {
        const u8 number = 1 << static_cast<u8>(WordKind::Number);
        const u8 pointers = mask & static_cast<u8>(~number);
        if (pointers == 0) {
            return Verdict::NotPointer;
        }
        if ((mask & number) != 0) {
            return Verdict::Unclear;
        }
        return (pointers & (pointers - 1)) == 0 ? Verdict::Pointer : Verdict::Pointers;
    }

    [[nodiscard]] Verdict GetVerdict() const {
        return VerdictOf(KindMask());
    }
};

} // namespace Common::SaveState
