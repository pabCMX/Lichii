// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <bit>
#include <concepts>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Common::SaveState {

/// Plain data as bytes that another process of the same build can read: numbers, structs of
/// numbers, and the standard containers of them. It is the file form of the host state that
/// holds no pointer of the process (HostCapture gives such a value to CaptureVisitor::Packed).
///
/// A number or an enum is plain data by itself. A struct is plain data when its author says
/// so with a member:
///
///     struct Range {
///         static constexpr bool plain_data = true; // Common::SaveState::IsPlainData
///         u64 address;
///         u64 size;
///     };
///
/// Say it only for a struct whose bytes mean the same in another process: no pointer, no
/// member that owns memory. A struct with a container in it gets a pair of functions instead,
/// member by member, as friends in the struct:
///
///     friend void Pack(Common::SaveState::Packer& out, const Thing& thing);
///     friend bool Unpack(Common::SaveState::Unpacker& in, Thing& thing);
template <typename T>
concept MarkedPlainData = std::is_trivially_copyable_v<T> && requires { requires T::plain_data; };

template <typename T>
inline constexpr bool IsPlainData =
    std::is_arithmetic_v<T> || std::is_enum_v<T> || MarkedPlainData<T>;

/// An array of plain data is plain data.
template <typename T, size_t N>
inline constexpr bool IsPlainData<std::array<T, N>> = IsPlainData<T>;

class Packer {
public:
    void Bytes(const void* data, size_t size) {
        const u8* const begin = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), begin, begin + size);
    }
    void Count(u64 count) {
        Bytes(std::addressof(count), sizeof(count));
    }

    std::vector<u8> bytes;
};

/// Reads what a Packer wrote. A read past the end fails, and every read after it.
class Unpacker {
public:
    explicit Unpacker(std::span<const u8> bytes_) : bytes{bytes_} {}

    [[nodiscard]] bool Bytes(void* data, size_t size) {
        if (failed || size > bytes.size() - at) {
            failed = true;
            return false;
        }
        std::memcpy(data, bytes.data() + at, size);
        at += size;
        return true;
    }
    /// A count of elements that each take one byte or more: it cannot be larger than the
    /// bytes that are left. So a Pack of a struct must write one byte or more, and an array of
    /// no elements is not an element type.
    [[nodiscard]] bool Count(u64& count) {
        if (!Bytes(std::addressof(count), sizeof(count)) || count > bytes.size() - at) {
            failed = true;
            return false;
        }
        return true;
    }
    /// The next `size` bytes, or null when fewer are left.
    [[nodiscard]] const u8* Take(size_t size) {
        if (failed || size > bytes.size() - at) {
            failed = true;
            return nullptr;
        }
        const u8* const taken = bytes.data() + at;
        at += size;
        return taken;
    }
    /// Bytes that are not read yet.
    [[nodiscard]] size_t Left() const {
        return failed ? 0 : bytes.size() - at;
    }
    /// All bytes were read, and no read failed.
    [[nodiscard]] bool Done() const {
        return !failed && at == bytes.size();
    }

private:
    std::span<const u8> bytes;
    size_t at{};
    bool failed{};
};

/// A type that Pack and Unpack take. The functions are found through the Packer and Unpacker
/// arguments, so every overload of this file and every pair of a struct counts, in any order.
template <typename T>
concept Packable = requires(Packer& out, Unpacker& in, const T& from, T& to) {
    Pack(out, from);
    { Unpack(in, to) } -> std::same_as<bool>;
};

template <typename T>
    requires IsPlainData<T>
void Pack(Packer& out, const T& value) {
    out.Bytes(std::addressof(value), sizeof(T));
}

template <typename T>
    requires(IsPlainData<T> && !std::is_const_v<T>)
[[nodiscard]] bool Unpack(Unpacker& in, T& value) {
    return in.Bytes(std::addressof(value), sizeof(T));
}

template <typename A, typename B>
    requires Packable<A> && Packable<B>
void Pack(Packer& out, const std::pair<A, B>& value) {
    Pack(out, value.first);
    Pack(out, value.second);
}

template <typename A, typename B>
    requires Packable<A> && Packable<B>
[[nodiscard]] bool Unpack(Unpacker& in, std::pair<A, B>& value) {
    return Unpack(in, value.first) && Unpack(in, value.second);
}

template <typename T, size_t N>
    requires(!IsPlainData<std::array<T, N>> && Packable<T>)
void Pack(Packer& out, const std::array<T, N>& value) {
    for (const T& element : value) {
        Pack(out, element);
    }
}

template <typename T, size_t N>
    requires(!IsPlainData<std::array<T, N>> && Packable<T>)
