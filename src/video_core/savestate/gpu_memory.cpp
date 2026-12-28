// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU memory side of a save state: the GPU and device maps, the fence work, the buffers.

#include <algorithm>
#include <functional>
#include <memory>
#include <map>
#include <utility>
#include <vector>

#include "common/scratch_buffer.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/device_memory_manager.h"
#include "core/hle/kernel/k_process.h"
#include "core/savestate/manager.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/gpu_trace/recorder.h"
#include "video_core/gpu_trace/state.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host1x/host1x.h"
#include "video_core/memory_manager.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "video_core/savestate/gpu_state.h"

namespace VideoCore::SaveState {

namespace {

using Common::SaveState::MapRun;
using VideoCommon::GpuSplit;
using VideoCommon::GpuTrace::StateAccess;

/// A tag bit that no table uses: it makes a run differ from every run of a save.
constexpr u64 MapAgainTag = u64{1} << 63;

/// The device table with the parts marked whose process addresses overlap `host_changed`.
std::vector<MapRun> MarkChangedBacking(std::span<const MapRun> device,
                                       std::span<const MapRun> host_changed) {
    std::vector<MapRun> marked;
    for (const MapRun& run : device) {
        // Cut the run where a changed range starts or ends. Its target is a process address.
        u64 at = run.target;
        const u64 end = run.target + run.size;
        while (at < end) {
            const auto next = std::ranges::upper_bound(
                host_changed, at, {}, [](const MapRun& range) { return range.address + range.size; });
            const bool inside = next != host_changed.end() && next->address <= at;
            u64 piece_end = end;
            if (next != host_changed.end()) {
                piece_end = (std::min)(end, inside ? next->address + next->size : next->address);
            }
            marked.push_back({.address = run.address + (at - run.target),
                              .size = piece_end - at,
                              .target = at,
                              .tag = run.tag | (inside ? MapAgainTag : 0)});
            at = piece_end;
        }
    }
    return marked;
}

/// A GPU address space maps whole pages, small or big ones (the tag's bit 32). A map call that
/// starts inside a big page gives that page a wrong device address. So the change is widened to
/// whole pages: each changed range grows to the page size of its run, all of it is unmapped,
/// and everything that the save had there is mapped again.
Common::SaveState::MapChange WholePages(const Common::SaveState::MapChange& change,
                                        std::span<const MapRun> saved, u64 page_size,
                                        u64 big_page_size) {
    std::vector<MapRun> ranges;
    const auto add = [&](const MapRun& run) {
        const u64 size = (run.tag >> 32) != 0 ? big_page_size : page_size;
        const u64 begin = run.address / size * size;
        const u64 end = (run.address + run.size + size - 1) / size * size;
        ranges.push_back({.address = begin, .size = end - begin});
    };
    std::ranges::for_each(change.unmap, add);
    std::ranges::for_each(change.map, add);
    std::ranges::sort(ranges, {}, &MapRun::address);
    Common::SaveState::MapChange whole;
    for (const MapRun& range : ranges) {
        if (!whole.unmap.empty() &&
            range.address <= whole.unmap.back().address + whole.unmap.back().size) {
            MapRun& last = whole.unmap.back();
            last.size = (std::max)(last.address + last.size, range.address + range.size) -
                        last.address;
        } else {
            whole.unmap.push_back(range);
        }
    }
    for (const MapRun& range : whole.unmap) {
        const u64 range_end = range.address + range.size;
        for (const MapRun& run : saved) {
            const u64 begin = (std::max)(run.address, range.address);
            const u64 end = (std::min)(run.address + run.size, range_end);
            if (begin >= end) {
                continue;
            }
            whole.map.push_back({.address = begin,
                                 .size = end - begin,
                                 .target = run.linear ? run.target + (begin - run.address) : 0,
                                 .tag = run.tag,
                                 .linear = run.linear});
        }
    }
    return whole;
}

} // Anonymous namespace

u32 AddressSpaceId(Core::System& system, const Tegra::MemoryManager& manager) {
    return static_cast<u32>(manager.GetID() - system.GPU().FirstAddressSpaceId());
}

namespace {

using Managers = std::map<u32, Tegra::MemoryManager*>;

Managers AddressSpaces(Core::System& system, std::span<Tegra::MemoryManager* const> open_spaces) {
    Managers spaces;
    for (auto* manager : open_spaces) {
        spaces.emplace(AddressSpaceId(system, *manager), manager);
    }
    for (const auto& channel : LiveChannels(system.GPU())) {
        spaces.emplace(AddressSpaceId(system, *channel->memory_manager), channel->memory_manager);
    }
    return spaces;
}

// NV shared ranges also use the process slot as a key. A load cannot renumber one table alone.
bool ApplicationOwns(Core::System& system, u64 tag) {
    return (tag >> 32) <= 1 && system.ApplicationProcess() &&
           system.Host1x().MemoryManager().RegisteredProcessAtStop(Core::Asid{tag & 0xffffffff}) ==
               &system.ApplicationMemory();
}

constexpr u64 DeviceLimit = u64{1} << Tegra::MaxwellDeviceTraits::device_virtual_bits;

bool Fits(u64 address, u64 size, u64 limit, u64 page_size) {
    return size && address < limit && size <= limit - address &&
           ((address | size) & (page_size - 1)) == 0;
}

bool ValidDeviceMaps(Core::System& system, std::span<const MapRun> maps) {
    u64 end{};
    for (const auto& run : maps) {
        if (!run.linear || run.address < end || !ApplicationOwns(system, run.tag) ||
            !Fits(run.address, run.size, DeviceLimit, Core::DEVICE_PAGESIZE)) {
            return false;
        }
        const auto& table = system.ApplicationProcess()->GetPageTable().GetImpl();
        if (!Fits(run.target, run.size, u64{1} << table.GetAddressSpaceBits(),
                  Core::DEVICE_PAGESIZE)) {
            return false;
        }
        end = run.address + run.size;
    }
    return true;
}

bool ValidGpuMaps(const VideoCommon::GpuTrace::AddressSpaceRecord& space,
                  std::span<const MapRun> maps) {
    u64 end{};
    for (const auto& run : maps) {
        const u64 page = u64{1} << (run.tag >> 32 ? space.big_page_bits : space.page_bits);
        const u32 kind = static_cast<u32>(run.tag);
        if (run.address < end || (run.tag >> 32) > 1 || kind > 0xff ||
            !Fits(run.address, run.size, u64{1} << space.address_space_bits, page) ||
            (run.linear ? !Fits(run.target, run.size, DeviceLimit, Core::DEVICE_PAGESIZE)
                        : run.target != 0 || kind != static_cast<u32>(Tegra::PTEKind::INVALID))) {
            return false;
        }
        end = run.address + run.size;
    }
    return true;
}

MapRun RunOf(const VideoCommon::GpuTrace::MapLog::Entry& entry) {
    return {.address = entry.gpu_address,
            .size = entry.end - entry.gpu_address,
            .target = entry.sparse ? 0 : entry.device_address,
            .tag = entry.kind | (u64{entry.big_pages} << 32),
            .linear = !entry.sparse};
}

bool ValidSpace(const VideoCommon::GpuTrace::AddressSpaceRecord& geometry,
                const MapTables::Space& space) {
    if (!ValidGpuMaps(geometry, space.maps) ||
        !ValidGpuMaps(geometry, space.big)) {
        return false;
    }
    for (size_t i = 0; i < space.kinds.size(); ++i) {
        const auto [at, kind] = space.kinds[i];
        if (kind > 0xff || at >= (u64{1} << geometry.address_space_bits) ||
            (i && at <= space.kinds[i - 1].first)) {
            return false;
        }
    }
    return std::ranges::all_of(space.maps, [](const MapRun& run) { return !(run.tag >> 32); }) &&
           std::ranges::all_of(space.big, [](const MapRun& run) { return (run.tag >> 32) == 1; });
}

void JoinPages(std::vector<MapRun>& runs) {
    size_t count{};
    for (const auto& run : runs) {
        if (count) {
            auto& last = runs[count - 1];
            if (last.address + last.size == run.address && last.tag == run.tag &&
                last.linear == run.linear && (!last.linear || last.target + last.size == run.target)) {
                last.size += run.size;
                continue;
            }
        }
        runs[count++] = run;
    }
    runs.resize(count);
}

MapTables ReadMaps(Core::System& system, const Managers& managers) {
    MapTables tables;
    for (const auto& record : system.Host1x().MemoryManager().Maps()) {
        tables.device.push_back({.address = record.address,
                                 .size = record.size,
                                 .target = record.virtual_address,
                                 .tag = record.asid | (u64{record.track} << 32)});
    }
    if (!ValidDeviceMaps(system, tables.device)) {
        throw Core::SaveState::Refusal{Core::SaveState::Refusal::Kind::Moment,
                                       "a GPU device map is outside the game's address space"};
    }
    for (const auto& [id, manager] : managers) {
        MapTables::Space space{.id = id, .kinds = StateAccess::PageKinds(*manager)};
        const auto geometry = StateAccess::AddressSpace(*manager);
        for (const auto& entry : StateAccess::Maps(*manager)) {
            if (entry.end > (u64{1} << geometry.address_space_bits) ||
                entry.gpu_address >= entry.end || !StateAccess::HasOtherPageSize(*manager, entry)) {
                (entry.big_pages ? space.big : space.maps).push_back(RunOf(entry));
                continue;
            }
            // The log holds the last writer only. A small map can split one big
            // page into two log entries or hide it entirely.
            if (!entry.big_pages) {
                space.maps.push_back(RunOf(entry));
            }
            const u64 stride = u64{1} << (entry.big_pages ? geometry.page_bits : geometry.big_page_bits);
            for (u64 at = entry.gpu_address & ~(stride - 1); at < entry.end; at += stride) {
                if (const auto big = StateAccess::PageAt(*manager, at, true, entry.kind)) {
                    if (space.big.empty() || space.big.back().address != big->gpu_address) {
                        space.big.push_back(RunOf(*big));
                    } else if (entry.big_pages) {
                        space.big.back() = RunOf(*big);
                    }
                }
                if (entry.big_pages) {
                    if (const auto small = StateAccess::PageAt(*manager, at, false, entry.kind)) {
                        space.maps.push_back(RunOf(*small));
                    }
                }
            }
        }
        JoinPages(space.maps);
        JoinPages(space.big);
        if (!ValidSpace(geometry, space)) {
            throw Core::SaveState::Refusal{Core::SaveState::Refusal::Kind::Moment,
                                           "a GPU mapping does not fit its page table"};
        }
        tables.spaces.push_back(std::move(space));
    }
    return tables;
}

} // Anonymous namespace

MapTables CurrentMaps(Core::System& system, std::span<Tegra::MemoryManager* const> open_spaces) {
    return ReadMaps(system, AddressSpaces(system, open_spaces));
}

MapRestore PlanMapRestore(Core::System& system, const MapTables& saved,
                          std::span<const MapRun> host_changed,
                          std::span<Tegra::MemoryManager* const> open_spaces) {
    MapRestore restore;
    const auto managers = AddressSpaces(system, open_spaces);
    const MapTables now = ReadMaps(system, managers);
    if (now.spaces.size() != saved.spaces.size()) {
        restore.refusal = "a GPU address space was made or destroyed since the save";
        return restore;
    }
    if (!ValidDeviceMaps(system, saved.device)) {
        restore.refusal = "a saved GPU device map is outside the game's address space";
        return restore;
    }
    restore.device = Common::SaveState::DiffMaps(MarkChangedBacking(now.device, host_changed),
                                                 saved.device);
    for (const MapTables::Space& space : now.spaces) {
        const auto old = std::ranges::find(saved.spaces, space.id, &MapTables::Space::id);
        if (old == saved.spaces.end()) {
            restore.refusal = "a GPU address space was made or destroyed since the save";
            return restore;
        }
        auto* const manager = managers.at(space.id);
        const auto geometry = StateAccess::AddressSpace(*manager);
        if (!ValidSpace(geometry, *old)) {
            restore.refusal = "a saved GPU mapping does not fit its page table";
            return restore;
        }
        const u64 big = u64{1} << geometry.big_page_bits;
        auto change = Common::SaveState::DiffMaps(space.maps, old->maps);
        if (!space.big.empty() || !old->big.empty()) {
            // Unmap clears both PTEs. Diff each page size separately, then
            // replay both tables in the affected big pages. The big reservations go first:
            // each drops the small pages under it.
            const auto diff = Common::SaveState::DiffMaps(space.big, old->big);
            change.unmap.insert(change.unmap.end(), diff.unmap.begin(), diff.unmap.end());
            change.map.insert(change.map.end(), diff.map.begin(), diff.map.end());
            auto layers = old->big;
            const auto mapped = std::ranges::stable_partition(layers, std::logical_not{},
                                                              &MapRun::linear);
            layers.insert(mapped.begin(), old->maps.begin(), old->maps.end());
            change = WholePages(change, layers, big, big);
        } else {
            change = WholePages(change, old->maps, u64{1} << geometry.page_bits, big);
        }
        restore.spaces.push_back({space.id, std::move(change), manager, old->kinds});
    }
    return restore;
}

RetiredCaches UnmapForRestore(Core::System& system, const MapRestore& restore) {
    RetiredCaches retired{};
    RunOnGpuBack([&] {
        auto& smmu = system.Host1x().MemoryManager();
        // Watches can survive even when the map diff is empty.
        GpuSplit::Get().LendRender([&] {
            auto* const rasterizer = system.GPU().Renderer().ReadRasterizer();
            retired.placeholders = rasterizer->DropGuestBuffers(false);
            retired.images = rasterizer->ReloadGuestImages();
            VideoCommon::GpuTrace::FinishRecording();
            smmu.ReleaseCachedPagesForLoad();
        });
        for (const MapRestore::Space& space : restore.spaces) {
            for (const MapRun& run : space.maps.unmap) {
                space.manager->Unmap(run.address, run.size);
            }
        }
        for (const MapRun& run : restore.device.unmap) {
            smmu.Unmap(run.address, run.size);
        }
        smmu.ClearKeptPages();
    });
    return retired;
}

void MapForRestore(Core::System& system, const MapRestore& restore) {
    RunOnGpuBack([&system, &restore] {
        auto& smmu = system.Host1x().MemoryManager();
        for (const MapRun& run : restore.device.map) {
            smmu.Map(run.address, run.target, run.size, Core::Asid{run.tag & 0xffffffff},
                     ((run.tag >> 32) & 1) != 0);
        }
        for (const MapRestore::Space& space : restore.spaces) {
            auto* const manager = space.manager;
            for (const MapRun& run : space.maps.map) {
                const bool big_pages = (run.tag >> 32) != 0;
                if (run.linear) {
                    manager->Map(run.address, run.target, run.size,
                                 static_cast<Tegra::PTEKind>(run.tag & 0xffffffff), big_pages);
                } else {
                    manager->MapSparse(run.address, run.size, big_pages);
                }
            }
            StateAccess::RestoreKinds(*manager, space.kinds);
        }
    });
}

VideoCore::ListPlaceholders DropBuffers(Core::System& system) {
    VideoCore::ListPlaceholders placeholders;
    RunOnGpuBack([&system, &placeholders] {
        if (auto* rasterizer = system.GPU().Renderer().ReadRasterizer(); rasterizer != nullptr) {
            placeholders = rasterizer->DropGuestBuffers(true);
        }
    });
    return placeholders;
}

bool RendererHasSaveStates(Core::System& system) {
    const auto* const rasterizer = system.GPU().Renderer().ReadRasterizer();
    return rasterizer != nullptr && rasterizer->HasSaveStates();
}

void InvalidateRestored(Core::System& system,
                        std::span<const Common::SaveState::MemoryRange> restored) {
    // The device addresses that show the restored memory, page by page, joined into runs.
    auto& smmu = system.Host1x().MemoryManager();
    const u8* const base = system.DeviceMemory().buffer.BackingBasePointer();
    std::vector<DAddr> pages;
    Common::ScratchBuffer<u32> scratch;
    for (const auto& range : restored) {
        for (u64 offset = 0; offset < range.size; offset += Core::DEVICE_PAGESIZE) {
            smmu.ApplyOpOnPointer(base + range.offset + offset, scratch, [&](DAddr address) {
                if (address >= Core::DEVICE_PAGESIZE) {
                    pages.push_back(address & ~DAddr{Core::DEVICE_PAGEMASK});
                }
            });
        }
    }
    std::ranges::sort(pages);
    std::vector<std::pair<DAddr, u64>> runs;
    for (const DAddr page : pages) {
        if (!runs.empty() && runs.back().first + runs.back().second >= page) {
            runs.back().second =
                (std::max)(runs.back().second, page + Core::DEVICE_PAGESIZE - runs.back().first);
        } else {
            runs.emplace_back(page, Core::DEVICE_PAGESIZE);
        }
    }
    RunOnGpuBack([&system, &runs] {
        auto* const rasterizer = system.GPU().Renderer().ReadRasterizer();
        if (rasterizer == nullptr) {
            return;
        }
        for (const auto& [address, size] : runs) {
            rasterizer->OnCacheInvalidation(address, size);
        }
    });
}

} // namespace VideoCore::SaveState
