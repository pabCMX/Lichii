// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/savestate/memory_image.h"
#include "common/savestate/pointer_table.h"
#include "common/savestate/state_file.h"
#include "common/scm_rev.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_memory_layout.h"
#include "core/hle/kernel/k_port.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/savestate/guest_memory.h"
#include "core/savestate/host_capture.h"
#include "core/savestate/kernel_image.h"
#include "core/savestate/pointer_table.h"
#include "core/savestate/saved_heaps.h"
#include "core/savestate/service_capture.h"
#include "core/savestate/stop_point.h"
#include "core/savestate/thread_rebuild.h"
#include "core/savestate/timers.h"

namespace Core::SaveState {

namespace {

using Common::SaveState::FieldTally;
using Common::SaveState::HostAnchor;
using Common::SaveState::ProcessBases;
using Common::SaveState::WordKind;
using Verdict = FieldTally::Verdict;
using json = nlohmann::json;

constexpr u32 ImageVersion = 1;

std::string Hex(u64 value) {
    return fmt::format("{:#x}", value);
}

u64 FromHex(const json& value) {
    return std::stoull(value.get<std::string>(), nullptr, 16);
}

u64 WordAt(const u8* bytes) {
    u64 value;
    std::memcpy(std::addressof(value), bytes, sizeof(value));
    return value;
}

void PutWord(u8* bytes, u64 value) {
    std::memcpy(bytes, std::addressof(value), sizeof(value));
}

/// One entry of the host state list as the file has it.
struct SavedEntry {
    enum class Form : u8 { Raw, GuestRaw, Value, Pointers, Packed, Timer, None };
    Form form{};
    u64 size{};    ///< Bytes of a raw block or a value, elements of a list, events of a timer
    u64 at{};      ///< Of its bytes in the chunk "kernel_entries"
    u64 hosts_at{}; ///< Raw: of one byte for each word, 1 for a host pointer
    std::string what; ///< The type of the object or value, when the capture named it
};

constexpr std::array FORM_NAMES{"raw", "guest_raw", "value", "pointers", "packed", "timer",
                                "none"};

using PendingEvent = Timing::CoreTiming::PendingEvent;
using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// One event of a timer entry in the file: due time, period, order.
constexpr u64 TimerEventBytes = 3 * sizeof(u64);

/// Writes the entries of the list to memory, in order.
struct Writer final : CaptureVisitor {
    Writer(const KernelScan& scan_, std::vector<PendingEvent> scheduled_)
        : scan{scan_}, scheduled{std::move(scheduled_)} {}

    void Raw(void* data, size_t size) override {
        if (Common::SaveState::KindByRange(reinterpret_cast<u64>(data), scan.ranges) ==
            WordKind::Guest) {
            // It comes with guest memory.
            entries.push_back({SavedEntry::Form::GuestRaw, size, 0, 0, std::exchange(name, {})});
            return;
        }
        const auto start = Clock::now();
        const u8* const begin = static_cast<const u8*>(data);
        const std::vector<bool> hosts =
            HostPointerWords(scan, begin, size, std::addressof(words_asked));
        const double flags_ms = MsSince(start);
        // The block, then one byte for each word: 1 for a host pointer.
        SavedEntry entry{SavedEntry::Form::Raw, size, bytes.size(), bytes.size() + size,
                         std::exchange(name, {})};
        bytes.resize(entry.hosts_at + hosts.size());
        std::memcpy(bytes.data() + entry.at, begin, size);
        u8* const flags = bytes.data() + entry.hosts_at;
        for (size_t word = 0; word < hosts.size(); ++word) {
            flags[word] = hosts[word] ? 1 : 0;
        }
        entries.push_back(entry);
        raw_bytes += size;
        raw_flags_ms += flags_ms;
        raw_ms += MsSince(start);
    }
    void Value(void* data, size_t size) override {
        entries.push_back(
            {SavedEntry::Form::Value, size, bytes.size(), 0, std::exchange(name, {})});
        const u8* const begin = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), begin, begin + size);
    }
    void Pointers(const PointerList& list) override {
        const std::vector<u64> words = list.get();
        entries.push_back(
            {SavedEntry::Form::Pointers, words.size(), bytes.size(), 0, std::exchange(name, {})});
        const u8* const begin = reinterpret_cast<const u8*>(words.data());
        bytes.insert(bytes.end(), begin, begin + words.size() * sizeof(u64));
    }
    void Packed(const PackedValue& value) override {
        const std::vector<u8> packed = value.get();
        // A value that does not read back from its own bytes has no file form now: the
        // images of nx2:gsv with a video decoder image, while a movie plays. A file with it
        // would never load, so the save must not be made.
        if (unfit.empty() && value.fits && !value.fits(packed)) {
            unfit = name.empty() ? "a value" : name;
        }
        entries.push_back(
            {SavedEntry::Form::Packed, packed.size(), bytes.size(), 0, std::exchange(name, {})});
        bytes.insert(bytes.end(), packed.begin(), packed.end());
        packed_bytes += packed.size();
    }
    void Timer(const std::shared_ptr<Timing::EventType>& type) override {
        // For each scheduled event of the type: due time, period, order.
        SavedEntry entry{SavedEntry::Form::Timer, 0, bytes.size(), 0, std::exchange(name, {})};
        for (const PendingEvent& event : scheduled) {
            if (event.type == type) {
                const std::array<u64, 3> words{static_cast<u64>(event.time_ns),
                                               static_cast<u64>(event.reschedule_ns),
                                               event.fifo_order};
                const u8* const begin = reinterpret_cast<const u8*>(words.data());
                bytes.insert(bytes.end(), begin, begin + sizeof(words));
                ++entry.size;
            }
        }
        entries.push_back(entry);
    }
    void NoFileForm(std::string_view what) override {
        name.clear();
        entries.push_back({SavedEntry::Form::None, 0, 0, 0, std::string{what}});
    }
    void Named(std::string_view what) override {
        name = what;
    }

    const KernelScan& scan;
    /// The scheduled core timing events of the machine.
    std::vector<PendingEvent> scheduled;
    std::vector<SavedEntry> entries;
    std::vector<u8> bytes;
    /// The name of the next entry, when the capture gave one.
    std::string name;
    /// The first packed value that does not read back from its own bytes, by its name.
    std::string unfit;
    /// Sizes of the captured data and the number of words checked against the process map.
    u64 raw_bytes{}, packed_bytes{}, words_asked{};
    double raw_ms{};
    /// Of raw_ms: the search for host pointers.
    double raw_flags_ms{};
};

/// What a pointer of the file is in this process.
struct Mover {
    ProcessBases saved;
    ProcessBases now;
    std::vector<HostAnchor> saved_anchors;
    std::vector<HostAnchor> now_anchors;
    u64 guest{}, exe{}, arena{}, anchored{};
    /// A heap whose objects can go to another slot than they had in the file (SlotPlaces): the
    /// offset of the heap in guest memory, the size of a slot, and the slot of this machine for
    /// each slot of the file.
    struct SlotMove {
        u64 heap{};
        u64 size{};
        std::vector<u32> slot;
    };
    std::vector<SlotMove> moves;

    /// The offset in guest memory of this machine for an offset of the file.
    [[nodiscard]] u64 Place(u64 offset) const {
        for (const SlotMove& move : moves) {
            const u64 inside = offset - move.heap;
            if (inside < move.slot.size() * move.size) {
                return move.heap + move.slot[inside / move.size] * move.size + inside % move.size;
            }
        }
        return offset;
    }

    /// The word for this process, for a word that is a pointer into guest memory, into the
    /// module or to an anchor. No answer for any other word. `host` says that the saving
    /// process saw a host pointer in it. `arena` allows a pointer into the second mapping.
    [[nodiscard]] std::optional<u64> Move(u64 value, bool host, bool arena_field) {
        if (host) {
            const auto place = Common::SaveState::FixByAnchor(value, saved_anchors, now_anchors);
            if (place) {
                ++anchored;
                return place->value;
            }
            return std::nullopt;
        }
        const auto kind = Common::SaveState::SavedKind(value, saved);
        if (!kind || *kind == WordKind::Null || (*kind == WordKind::Arena && !arena_field)) {
            return std::nullopt;
        }
        ++(*kind == WordKind::Guest ? guest : *kind == WordKind::Exe ? exe : arena);
        if (*kind == WordKind::Guest) {
            return now.guest.guest_base + Place(value - saved.guest.guest_base);
        }
        return Common::SaveState::FixWord(*kind, value, saved, now);
    }

    /// The slab heaps of the file: offset in guest memory and size.
    std::vector<std::pair<u64, u64>> heap_ranges;
    u64 raw_guest_numbers{}, raw_arena_numbers{};

    /// Raw blocks have no field table. Lock words and padding can look like addresses.
    /// Treat a guest address as a pointer only if it points into a saved slab heap.
    /// Treat values in the second mapping's range as numbers.
    [[nodiscard]] std::optional<u64> MoveRaw(u64 value, bool host) {
        if (!host) {
            const auto kind = Common::SaveState::SavedKind(value, saved);
            if (kind == WordKind::Guest) {
                const u64 offset = value - saved.guest.guest_base;
                const bool in_heap = std::ranges::any_of(heap_ranges, [offset](const auto& heap) {
                    return offset - heap.first <= heap.second;
                });
                if (!in_heap) {
                    ++raw_guest_numbers;
                    return std::nullopt;
                }
            } else if (kind == WordKind::Arena) {
                ++raw_arena_numbers;
                return std::nullopt;
            }
        }
        return Move(value, host, false);
    }
};

/// A service can create events on demand. Its owning slots must change with the
/// slab, before a later service restore can fail and leave shutdown to close them.
struct EventChanges {
    struct Removed {
        std::string role;
        Kernel::KReadableEvent* readable;
        bool owned{};
    };
    std::map<Kernel::KEvent*, Removed> live_only;
    std::vector<std::pair<Kernel::KEvent**, Kernel::KEvent*>> updates;

    /// The slot takes the event that the file has there, at its place in this machine.
    bool Plan(Kernel::KEvent*& owner, u64 saved, Mover& mover) {
        auto* const target = reinterpret_cast<Kernel::KEvent*>(
            saved ? mover.Move(saved, false, false).value_or(0) : 0);
        if (saved && !target) {
            return false;
        }
        if (const auto it = live_only.find(owner); it != live_only.end()) {
            // Two slots cannot own one event.
            if (std::exchange(it->second.owned, true)) {
                return false;
            }
        }
        if (owner != target) {
            updates.emplace_back(&owner, target);
        }
        return true;
    }
};

/// Reads the entries of a file into this machine's list, in order.
struct Reader final : CaptureVisitor {
    Reader(const std::vector<SavedEntry>& entries_, std::span<const u8> bytes_, Mover& mover_,
           const KernelScan& scan_, PreparedHostState& prepared_)
        : entries{entries_}, bytes{bytes_}, mover{mover_}, scan{scan_}, prepared{prepared_} {}