[[nodiscard]] bool Unpack(Unpacker& in, std::array<T, N>& value) {
    for (T& element : value) {
        if (!Unpack(in, element)) {
            return false;
        }
    }
    return true;
}

namespace Detail {

/// The words of a std::vector<bool> as bytes, where the library shows them: libstdc++ and the
/// Microsoft library keep the bits in words of the host's order, the first element in the
/// lowest bit. Null for any other library, and the caller goes bit by bit. A Pack only reads
/// through the pointer.
template <typename Bits>
u8* BitStorage(Bits& bits) {
    if constexpr (std::endian::native != std::endian::little) {
        return nullptr;
    } else if constexpr (requires(Bits& b) { b.begin()._M_p; }) {
        return reinterpret_cast<u8*>(bits.begin()._M_p);
    } else if constexpr (requires(Bits& b) { b._Myvec.data(); }) {
        return reinterpret_cast<u8*>(bits._Myvec.data());
    } else {
        return nullptr;
    }
}

/// BitStorage holds for this library: a test pattern reads back from the storage as it was
/// set. Checked once in a process.
inline bool BitStorageWorks() {
    static const bool works = [] {
        std::vector<bool> bits(200);
        for (size_t index = 0; index < bits.size(); index += 3) {
            bits[index] = true;
        }
        const u8* const storage = BitStorage(bits);
        if (storage == nullptr) {
            return false;
        }
        for (size_t index = 0; index < bits.size(); ++index) {
            if (((storage[index / 8] >> (index % 8)) & 1) != (bits[index] ? 1 : 0)) {
                return false;
            }
        }
        return true;
    }();
    return works;
}

} // namespace Detail

/// The count, then the bits in words of 64 bits: element i is bit i % 8 of byte i / 8. The bits
/// after the last element are 0.
inline void Pack(Packer& out, const std::vector<bool>& value) {
    const size_t count = value.size();
    out.Count(count);
    const size_t at = out.bytes.size();
    out.bytes.resize(at + (count + 63) / 64 * 8);
    if (count == 0) {
        return;
    }
    u8* const bytes = out.bytes.data() + at;
    if (Detail::BitStorageWorks()) {
        std::memcpy(bytes, Detail::BitStorage(const_cast<std::vector<bool>&>(value)),
                    (count + 7) / 8);
        if (count % 8 != 0) {
            bytes[count / 8] &= static_cast<u8>((1U << (count % 8)) - 1);
        }
        return;
    }
    for (size_t index = 0; index < count; ++index) {
        if (value[index]) {
            bytes[index / 8] |= static_cast<u8>(1U << (index % 8));
        }
    }
}

/// A bit after the last element that is not 0 fails: the bytes are no value then.
[[nodiscard]] inline bool Unpack(Unpacker& in, std::vector<bool>& value) {
    u64 count = 0;
    if (!in.Bytes(std::addressof(count), sizeof(count))) {
        return false;
    }
    const u64 words = count / 64 + (count % 64 != 0 ? 1 : 0);
    if (words > in.Left() / 8) {
        return false;
    }
    const u8* const bytes = in.Take(words * 8);
    for (u64 index = count; index < words * 64; ++index) {
        if (((bytes[index / 8] >> (index % 8)) & 1) != 0) {
            return false;
        }
    }
    value.assign(count, false);
    if (count == 0) {
        return true;
    }
    if (Detail::BitStorageWorks()) {
        std::memcpy(Detail::BitStorage(value), bytes, (count + 7) / 8);
        return true;
    }
    for (u64 index = 0; index < count; ++index) {
        if (((bytes[index / 8] >> (index % 8)) & 1) != 0) {
            value[index] = true;
        }
    }
    return true;
}

template <typename T>
    requires Packable<T>
void Pack(Packer& out, const std::optional<T>& value) {
    const u8 has = value ? 1 : 0;
    out.Bytes(std::addressof(has), 1);
    if (value) {
        Pack(out, *value);
    }
}

template <typename T>
    requires Packable<T>
[[nodiscard]] bool Unpack(Unpacker& in, std::optional<T>& value) {
    u8 has = 0;
    if (!in.Bytes(std::addressof(has), 1)) {
        return false;
    }
    value.reset();
    return has == 0 || Unpack(in, value.emplace());
}

namespace Detail {

template <typename Container>
void PackElements(Packer& out, const Container& value) {
    // At least the bytes of the elements in memory: a guess that saves the copies of the
    // growth for the large values (the device memory's kept pages: 88 MB).
    out.bytes.reserve(out.bytes.size() + sizeof(u64) +
                      value.size() * sizeof(typename Container::value_type));
    out.Count(value.size());
    for (const auto& element : value) {
        Pack(out, element);
    }
}

/// `add` puts one read element into the container.
template <typename Element, typename Add>
bool UnpackElements(Unpacker& in, Add&& add) {
    u64 count = 0;
    if (!in.Count(count)) {
        return false;
    }
    for (u64 index = 0; index < count; ++index) {
        Element element{};
        if (!Unpack(in, element)) {
            return false;
        }
        add(std::move(element));
    }
    return true;
}

} // namespace Detail

