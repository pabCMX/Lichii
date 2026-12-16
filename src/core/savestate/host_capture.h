// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/savestate/plain_pack.h"

namespace Kernel {
class KEvent;
}

namespace Core::Timing {
struct EventType;
}

namespace Core::SaveState {

/// Host-side state that a save state keeps: the one list of what each subsystem holds on the
/// host. A subsystem gives its state to a capture.
///
///     void Thing::CaptureHostState(HostCapture& capture) {
///         capture.Object(m_counters);      // bytes of a plain object
///         capture.Buffer(m_table);         // contents of a vector that keeps its size
///         capture.Copy(m_registered);      // a container
///     }
///
/// The file writer and reader visit the same entries in the same order.

/// A container of pointers as plain values, for a visitor.
struct PointerList {
    std::function<std::vector<u64>()> get;
    std::function<void(std::span<const u64>)> set;
    /// An array or a list of an owner (PointerState): each place has its own meaning, and
    /// `set` takes as many words as `get` gave.
    bool by_place{};
    /// The stable slots of the service that closes these events on shutdown.
    std::span<Kernel::KEvent*> owned_events{};
};

/// A plain value encoded as bytes (common/savestate/plain_pack.h). `set` returns true if the
/// bytes encode a complete value.
struct PackedValue {
    std::function<std::vector<u8>()> get;
    std::function<bool(std::span<const u8>)> set;
    /// Would `set` take these bytes? It changes nothing. A reader asks it for every entry
    /// before it changes the machine.
    std::function<bool(std::span<const u8>)> fits;
    /// Acquire host resources at the load check. The returned step installs them at this entry.
    std::function<std::function<void()>(std::span<const u8>)> prepare{};
};

/// Takes the entries of a capture in the order of the calls.
class CaptureVisitor {
public:
    virtual ~CaptureVisitor() = default;
    /// `size` bytes at `data`. They can hold pointers.
    virtual void Raw(void* data, size_t size) = 0;
    /// A raw block in which every pointer is to guest memory, to the emulator's module or
    /// into a host block that has an anchor (HostCapture::ClosedBuffer). A visitor that does
    /// not tell the two apart takes it as a raw block.
    virtual void ClosedRaw(void* data, size_t size) {
        Raw(data, size);
    }
    /// A plain value that the capture took out of its place: `data` is a copy that the
    /// capture writes back after the call, so its address means nothing.
    virtual void Value(void* data, size_t size) = 0;
    /// A container whose elements are pointers.
    virtual void Pointers(const PointerList& list) = 0;
    /// A value that holds no pointer of the process, for example a table of numbers.
    virtual void Packed(const PackedValue& value) = 0;
    /// The schedule of a core timing event type that the owner of the list holds. The type is
    /// host state, so a file holds only when its events are due.
    virtual void Timer(const std::shared_ptr<Timing::EventType>& type) = 0;
    /// An entry that another process cannot read yet: a container of another kind, named by
    /// its type.
    virtual void NoFileForm(std::string_view what) = 0;
    /// What the next entry is: the type of its object or value. A file keeps it, and a
    /// reader refuses a file whose entry at a place has another name.
    virtual void Named(std::string_view) {}
    /// `size` bytes at `data` of the next raw block belong to the host process
    /// (HostCapture::HostMember).
    virtual void HostMember(void*, size_t) {}
};

namespace Detail {

/// The name of T as the compiler writes it. The build has no RTTI.
template <typename T>
constexpr std::string_view TypeName() {
#if defined(_MSC_VER) && !defined(__clang__)
    const std::string_view text = __FUNCSIG__;
    const auto begin = text.find("TypeName<") + 9;
    return text.substr(begin, text.rfind(">(") - begin);
#else
    const std::string_view text = __PRETTY_FUNCTION__;
    const auto begin = text.find("T = ") + 4;
    return text.substr(begin, text.find_first_of(";]", begin) - begin);
#endif
}

template <typename T>
concept PointerContainer = requires(T& value, const typename T::value_type* first) {
    requires std::is_pointer_v<typename T::value_type>;
    value.begin();
    value.end();
    T(first, first);
};

template <typename T>
inline constexpr bool IsPointerArray = false;
template <typename T, size_t N>
inline constexpr bool IsPointerArray<std::array<T*, N>> = true;

} // namespace Detail

class HostCapture {
public:
    using Undo = std::vector<std::function<void()>>;
    explicit HostCapture(CaptureVisitor& visitor_, Undo* undo_ = nullptr)
        : visitor{visitor_}, undo{undo_} {}
    HostCapture(const HostCapture&) = delete;
    HostCapture& operator=(const HostCapture&) = delete;

    /// `size` bytes at `data`.
    void Raw(void* data, size_t size) {
        visitor.Raw(data, size);
    }

