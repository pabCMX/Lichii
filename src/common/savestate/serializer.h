// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Common::SaveState {

class Serializer;

/// A four-letter marker value, for Serializer::Marker.
[[nodiscard]] constexpr u32 Tag(const char (&name)[5]) {
    return static_cast<u32>(static_cast<u8>(name[0])) |
           static_cast<u32>(static_cast<u8>(name[1])) << 8 |
           static_cast<u32>(static_cast<u8>(name[2])) << 16 |
           static_cast<u32>(static_cast<u8>(name[3])) << 24;
}

/// A type that has a member `void SaveState(Serializer&)`. The member lists the fields once, and
/// the serializer's mode decides if they are measured, written or read.
template <typename T>
concept HasSaveState = requires(T& value, Serializer& s) { value.SaveState(s); };

/// A plain value that is copied as bytes. Pointers are refused: an address is not state.
template <typename T>
concept PlainValue = std::is_trivially_copyable_v<T> && !std::is_pointer_v<T> &&
                     !std::is_member_pointer_v<T> && !HasSaveState<T>;

/// Writes state to bytes and reads it back with one field list.
/// Use it like this:
///
///     void Thing::SaveState(Serializer& s) {
///         s.Marker(Tag("THNG"));
///         s.Do(count);
///         s.Do(entries);
///     }
///
/// Measure counts the bytes, Write appends them, Read fills the fields. A Read that runs past the
/// end, or meets another marker, sets an error and reads zeros from then on. Check Ok() at the
/// end.
class Serializer {
public:
    enum class Mode { Measure, Write, Read };

    [[nodiscard]] static Serializer Measure() {
        return Serializer{Mode::Measure};
    }
    [[nodiscard]] static Serializer Write(std::vector<u8>& out) {
        Serializer s{Mode::Write};
        s.out = &out;
        return s;
    }
    [[nodiscard]] static Serializer Read(std::span<const u8> in) {
        Serializer s{Mode::Read};
        s.in = in;
        return s;
    }

    [[nodiscard]] bool IsReading() const {
        return mode == Mode::Read;
    }
    /// Bytes measured, written or read so far.
    [[nodiscard]] size_t Position() const {
        return position;
    }
    [[nodiscard]] bool Ok() const {
        return error.empty();
    }
    [[nodiscard]] const std::string& Error() const {
        return error;
    }
    /// Keeps the first error. A serializer function calls it when the data makes no sense.
    void Fail(std::string reason) {
        if (error.empty()) {
            error = std::move(reason);
        }
    }

    /// Raw bytes with no length. Both sides must know the size.
    void Bytes(void* data, size_t size) {
        // An empty vector can have no data pointer.
        if (size == 0) {
            return;
        }
        switch (mode) {
        case Mode::Measure:
            break;
        case Mode::Write:
            out->insert(out->end(), static_cast<const u8*>(data),
                        static_cast<const u8*>(data) + size);
            break;
        case Mode::Read:
            if (!Ok() || size > in.size() - position) {
                Fail("the data ends too early");
                std::memset(data, 0, size);
                return;
            }
            std::memcpy(data, in.data() + position, size);
            break;
        }
        position += size;
    }

    /// A tag that both sides must agree on. It finds a field list that changed on one side only.
    void Marker(u32 tag) {
        u32 found = tag;
        Do(found);
        if (IsReading() && Ok() && found != tag) {
            Fail("a marker does not match: the state has another layout");
        }
    }

    template <PlainValue T>
    void Do(T& value) {
        Bytes(std::addressof(value), sizeof(T));
    }

    template <HasSaveState T>
    void Do(T& value) {
        value.SaveState(*this);
    }

    template <typename T>
    void Do(std::atomic<T>& value) {
        T plain = value.load(std::memory_order_relaxed);
        Do(plain);
        if (IsReading()) {
            value.store(plain, std::memory_order_relaxed);
        }
    }

