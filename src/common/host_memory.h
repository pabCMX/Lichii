// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <stop_token>
#include <utility>
#include <vector>
#include "common/common_funcs.h"
#include "common/common_types.h"

namespace Common {

enum class MemoryPermission : u32 {
    Read = 1 << 0,
    Write = 1 << 1,
    ReadWrite = Read | Write,
    Execute = 1 << 2,
};
DECLARE_ENUM_FLAG_OPERATORS(MemoryPermission)

/**
 * A low level linear memory buffer, which supports multiple mappings
 * Its purpose is to rebuild a given sparse memory layout, including mirrors.
 */
class HostMemory {
public:
    explicit HostMemory(size_t backing_size_, size_t virtual_size_);
    ~HostMemory();

    /**
     * Copy constructors. They shall return a copy of the buffer without the mappings.
     * TODO: Implement them with COW if needed.
     */
    HostMemory(const HostMemory& other) = delete;
    HostMemory& operator=(const HostMemory& other) = delete;

    /**
     * Move constructors. They will move the buffer and the mappings to the new object.
     */
    HostMemory(HostMemory&& other) noexcept;
    HostMemory& operator=(HostMemory&& other) noexcept;

    void Map(size_t virtual_offset, size_t host_offset, size_t length, MemoryPermission perms,
             bool separate_heap);

    void Unmap(size_t virtual_offset, size_t length, bool separate_heap);

    void Protect(size_t virtual_offset, size_t length, MemoryPermission perms);

#ifdef HAS_NCE
    [[nodiscard]] bool EnableDirectMappedAddress();
    [[nodiscard]] bool IsDirectMapped() const noexcept {
        return direct_mapped;
    }
#endif
    void ResetVirtualMappings();

    /// Clears guest memory being handed out. Memory still zero since it was created (or since its
    /// last full clear) is skipped: clearing it only made the host give every page real memory.
    void ClearBackingRegion(size_t physical_offset, size_t length, u32 fill_value);

    /// Memory written once and read again rarely: its pages leave the working set (backing and,
    /// when given, its view at virtual_offset), so the OS compresses or pages them out first when
    /// it needs RAM. The contents stay; using the pages brings them back.
    void HintCold(size_t physical_offset, size_t length,
                  std::optional<size_t> virtual_offset) const;
    /// Windows: resident pages of guest memory (backing and its views) that hold only zeros leave
    /// the working set, like HintCold. Returns {resident bytes looked at, bytes trimmed}.
    std::pair<size_t, size_t> TrimZeroPages(std::stop_token stop = {}) const;

    /// A mapped range in the fastmem arena, relative to its base.
    struct MappedView {
        size_t address{};
        size_t size{};
    };
    /// What is mapped in [virtual_offset, virtual_offset + length), in address order, with one
    /// look-up. Empty on a host that keeps no record of its views (every host but Windows).
    [[nodiscard]] std::vector<MappedView> MappedViews(size_t virtual_offset, size_t length) const;

    /// Bytes ClearBackingRegion has filled with zeros (memset) since start.
    static u64 ZeroFilledBytes() noexcept;

    /// Bytes Map, Unmap and Protect have covered since start.
    static u64 MappedBytes() noexcept;

#ifdef _WIN32
    /// A stopped load can report a broken partial remap and keep the game suspended.
    /// Outside a load the caller cannot recover from losing a retained view.
    class MappingRestore {
    public:
        explicit MappingRestore(const HostMemory& arena);
        ~MappingRestore();
        MappingRestore(const MappingRestore&) = delete;
        MappingRestore& operator=(const MappingRestore&) = delete;

    private:
        const HostMemory* previous;
    };
#endif

    /// Pages the kernel hands out (cleared or not).
    void MarkUsed(size_t physical_offset, size_t length);

    /// Pages given back to the kernel: their contents are no longer known to be zero.
    void MarkDirty(size_t physical_offset, size_t length);

    /// A new kernel on this memory: everything a previous one used may hold data.
    void ForgetContents();

    /// The backing memory is tracked in granules of this size.
    static constexpr size_t GranuleSize = size_t{1} << 16;

    [[nodiscard]] size_t NumGranules() const noexcept {
        return num_granules;
    }

    /// True when the kernel handed out memory in this granule at least once. Memory in other
    /// granules was never used through the kernel's page allocator. A save state uses it to
    /// find the memory that can hold data.
    [[nodiscard]] bool IsGranuleUsed(size_t index) const noexcept {
        return (granules[index].load(std::memory_order_relaxed) & GranuleUsed) != 0;
    }

    [[nodiscard]] u8* BackingBasePointer() noexcept {
        return backing_base;
    }
    [[nodiscard]] const u8* BackingBasePointer() const noexcept {
        return backing_base;
    }

    [[nodiscard]] size_t BackingSize() const noexcept {
        return backing_size;
    }

    [[nodiscard]] u8* VirtualBasePointer() noexcept {
        return virtual_base;
    }
    [[nodiscard]] const u8* VirtualBasePointer() const noexcept {
        return virtual_base;
    }

    [[nodiscard]] size_t VirtualSize() const noexcept {
        return virtual_size;
    }

    bool IsInVirtualRange(void* address) const noexcept {
        return address >= virtual_base && address < virtual_base + virtual_size;
    }

private:
    void Swap(HostMemory& other) noexcept;

#ifdef HAS_NCE
    [[nodiscard]] bool NormalizeVirtualOffset(size_t& address, size_t length) const noexcept;
    bool direct_mapped{};
#endif

    friend class HostMemoryTestAccess;
    struct AllocationTestControl {
        size_t backing_size;
        size_t virtual_size;
        bool fail_fastmem;
        bool fail_fallback;
        size_t fastmem_attempts{};
        size_t fallback_attempts{};
    };
    static thread_local AllocationTestControl* allocation_test_control;

    size_t backing_size{};
    size_t virtual_size{};

#if !(defined(__OPENORBIS__) || defined(__managarm__))
    // Low level handler for the platform dependent memory routines
    class Impl;
    std::unique_ptr<Impl> impl;
#endif
    u8* backing_base{};
    u8* virtual_base{};
    size_t virtual_base_offset{};

    static constexpr size_t GranuleShift = 16; ///< 64 KiB of backing per state byte
    static constexpr u8 GranuleUsed = 1 << 0;   ///< Handed out at least once
    static constexpr u8 GranuleDirty = 1 << 1;  ///< May hold non-zero data
    std::unique_ptr<std::atomic<u8>[]> granules;
    size_t num_granules{};
    // Windows requires it for kernels whom lack proper support for some functions!
    bool fallback_buffer{false};
};

/// Bit k: page k of the `pages` (at most 64) 4 KiB pages at `address` is in the working set,
/// so that a read takes no page fault (Windows; Linux: in RAM, on a host of 4 KiB pages). No
/// value when the host cannot tell. A save state pass uses it on the backing memory.
[[nodiscard]] std::optional<u64> PagesInWorkingSet(const u8* address, size_t pages);

/// Takes page k at `address` out of the working set for each bit k of `pages` (Windows:
/// VirtualUnlock, as ZeroTrim does). The content stays, and a read brings the page back.
/// Returns the count of pages that it asked to leave. Does nothing on other hosts.
u64 LeaveWorkingSet(const u8* address, u64 pages);

} // namespace Common
