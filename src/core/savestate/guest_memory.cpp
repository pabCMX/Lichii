// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

#include "common/cityhash.h"
#include "common/host_memory.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_memory_block.h"
#include "core/hle/kernel/k_memory_layout.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "core/savestate/guest_memory.h"

namespace Core::SaveState {

using Common::SaveState::LeftView;
using Common::SaveState::MapChange;
using Common::SaveState::MapRun;

nlohmann::json MemoryImageJson(const Common::SaveState::MemoryImageStats& stats, bool restore) {
    const auto mib = [](u64 bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); };
    const auto& times = stats.times;
    nlohmann::json json{
        {"mib", mib(stats.raw_bytes)},
        {"pages", stats.pages},
        {"zero_pages", stats.zero_pages},
        {"blocks", stats.blocks},
        {"ms", stats.ms},
        {"times",
         {{"pass_ms", times.pass_ms},
          {"work_hash_ms", times.work_hash_ms},
          {"work_zero_ms", times.work_zero_ms},
          {"work_zstd_ms", times.work_zstd_ms},
          {"work_file_ms", times.work_file_ms},
          {"work_copy_ms", times.work_copy_ms},
          {"page_faults", times.page_faults},
          {"threads", times.threads},
          {"file_writes", times.file_writes},
          {"unbuffered", times.unbuffered},
          {"index_ms", times.index_ms},
          {"commit_ms", times.commit_ms}}}};
    json["ram"]["start"]["available_mib"] = mib(stats.available_start_bytes);
    if (restore) {
        json.update({{"restored_blocks", stats.restored_blocks},
                     {"fetched_pages", stats.fetched_pages},
                     {"zeroed_pages", stats.zeroed_pages},
                     {"frames_read", stats.frames_read},
                     {"read_mib", mib(stats.read_bytes)}});
    } else {
        json.update({{"new_pages", stats.new_pages},
                     {"snapshot_blocks", stats.snapshot_blocks},
                     {"shared_pages", stats.shared_pages},
                     {"shared_in_save_pages", stats.shared_in_save_pages},
                     {"added_mib", mib(stats.added_bytes)},
                     {"store_mib", mib(stats.store_bytes)},
                     {"table_mib", mib(stats.table_bytes)},
                     {"index_mib", mib(stats.index_bytes)},
                     {"index_pages", stats.index_pages}});
    }
    return json;
}

std::vector<Common::SaveState::MemoryRange> GuestMemoryRanges(System& system) {
    const auto& buffer = system.DeviceMemory().buffer;
    const size_t granule = buffer.GranuleSize;
    std::vector<bool> used(buffer.NumGranules());
    for (size_t index = 0; index < used.size(); ++index) {
        used[index] = buffer.IsGranuleUsed(index);
    }
    // The kernel takes these regions directly, not through its page allocator.
    const auto& layout = system.Kernel().MemoryLayout();
    const auto mark = [&](const auto& extents) {
        if (extents.GetSize() == 0 || extents.GetAddress() < DramMemoryMap::Base) {
            return;
        }
        const size_t first = (extents.GetAddress() - DramMemoryMap::Base) / granule;
        const size_t last = (extents.GetEndAddress() - 1 - DramMemoryMap::Base) / granule;
        for (size_t index = first; index <= last && index < used.size(); ++index) {
            used[index] = true;
        }
    };
    // The kernel region holds the slab heaps of the kernel objects and the page table heap
    // region with the reference counts of page table pages. The memory blocks, block infos and
    // page table pages themselves are host memory of the dynamic page managers
    // (KDynamicPageManager::CaptureHostState).
    mark(layout.GetKernelRegionPhysicalExtents());
    mark(layout.GetKernelSlabRegionPhysicalExtents());
    mark(layout.GetKernelPageTableHeapRegionPhysicalExtents());
    mark(layout.GetKernelPoolManagementRegionPhysicalExtents());

    std::vector<Common::SaveState::MemoryRange> ranges;
    for (size_t index = 0; index < used.size();) {
        if (!used[index]) {
            ++index;
            continue;
        }
        size_t run_end = index;
        while (run_end < used.size() && used[run_end]) {
            ++run_end;
        }
        const u64 offset = index * granule;
        const u64 end = (std::min<u64>)(run_end * granule, buffer.BackingSize());
        ranges.push_back({offset, end - offset});
        index = run_end;
    }
    return ranges;
}