    /// The next entry, when it has the form, the size and the name that this machine's list
    /// asks for.
    const SavedEntry* Next(SavedEntry::Form form, std::optional<u64> size) {
        current = std::exchange(name, {});
        if (!error.empty()) {
            return nullptr;
        }
        if (next >= entries.size() || entries[next].form != form ||
            (size && entries[next].size != *size)) {
            error = fmt::format(
                "entry {} of the list: this machine has {} of {} bytes ({}), the file has {}", next,
                FORM_NAMES[static_cast<size_t>(form)], size.value_or(0), current,
                next < entries.size()
                    ? fmt::format("{} of {} ({})",
                                  FORM_NAMES[static_cast<size_t>(entries[next].form)],
                                  entries[next].size, entries[next].what)
                    : "no more entries");
            return nullptr;
        }
        if (!current.empty() && !entries[next].what.empty() && current != entries[next].what) {
            error = fmt::format("entry {} of the list: this machine has {}, the file has {}", next,
                                current, entries[next].what);
            return nullptr;
        }
        return std::addressof(entries[next++]);
    }

    void Raw(void* data, size_t size) override {
        // The host members that the capture named for this block.
        const std::vector<std::pair<const u8*, size_t>> members = std::move(host_members);
        host_members.clear();
        const bool in_guest = Common::SaveState::KindByRange(reinterpret_cast<u64>(data),
                                                             scan.ranges) == WordKind::Guest;
        const SavedEntry* const entry =
            Next(in_guest ? SavedEntry::Form::GuestRaw : SavedEntry::Form::Raw, size);
        if (entry == nullptr || in_guest) {
            return;
        }
        u8* const target = static_cast<u8*>(data);
        const u8* const source = bytes.data() + entry->at;
        const u8* const hosts = bytes.data() + entry->hosts_at;
        const size_t words = size / sizeof(u64);
        // A word of a host member keeps this machine's value, whatever the file has.
        std::vector<bool> stays(words);
        for (const auto& [member, member_size] : members) {
            const size_t at = static_cast<size_t>(member - target);
            if (member < target || at % sizeof(u64) != 0 || member_size % sizeof(u64) != 0 ||
                at / sizeof(u64) + member_size / sizeof(u64) > words) {
                error = fmt::format("entry {} of the list: a host member of {} bytes is not "
                                    "whole words of its block of {} bytes",
                                    next - 1, member_size, size);
                return;
            }
            for (size_t word = at / sizeof(u64); word < (at + member_size) / sizeof(u64); ++word) {
                stays[word] = true;
            }
        }
        if (dry) {
            return;
        }
        if (undo) {
            if (closed) {
                // Dynamic pages can be large. They have no host members and the load
                // does not consult them until after the kernel lists are in place.
                pending.push_back({target, source, hosts, size});
                ++raw;
                return;
            }
            undo->emplace_back([target, saved = std::vector<u8>(target, target + size)] {
                std::memcpy(target, saved.data(), saved.size());
            });
        }
        // The words that the saving process marked as host pointers and that no anchor gives a
        // value for, with this machine's own word at each.
        std::vector<size_t> unanchored;
        std::vector<u64> own_words;
        for (size_t word = 0; word < words; ++word) {
            if (stays[word]) {
                host_member_words += hosts[word] != 0 ? 1 : 0;
                continue;
            }
            const u64 value = WordAt(source + word * sizeof(u64));
            if (const auto moved = mover.MoveRaw(value, hosts[word] != 0)) {
                PutWord(target + word * sizeof(u64), *moved);
            } else if (hosts[word] != 0) {
                unanchored.push_back(word);
                own_words.push_back(WordAt(target + word * sizeof(u64)));
            } else {
                PutWord(target + word * sizeof(u64), value);
            }
        }
        // Such a word had the value of a mapped address of the saving process. In a field that
        // holds a host pointer this machine's own word stays: only it is usable here. But a
        // number can have the value of an address (a word of bits, a time). This machine's
        // word tells them apart: a pointer field has a pointer or null here too, and a number
        // here means a field of numbers, which takes the file's number. A closed block has no
        // such pointer field at all, so every one of these words is a number.
        const std::vector<bool> own_is_host =
            closed || unanchored.empty()
                ? std::vector<bool>(unanchored.size())
                : HostPointerWords(scan, reinterpret_cast<const u8*>(own_words.data()),
                                   own_words.size() * sizeof(u64));
        u64 kept = 0;
        for (size_t index = 0; index < unanchored.size(); ++index) {
            const size_t word = unanchored[index];
            if (!closed && (own_words[index] == 0 || own_is_host[index])) {
                ++kept;
            } else {
                PutWord(target + word * sizeof(u64), WordAt(source + word * sizeof(u64)));
            }
        }
        host_words_kept += kept;
        numbers_like_addresses += unanchored.size() - kept;
        std::memcpy(target + words * sizeof(u64), source + words * sizeof(u64),
                    size - words * sizeof(u64));
        ++raw;
    }
    void ClosedRaw(void* data, size_t size) override {
        closed = true;
        Raw(data, size);
        closed = false;
    }
    void Named(std::string_view what) override {
        name = what;
    }
    void HostMember(void* data, size_t size) override {
        host_members.emplace_back(static_cast<const u8*>(data), size);
    }
    void Value(void* data, size_t size) override {
        if (const SavedEntry* const entry = Next(SavedEntry::Form::Value, size);
            entry != nullptr && !dry) {
            if (undo) {
                pending.push_back({static_cast<u8*>(data), bytes.data() + entry->at, nullptr, size});
            } else {
                std::memcpy(data, bytes.data() + entry->at, size);
            }
            ++values;
        }
    }
    void Pointers(const PointerList& list) override {
        const SavedEntry* const entry = Next(SavedEntry::Form::Pointers, std::nullopt);
        if (entry && !list.owned_events.empty()) {
            if (dry) {
                if (!events || entry->size != list.owned_events.size()) {
                    error = "the service event array has a different size";
                    return;
                }
                for (size_t i = 0; i < entry->size; ++i) {
                    const u64 saved = WordAt(bytes.data() + entry->at + i * sizeof(u64));
                    if (!events->Plan(list.owned_events[i], saved, mover)) {
                        error = fmt::format("entry {} has another owner for event {}", next - 1, i);
                        return;
                    }
                }
            } else {
                pointers_from_file += entry->size;
                ++lists;
            }
            return;
        }
        if (entry == nullptr || dry) {
            // The check walk does not compare the count of a list: it can follow state that
            // an entry before it sets at the real load (nx2:gsv makes its backings from a
            // packed value and then gives two pointers for each one).
            return;
        }
        std::vector<u64> words;
        if (list.by_place) {
            // By place: null, a kernel object, or a pointer into a block that is an anchor
            // comes from the file. At any other place this machine's own pointer stays.
            words = list.get();
            if (words.size() != entry->size) {
                error = fmt::format("entry {} of the list: an array of {} pointers, the file has {}",
                                    next - 1, words.size(), entry->size);
                return;
            }
            for (u64 index = 0; index < entry->size; ++index) {
                const u64 value = WordAt(bytes.data() + entry->at + index * sizeof(u64));
                if (value == 0) {
                    words[index] = 0;
                    ++pointers_from_file;
                } else if (Common::SaveState::SavedKind(value, mover.saved) == WordKind::Guest) {
                    words[index] = *mover.Move(value, false, false);
                    ++pointers_from_file;
                } else if (const auto anchored = mover.Move(value, true, false)) {
                    words[index] = *anchored;
                    ++pointers_from_file;
                } else {
                    ++pointers_left_out;
                    ++pointers_kept;
                }
            }
            list.set(words);
            ++lists;
            return;
        }
        for (u64 index = 0; index < entry->size; ++index) {
            const u64 value = WordAt(bytes.data() + entry->at + index * sizeof(u64));
            // Only a pointer to a kernel object comes from the file.
            if (Common::SaveState::SavedKind(value, mover.saved) == WordKind::Guest) {
                words.push_back(*mover.Move(value, false, false));
                ++pointers_from_file;
            } else {
                ++pointers_left_out;
            }
        }
        // A host object of this machine, for example the thread object of a host thread,
        // stays in the list.
        for (const u64 own : list.get()) {
            if (Common::SaveState::KindByRange(own, scan.ranges) != WordKind::Guest) {
                words.push_back(own);
                ++pointers_kept;
            }
        }
        list.set(words);
        ++lists;
    }
    void Packed(const PackedValue& value) override {
        const SavedEntry* const entry = Next(SavedEntry::Form::Packed, std::nullopt);
        if (entry == nullptr) {
            return;
        }
        const auto start = Clock::now();
        const std::span<const u8> of_file = bytes.subspan(entry->at, entry->size);
        bool fits{};
        if (value.prepare) {
            auto& step = prepared.steps[next - 1];
            if (dry && !step) {
                try {
                    step = value.prepare(of_file);
                } catch (const std::exception& e) {
                    error = fmt::format("entry {} ({}): {}", next - 1, current, e.what());
                    return;
                }
            }
            fits = static_cast<bool>(step);
            if (!dry && fits) {
                std::exchange(step, {})();
            }
        } else {
            fits = dry ? !value.fits || value.fits(of_file) : value.set(of_file);
        }
        packed_ms += MsSince(start);
        if (!fits) {
            error = fmt::format("entry {} of the list ({}): the file's {} bytes are not a value "
                                "of it",
                                next - 1, current, entry->size);
            return;
        }
        ++packed;
    }
    void Timer(const std::shared_ptr<Timing::EventType>& type) override {
        const SavedEntry* const entry = Next(SavedEntry::Form::Timer, std::nullopt);
        if (entry == nullptr || dry) {
            return;
        }
        // The file's events for this machine's type. SetLoadedTimers schedules them.
        timer_types.push_back(type);
        for (u64 index = 0; index < entry->size; ++index) {
            const u8* const words = bytes.data() + entry->at + index * TimerEventBytes;
            timer_events.push_back({.name = type ? type->name : std::string{},
                                    .time_ns = static_cast<s64>(WordAt(words)),
                                    .reschedule_ns = static_cast<s64>(WordAt(words + 8)),
                                    .fifo_order = WordAt(words + 16),
                                    .type = type});
        }
    }
    void NoFileForm(std::string_view what) override {
        if (Next(SavedEntry::Form::None, std::nullopt) != nullptr) {
            ++no_file_form[std::string{what}];
        }
    }

    const std::vector<SavedEntry>& entries;
    std::span<const u8> bytes;
    Mover& mover;
    const KernelScan& scan;
    PreparedHostState& prepared;
    size_t next{};
    std::string error;
    u64 raw{}, values{}, lists{}, packed{};
    /// The time of the packed values: their check, or their `set`.
    double packed_ms{};
    u64 host_words_kept{}, pointers_from_file{}, pointers_left_out{}, pointers_kept{};
    /// Words of raw blocks that had the value of an address in the saving process and are
    /// numbers in this machine.
    u64 numbers_like_addresses{};
    /// The raw block in work is a closed one (CaptureVisitor::ClosedRaw).
    bool closed{};
    /// The name of the next entry, when the capture gave one, and that of the entry in work.
    std::string name;
    std::string current;
    EventChanges* events{};
    HostCapture::Undo* undo{};
    struct PendingBlock {
        u8* target;
        const u8* source;
        const u8* hosts;
        size_t size;
    };
    std::vector<PendingBlock> pending;

    // The kernel's page buffers and bitmaps have stable addresses. No allocations here.
    void CommitBuffers() noexcept {
        for (const auto& [target, source, hosts, size] : pending) {
            size_t at = 0;
            if (hosts) {
                for (; at + sizeof(u64) <= size; at += sizeof(u64)) {
                    const u64 value = WordAt(source + at);
                    const auto moved = mover.MoveRaw(value, hosts[at / sizeof(u64)] != 0);
                    PutWord(target + at, moved.value_or(value));
                }
            }
            std::memcpy(target + at, source + at, size - at);
        }
        undo = nullptr;
    }

