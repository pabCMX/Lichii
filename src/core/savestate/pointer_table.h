// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <utility>
#include <vector>

#include "common/savestate/pointer_table.h"
#include "core/hle/kernel/kernel.h"

namespace Core {
class System;
}

namespace Core::SaveState {

/// One slab heap at a stop: where it is, which slots are free, and what the words of its live
/// objects are.
struct HeapScan {
    Kernel::KernelCore::SlabHeapInfo info;
    std::vector<bool> free; ///< By slot
    bool list_ok{};         ///< The free list was whole
    u32 live{};
    std::vector<Common::SaveState::FieldTally> fields; ///< By word of an object
};

/// The slab heaps that have slots, and the address ranges of the process.
struct KernelScan {
    Common::SaveState::GuestRanges ranges;
    u64 exe_base{};
    u64 exe_size{};
    std::vector<HeapScan> heaps;
};

/// Reads the slab heaps. The machine must be stopped, or have no running thread.
[[nodiscard]] KernelScan ScanKernelObjects(System& system);

/// The host objects and blocks that kernel objects point at and that every boot has, with a
/// name for each: the kernel, the system, the device memory and the kernel's two system
/// resources with their block info managers, then each block of host memory
/// that the kernel gives to a host capture (KernelCore::CaptureHostState, with the blocks of
/// each process). The order is the same in every boot of one build. The machine must be
/// stopped.
struct NamedAnchors {
    std::vector<std::string> names;
    std::vector<Common::SaveState::HostAnchor> anchors;
};
[[nodiscard]] NamedAnchors HostAnchorsAtStop(System& system,
                                             const Common::SaveState::GuestRanges& ranges);

/// For each 8-byte word of `size` bytes at `data`: is it a pointer that only this process can
/// use, to memory outside guest memory and outside the emulator's module. `asked` gets the
/// count of words whose value alone did not decide, so the memory map of the process did.
[[nodiscard]] std::vector<bool> HostPointerWords(const KernelScan& scan, const u8* data,
                                                 size_t size, u64* asked = nullptr);

/// The fields, as (index in scan.heaps, word), that hold a pointer into the second mapping of
/// guest memory. A list by hand: that range is 512 GiB wide, and the data cannot tell a
/// pointer into it from two 32-bit numbers side by side. Now: the base of the mapping in the
/// game's page table.
[[nodiscard]] std::vector<std::pair<size_t, size_t>> ArenaPointerFields(System& system,
                                                                        const KernelScan& scan);

} // namespace Core::SaveState