    /// A member of the next raw block that belongs to the host process: a reference or a
    /// pointer to a host object that has no anchor, a container, a smart pointer, a lock of
    /// the host's own kind. A load from a file leaves its bytes as this machine has them.
    /// Call it before the Object, Buffer or Raw call of the block. Every other word of a raw
    /// block that looks like an address of the saving process and has no anchor is a number.
    /// KThread::ForEachHostMember marks these members in guest memory.
    void HostMember(void* data, size_t size) {
        visitor.HostMember(data, size);
    }
    template <typename T>
    void HostMember(T& member) {
        HostMember(std::addressof(member), sizeof(T));
    }

    /// The bytes of one object. Use it for an object whose members are plain data, pointers to
    /// things that stay, and locks that nobody holds at a stop point.
    template <typename T>
    void Object(T& object) {
        visitor.Named(Detail::TypeName<T>());
        Raw(std::addressof(object), sizeof(T));
    }

    /// The contents of a vector of plain values that never changes its size.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void Buffer(std::vector<T>& vector) {
        visitor.Named(Detail::TypeName<std::vector<T>>());
        Raw(vector.data(), vector.size() * sizeof(T));
    }

    /// The contents of a vector that never changes its size and in which every pointer is to
    /// guest memory, to the emulator's module or into a host block that has an anchor: a pool
    /// whose objects point at each other. Its other words are numbers. So a word that looks
    /// like some other address of the saving process is a number, and a load from a file takes
    /// the file's value for it. Buffer would keep this machine's own word there, which is
    /// wrong for a number, also when this machine has 0 at the place.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void ClosedBuffer(std::vector<T>& vector) {
        visitor.ClosedRaw(vector.data(), vector.size() * sizeof(T));
    }

    /// The contents of a vector of plain values that never changes its size and that holds no
    /// address: counts, bit maps. A load from a file puts the bytes back as they are.
    ///
    /// Buffer relocates words that look like pointers. A page heap bitmap can contain the
    /// same bit patterns as mapped addresses. PlainBuffer preserves every bit.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void PlainBuffer(std::vector<T>& vector) {
        Plain(vector.data(), vector.size() * sizeof(T));
    }

    /// `size` bytes at `data` with no address in them, as PlainBuffer. It can come after a raw
    /// block that covers the same bytes, for a part of that block that is numbers: at a load
    /// from a file it writes the file's bytes over what the raw block left there.
    void Plain(void* data, size_t size) {
        visitor.Value(data, size);
    }

    /// One object of plain numbers.
    template <typename T>
        requires std::is_trivially_copyable_v<T>
    void PlainObject(T& object) {
        Plain(std::addressof(object), sizeof(T));
    }

    /// Visit the values in order. The caller holds any locks that protect them.
    template <typename... T>
    void Copy(T&... values) {
        (Visit(values), ...);
    }

    template <size_t N>
    void OwnedEvents(std::array<Kernel::KEvent*, N>& events) {
        Visit(events, events);
    }

    /// A condition that must hold on both the saving and the loading machine.
    void Require(std::string_view name, bool available) {
        const auto fits = [available](std::span<const u8> bytes) {
            return available && bytes.empty();
        };
        visitor.Named(name);
        visitor.Packed({.get = [] { return std::vector<u8>{}; }, .set = fits, .fits = fits});
    }

    /// A host resource that must already match at the load check. Its owner supplies
    /// a stable identity made of plain values, with no process addresses or padding.
    template <Common::SaveState::Packable T>
    void RequireSame(std::string_view name, const T& identity) {
        Common::SaveState::Packer out;
        Pack(out, identity);
        const auto same = [&](std::span<const u8> bytes) {
            return std::ranges::equal(bytes, out.bytes);
        };
        visitor.Named(name);
        visitor.Packed({.get = [&] { return out.bytes; }, .set = same, .fits = same});
    }

    /// An atomic value.
    template <typename T>
    void Atomic(std::atomic<T>& value) {
        T copy = value.load();
        visitor.Named(Detail::TypeName<std::atomic<T>>());
        visitor.Value(std::addressof(copy), sizeof(T));
        value.store(copy);
    }

    /// State that its owner reads and sets as one value of plain data, for state that is no
    /// member of the right shape: the ranges of a range set, the blocks of an allocator.
    /// Both callbacks take the owner's lock. The caller must leave it unlocked.
    template <typename Get, typename Set>
        requires Common::SaveState::Packable<std::remove_cvref_t<std::invoke_result_t<Get&>>>
    void State(Get get, Set set, std::string_view name = {}) {
        using T = std::remove_cvref_t<std::invoke_result_t<Get&>>;
        visitor.Named(name.empty() ? Detail::TypeName<T>() : name);
        visitor.Packed({.get =
                            [&get] {
                                Common::SaveState::Packer out;
                                const T value = get();
                                Pack(out, value);
                                return std::move(out.bytes);
                            },
                        .set =
                            [&set](std::span<const u8> bytes) {
                                Common::SaveState::Unpacker in{bytes};
                                T read{};
                                if (!Unpack(in, read) || !in.Done()) {
                                    return false;
                                }
                                set(std::as_const(read));
                                return true;
                            },
                        .fits = Fits<T>});
    }

    /// State whose host resources must be ready before the machine changes. The returned
    /// step must own everything it needs after this visit.
    template <typename Get, typename Prepare>
    void PreparedState(Get get, Prepare prepare, std::string_view name = {}) {
        using T = std::remove_cvref_t<std::invoke_result_t<Get&>>;
        const auto read = [&](std::span<const u8> bytes) -> std::function<void()> {
            Common::SaveState::Unpacker in{bytes};
            T value{};
            if (!Unpack(in, value) || !in.Done()) {
                return {};
            }
            return prepare(std::move(value));
        };
        visitor.Named(name.empty() ? Detail::TypeName<T>() : name);
        visitor.Packed({.get = [&] {
                            Common::SaveState::Packer out;
                            Pack(out, get());
                            return std::move(out.bytes);
                        },
                        .set = [&](std::span<const u8> bytes) {
                            if (auto apply = read(bytes)) {
                                apply();
                                return true;
                            }
                            return false;
                        },
                        .fits = Fits<T>,
                        .prepare = read});
    }

    /// Pointers that their owner reads and sets as one list, place by place, as State does for
    /// plain data: pointers to kernel objects and into the kernel's own blocks. `set` gets as
    /// many words as `get` gave. `get` and `set` take the owner's lock themselves.
    template <typename Get, typename Set>
    void PointerState(Get get, Set set) {
        visitor.Pointers({.get = [&get] { return std::vector<u64>{get()}; },
                          .set = [&set](std::span<const u64> words) { set(words); },
                          .by_place = true});
    }

    /// The schedule of a core timing event type.
    void Timer(const std::shared_ptr<Timing::EventType>& type) {
        visitor.Timer(type);
    }

    /// Run a step at this point in the load.
    void OnLoad(std::function<void()> from_file) {
        // An entry with no bytes: the step runs where a reader comes to it.
        visitor.Named("a load step");
        visitor.Packed({.get = [] { return std::vector<u8>{}; },
                        .set =
                            [&from_file](std::span<const u8> bytes) {
                                if (!bytes.empty()) {
                                    return false;
                                }
                                from_file();
                                return true;
                            },
                        .fits = [](std::span<const u8> bytes) { return bytes.empty(); }});
    }