    /// Only the checks: nothing of the machine changes. A load walks the list this way first,
    /// so a file whose list does not fit this machine's is refused before the first change.
    bool dry{};
    /// The host members of the next raw block, and the words of such members that the saving
    /// process had a host pointer in.
    std::vector<std::pair<const u8*, size_t>> host_members;
    u64 host_member_words{};
    std::map<std::string, u64> no_file_form;
    std::vector<std::shared_ptr<Timing::EventType>> timer_types;
    std::vector<PendingEvent> timer_events;
};

/// What a thread or an event is in every boot, by class and by slot of its heap, for the live
/// slots. The slot is not that: the services make their threads and events while other
/// services start, so the order of the slots changes from boot to boot.
///
/// - A thread: the name of its process, and its number among the threads of that name in the
///   order of their ids. A thread of the game counts by its id, because the game's threads
///   come and go.
/// - An event with a name: the name of its owner process and what its maker says it is
///   (Service::KernelHelpers::DebugEventIdentity). For a name with no service context that is
///   sure only when the boot gave the name once (RepeatedNames).
/// - An event with no name: its slot, so it pairs only with an event at the same slot. Only
///   the game holds such an event of the game. Every other one belongs to host code.
///
/// A role that starts with "game#" belongs to the game alone: no host code of this boot holds
/// that object, so one side can have it without the other (GameRole).
using Roles = std::map<std::string, std::map<size_t, std::string>>;
Roles ObjectRoles(System& system, const KernelScan& scan) {
    Roles roles;
    const Kernel::KProcess* const game = system.Kernel().ApplicationProcess();
    const auto name_of = [](const Kernel::KProcess* process) {
        return std::string{process != nullptr ? process->GetName() : ""};
    };
    for (const HeapScan& heap : scan.heaps) {
        const std::string_view class_name{heap.info.name};
        const bool is_thread = class_name == "KThread";
        if (!is_thread && class_name != "KEvent") {
            continue;
        }
        auto& out = roles[std::string{class_name}];
        // The threads that are not the game's, by process name: id and slot.
        std::map<std::string, std::map<u64, size_t>> by_name;
        for (size_t slot = 0; slot < heap.free.size(); ++slot) {
            if (heap.free[slot]) {
                continue;
            }
            const u64 address = heap.info.start + slot * heap.info.object_size;
            if (is_thread) {
                const auto* const thread = reinterpret_cast<const Kernel::KThread*>(address);
                const Kernel::KProcess* const process = thread->GetOwnerProcess();
                if (process != nullptr && process == game) {
                    out[slot] = fmt::format("game#{}", thread->GetThreadId());
                } else {
                    by_name[name_of(process)][thread->GetThreadId()] = slot;
                }
                continue;
            }
            auto* const event = reinterpret_cast<Kernel::KEvent*>(address);
            const Kernel::KProcess* const owner = event->GetOwner();
            const std::string identity = Service::KernelHelpers::DebugEventIdentity(
                std::addressof(event->GetReadableEvent()));
            if (!identity.empty()) {
                out[slot] = fmt::format("{}:{}", name_of(owner), identity);
            } else if (owner != nullptr && owner == game) {
                out[slot] = fmt::format("game#{}", slot);
            } else {
                out[slot] = fmt::format("no name#{}", slot);
            }
        }
        for (const auto& [name, threads] : by_name) {
            size_t number = 0;
            for (const auto& [id, slot] : threads) {
                out[slot] = fmt::format("{}#{}", name, number++);
            }
        }
    }
    return roles;
}

bool GameRole(std::string_view role) {
    return role.starts_with("game#");
}

/// The roles of the events with a name that has no service context and that their boot gave
/// more than once: "...#<number> of <count>" with a count over 1. The number in such a role is
/// the order in which these events were made, which is no sure identity
/// (Service::KernelHelpers::DebugEventIdentity).
std::vector<std::string> RepeatedNames(const Roles& roles) {
    std::vector<std::string> repeated;
    if (const auto events = roles.find("KEvent"); events != roles.end()) {
        for (const auto& [slot, role] : events->second) {
            const size_t of = role.rfind(" of ");
            if (of != std::string::npos && role.substr(of) != " of 1" &&
                role.find_first_not_of("0123456789", of + 4) == std::string::npos) {
                repeated.push_back(role);
            }
        }
    }
    return repeated;
}

/// The events of a heap that the host objects of a state list name: a pointer list or a raw
/// block of a host object has a word that points at the event or at its readable event. The
/// owner of such an event gives its pointer to the state, so the pointer follows a load. Give
/// it the services' part of a list: the kernel's own blocks point into the heap for their
/// lists.
struct NamedSlots final : CaptureVisitor {
    NamedSlots(u64 begin_, u64 object_size_, size_t slot_count,
               const Common::SaveState::GuestRanges& ranges_)
        : begin{begin_}, object_size{object_size_}, ranges{ranges_}, named(slot_count) {}

    void Word(u64 word) {
        if (word < begin || (word - begin) / object_size >= named.size()) {
            return;
        }
        const u64 inside = (word - begin) % object_size;
        if (inside == 0 || Kernel::KEvent::IsWaitObjectOffset(inside)) {
            named[(word - begin) / object_size] = true;
        }
    }
    void Words(const u8* data, size_t count) {
        for (size_t index = 0; index < count; ++index) {
            Word(WordAt(data + index * sizeof(u64)));
        }
    }
    void Raw(void* data, size_t size) override {
        // A block in guest memory is kernel memory: its pointers are no owner's.
        if (Common::SaveState::KindByRange(reinterpret_cast<u64>(data), ranges) !=
            WordKind::Guest) {
            Words(static_cast<const u8*>(data), size / sizeof(u64));
        }
    }
    void Value(void*, size_t) override {}
    void Pointers(const PointerList& list) override {
        for (const u64 word : list.get()) {
            Word(word);
        }
    }
    void Packed(const PackedValue&) override {}
    void Timer(const std::shared_ptr<Timing::EventType>&) override {}
    void NoFileForm(std::string_view) override {}

    u64 begin;
    u64 object_size;
    const Common::SaveState::GuestRanges& ranges;
    std::vector<bool> named;
};

/// The slot of this machine for each slot of a heap of the file. An object of the file goes to
/// the slot where this machine has the object of the same role: host code of this boot (a
/// host thread, a host stack, a service that signals its event) names that slot. An object of
/// the game that only one side has keeps its slot when no such object needs it. The free
/// slots fill what is left. Empty when every slot keeps its place.
///
/// The object at the first slot can move as any other one: a slab heap keeps its own start
/// and end at a load (KernelCore::CaptureHostState).
///
/// No answer, with a text in `error`, when a role belongs to two objects of one side.
/// `only_file` and `only_own` get the roles that are not the game's and that one side
/// alone has. The caller must refuse the load for them: host code of this boot would hold an
/// object that the file overwrites, or an object of the file would have no host code.
std::optional<std::vector<u32>> SlotPlaces(const std::map<size_t, std::string>& file_roles,
                                           const std::map<size_t, std::string>& own_roles,
                                           size_t slot_count, std::string& error,
                                           std::vector<std::string>& only_file,
                                           std::vector<std::string>& only_own) {
    constexpr u32 None = ~u32{0};
    std::map<std::string_view, size_t> own_slot, file_slot;
    for (const auto& [slot, role] : own_roles) {
        if (!own_slot.emplace(role, slot).second) {
            error = fmt::format("two objects of this machine have the role {}", role);
            return std::nullopt;
        }
    }
    for (const auto& [slot, role] : file_roles) {
        if (!file_slot.emplace(role, slot).second) {
            error = fmt::format("two objects of the file have the role {}", role);
            return std::nullopt;
        }
        if (!GameRole(role) && !own_slot.contains(role)) {
            only_file.push_back(role);
        }
    }
    for (const auto& [slot, role] : own_roles) {
        if (!GameRole(role) && !file_slot.contains(role)) {
            only_own.push_back(role);
        }
    }
    std::vector<u32> place(slot_count, None);
    std::vector<bool> taken(slot_count);
    const auto put = [&](size_t from, size_t to) {
        place[from] = static_cast<u32>(to);
        taken[to] = true;
    };
    for (const auto& [slot, role] : file_roles) {
        if (const auto own = own_slot.find(role); own != own_slot.end()) {
            put(slot, own->second);
        }
    }
    // Then every other slot: its own place when that is free, else the next free place.
    for (size_t slot = 0; slot < slot_count; ++slot) {
        if (place[slot] == None && !taken[slot]) {
            put(slot, slot);
        }
    }
    size_t next = 0;
    bool moved = false;
    for (size_t slot = 0; slot < slot_count; ++slot) {
        if (place[slot] == None) {
            while (taken[next]) {
                ++next;
            }
            put(slot, next);
        }
        moved = moved || place[slot] != slot;
    }
    // Each slot of this machine gets one slot of the file.
    std::vector<bool> seen(slot_count);
    for (const u32 to : place) {
        if (to >= slot_count || seen[to]) {
            error = "the slots of the file do not fit the slots of this machine";
            return std::nullopt;
        }
        seen[to] = true;
    }
    if (!moved) {
        place.clear();
    }
    return place;
}

/// Where the game's code and the regions of its address space start. A state fits a boot only
/// when the game is at the same places there: this boot's services hold addresses of this boot's game.
/// Null with no game.
json GameLayout(System& system) {
    Kernel::KProcess* const game = system.Kernel().ApplicationProcess();
    if (game == nullptr) {
        return nullptr;
    }
    const auto& table = game->GetPageTable();
    return json::array({GetInteger(game->GetEntryPoint()),
                        GetInteger(table.GetCodeRegionStart()),
                        GetInteger(table.GetAliasCodeRegionStart()),
                        GetInteger(table.GetAliasRegionStart()),
                        GetInteger(table.GetHeapRegionStart()),
                        GetInteger(table.GetStackRegionStart()),
                        GetInteger(table.GetKernelMapRegionStart())});
}

/// What the kernel adds to a physical address to get the address in its linear region. It is
/// another number in each boot.
u64 LinearOffset(System& system) {
    return GetInteger(
        system.Kernel().MemoryLayout().GetLinearVirtualAddress(Kernel::KPhysicalAddress{0}));
}

} // Anonymous namespace