/// A vector of plain data is its count and the bytes of its elements, as one copy.
template <typename T>
    requires Packable<T>
void Pack(Packer& out, const std::vector<T>& value) {
    if constexpr (IsPlainData<T>) {
        out.Count(value.size());
        out.Bytes(value.data(), value.size() * sizeof(T));
    } else {
        Detail::PackElements(out, value);
    }
}

template <typename T>
    requires Packable<T>
[[nodiscard]] bool Unpack(Unpacker& in, std::vector<T>& value) {
    value.clear();
    if constexpr (IsPlainData<T>) {
        u64 count = 0;
        if (!in.Count(count) || count > in.Left() / sizeof(T)) {
            return false;
        }
        if (count == 0) {
            return true;
        }
        value.resize(count);
        return in.Bytes(value.data(), count * sizeof(T));
    } else {
        return Detail::UnpackElements<T>(in,
                                         [&](T&& element) { value.push_back(std::move(element)); });
    }
}

template <typename T>
    requires Packable<T>
void Pack(Packer& out, const std::deque<T>& value) {
    Detail::PackElements(out, value);
}

template <typename T>
    requires Packable<T>
[[nodiscard]] bool Unpack(Unpacker& in, std::deque<T>& value) {
    value.clear();
    return Detail::UnpackElements<T>(in, [&](T&& element) { value.push_back(std::move(element)); });
}

template <typename T>
    requires Packable<T>
void Pack(Packer& out, const std::set<T>& value) {
    Detail::PackElements(out, value);
}

template <typename T>
    requires Packable<T>
[[nodiscard]] bool Unpack(Unpacker& in, std::set<T>& value) {
    value.clear();
    return Detail::UnpackElements<T>(in, [&](T&& element) { value.insert(std::move(element)); });
}

template <typename K, typename V>
    requires Packable<K> && Packable<V>
void Pack(Packer& out, const std::map<K, V>& value) {
    out.Count(value.size());
    for (const auto& [key, element] : value) {
        Pack(out, key);
        Pack(out, element);
    }
}

template <typename K, typename V>
    requires Packable<K> && Packable<V>
[[nodiscard]] bool Unpack(Unpacker& in, std::map<K, V>& value) {
    value.clear();
    return Detail::UnpackElements<std::pair<K, V>>(
        in, [&](std::pair<K, V>&& element) { value.insert(std::move(element)); });
}

/// The types that Skip walks: numbers, and pairs, arrays and vectors of them. A struct or an
/// enum can have its own Unpack, which can refuse bytes, so it is not one of them.
template <typename T>
inline constexpr bool IsSkippable = std::is_arithmetic_v<T>;
template <typename A, typename B>
inline constexpr bool IsSkippable<std::pair<A, B>> = IsSkippable<A> && IsSkippable<B>;
template <typename T, size_t N>
inline constexpr bool IsSkippable<std::array<T, N>> = IsSkippable<T>;
template <typename T>
inline constexpr bool IsSkippable<std::vector<T>> = !std::is_same_v<T, bool> && IsSkippable<T>;

/// Reads past a value of T as Unpack would, with the same checks, and keeps nothing: true
/// where Unpack of the same bytes is true.
template <typename T>
    requires IsSkippable<T>
[[nodiscard]] bool Skip(Unpacker& in) {
    if constexpr (std::is_arithmetic_v<T> ||
                  (IsPlainData<T> && requires { std::tuple_size<T>::value; })) {
        return in.Take(sizeof(T)) != nullptr;
    } else if constexpr (requires { typename T::first_type; typename T::second_type; }) {
        return Skip<typename T::first_type>(in) && Skip<typename T::second_type>(in);
    } else if constexpr (requires { std::tuple_size<T>::value; }) {
        for (size_t i = 0; i < std::tuple_size_v<T>; ++i) {
            if (!Skip<typename T::value_type>(in)) {
                return false;
            }
        }
        return true;
    } else {
        using Element = typename T::value_type;
        u64 count = 0;
        if constexpr (IsPlainData<Element>) {
            if (!in.Count(count) || count > in.Left() / sizeof(Element)) {
                return false;
            }
            return count == 0 || in.Take(count * sizeof(Element)) != nullptr;
        } else {
            if (!in.Count(count)) {
                return false;
            }
            for (u64 index = 0; index < count; ++index) {
                if (!Skip<Element>(in)) {
                    return false;
                }
            }
            return true;
        }
    }
}

} // namespace Common::SaveState