std::vector<MapBlock> MemoryMap(Kernel::KProcess& process) {
    auto& page_table = process.GetPageTable();
    const u64 start = GetInteger(page_table.GetAddressSpaceStart());
    const u64 end = start + page_table.GetAddressSpaceSize();
    std::vector<MapBlock> blocks;
    for (u64 address = start; address < end;) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page_info{};
        if (page_table.QueryInfo(&info, &page_info, address).IsError() || info.m_size == 0) {
            break;
        }
        if (static_cast<u32>(info.m_state) != 0) {
            blocks.push_back({.address = info.m_address,
                              .size = info.m_size,
                              .state = static_cast<u32>(info.m_state),
                              .permission = static_cast<u32>(info.m_permission),
                              .attribute = static_cast<u32>(info.m_attribute),
                              .ipc_lock_count = info.m_ipc_lock_count,
                              .device_use_count = info.m_device_use_count,
                              .executable = True(info.GetSvcMemoryInfo().permission &
                                                 Kernel::Svc::MemoryPermission::Execute)});
        }
        const u64 next = info.m_address + info.m_size;
        if (next <= address) {
            break;
        }
        address = next;
    }
    return blocks;
}

std::vector<MapRun> HostMap(System& system, Kernel::KProcess& process) {
    const auto& entries = process.GetPageTable().GetImpl().entries;
    const uintptr_t backing =
        reinterpret_cast<uintptr_t>(system.DeviceMemory().buffer.BackingBasePointer());
    std::vector<MapRun> runs;
    for (const MapBlock& block : MemoryMap(process)) {
        const auto permission = static_cast<Kernel::KMemoryPermission>(block.permission);
        const u64 tag = (True(permission & Kernel::KMemoryPermission::UserRead) ? HostMapRead : 0) |
                        (True(permission & Kernel::KMemoryPermission::UserWrite) ? HostMapWrite : 0) |
                        (block.executable ? HostMapExecute : 0);
        for (u64 address = block.address; address < block.address + block.size;
             address += Memory::LICHII_PAGESIZE) {
            // The entry holds the host address of the page less the page's own address.
            const uintptr_t pointer = entries[address >> Memory::LICHII_PAGEBITS].Pointer(true);
            if (pointer == 0) {
                continue;
            }
            const u64 target = pointer + address - backing;
            if (!runs.empty()) {
                MapRun& last = runs.back();
                if (last.address + last.size == address && last.target + last.size == target &&
                    last.tag == tag) {
                    last.size += Memory::LICHII_PAGESIZE;
                    continue;
                }
            }
            runs.push_back({.address = address,
                            .size = Memory::LICHII_PAGESIZE,
                            .target = target,
                            .tag = tag});
        }
    }
    return runs;
}

namespace {

/// Calls unmap(address, size) for the unmap runs of `change`. Runs that go on from each other
/// are one call: an unmap takes only the addresses, and on Windows each unmap of a part of a
/// view maps the rest of the view again.
template <typename Unmap>
void ForJoinedUnmapRuns(const MapChange& change, Unmap&& unmap) {
    u64 unmap_begin = 0;
    u64 unmap_size = 0;
    for (const MapRun& run : change.unmap) {
        if (unmap_size != 0 && unmap_begin + unmap_size == run.address) {
            unmap_size += run.size;
            continue;
        }
        if (unmap_size != 0) {
            unmap(unmap_begin, unmap_size);
        }
        unmap_begin = run.address;
        unmap_size = run.size;
    }
    if (unmap_size != 0) {
        unmap(unmap_begin, unmap_size);
    }
}

} // Anonymous namespace