nlohmann::json SaveKernelImageAtStop(System& system, const std::filesystem::path& path,
                                     s64 guest_time_ns) {
    json steps = json::object();
    auto step_start = Clock::now();
    const auto step_done = [&steps, &step_start](const char* name) {
        steps[name] = MsSince(step_start);
        step_start = Clock::now();
    };
    if (auto* game = system.Kernel().ApplicationProcess()) {
        Kernel::KScopedLightLock lock{game->GetListLock()};
        for (auto& thread : game->GetThreadList()) {
            if (!StopPoint::WaitIsRebuilt(system.Kernel(), *game, thread)) {
                return {{"error", fmt::format("cannot restore the wait of thread {} in call {:#x}",
                                              thread.GetThreadId(), thread.GetCurrentSvcPlusOne() - 1)},
                        {"moment", true}};
            }
        }
    }
    const KernelScan scan = ScanKernelObjects(system);
    if (!scan.exe_size) {
        return {{"error", "cannot locate the emulator module"}, {"moment", true}};
    }
    std::vector<u8> slabs;
    json heaps = SavedHeapsToJson(scan, slabs);
    step_done("scan");
    const NamedAnchors named = HostAnchorsAtStop(system, scan.ranges);
    step_done("anchors");
    json anchors = json::array();
    for (size_t index = 0; index < named.anchors.size(); ++index) {
        anchors.push_back({{"name", named.names[index]},
                           {"base", Hex(named.anchors[index].base)},
                           {"size", named.anchors[index].size}});
    }
    Writer writer{scan, system.CoreTiming().ListPendingEvents()};
    // The bytes of the last image, so that the buffer does not grow by copies (an image is
    // about 170 MB, half of it the device memory's kept pages).
    static std::atomic<size_t> last_image_bytes{0};
    writer.bytes.reserve(last_image_bytes.load(std::memory_order_relaxed));
    {
        HostCapture capture{writer};
        system.Kernel().CaptureHostState(capture);
    }
    // The list of registered services follows the kernel's.
    const size_t kernel_entries = writer.entries.size();
    {
        HostCapture capture{writer};
        CaptureServices(system, capture);
    }
    last_image_bytes.store(writer.bytes.size(), std::memory_order_relaxed);
    step_done("capture");
    if (!writer.unfit.empty()) {
        return {{"error", fmt::format("the current value of {} cannot be saved", writer.unfit)},
                {"moment", true}};
    }
    // The host side of the game's page table: address, size, offset in guest memory, tag.
    json host_map = json::array();
    if (auto* const game = system.Kernel().ApplicationProcess(); game != nullptr) {
        for (const Common::SaveState::MapRun& run : HostMap(system, *game)) {
            host_map.push_back(json::array({run.address, run.size, run.target, run.tag}));
        }
    }
    json entries = json::array();
    for (const SavedEntry& entry : writer.entries) {
        entries.push_back({{"form", FORM_NAMES[static_cast<size_t>(entry.form)]},
                           {"size", entry.size},
                           {"at", entry.at},
                           {"hosts_at", entry.hosts_at},
                           {"what", entry.what}});
    }
    const Roles roles = ObjectRoles(system, scan);
    std::map<size_t, std::vector<size_t>> startup;
    for (const auto& heap : scan.heaps) {
        if (std::string_view{heap.info.name} != "KThread") {
            continue;
        }
        const auto& info = heap.info;
        for (const auto& [slot, role] : roles.at("KThread")) {
            const auto* thread = reinterpret_cast<const Kernel::KThread*>(
                info.start + slot * info.object_size);
            for (const auto* child : thread->PendingStartedThreads()) {
                startup[slot].push_back((reinterpret_cast<u64>(child) - info.start) /
                                        info.object_size);
            }
        }
    }
    const json layout{{"startup", startup},
                      {"event_epoch", Service::KernelHelpers::DebugEventEpoch()},
                      {"guest_base", Hex(scan.ranges.guest_base)},
                      {"guest_size", scan.ranges.guest_size},
                      {"arena_base", Hex(scan.ranges.arena_base)},
                      {"arena_size", scan.ranges.arena_size},
                      {"exe_base", Hex(scan.exe_base)},
                      {"exe_size", scan.exe_size},
                      {"anchors", std::move(anchors)},
                      {"heaps", std::move(heaps)},
                      {"entries", std::move(entries)},
                      {"wait_lists", WaitListsAtStop(system)},
                      {"host_map", std::move(host_map)},
                      {"guest_time_ns", guest_time_ns},
                      {"linear_offset", Hex(LinearOffset(system))},
                      {"game_layout", GameLayout(system)},
                      {"application_build_id", system.GetApplicationProcessBuildID()},
                      {"save_folders", OpenSaveFolders(system)},
                      {"kernel_entries", kernel_entries},
                      {"roles", roles}};
    const std::string layout_text = layout.dump();
    step_done("layout");

    Common::SaveState::StateFile file;
    file.identity.program_id =
        system.ApplicationProcess() != nullptr ? system.GetApplicationProcessProgramID() : 0;
    file.identity.emulator_build = Common::g_scm_rev;
    file.Set("kernel_layout", ImageVersion, {layout_text.begin(), layout_text.end()});
    const size_t slab_bytes = slabs.size();
    const size_t entry_bytes = writer.bytes.size();
    file.Set("kernel_slabs", ImageVersion, std::move(slabs));
    file.Set("kernel_entries", ImageVersion, std::move(writer.bytes));
    std::string error;
    Common::SaveState::FileTimes file_times;
    if (!file.Write(path, error, std::addressof(file_times))) {
        return {{"error", error}};
    }
    step_done("file");
    // "capture" has the raw blocks and the packed values in it, "file" the pack and the disk.
    steps["raw_blocks"] = writer.raw_ms;
    steps["raw_host_flags"] = writer.raw_flags_ms;
    steps["file_pack"] = file_times.pack_ms;
    steps["file_disk"] = file_times.disk_ms;
    return {{"file", path.generic_string()},
            {"heaps", scan.heaps.size()},
            {"slab_bytes", slab_bytes},
            {"entries", writer.entries.size()},
            {"service_entries", writer.entries.size() - kernel_entries},
            {"entry_bytes", entry_bytes},
            {"raw_bytes", writer.raw_bytes},
            {"packed_bytes", writer.packed_bytes},
            {"raw_words_asked", writer.words_asked},
            {"step_ms", std::move(steps)},
            {"anchors", named.anchors.size()},
            {"events_with_a_repeated_name", json::array()}};
}

std::string KernelImageFile::CheckIdentity(const System& system) const {
    if (file.identity.emulator_build != Common::g_scm_rev) {
        return fmt::format("the file is of the build {}, this is {}", file.identity.emulator_build,
                           Common::g_scm_rev);
    }
    const u64 program_id = system.GetApplicationProcessProgramID();
    if (file.identity.program_id != program_id) {
        return fmt::format("the file is of the game {:016X}, this is {:016X}",
                           file.identity.program_id, program_id);
    }
    if (!layout.contains("application_build_id") ||
        layout.at("application_build_id") != json(system.GetApplicationProcessBuildID())) {
        return "the game executable differs from the saved build";
    }
    return {};
}

std::optional<KernelImageFile> ReadKernelImage(const std::filesystem::path& path,
                                               std::string& error) {
    Common::SaveState::FileTimes times;
    auto file = Common::SaveState::StateFile::Read(path, error, std::addressof(times));
    if (!file) {
        return std::nullopt;
    }
    const auto start = Clock::now();
    const auto* const layout_chunk = file->Find("kernel_layout");
    if (layout_chunk == nullptr || file->Find("kernel_slabs") == nullptr ||
        file->Find("kernel_entries") == nullptr || layout_chunk->version != ImageVersion) {
        error = "the file has no kernel image of this version";
        return std::nullopt;
    }
    json layout;
    try {
        layout = json::parse(layout_chunk->bytes.begin(), layout_chunk->bytes.end());
    } catch (const std::exception& e) {
        error = fmt::format("the file's layout cannot be read: {}", e.what());
        return std::nullopt;
    }
    json steps{{"read", times.disk_ms}, {"unpack", times.pack_ms}, {"layout", MsSince(start)}};
    return KernelImageFile{
        .file = std::move(*file), .layout = std::move(layout), .step_ms = std::move(steps)};
}

nlohmann::json LoadKernelImageAtStop(System& system, const std::filesystem::path& path,
                                     s64 guest_time_ns,
                                     const std::filesystem::path& memory_image,
                                     bool check_only) {
    std::string error;
    const auto file = ReadKernelImage(path, error);
    if (!file) {
        return {{"error", error}};
    }
    if (memory_image.empty()) {
        return LoadKernelImageAtStop(system, *file, guest_time_ns, nullptr, check_only);
    }
    Common::SaveState::MemoryStoreLock lock{memory_image};
    return LoadKernelImageAtStop(system, *file, guest_time_ns, &lock, check_only);
}

