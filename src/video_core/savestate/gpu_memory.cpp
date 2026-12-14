// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU memory side of a save state: the GPU and device maps, the fence work, the buffers.

#include <algorithm>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "common/scratch_buffer.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/device_memory_manager.h"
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

Tegra::MemoryManager* AddressSpace(Core::System& system, u32 id) {
    for (const auto& channel : LiveChannels(system.GPU())) {
        if (AddressSpaceId(system, *channel->memory_manager) == id) {
            return channel->memory_manager;
        }
    }
    return nullptr;
}

} // Anonymous namespace

MapTables CurrentMaps(Core::System& system) {
    MapTables tables;
    for (const auto& record : system.Host1x().MemoryManager().Maps()) {
        tables.device.push_back({.address = record.address,
                                 .size = record.size,
                                 .target = record.virtual_address,
                                 .tag = record.asid | (u64{record.track} << 32)});
    }
    std::set<u32> seen;
    for (const auto& channel : LiveChannels(system.GPU())) {
        const u32 id = AddressSpaceId(system, *channel->memory_manager);
        if (!seen.insert(id).second) {
            continue;
        }
        MapTables::Space space{.id = id};
        for (const auto& entry : StateAccess::Maps(*channel->memory_manager)) {
            space.maps.push_back({.address = entry.gpu_address,
                                  .size = entry.end - entry.gpu_address,
                                  .target = entry.sparse ? 0 : entry.device_address,
                                  .tag = entry.kind | (u64{entry.big_pages} << 32),
                                  .linear = !entry.sparse});
        }
        tables.spaces.push_back(std::move(space));
    }
    return tables;
}

MapRestore PlanMapRestore(Core::System& system, const MapTables& saved,
                          std::span<const MapRun> host_changed) {
    MapRestore restore;
    const MapTables now = CurrentMaps(system);
    if (now.spaces.size() != saved.spaces.size()) {
        restore.refusal = "a GPU address space was made or destroyed since the save";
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
        Tegra::MemoryManager* const manager = AddressSpace(system, space.id);
        const auto geometry = StateAccess::AddressSpace(*manager);
        restore.spaces.push_back(
            {space.id, WholePages(Common::SaveState::DiffMaps(space.maps, old->maps), old->maps,
                                  u64{1} << geometry.page_bits, u64{1} << geometry.big_page_bits)});
    }
    return restore;
}

RetiredCaches UnmapForRestore(Core::System& system, const MapRestore& restore) {
    RetiredCaches retired{};
    GpuSplit::Get().Run([&] {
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
            if (Tegra::MemoryManager* const manager = AddressSpace(system, space.id)) {
                for (const MapRun& run : space.maps.unmap) {
                    manager->Unmap(run.address, run.size);
                }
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
    GpuSplit::Get().Run([&system, &restore] {
        auto& smmu = system.Host1x().MemoryManager();
        for (const MapRun& run : restore.device.map) {
            smmu.Map(run.address, run.target, run.size, Core::Asid{run.tag & 0xffffffff},
                     ((run.tag >> 32) & 1) != 0);
        }
        for (const MapRestore::Space& space : restore.spaces) {
            Tegra::MemoryManager* const manager = AddressSpace(system, space.id);
            if (manager == nullptr) {
                continue;
            }
            for (const MapRun& run : space.maps.map) {
                const bool big_pages = (run.tag >> 32) != 0;
                if (run.linear) {
                    manager->Map(run.address, run.target, run.size,
                                 static_cast<Tegra::PTEKind>(run.tag & 0xffffffff), big_pages);
                } else {
                    manager->MapSparse(run.address, run.size, big_pages);
                }
            }
        }
    });
}

VideoCore::ListPlaceholders DropBuffers(Core::System& system) {
    VideoCore::ListPlaceholders placeholders;
    GpuSplit::Get().Run([&system, &placeholders] {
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
    GpuSplit::Get().Run([&system, &runs] {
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