private:
    /// PackedValue::fits for a value of T.
    template <typename T>
    static bool Fits(std::span<const u8> bytes) {
        Common::SaveState::Unpacker in{bytes};
        // A value of numbers and containers of them: a walk that builds nothing.
        if constexpr (Common::SaveState::IsSkippable<T>) {
            return Common::SaveState::Skip<T>(in) && in.Done();
        } else {
            T read{};
            return Unpack(in, read) && in.Done();
        }
    }

    template <typename T>
    void Visit(T& value, std::span<Kernel::KEvent*> owned_events = {}) {
        visitor.Named(Detail::TypeName<T>());
        if constexpr (Detail::PointerContainer<T>) {
            if (undo) {
                // Keep the old registry until all kernel roots and host stacks are ready.
                auto previous = std::make_shared<T>(value);
                undo->emplace_back([&value, previous] { value = std::move(*previous); });
            }
            using Element = typename T::value_type;
            visitor.Pointers({.get =
                                  [&value] {
                                      std::vector<u64> words;
                                      for (const Element element : value) {
                                          words.push_back(reinterpret_cast<u64>(element));
                                      }
                                      return words;
                                  },
                              .set =
                                  [&value](std::span<const u64> words) {
                                      std::vector<Element> elements;
                                      for (const u64 word : words) {
                                          elements.push_back(reinterpret_cast<Element>(word));
                                      }
                                      value = T(elements.data(), elements.data() + elements.size());
                                  },
                              .by_place = false});
        } else if constexpr (Detail::IsPointerArray<T>) {
            // An array keeps its size: the visitor gives back as many words as it got.
            using Element = typename T::value_type;
            visitor.Pointers({.get =
                                  [&value] {
                                      std::vector<u64> words;
                                      for (const Element element : value) {
                                          words.push_back(reinterpret_cast<u64>(element));
                                      }
                                      return words;
                                  },
                              .set =
                                  [&value](std::span<const u64> words) {
                                      for (size_t index = 0;
                                           index < value.size() && index < words.size(); ++index) {
                                          value[index] = reinterpret_cast<Element>(words[index]);
                                      }
                                  },
                              .by_place = true,
                              .owned_events = owned_events});
        } else if constexpr (Common::SaveState::Packable<T>) {
            visitor.Packed({.get =
                                [&value] {
                                    Common::SaveState::Packer out;
                                    Pack(out, std::as_const(value));
                                    return std::move(out.bytes);
                                },
                            .set =
                                [&value](std::span<const u8> bytes) {
                                    Common::SaveState::Unpacker in{bytes};
                                    T read{};
                                    if (!Unpack(in, read) || !in.Done()) {
                                        return false;
                                    }
                                    value = std::move(read);
                                    return true;
                                },
                            .fits = Fits<T>});
        } else {
            visitor.NoFileForm(Detail::TypeName<T>());
        }
    }

    CaptureVisitor& visitor;
    Undo* undo;
};

} // namespace Core::SaveState