nlohmann::json LoadKernelImageAtStop(System& system, const KernelImageFile& image,
                                     s64 guest_time_ns,
                                     Common::SaveState::MemoryStoreLock* memory_image,
                                     bool check_only, Common::SaveState::Progress* progress,
                                     const ThreadRebuilder& rebuild,
                                     PreparedHostState* prepared) {
    PreparedHostState local;
    auto& resources = prepared ? *prepared : local;
    // Where the time of the call goes, in ms: each step since the step before it.
    json steps = json::object();
    auto step_start = Clock::now();
    const auto step_done = [&steps, &step_start](const char* name) {
        steps[name] = MsSince(step_start);
        step_start = Clock::now();
    };
    const Common::SaveState::StateFile* const file = std::addressof(image.file);
    const auto* const slab_chunk = file->Find("kernel_slabs");
    const auto* const entry_chunk = file->Find("kernel_entries");
    if (const auto error = image.CheckIdentity(system); !error.empty()) {
        return {{"error", error}};
    }

    // The layout is data of a file: nothing of it is used before it is checked.
    const KernelScan scan = ScanKernelObjects(system);
    Mover mover{.saved = {{0, 0, 0, 0}, 0, 0},
                .now = {scan.ranges, scan.exe_base, scan.exe_size},
                .saved_anchors = {},
                .now_anchors = {}};
    std::vector<SavedHeap> heaps;
    std::vector<SavedEntry> entries;
    std::vector<std::string> anchor_names;
    json wait_lists = json::array();
    json host_map = json::array();
    s64 file_guest_time_ns = 0;
    u64 file_kernel_entries = 0;
    u64 file_linear_offset = 0;
    Roles file_roles;
    try {
        const json& layout = image.layout;
        host_map = layout.at("host_map");
        file_guest_time_ns = layout.at("guest_time_ns").get<s64>();
        file_kernel_entries = layout.at("kernel_entries").get<u64>();
        file_linear_offset = FromHex(layout.at("linear_offset"));
        if (layout.at("game_layout") != GameLayout(system)) {
            return {{"error", "the game's address space is at other places in this boot than "
                              "in the file"}};
        }
        file_roles = layout.at("roles").get<Roles>();
        mover.saved = {{FromHex(layout.at("guest_base")), layout.at("guest_size").get<u64>(),
                        FromHex(layout.at("arena_base")), layout.at("arena_size").get<u64>()},
                       FromHex(layout.at("exe_base")), layout.at("exe_size").get<u64>()};
        for (const json& item : layout.at("anchors")) {
            anchor_names.push_back(item.at("name").get<std::string>());
            mover.saved_anchors.push_back({FromHex(item.at("base")), item.at("size").get<u64>()});
        }
        heaps = SavedHeapsFromJson(layout.at("heaps"));
        const u64 chunk_size = entry_chunk->bytes.size();
        for (const json& item : layout.at("entries")) {
            const std::string form = item.at("form").get<std::string>();
            const auto found = std::ranges::find(FORM_NAMES, form);
            if (found == FORM_NAMES.end()) {
                return {{"error", fmt::format("the file has an entry of the form {}", form)}};
            }
            SavedEntry entry{static_cast<SavedEntry::Form>(found - FORM_NAMES.begin()),
                             item.at("size").get<u64>(), item.at("at").get<u64>(),
                             item.at("hosts_at").get<u64>(), item.at("what").get<std::string>()};
            // Where the readers below read: inside the chunk.
            u64 bytes = 0, hosts = 0;
            if (entry.form == SavedEntry::Form::Raw) {
                bytes = entry.size;
                hosts = entry.size / sizeof(u64);
            } else if (entry.form == SavedEntry::Form::Value ||
                       entry.form == SavedEntry::Form::Packed) {
                bytes = entry.size;
            } else if (entry.form == SavedEntry::Form::Pointers) {
                if (entry.size > chunk_size / sizeof(u64)) {
                    return {{"error", "an entry of the file is larger than the file"}};
                }
                bytes = entry.size * sizeof(u64);
            } else if (entry.form == SavedEntry::Form::Timer) {
                if (entry.size > chunk_size / TimerEventBytes) {
                    return {{"error", "an entry of the file is larger than the file"}};
                }
                bytes = entry.size * TimerEventBytes;
            }
            if (entry.at > chunk_size || bytes > chunk_size - entry.at ||
                entry.hosts_at > chunk_size || hosts > chunk_size - entry.hosts_at) {
                return {{"error", "an entry of the file is not inside the file"}};
            }
            entries.push_back(entry);
        }
    } catch (const std::exception& e) {
        return {{"error", fmt::format("the file's layout cannot be read: {}", e.what())}};
    }
    step_done("parse");
    if (!mover.now.exe_size || mover.saved.guest.guest_size != mover.now.guest.guest_size ||
        mover.saved.exe_size != mover.now.exe_size) {
        return {{"error", "guest memory or the module has another size than in the file"}};
    }
    // Each heap of the file is a heap of this machine, of the same shape.
    const u64 slab_region_offset =
        reinterpret_cast<u64>(
            system.DeviceMemory().GetPointer<u8>(Core::DramMemoryMap::SlabHeapBase)) -
        scan.ranges.guest_base;
    const u64 slab_region_size = system.Kernel().MemoryLayout().GetSlabRegion().GetSize();
    std::map<std::string, size_t> heap_now;
    for (size_t index = 0; index < scan.heaps.size(); ++index) {
        heap_now[scan.heaps[index].info.name] = index;
    }
    if (heaps.size() != scan.heaps.size()) {
        return {{"error", "this machine has another number of slab heaps than the file"}};
    }
    std::set<std::string_view> seen_heaps;
    for (const SavedHeap& heap : heaps) {
        if (!seen_heaps.insert(heap.name).second) {
            return {{"error", fmt::format("the file repeats the heap {}", heap.name)}};
        }
        if (const std::string problem =
                HeapProblem(heap, slab_chunk->bytes.size(), mover.saved.guest.guest_size);
            !problem.empty()) {
            return {{"error", fmt::format("the file's heap {}: {}", heap.name, problem)}};
        }
        const auto found = heap_now.find(heap.name);
        if (found == heap_now.end()) {
            return {{"error", fmt::format("this machine has no heap {}", heap.name)}};
        }
        const auto& info = scan.heaps[found->second].info;
        if (info.object_size != heap.object_size || info.slot_count != heap.slot_count) {
            return {{"error", fmt::format("this machine has the heap {} in another shape",
                                          heap.name)}};
        }
        // A heap in the slab region is at one place in every boot, and host objects of this
        // machine point at the objects that the kernel made there at its start. A heap that
        // the kernel took from the page pools goes to the file's place: the state of the
        // pools comes from the file too.
        // This machine's own place decides which rule holds: the file is not trusted.
        const u64 own_offset = info.start - scan.ranges.guest_base;
        const bool in_slab_region = own_offset - slab_region_offset < slab_region_size;
        const bool file_in_slab_region = heap.offset - slab_region_offset < slab_region_size;
        if (in_slab_region ? own_offset != heap.offset : file_in_slab_region) {
            return {{"error", fmt::format("this machine has the heap {} at another place",
                                          heap.name)}};
        }
    }
    // The anchors: the same things in the same order, each of the same size.
    const NamedAnchors named_now = HostAnchorsAtStop(system, scan.ranges);
    if (named_now.names != anchor_names) {
        return {{"error", "this machine has other anchors than the file"}};
    }
    for (size_t index = 0; index < anchor_names.size(); ++index) {
        if (named_now.anchors[index].size != mover.saved_anchors[index].size) {
            return {{"error", fmt::format("the anchor {} has another size than in the file",
                                          anchor_names[index])}};
        }
    }
    mover.now_anchors = named_now.anchors;
    for (const SavedHeap& heap : heaps) {
        mover.heap_ranges.emplace_back(heap.offset, heap.object_size * heap.slot_count);
    }

    // Where each thread and each event of the file goes: to the slot of this machine's object
    // of the same role. The file must name a role for each of them and for nothing else.
    std::map<std::string, std::vector<u32>> places;
    // The roles that one side alone has, with the class.
    json only_file = json::array(), only_own = json::array();
    json events_that_come = json::array(), events_that_go = json::array();
    EventChanges events;
    // The events that come, by their slot in the file.
    std::map<size_t, std::string> events_to_name;
    const Roles own_roles = ObjectRoles(system, scan);
    for (const SavedHeap& heap : heaps) {
        const bool is_thread = heap.name == "KThread";
        if (!is_thread && heap.name != "KEvent") {
            continue;
        }
        const auto& roles_of_file = file_roles[heap.name];
        size_t live_objects = 0;
        for (size_t slot = 0; slot < heap.slot_count; ++slot) {
            live_objects += heap.free[slot] == '0';
        }
        for (const auto& [slot, role] : roles_of_file) {
            if (slot >= heap.slot_count || heap.free[slot] != '0') {
                return {{"error", "the file names a role for a slot with no object"}};
            }
        }
        if (roles_of_file.size() != live_objects) {
            return {{"error", fmt::format("the file does not name a role for each {}",
                                          heap.name)}};
        }
        std::string place_error;
        std::vector<std::string> file_alone, own_alone;
        const auto own = own_roles.find(heap.name);
        const auto found = SlotPlaces(
            roles_of_file, own != own_roles.end() ? own->second : Roles::mapped_type{},
            heap.slot_count, place_error, file_alone, own_alone);
        if (!found) {
            return {{"error", fmt::format("{}: {}", heap.name, place_error)}};
        }
        // An event that one side alone has is no fault when a host object of the state list
        // names it: a service made it when the game asked for it (nx2:gpu makes the event of
        // an id at the first request for it, nx2:vi2 makes its frame wait event at the first
        // wait), and the service's pointer comes from the file. So the event of the file has
        // its owner here, and this machine's event has none left.
        const HeapScan& own_heap = scan.heaps[heap_now.at(heap.name)];
        NamedSlots own_named{own_heap.info.start, heap.object_size, heap.slot_count, scan.ranges};
        NamedSlots file_named{mover.saved.guest.guest_base + heap.offset, heap.object_size,
                              heap.slot_count, scan.ranges};
        if (!is_thread && !own_alone.empty()) {
            HostCapture capture{own_named};
            CaptureServices(system, capture);
        }
        if (!is_thread && !file_alone.empty()) {
            for (size_t index = file_kernel_entries; index < entries.size(); ++index) {
                const SavedEntry& entry = entries[index];
                if (entry.form == SavedEntry::Form::Raw) {
                    file_named.Words(entry_chunk->bytes.data() + entry.at,
                                     entry.size / sizeof(u64));
                } else if (entry.form == SavedEntry::Form::Pointers) {
                    file_named.Words(entry_chunk->bytes.data() + entry.at, entry.size);
                }
            }
        }
        const auto slot_of = [](const std::map<size_t, std::string>& roles,
                                const std::string& role) {
            return std::ranges::find(roles, role, [](const auto& item) { return item.second; })
                ->first;
        };
        for (const std::string& role : file_alone) {
            if (const size_t slot = slot_of(roles_of_file, role); file_named.named[slot]) {
                events_that_come.push_back(role);
                events_to_name[slot] = role;
            } else {
                only_file.push_back(fmt::format("{} {}", heap.name, role));
            }
        }
        for (const std::string& role : own_alone) {
            const auto slot = slot_of(own->second, role);
            if (is_thread || !own_named.named[slot]) {
                only_own.push_back(fmt::format("{} {}", heap.name, role));
                continue;
            }
            auto* event = reinterpret_cast<Kernel::KEvent*>(
                own_heap.info.start + slot * heap.object_size);
            events.live_only.emplace(event, EventChanges::Removed{role, &event->GetReadableEvent()});
        }
        if (!found->empty()) {
            places[heap.name] = *found;
            mover.moves.push_back({heap.offset, heap.object_size, *found});
        }
    }
    // An event of a name with no service context that its boot gave more than once has no sure
    // identity.
    std::vector<std::string> repeated = RepeatedNames(file_roles);
    for (std::string& role : RepeatedNames(own_roles)) {
        if (std::ranges::find(repeated, role) == repeated.end()) {
            repeated.push_back(std::move(role));
        }
    }
    // The creation number is stable within one run of the name counters.
    // Reusing a slot or restarting the game must not exchange two owners.
    if (!repeated.empty() && image.layout.contains("event_epoch") &&
        image.layout.at("event_epoch") == Service::KernelHelpers::DebugEventEpoch()) {
        const auto& saved = file_roles.at("KEvent");
        const auto& live = own_roles.at("KEvent");
        std::erase_if(repeated, [&](const std::string& role) {
            const auto it = std::ranges::find(saved, role, &Roles::mapped_type::value_type::second);
            return it != saved.end() && live.contains(it->first) && live.at(it->first) == role;
        });
    }
    const bool one_sided = !only_file.empty() || !only_own.empty();
    if (one_sided || !repeated.empty()) {
        return {{"error",
                 one_sided
                     ? "the file and this machine do not have the same threads and events"
                     : "events of a name that was given more than once have no sure identity"},
                {"only_in_the_file", std::move(only_file)},
                {"only_in_this_machine", std::move(only_own)},
                {"events_with_a_repeated_name", std::move(repeated)}};
    }
    // Resolve the file's wait lists before any slab changes. Event, port and session
    // handles name a synchronization object inside the slab object.
    const auto live_slot = [&heaps](u64 offset) -> const SavedHeap* {
        for (const auto& heap : heaps) {
            const u64 slot = (offset - heap.offset) / heap.object_size;
            if (slot < heap.slot_count && heap.free[slot] == '0') {
                return &heap;
            }
        }
        return nullptr;
    };
    const auto is_wait_object = [&](u64 offset) {
        const auto* heap = live_slot(offset);
        if (!heap) {
            return false;
        }
        const u64 within = (offset - heap->offset) % heap->object_size;
        if (heap->name == "KEvent") {
            return Kernel::KEvent::IsWaitObjectOffset(within);
        }
        if (heap->name == "KPort") {
            return Kernel::KPort::IsWaitObjectOffset(within);
        }
        if (heap->name == "KSession") {
            return Kernel::KSession::IsWaitObjectOffset(within);
        }
        return within == 0 && (heap->name == "KThread" || heap->name == "KProcess");
    };
    const auto& thread_heap = *std::ranges::find(heaps, "KThread", &SavedHeap::name);
    const auto& thread_roles = file_roles.at("KThread");
    std::multiset<std::pair<u64, u64>> expected_waits;
    std::vector<u64> targets;
    for (const auto& [slot, role] : thread_roles) {
        if (!GameRole(role)) {
            continue;
        }
        const u64 at = slot * thread_heap.object_size;
        const auto* data = slab_chunk->bytes.data() + thread_heap.bytes_at + at;
        if (!Kernel::KThread::ReadWaitObjects(data, targets)) {
            return {{"error", "the file has an invalid wait object count"}};
        }
        for (const auto target : targets) {
            expected_waits.emplace(target - mover.saved.guest.guest_base, thread_heap.offset + at);
        }
    }
    try {
        std::set<u64> objects;
        for (const auto& list : image.layout.at("wait_lists").get_ref<const json::array_t&>()) {
            const u64 object = FromHex(list.at("object"));
            if (Hex(object) != list.at("object").get_ref<const std::string&>() ||
                !is_wait_object(object) || !objects.insert(object).second) {
                return {{"error", "the file has an invalid or duplicate wait object"}};
            }
            json threads = json::array();
            for (const auto& item : list.at("threads").get_ref<const json::array_t&>()) {
                const u64 thread = FromHex(item);
                const auto* heap = live_slot(thread);
                if (Hex(thread) != item.get_ref<const std::string&>() || !heap ||
                    heap->name != "KThread" || (thread - heap->offset) % heap->object_size != 0) {
                    return {{"error", "the file has an invalid waiting thread"}};
                }
                const auto found = expected_waits.find({object, thread});
                if (found == expected_waits.end()) {
                    return {{"error", "the listed thread does not wait on this object"}};
                }
                expected_waits.erase(found);
                threads.push_back(Hex(mover.Place(thread)));
            }
            if (threads.empty()) {
                return {{"error", "the file has an empty wait list"}};
            }
            wait_lists.push_back({{"object", Hex(mover.Place(object))},
                                  {"threads", std::move(threads)}});
        }
    } catch (const std::exception& e) {
        return {{"error", fmt::format("the file's wait lists cannot be read: {}", e.what())}};
    }
    if (!expected_waits.empty()) {
        return {{"error", "a waiting thread is absent from its object's wait list"}};
    }
    // The slot of this machine for a slot of the file.
    const auto place_of = [&places](const SavedHeap& heap, size_t slot) {
        const auto it = places.find(heap.name);
        return it != places.end() ? size_t{it->second[slot]} : slot;
    };

    std::map<size_t, std::vector<Kernel::KThread*>> startup;
    try {
        const auto& threads = thread_heap;
        const auto& roles = thread_roles;
        const auto& records = image.layout.at("startup").get_ref<const json::array_t&>();
        std::set<size_t> children;
        for (const auto& record : records) {
            const auto parent = record.at(0).get<size_t>();
            if (!roles.contains(parent) || startup.contains(place_of(threads, parent))) {
                return {{"error", "invalid parent in the startup list"}};
            }
            auto& restored = startup[place_of(threads, parent)];
            for (const auto& item : record.at(1).get_ref<const json::array_t&>()) {
                const auto child = item.get<size_t>();
                if (parent == child || !roles.contains(child) || !children.insert(child).second) {
                    return {{"error", "invalid child in the startup list"}};
                }
                restored.push_back(reinterpret_cast<Kernel::KThread*>(
                    scan.ranges.guest_base + threads.offset +
                    place_of(threads, child) * threads.object_size));
            }
        }
    } catch (const std::exception& e) {
        return {{"error", fmt::format("the startup list cannot be read: {}", e.what())}};
    }

    // The members of kernel objects that belong to the host process (a fiber, a host page
    // table, a vector): the file has the saving process's bytes there. An object that this
    // machine has at the same slot keeps this machine's bytes of them. That is checked first.
    const auto live_slots = [&scan, &heap_now](const char* name, const auto& each) {
        const auto found = heap_now.find(name);
        if (found == heap_now.end()) {
            return;
        }
        const HeapScan& heap = scan.heaps[found->second];
        for (size_t slot = 0; slot < heap.info.slot_count; ++slot) {
            if (!heap.free[slot]) {
                each(slot, heap.info.start + slot * heap.info.object_size);
            }
        }
    };
    struct KeptMember {
        u8* at;
        std::vector<u8> bytes;
    };
    // By class and slot.
    std::map<std::pair<std::string, size_t>, std::vector<KeptMember>> kept;
    const auto keep = [&kept](const char* name, size_t slot) {
        return [&kept, name, slot](void* at, size_t size) {
            u8* const begin = static_cast<u8*>(at);
            kept[{name, slot}].push_back({begin, {begin, begin + size}});
        };
    };
    live_slots("KThread", [&keep](size_t slot, u64 address) {
        reinterpret_cast<Kernel::KThread*>(address)->ForEachHostMember(keep("KThread", slot));
    });
    live_slots("KProcess", [&keep](size_t slot, u64 address) {
        reinterpret_cast<Kernel::KProcess*>(address)->ForEachHostMember(keep("KProcess", slot));
    });
    live_slots("KSecureSystemResource", [&keep](size_t slot, u64 address) {
        reinterpret_cast<Kernel::KSecureSystemResource*>(address)->ForEachHostMember(
            keep("KSecureSystemResource", slot));
    });
    // A thread that only one side has is no problem: its host members go away, or are made
    // new. For a process or a system resource this code can do neither.
    std::vector<Kernel::KThread*> threads_that_go;
    for (const SavedHeap& heap : heaps) {
        const bool is_thread = heap.name == "KThread";
        if (!is_thread && heap.name != "KProcess" && heap.name != "KSecureSystemResource") {
            continue;
        }
        const HeapScan& own = scan.heaps[heap_now.at(heap.name)];
        // The slots of this machine that get an object of the file.
        std::vector<bool> filled(heap.slot_count);
        for (size_t slot = 0; slot < heap.slot_count; ++slot) {
            if (heap.free[slot] == '0') {
                filled[place_of(heap, slot)] = true;
            }
        }
        for (size_t slot = 0; slot < heap.slot_count; ++slot) {
            if (filled[slot] == !own.free[slot]) {
                continue;
            }
            if (!is_thread) {
                return {{"error",
                         fmt::format("slot {} of {} has an object in {} only", slot, heap.name,
                                     filled[slot] ? "the file" : "this machine")}};
            }
            if (!filled[slot]) {
                threads_that_go.push_back(reinterpret_cast<Kernel::KThread*>(
                    own.info.start + slot * own.info.object_size));
            }
        }
    }

    // The waits of the threads that keep their host stack and are not the game's. A service
    // thread outside the gate (the time worker, am's observer of the game's process) waits on
    // events or on a process with list nodes and a queue object on its own stack. The file has
    // the saving process's addresses in those places, and the load sets them to null: the
    // thread could never wake again. So this machine's nodes and queues are taken now and put
    // back after the load.
    using WaitNode = Kernel::KSynchronizationObject::ThreadListNode;
    struct KeptWait {
        Kernel::KSynchronizationObject* object;
        std::vector<WaitNode*> nodes;
    };
    std::vector<KeptWait> kept_waits;
    std::map<Kernel::KThread*, Kernel::KThreadQueue*> kept_queues;
    {
        const Kernel::KProcess* const game = system.Kernel().ApplicationProcess();
        // The objects whose lists are taken here.
        std::set<const Kernel::KSynchronizationObject*> handled;
        const auto keep_waits = [&](Kernel::KSynchronizationObject* object) {
            handled.insert(object);
            std::vector<WaitNode*> nodes;
            for (WaitNode* const node : object->WaitNodes()) {
                if (node->thread->GetOwnerProcess() != game &&
                    std::ranges::find(threads_that_go, node->thread) == threads_that_go.end()) {
                    nodes.push_back(node);
                    kept_queues[node->thread] = node->thread->GetWaitQueueForLoad();
                }
            }
            if (!nodes.empty()) {
                kept_waits.push_back({object, std::move(nodes)});
            }
        };
        live_slots("KEvent", [&](size_t, u64 address) {
            auto* const event = reinterpret_cast<Kernel::KEvent*>(address);
            if (!events.live_only.contains(event)) {
                keep_waits(std::addressof(event->GetReadableEvent()));
            }
        });
        live_slots("KProcess", [&](size_t, u64 address) {
            keep_waits(reinterpret_cast<Kernel::KProcess*>(address));
        });
        // A wait is put back whole or not at all: its queue takes the thread's node out of the
        // list of every object of the wait. A wait with another class stays as the load leaves it.
        std::erase_if(kept_queues, [&handled](const auto& item) {
            return item.second == nullptr ||
                   !std::ranges::all_of(
                       Kernel::KSynchronizationObject::ObjectsOfWait(item.second),
                       [&handled](const auto* object) { return handled.contains(object); });
        });
    }

    step_done("checks");
    // The memory image must be a whole image that fits guest memory.
    std::span<const Common::SaveState::MemoryRange> image_ranges;
    if (memory_image) {
        std::string image_error;
        const auto ranges = memory_image->ReadRanges(scan.ranges.guest_size, image_error);
        if (!ranges) {
            return {{"error", fmt::format("the memory image cannot be used: {}", image_error)}};
        }
        image_ranges = *ranges;
        // On Windows the pages that this machine has not used yet are only reserved. The restore
        // writes them, so they are committed here, where the load can still refuse.
        auto& buffer = system.DeviceMemory().buffer;
        size_t uncommitted = 0;
        for (const Common::SaveState::MemoryRange& range : image_ranges) {
            uncommitted += buffer.UncommittedBytes(range.offset, range.size);
        }
        if (!buffer.HasCommitRoom(uncommitted) ||
            !std::ranges::all_of(image_ranges, [&buffer](const auto& range) {
                return buffer.CommitBacking(range.offset, range.size);
            })) {
            return {{"error", "there is not enough memory for the state"}};
        }
    }

    // Check each entry's type, size, name and packed data before changing guest memory
    // or kernel objects. Open service sessions can differ between boots.
    {
        Reader check{entries, entry_chunk->bytes, mover, scan, resources};
        check.dry = true;
        check.events = &events;
        {
            HostCapture capture{check};
            system.Kernel().CaptureHostState(capture);
        }
        if (check.error.empty() && check.next != file_kernel_entries) {
            check.error = fmt::format("the file's kernel list has {} entries, this machine's "
                                      "has {}",
                                      file_kernel_entries, check.next);
        }
        if (check.error.empty()) {
            HostCapture capture{check};
            CaptureServices(system, capture);
        }
        if (check.error.empty() && check.next != entries.size()) {
            check.error = fmt::format("the file has {} entries, this machine's list has {}",
                                      entries.size(), check.next);
        }
        if (!check.error.empty()) {
            return {{"error", check.error}};
        }
        // The gate holds each service loop outside its kernel waits. A waiter that is not
        // the game's would keep a list node in a slot that the load frees.
        for (const auto& [event, removed] : events.live_only) {
            const auto waiters = removed.readable->WaitNodes();
            const bool host_wait = std::ranges::any_of(waiters, [&](const auto* node) {
                return node->thread->GetOwnerProcess() != system.Kernel().ApplicationProcess();
            });
            if (host_wait) {
                only_own.push_back("KEvent " + removed.role);
            } else {
                events_that_go.push_back(removed.role);
            }
        }
        if (!only_own.empty()) {
            return {{"error", "the file and this machine do not have the same threads and events"},
                    {"only_in_the_file", std::move(only_file)},
                    {"only_in_this_machine", std::move(only_own)}};
        }
        steps["check_walk_packed"] = check.packed_ms;
    }
    step_done("check_walk");

    if (check_only) {
        return {{"checked", true}, {"step_ms", std::move(steps)}};
    }

    // The kernel image supplies the fixed slabs. Until the memory pass succeeds, shutdown
    // still needs the live process lists and the host members of their threads.
    json memory_report;
    if (memory_image) {
        Common::SaveState::MemoryImageStats stats;
        std::string image_error;
        if (!memory_image->Restore(reinterpret_cast<u8*>(scan.ranges.guest_base),
                                   scan.ranges.guest_size, stats, image_error, nullptr, progress,
                                   {slab_region_offset, slab_region_size})) {
            return {{"error", fmt::format("the memory image stopped part way: {}. The machine "
                                          "cannot be used any more",
                                          image_error)}};
        }
        memory_report = MemoryImageJson(stats, true);
        // The record of the memory that the kernel handed out is this boot's own, and the
        // file's memory is at the places of its boot. A later save takes the memory that the
        // record names, so the file's memory goes into it. And a page that is free in the
        // file's kernel can hold data now with no mark for it: every used part gets the mark,
        // so the kernel clears a page before it hands it out again.
        auto& buffer = system.DeviceMemory().buffer;
        for (const Common::SaveState::MemoryRange& range : image_ranges) {
            // The check committed these pages, so this only sets the mark.
            static_cast<void>(buffer.MarkUsed(range.offset, range.size));
        }
        buffer.ForgetContents();
    }

    step_done("memory_image");
    // Then the slab heaps.
    const auto arena_fields = ArenaPointerFields(system, scan);
    u64 live = 0, unclear_words = 0;
    // The host pointers of the file that got no place here: where, the value, the field.
    struct HostWord {
        u8* at;
        u64 value;
        std::string field;
    };
    std::vector<HostWord> host_words;
    // The old stacks and their queue nodes still own their resources. Keep the fixed
    // kernel objects intact for shutdown if relocation or stack allocation fails.
    std::vector<KeptMember> previous;
    for (const auto& heap : scan.heaps) {
        const auto& info = heap.info;
        if (info.start - scan.ranges.guest_base - slab_region_offset < slab_region_size) {
            auto* at = reinterpret_cast<u8*>(info.start);
            previous.push_back({at, {at, at + info.slot_count * info.object_size}});
        }
    }
    std::vector<std::pair<WaitNode*, WaitNode*>> old_links;
    std::vector<std::pair<Kernel::KThread*, u64>> released;
    std::vector<std::pair<Kernel::KThread*, size_t>> restored_threads;
    HostCapture::Undo undo;
    auto rollback = SCOPE_GUARD {
        for (auto it = undo.rbegin(); it != undo.rend(); ++it) {
            (*it)();
        }
        for (const auto& [node, next] : old_links) {
            node->next = next;
        }
        for (const auto& block : previous) {
            std::memcpy(block.at, block.bytes.data(), block.bytes.size());
        }
    };

    for (const SavedHeap& heap : heaps) {
        const size_t index = heap_now.at(heap.name);
        const HeapScan& now_heap = scan.heaps[index];
        u8* const target = reinterpret_cast<u8*>(scan.ranges.guest_base + heap.offset);
        const u8* const source = slab_chunk->bytes.data() + heap.bytes_at;
        const size_t words = heap.object_size / sizeof(u64);
        // What each word of an object is, by this machine and the file together.
        std::vector<Verdict> verdicts(words);
        std::vector<bool> arena(words);
        for (size_t word = 0; word < words; ++word) {
            const u8 file_mask =
                static_cast<u8>(std::stoul(heap.kinds.substr(word * 2, 2), nullptr, 16));
            verdicts[word] = FieldTally::VerdictOf(file_mask | now_heap.fields[word].KindMask());
            arena[word] = std::ranges::find(arena_fields, std::pair{index, word}) !=
                          arena_fields.end();
        }
        for (size_t slot = 0; slot < heap.slot_count; ++slot) {
            const u8* const from = source + slot * heap.object_size;
            u8* const to = target + place_of(heap, slot) * heap.object_size;
            if (heap.name == "KThread" && heap.free[slot] != '0' &&
                !now_heap.free[place_of(heap, slot)]) {
                // Keep this live thread until the replacement stacks are ready.
                const auto word = WordAt(from);
                released.emplace_back(reinterpret_cast<Kernel::KThread*>(to),
                                      mover.Move(word, false, false).value_or(word));
                continue;
            }
            std::memcpy(to, from, heap.object_size);
            if (heap.free[slot] != '0') {
                // A free slot starts with the next free slot.
                if (const auto moved = mover.Move(WordAt(from), false, false)) {
                    PutWord(to, *moved);
                }
                continue;
            }
            ++live;
            // A page buffer is a page of the game's own data (the thread local storage of
            // its threads), not a kernel object: no word of it is a pointer of this process.
            if (heap.name == "KPageBuffer") {
                continue;
            }
            for (size_t word = 0; word < words; ++word) {
                if (verdicts[word] == Verdict::NotPointer) {
                    continue;
                }
                const u64 value = WordAt(from + word * sizeof(u64));
                const auto kind = Common::SaveState::SavedKind(value, mover.saved);
                if (verdicts[word] == Verdict::Unclear) {
                    unclear_words += kind && *kind != WordKind::Null;
                    continue;
                }
                if (const auto moved = mover.Move(value, !kind, arena[word])) {
                    PutWord(to + word * sizeof(u64), *moved);
                } else if (!kind) {
                    host_words.push_back({to + word * sizeof(u64), value,
                                          fmt::format("{}+{:#x}", heap.name, word * sizeof(u64))});
                }
            }
        }
    }
    const u64 slab_guest = mover.guest, slab_exe = mover.exe, slab_arena = mover.arena,
              slab_anchored = mover.anchored;

    // The host members: this machine's bytes go back into each object that both sides have.
    // A thread that only the file has gets new ones: it has no host stack yet.
    u64 threads_own_stack = 0, threads_no_stack = 0;
    // The host members that this step set, by their start.
    std::map<const u8*, size_t> set_members;
    for (const SavedHeap& heap : heaps) {
        for (size_t slot = 0; slot < heap.slot_count; ++slot) {
            if (heap.free[slot] != '0') {
                continue;
            }
            const size_t place = place_of(heap, slot);
            if (const auto own = kept.find({heap.name, place}); own != kept.end()) {
                for (const KeptMember& member : own->second) {
                    std::memcpy(member.at, member.bytes.data(), member.bytes.size());
                    set_members[member.at] = member.bytes.size();
                }
                threads_own_stack += heap.name == "KThread";
            } else if (heap.name == "KThread") {
                ++threads_no_stack;
                auto* const thread = reinterpret_cast<Kernel::KThread*>(
                    scan.ranges.guest_base + heap.offset + place * heap.object_size);
                thread->MakeHostMembers();
                thread->ForEachHostMember([&set_members](void* at, size_t size) {
                    set_members[static_cast<const u8*>(at)] = size;
                });
            }
            if (heap.name == "KThread") {
                auto* thread = reinterpret_cast<Kernel::KThread*>(
                    scan.ranges.guest_base + heap.offset + place * heap.object_size);
                restored_threads.emplace_back(thread, place);
            }
        }
    }
    const auto in_set_member = [&set_members](const u8* at) {
        const auto next = set_members.upper_bound(at);
        if (next == set_members.begin()) {
            return false;
        }
        const auto& [begin, size] = *std::prev(next);
        return at < begin + size;
    };

    // The address of a secure system resource's memory is in the kernel's linear region. The
    // kernel puts that region at a random place in each boot, and frees the memory by its
    // physical address, which it gets with this boot's offset. So the address moves by the
    // difference of the two offsets. Every other number of that region in the file is used
    // only against other numbers of the file (a manager's base and the pages it gave out),
    // and stays.
    const u64 linear_move = LinearOffset(system) - file_linear_offset;
    u64 linear_addresses_moved = 0;
    for (const SavedHeap& heap : heaps) {
        if (heap.name != "KSecureSystemResource") {
            continue;
        }
        for (size_t slot = 0; slot < heap.slot_count; ++slot) {
            if (heap.free[slot] == '0') {
                reinterpret_cast<Kernel::KSecureSystemResource*>(
                    scan.ranges.guest_base + heap.offset + place_of(heap, slot) * heap.object_size)
                    ->MoveResourceAddressAfterLoad(linear_move);
                ++linear_addresses_moved;
            }
        }
    }

    // A host word that still has the file's value has no rule. It becomes null: a pointer
    // into the saving process must not be followed by mistake. A word of a member that the
    // step above set has its rule. In the boot that made the file it has the file's value too,
    // so the value alone does not tell.
    u64 host_words_no_rule = 0;
    std::map<std::string, u64> no_rule_fields;
    json no_rule_places = json::array();
    for (const HostWord& word : host_words) {
        if (in_set_member(word.at)) {
            continue;
        }
        if (WordAt(word.at) == word.value) {
            ++host_words_no_rule;
            ++no_rule_fields[word.field];
            if (no_rule_places.size() < 64) {
                no_rule_places.push_back(
                    {word.field, Hex(reinterpret_cast<u64>(word.at) - scan.ranges.guest_base)});
            }
            PutWord(word.at, 0);
        }
    }

    // The waits that were taken before the load. A thread object is the file's now: a thread
    // goes on with its wait only when it waits in the file too.
    u64 waits_kept = 0;
    for (const KeptWait& wait : kept_waits) {
        std::vector<WaitNode*> nodes;
        for (WaitNode* const node : wait.nodes) {
            const auto queue = kept_queues.find(node->thread);
            if (queue != kept_queues.end() &&
                (node->thread->GetRawState() & Kernel::ThreadState::Mask) ==
                    Kernel::ThreadState::Waiting) {
                nodes.push_back(node);
                node->thread->SetWaitQueueAfterLoad(queue->second);
            }
        }
        for (auto* node : nodes) {
            old_links.emplace_back(node, node->next);
        }
        wait.object->LinkWaiters(nodes);
        waits_kept += nodes.size();
    }

    step_done("slabs_and_members");
    Reader reader{entries, entry_chunk->bytes, mover, scan, resources};
    {
        reader.undo = &undo;
        HostCapture capture{reader, &undo};
        system.Kernel().CaptureHostState(capture);
    }
    const size_t kernel_entries = reader.next;
    if (reader.error.empty() && kernel_entries != file_kernel_entries) {
        reader.error = fmt::format("the file's kernel list has {} entries, this machine's has {}",
                                   file_kernel_entries, kernel_entries);
    }
    if (!reader.error.empty()) {
        return {{"error", reader.error}};
    }
    if (rebuild) {
        rebuild(wait_lists);
    }
    reader.CommitBuffers();
    for (const auto& [owner, event] : events.updates) {
        *owner = event;
    }
    rollback.Cancel();
    for (const auto& [event, removed] : events.live_only) {
        Service::KernelHelpers::ServiceContext::ForgetEvent(event, removed.readable);
    }
    for (const auto& [thread, next] : released) {
        thread->DetachHostState();
        PutWord(reinterpret_cast<u8*>(thread), next);
    }
    for (const auto& [thread, place] : restored_threads) {
        if (auto it = startup.find(place); it != startup.end()) {
            thread->RestoreStartedThreads(std::move(it->second));
        } else if (thread->HasPendingStartedThreads()) {
            thread->RestoreStartedThreads({});
        }
    }
    // Each service entry goes to the object at the same position in this machine's list.
    if (reader.error.empty()) {
        HostCapture capture{reader};
        CaptureServices(system, capture);
    }
    if (reader.error.empty() && reader.next != entries.size()) {
        reader.error = fmt::format("the file has {} entries, this machine's list has {}",
                                   entries.size(), reader.next);
    }
    // An event that came from the file gets the name that its boot gave it. So a save after
    // this load names it as that boot did, and a later load in this boot pairs it by its name.
    for (const SavedHeap& heap : heaps) {
        if (heap.name != "KEvent") {
            continue;
        }
        for (const auto& [slot, role] : events_to_name) {
            auto* const event = reinterpret_cast<Kernel::KEvent*>(
                scan.ranges.guest_base + heap.offset + place_of(heap, slot) * heap.object_size);
            // The role is "<owner>:<identity>" (ObjectRoles).
            const Kernel::KProcess* const owner = event->GetOwner();
            const std::string_view owner_name = owner != nullptr ? owner->GetName() : "";
            if (std::string_view{role}.substr(0, owner_name.size() + 1) ==
                fmt::format("{}:", owner_name)) {
                Service::KernelHelpers::AdoptDebugEventIdentity(
                    std::addressof(event->GetReadableEvent()), owner_name,
                    std::string_view{role}.substr(owner_name.size() + 1));
            }
        }
    }

    step_done("list");
    steps["list_packed"] = reader.packed_ms;
    // The timer events last, when the list was read to its end: the file's for the types that
    // the list named, and this machine's own for every other type.
    json timers;
    if (reader.error.empty()) {
        timers = SetLoadedTimers(system.CoreTiming(), std::move(reader.timer_events),
                                 reader.timer_types, guest_time_ns, file_guest_time_ns);
    }
    // The events of the file have the serial numbers of the boot that saved them. The next
    // event of this boot gets a number over them all.
    system.Kernel().ObjectListContainer().ForEachObject([](Kernel::KAutoObjectWithList& object) {
        if (const auto* const event = object.DynamicCast<const Kernel::KEvent*>()) {
            Kernel::KEvent::KeepSerialsOver(event->Serial());
        }
    });
    // The live objects of the file that went to another slot than they had.
    const auto moved_objects = [&](const std::string& class_name) {
        u64 count = 0;
        if (const auto it = places.find(class_name); it != places.end()) {
            for (const auto& [slot, role] : file_roles[class_name]) {
                count += it->second[slot] != slot;
            }
        }
        return count;
    };
    json moved_events = json::array();
    if (const auto it = places.find("KEvent"); it != places.end()) {
        for (const auto& [slot, role] : file_roles["KEvent"]) {
            if (it->second[slot] != slot) {
                moved_events.push_back(role);
            }
        }
    }
    // How the events of the file are known: by a name, as the game's own, or by the slot alone.
    json event_roles{{"with_a_name", 0}, {"of_the_game", 0}, {"with_no_name", 0}};
    for (const auto& [slot, role] : file_roles["KEvent"]) {
        const char* const kind = GameRole(role)                  ? "of_the_game"
                                 : role.starts_with("no name#") ? "with_no_name"
                                                                 : "with_a_name";
        event_roles[kind] = event_roles[kind].get<u64>() + 1;
    }
    json report{{"heaps", heaps.size()},
                {"guest_memory", std::move(memory_report)},
                {"wait_lists", std::move(wait_lists)},
                {"threads_at_another_slot_than_in_the_file", moved_objects("KThread")},
                {"events_at_another_slot_than_in_the_file", moved_objects("KEvent")},
                {"roles_of_those_events", std::move(moved_events)},
                {"event_roles", std::move(event_roles)},
                {"events_only_in_the_file_that_a_host_object_names", std::move(events_that_come)},
                {"events_only_in_this_machine_that_a_host_object_names", std::move(events_that_go)},
                {"host_map", std::move(host_map)},
                {"timers", std::move(timers)},
                {"live_objects", live},
                {"threads_with_this_machine's_host_stack", threads_own_stack},
                {"threads_with_no_host_stack", threads_no_stack},
                {"secure_memory_addresses_moved", linear_addresses_moved},
                {"waits_kept_of_threads_that_are_not_the_game's", waits_kept},
                {"objects",
                 {{"fixed_guest", slab_guest},
                  {"fixed_exe", slab_exe},
                  {"fixed_arena", slab_arena},
                  {"fixed_by_anchor", slab_anchored},
                  {"host_words_set_by_a_member_rule", host_words.size() - host_words_no_rule},
                  {"host_words_with_no_rule", host_words_no_rule},
                  {"fields_with_no_rule", no_rule_fields},
                  {"places_with_no_rule", std::move(no_rule_places)},
                  {"unclear_words_left_alone", unclear_words}}},
                {"list",
                 {{"entries", reader.next},
                  {"kernel_entries", kernel_entries},
                  {"raw_blocks", reader.raw},
                  {"values", reader.values},
                  {"pointer_lists", reader.lists},
                  {"packed_values", reader.packed},
                  {"raw_words_in_guest_range_taken_as_numbers", mover.raw_guest_numbers},
                  {"raw_words_in_second_mapping_range_taken_as_numbers", mover.raw_arena_numbers},
                  {"fixed_guest", mover.guest - slab_guest},
                  {"fixed_exe", mover.exe - slab_exe},
                  {"fixed_by_anchor", mover.anchored - slab_anchored},
                  {"host_words_in_host_members", reader.host_member_words},
                  {"host_words_kept_from_this_machine", reader.host_words_kept},
                  {"numbers_with_the_value_of_an_address", reader.numbers_like_addresses},
                  {"pointers_from_the_file", reader.pointers_from_file},
                  {"host_pointers_of_the_file_left_out", reader.pointers_left_out},
                  {"host_pointers_kept_from_this_machine", reader.pointers_kept},
                  {"no_file_form", reader.no_file_form}}}};
    if (!reader.error.empty()) {
        report["error"] = reader.error + ". The machine cannot be used any more";
    }
    step_done("rest");
    report["step_ms"] = std::move(steps);
    return report;
}