void ApplyHostMap(System& system, Kernel::KProcess& process, const MapChange& change,
                  std::span<const MapRun> result, size_t* mapped) {
#ifdef _WIN32
    const Common::HostMemory::MappingRestore restoring{system.DeviceMemory().buffer};
#endif
    auto& memory = process.GetMemory();
    auto& table = process.GetPageTable().GetImpl();
    ForJoinedUnmapRuns(change, [&](u64 address, u64 size) {
        memory.UnmapRegion(table, Common::ProcessAddress{address}, size, false);
    });
    // Remove any views that could block the new mapping and log the first one.
    const auto& buffer = system.DeviceMemory().buffer;
    const std::vector<LeftView> left = Common::SaveState::ViewsInTheWay(
        change, Memory::LICHII_PAGESIZE,
        [&buffer](u64 address, u64 size) { return buffer.MappedViews(address, size); },
        [&table](u64 address) {
            return std::as_const(table).entries[address >> Memory::LICHII_PAGEBITS].Pointer(true) !=
                   0;
        });
    for (const LeftView& view : left) {
        memory.UnmapRegion(table, Common::ProcessAddress{view.address}, view.size, false);
    }
    if (!left.empty()) {
        LOG_WARNING(Core,
                    "Save state load: {} views of the host arena were in the way of a map, the "
                    "first at {:#x}, {:#x} bytes (unmap step covered it: {}, page table entry: {})",
                    left.size(), left.front().address, left.front().size, left.front().unmapped,
                    left.front().has_entry);
    }
    for (const MapRun& run : change.map) {
        Common::MemoryPermission permission{};
        if ((run.tag & HostMapRead) != 0) {
            permission |= Common::MemoryPermission::Read;
        }
        if ((run.tag & HostMapWrite) != 0) {
            permission |= Common::MemoryPermission::Write;
        }
#if defined(HAS_NCE) || defined(HAS_HYPERVISOR)
        if ((run.tag & HostMapExecute) != 0) {
            permission |= Common::MemoryPermission::Execute;
        }
#endif
        memory.MapMemoryRegion(table, Common::ProcessAddress{run.address}, run.size,
                               Common::PhysicalAddress{DramMemoryMap::Base + run.target},
                               permission, false);
        if (mapped) {
            ++*mapped;
        }
    }
    for (const auto& watch : process.GetWatchpoints()) {
        if (watch.type != Kernel::DebugWatchpointType::None) {
            const u64 mask = Memory::LICHII_PAGESIZE - 1;
            for (u64 page = GetInteger(watch.start_address) & ~mask;
                 page < GetInteger(watch.end_address); page += Memory::LICHII_PAGESIZE) {
                memory.MarkRegionDebug(Common::ProcessAddress{page}, Memory::LICHII_PAGESIZE, true);
            }
        }
    }
    if (change.unmap.empty() && left.empty()) {
        return;
    }
    // On Windows an unmap of a part of a fastmem view maps the rest of the view again with
    // write access (HostMemory, UnmapOnePlaceholder). A page there that the GPU caches watch
    // would lose its write trap, so every such page gets its protection again.
    u64 cached_begin = 0;
    u64 cached_size = 0;
    const auto protect = [&] {
        if (cached_size != 0) {
            memory.RasterizerMarkRegionCached(Common::ProcessAddress{cached_begin}, cached_size,
                                              true);
            cached_size = 0;
        }
    };
    for (const MapRun& run : result) {
        for (u64 address = run.address; address < run.address + run.size;
             address += Memory::LICHII_PAGESIZE) {
            if (table.entries[address >> Memory::LICHII_PAGEBITS].Type() !=
                Common::PageType::RasterizerCachedMemory) {
                protect();
                continue;
            }
            if (cached_size == 0) {
                cached_begin = address;
            }
            cached_size += Memory::LICHII_PAGESIZE;
        }
        protect();
    }
}

void RestoreHostTranslations(System& system, Kernel::KProcess& process,
                             std::span<const MapRun> changed,
                             std::span<const MapRun> removed) noexcept {
    auto& entries = process.GetPageTable().GetImpl().entries;
    const auto backing =
        reinterpret_cast<uintptr_t>(system.DeviceMemory().buffer.BackingBasePointer());
    for (const auto& run : changed) {
        entries.ZeroRegion(run.address >> Memory::LICHII_PAGEBITS,
                           (run.address + run.size) >> Memory::LICHII_PAGEBITS);
    }
    // Unmap clears entries without decommitting their storage.
    for (const auto& run : removed) {
        const auto pointer = backing + run.target - run.address;
        for (u64 address = run.address; address < run.address + run.size;
             address += Memory::LICHII_PAGESIZE) {
            entries.GetUnchecked(address >> Memory::LICHII_PAGEBITS)
                .Store(false, Common::PageType::Memory,
                       Common::PageTable::PageEntryData::INVALID_BLOCK_ID, pointer);
        }
    }
}

u64 CodeHash(Kernel::KProcess& process) {
    auto& memory = process.GetMemory();
    u64 hash = 0;
    for (const MapBlock& block : MemoryMap(process)) {
        if (!block.executable) {
            continue;
        }
        for (u64 offset = 0; offset < block.size; offset += 0x1000) {
            if (const u8* page = memory.GetPointerSilent(block.address + offset)) {
                hash = Common::CityHash64WithSeed(reinterpret_cast<const char*>(page), 0x1000,
                                                  hash ^ (block.address + offset));
            }
        }
    }
    return hash;
}

} // namespace Core::SaveState