    void Do(std::string& value) {
        const size_t count = Count(value.size(), 1);
        if (IsReading()) {
            value.resize(count);
        }
        Bytes(value.data(), count);
    }

    template <typename T>
    void Do(std::vector<T>& value) {
        const size_t count = Count(value.size(), MinSize<T>());
        if (IsReading()) {
            value.resize(count);
        }
        if constexpr (PlainValue<T>) {
            Bytes(value.data(), count * sizeof(T));
        } else {
            for (T& element : value) {
                Do(element);
            }
        }
    }

    /// std::vector<bool> has no element references, so it goes through a byte for each bit.
    void Do(std::vector<bool>& value) {
        const size_t count = Count(value.size(), 1);
        if (IsReading()) {
            value.resize(count);
        }
        for (size_t i = 0; i < count; ++i) {
            u8 bit = value[i] ? 1 : 0;
            Do(bit);
            if (IsReading()) {
                value[i] = bit != 0;
            }
        }
    }

    template <typename T>
    void Do(std::deque<T>& value) {
        const size_t count = Count(value.size(), MinSize<T>());
        if (IsReading()) {
            value.resize(count);
        }
        for (T& element : value) {
            Do(element);
        }
    }

    template <typename T, size_t N>
        requires(!PlainValue<std::array<T, N>>)
    void Do(std::array<T, N>& value) {
        for (T& element : value) {
            Do(element);
        }
    }

    template <typename T>
    void Do(std::optional<T>& value) {
        bool present = value.has_value();
        Do(present);
        if (IsReading()) {
            if (present) {
                value.emplace();
            } else {
                value.reset();
            }
        }
        if (present) {
            Do(*value);
        }
    }

    template <typename A, typename B>
        requires(!PlainValue<std::pair<A, B>>)
    void Do(std::pair<A, B>& value) {
        Do(value.first);
        Do(value.second);
    }

    template <typename K, typename V, typename... Rest>
    void Do(std::map<K, V, Rest...>& value) {
        DoMap(value);
    }

    template <typename K, typename V, typename... Rest>
    void Do(std::unordered_map<K, V, Rest...>& value) {
        DoMap(value);
    }

    /// The element count of a container. On Read it refuses a count that cannot fit in the rest
    /// of the data, so damaged data cannot ask for a huge allocation.
    size_t Count(size_t current, size_t min_element_size) {
        u64 count = current;
        Do(count);
        if (!IsReading()) {
            return current;
        }
        const size_t rest = in.size() - (std::min)(position, in.size());
        if (!Ok() || count > rest / (std::max<size_t>)(min_element_size, 1)) {
            Fail("a count is larger than the data");
            return 0;
        }
        return static_cast<size_t>(count);
    }

private:
    explicit Serializer(Mode mode_) : mode{mode_} {}

    template <typename T>
    static constexpr size_t MinSize() {
        if constexpr (PlainValue<T>) {
            return sizeof(T);
        } else {
            return 1;
        }
    }

    template <typename Map>
    void DoMap(Map& value) {
        using Key = typename Map::key_type;
        using Mapped = typename Map::mapped_type;
        const size_t count = Count(value.size(), 1);
        if (IsReading()) {
            value.clear();
            for (size_t i = 0; i < count && Ok(); ++i) {
                Key key{};
                Mapped mapped{};
                Do(key);
                Do(mapped);
                value.emplace(std::move(key), std::move(mapped));
            }
            return;
        }
        for (auto& [key, mapped] : value) {
            Key key_copy = key;
            Do(key_copy);
            Do(mapped);
        }
    }

    Mode mode;
    size_t position{};
    std::vector<u8>* out{};
    std::span<const u8> in{};
    std::string error;
};

/// The bytes of a value's state. For tests, and for a check that state does not change.
template <typename T>
[[nodiscard]] std::vector<u8> ToBytes(T& value) {
    std::vector<u8> bytes;
    Serializer s = Serializer::Write(bytes);
    s.Do(value);
    return bytes;
}

} // namespace Common::SaveState