namespace {

/// The runs of a file's host map, checked: each one lies in the game's address space and in
/// guest memory. An error text when one does not.
std::optional<std::vector<Common::SaveState::MapRun>> ParseFileHostMap(System& system,
                                                                       const json& file_map,
                                                                       std::string& error) {
    using Common::SaveState::MapRun;
    Kernel::KProcess& game = *system.Kernel().ApplicationProcess();
    auto& page_table = game.GetPageTable();
    const u64 space_start = GetInteger(page_table.GetAddressSpaceStart());
    const u64 space_size = page_table.GetAddressSpaceSize();
    const u64 guest_size = system.DeviceMemory().buffer.BackingSize();
    const u64 page_mask = Memory::LICHII_PAGESIZE - 1;

    std::vector<MapRun> saved;
    try {
        u64 end_of_last = 0;
        for (const json& item : file_map) {
            const MapRun run{.address = item.at(0).get<u64>(),
                             .size = item.at(1).get<u64>(),
                             .target = item.at(2).get<u64>(),
                             .tag = item.at(3).get<u64>()};
            const bool in_space = run.address - space_start < space_size &&
                                  run.size <= space_size - (run.address - space_start);
            const bool in_guest = run.target < guest_size && run.size <= guest_size - run.target;
            if (run.size == 0 || ((run.address | run.size | run.target) & page_mask) != 0 ||
                !in_space || !in_guest || run.address < end_of_last ||
                (run.tag & ~(HostMapRead | HostMapWrite | HostMapExecute)) != 0) {
                error = fmt::format("run {:#x} of the file's host map is not usable", run.address);
                return std::nullopt;
            }
            end_of_last = run.address + run.size;
            saved.push_back(run);
        }
    } catch (const std::exception& e) {
        error = fmt::format("the file's host map cannot be read: {}", e.what());
        return std::nullopt;
    }
    return saved;
}

} // Anonymous namespace

nlohmann::json ReadKernelImageHostMap(const KernelImageFile& file) {
    const auto found = file.layout.find("host_map");
    if (found == file.layout.end() || !found->is_array()) {
        return {{"error", "the file's layout has no host map"}};
    }
    return *found;
}

std::optional<HostMapRestore> PlanHostMapRestore(System& system,
                                                 std::span<const Common::SaveState::MapRun> own,
                                                 const nlohmann::json& file_map) {
    using Common::SaveState::MapRun;
    std::string error;
    auto saved = ParseFileHostMap(system, file_map, error);
    if (!saved) {
        return std::nullopt;
    }
    // MarkRegionDebug requires a mapped page. Keep every live watchpoint usable.
    for (const auto& watch : system.Kernel().ApplicationProcess()->GetWatchpoints()) {
        if (watch.type == Kernel::DebugWatchpointType::None) {
            continue;
        }
        u64 address = GetInteger(watch.start_address);
        for (const auto& run : *saved) {
            if (address - run.address < run.size) {
                address = run.address + run.size;
            }
        }
        if (address < GetInteger(watch.end_address)) {
            return std::nullopt;
        }
    }
    auto change = Common::SaveState::DiffMaps(own, *saved);
    std::vector<MapRun> changed = change.unmap;
    changed.insert(changed.end(), change.map.begin(), change.map.end());
    std::ranges::sort(changed, {}, &MapRun::address);
    for (size_t index = 1; index < changed.size();) {
        MapRun& last = changed[index - 1];
        if (changed[index].address <= last.address + last.size) {
            last.size = (std::max)(last.address + last.size,
                                   changed[index].address + changed[index].size) -
                        last.address;
            changed.erase(changed.begin() + static_cast<std::ptrdiff_t>(index));
        } else {
            ++index;
        }
    }
    return HostMapRestore{std::move(change), std::move(changed)};
}

void CommitHostMap(System& system, HostMapRestore& plan, const std::function<void()>& rebuild) {
    auto& game = *system.Kernel().ApplicationProcess();
    size_t mapped = 0;
    bool map_ready = false;
    try {
        ApplyHostMap(system, game, plan.change, &mapped);
        map_ready = true;
        rebuild();
    } catch (...) {
        plan.change.map.resize(mapped);
        std::swap(plan.change.map, plan.change.unmap);
        try {
            ApplyHostMap(system, game, plan.change);
        } catch (...) {
            map_ready = false;
        }
        if (!map_ready) {
            // Mapping can fail after the software entry changed but before the arena
            // view exists. Shutdown needs the old translations to release pages.
            RestoreHostTranslations(system, game, plan.changed, plan.change.map);
        }
        throw;
    }
}

std::string ApplyLoadedHostMap(System& system, std::span<const Common::SaveState::MapRun> own,
                               const nlohmann::json& file_map) {
    std::string error;
    const auto saved = ParseFileHostMap(system, file_map, error);
    if (!saved) {
        return error;
    }
    const auto change = Common::SaveState::DiffMaps(own, *saved);
    ApplyHostMap(system, *system.Kernel().ApplicationProcess(), change);
    return {};
}

} // namespace Core::SaveState
