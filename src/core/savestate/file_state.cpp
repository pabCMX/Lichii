// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <exception>
#include <fstream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/fs/fs_util.h"
#include "common/logging.h"
#include "common/savestate/map_diff.h"
#include "common/savestate/memory_image.h"
#include "common/scope_exit.h"
#include "core/arm/arm_interface.h"
#include "core/arm/exclusive_monitor.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/sm/sm.h"
#include "core/savestate/file_state.h"
#include "core/savestate/guest_memory.h"
#include "core/savestate/kernel_image.h"
#include "core/savestate/manager.h"
#include "core/savestate/service_capture.h"
#include "core/savestate/store_prefill.h"
#include "core/savestate/thread_rebuild.h"

namespace Core::SaveState {

namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

std::vector<Tegra::MemoryManager*> OpenGpuSpaces(System& system) {
    if (auto nvdrv = system.ServiceManager().GetService<Service::Nvidia::NVDRV>("nvdrv", false)) {
        return nvdrv->GetModule()->AddressSpacesAtStop();
    }
    return {};
}

double MsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// Stops the machine for a save or a load of the GPU state too. Logs the stop (LogStop) and
/// throws Refusal::Busy when it is not quiet. op: "save" or "load".
void RequireQuiet(const StopPoint& stop, const char* op, const std::filesystem::path& folder) {
    const StopReport& stopped = stop.Report();
    LogStop(op, "file", Common::FS::PathToUTF8String(folder.filename()), stopped);
    if (!stopped.stopped || !stopped.quiet) {
        throw Refusal{Refusal::Kind::Busy,
                      fmt::format("the machine did not reach a quiet stop: {}",
                                  fmt::join(stopped.problems, ", "))};
    }
}

/// The four files of one save are one generation, in a folder of their own. A save writes
/// its generation in "new" and then gives it the name "state" with one rename, so a state is
/// whole or not there. The generation before it has the name "old" for the moment between
/// the two renames: after a crash in that moment it is the state.
constexpr const char* StateName = "state";
constexpr const char* OldName = "old";
constexpr const char* NewName = "new";

StateFilePaths FilesOf(const std::filesystem::path& generation) {
    return {.kernel = generation / "kernel.lxstate",
            .memory = generation / "memory.bin",
            .gpu = generation / "gpu.lxstate",
            .gpu_maps = generation / "gpu-maps.json"};
}

/// The folder of the state that `folder` has, or of nothing.
std::filesystem::path Generation(const std::filesystem::path& folder) {
    std::error_code ec;
    if (std::filesystem::is_directory(folder / StateName, ec)) {
        return folder / StateName;
    }
    return folder / OldName;
}

/// The slab heaps of the kernel as ranges of the backing memory, at whole pages.
std::vector<Common::SaveState::MemoryRange> SlabHeapRanges(System& system) {
    constexpr u64 Page = 4096;
    const auto& buffer = system.DeviceMemory().buffer;
    const auto base = reinterpret_cast<uintptr_t>(buffer.BackingBasePointer());
    std::vector<Common::SaveState::MemoryRange> out;
    system.Kernel().ForEachSlabHeap([&](const Kernel::KernelCore::SlabHeapInfo& info) {
        const uintptr_t end = info.start + info.object_size * info.slot_count;
        if (info.start < base || end > base + buffer.BackingSize() || end <= info.start) {
            return;
        }
        const u64 first = (info.start - base) / Page * Page;
        const u64 last = (end - base + Page - 1) / Page * Page;
        out.push_back({first, last - first});
    });
    return out;
}

/// Where the time of a stop went (StopReport), and what made it try again.
json StopPartsJson(const StopReport& stop) {
    return {{"attempts", stop.attempts},
            {"suspend_ms", stop.suspend_ms},
            {"gate_ms", stop.gate_ms},
            {"rest_ms", stop.rest_ms},
            {"gpu_ms", stop.gpu_ms},
            {"pause_ms", stop.pause_ms},
            {"between_ms", stop.between_ms},
            {"finished_threads", stop.finished_threads},
            {"finish_ms", stop.finish_ms},
            {"gpu_wait_ms", stop.gpu_wait_ms},
            {"gpu_waits", stop.gpu_waits},
            {"gpu_waits_cleared", stop.gpu_waits_cleared},
            {"retry_problems", stop.retry_problems}};
}

/// Ended threads need no host stack. A successful load rebuilt every other thread.
json StopAtLoadJson(const StopReport& stop, const json& threads) {
    json out = StopPartsJson(stop);
    const json kept = threads.value("kept", json::object());
    u32 count = 0;
    for (const auto& [why, number] : kept.items()) {
        if (why != "ended") {
            count += number.get<u32>();
        }
    }
    out["kept_at_load"] = kept;
    out["kept_at_load_count"] = count;
    return out;
}

/// The host's side of the samples counter at the stop of a save or a load.
json SamplesCounterJson(const VideoCore::SamplesCounterState& state) {
    return {{"running", state.running},
            {"accumulating", state.accumulating},
            {"window_slots", state.window_slots},
            {"slots_in_use", state.slots_in_use},
            {"amend", state.amend},
            {"accumulation", state.accumulation},
            {"reports_waiting", state.reports_waiting},
            {"results_waiting", state.results_waiting}};
}

} // Anonymous namespace

StateFilePaths StateFilesIn(const std::filesystem::path& folder) {
    return FilesOf(Generation(folder));
}

bool HasStateFiles(const std::filesystem::path& folder) {
    if (folder.empty()) {
        return false;
    }
    const StateFilePaths files = StateFilesIn(folder);
    std::error_code ec;
    return std::filesystem::is_regular_file(files.kernel, ec) &&
           std::filesystem::is_regular_file(files.memory, ec) &&
           std::filesystem::is_regular_file(files.gpu, ec) &&
           std::filesystem::is_regular_file(files.gpu_maps, ec);
}

json MapTablesToJson(const VideoCore::SaveState::MapTables& tables) {
    const auto runs = [](const std::vector<Common::SaveState::MapRun>& list) {
        json out = json::array();
        for (const Common::SaveState::MapRun& run : list) {
            out.push_back(json::array({run.address, run.size, run.target, run.tag, run.linear}));
        }
        return out;
    };
    json spaces = json::array();
    for (const auto& space : tables.spaces) {
        spaces.push_back({{"id", space.id}, {"maps", runs(space.maps)},
                          {"big", runs(space.big)},
                          {"kinds", space.kinds}});
    }
    return {{"device", runs(tables.device)}, {"spaces", std::move(spaces)}};
}

VideoCore::SaveState::MapTables MapTablesFromJson(const json& value) {
    const auto runs = [](const json& list) {
        std::vector<Common::SaveState::MapRun> out;
        for (const json& item : list.get_ref<const json::array_t&>()) {
            out.push_back({.address = item.at(0).get<u64>(),
                           .size = item.at(1).get<u64>(),
                           .target = item.at(2).get<u64>(),
                           .tag = item.at(3).get<u64>(),
                           .linear = item.at(4).get<bool>()});
        }
        return out;
    };
    VideoCore::SaveState::MapTables tables;
    tables.device = runs(value.at("device"));
    for (const json& space : value.at("spaces").get_ref<const json::array_t&>()) {
        tables.spaces.push_back({space.at("id").get<u32>(), runs(space.at("maps")),
                                 runs(space.at("big")),
                                 space.at("kinds").get<std::vector<std::pair<u64, u32>>>()});
    }
    return tables;
}

json SaveStateFiles(System& system, const std::filesystem::path& folder,
                    const StopOptions& stop_options, Common::SaveState::Progress* progress) {
    const auto session = system.SaveStates().FileSession();
    const auto start = Clock::now();
    // The share of each part in the time of a first save: the stop, the GPU and the kernel up
    // to the memory pass, the pass, and the commit of the store after the stop.
    const auto progress_step = [progress](u32 end) {
        if (progress) {
            progress->Step(end);
        }
    };
    progress_step(10);
    const std::filesystem::path new_folder = folder / NewName;
    const StateFilePaths files = FilesOf(new_folder);
    std::error_code ec;
    const auto storage = [&](const std::string& what) {
        // The files of this save go. A state that the folder had stays.
        std::filesystem::remove_all(new_folder, ec);
        return Refusal{Refusal::Kind::Storage, what};
    };

    StopOptions options = stop_options;
    // The GPU state can be saved only at a quiet stop (StopOptions::gpu_boundary).
    options.gpu_boundary = true;
    options.saving = true;
    json report = json::object();
    // The first save of a slot ends the pre-fill of the store: from here on the store has the
    // pages of the game as it runs.
    report["prefill"] = system.SaveStates().Prefill().End("a save");
    // Guest memory goes to the store that all slots of the game share, next to the slot
    // folders. The new pages are written in the stop, and made safe after it.
    const std::filesystem::path store_root = folder.parent_path();
    Common::SaveState::PendingImage memory_image;
    Common::SaveState::MemoryImageStats stats;
    if (std::string error; !Common::SaveState::PrepareMemoryImage(store_root, memory_image, error)) {
        throw Refusal{Refusal::Kind::Storage, error};
    }
    // The staging folder is shared by all processes saving this slot.
    std::filesystem::remove_all(new_folder, ec);
    if (ec || !std::filesystem::create_directories(new_folder, ec)) {
        throw Refusal{Refusal::Kind::Storage, "cannot prepare the new state folder"};
    }
    // The end of the stop (after_stop_ms).
    Clock::time_point after_stop;
    {
        StopPoint stop{system, system.SaveStates().Gate(), options};
        RequireQuiet(stop, "save", folder);
        RequireNoRenderThread();
        RequireSaveStateRenderer(system);
        RequireNoHostOnlyState();
        // Where the time of a save goes, in ms: each step since the step before it.
        json steps = json::object();
        auto step_start = Clock::now();
        const auto step_done = [&](const char* name) {
            steps[name] = MsSince(step_start);
            step_start = Clock::now();
        };
        // What the fence thread still writes to guest memory belongs to the save.
        WaitFenceWork(system, stop);
        step_done("fences");

        std::string error;
        bool gpu_ok = false;
        VideoCore::ListPlaceholders placeholders;
        VideoCore::SamplesCounterState samples;
        VideoCore::GuestImageStats images;
        VideoCore::SaveState::ParkedSplits splits;
        VideoCore::SaveState::MapTables tables;
        // The parts of the GPU step, in ms: the hand-over to the GPU thread, then each call.
        json gpu_parts = json::object();
        auto part_start = Clock::now();
        const auto part_done = [&](const char* name) {
            gpu_parts[name] = MsSince(part_start);
            part_start = Clock::now();
        };
        stop.OnGpuThread([&] {
            part_done("to_gpu_thread");
            samples = VideoCore::SaveState::SamplesCounter(system);
            splits = VideoCore::SaveState::ParkedSplitsNow(system);
            part_done("counters");
            // The GPU's own copies of buffers and images go to guest memory, where the memory
            // image takes them.
            placeholders = VideoCore::SaveState::DropBuffers(system);
            part_done("drop_buffers");
            images = VideoCore::SaveState::FlushImages(system);
            part_done("flush_images");
            gpu_ok = VideoCore::SaveState::Save(system, files.gpu, error);
            part_done("gpu_file");
            tables = VideoCore::SaveState::CurrentMaps(system, OpenGpuSpaces(system));
            part_done("maps");
        });
        part_done("back");
        report["gpu_parts"] = std::move(gpu_parts);
        step_done("gpu_flush_and_save");
        if (images.kept_images != 0) {
            // Their contents stay only on the host GPU, so the file would not hold them.
            std::filesystem::remove_all(new_folder, ec);
            throw Refusal{Refusal::Kind::Moment, "some images cannot be read from the GPU yet"};
        }
        if (!gpu_ok) {
            throw storage(fmt::format("the GPU state was not saved: {}", error));
        }
        {
            std::ofstream file{files.gpu_maps, std::ios::binary | std::ios::trunc};
            file << MapTablesToJson(tables).dump();
            file.close();
            if (!file.good()) {
                throw storage("the file of the GPU map tables cannot be written");
            }
        }
        step_done("gpu_maps_file");
        // The memory pass runs on a thread of its own while the kernel image runs on this one
        // (the kernel keeps a thread object for each host thread that it sees, so the kernel
        // image stays on the save's thread). The pass writes only the store and its own
        // buffers, and a page that its read makes real, or that it gives back, keeps its
        // bytes. The kernel image writes guest memory only in the slab heaps: its walks take
        // the light locks of kernel objects (KLightLock writes its owner). So this thread
        // copies the blocks of the slab heaps before either starts, and the pass reads them
        // from that copy (BlockSnapshot): no read of the pass meets a write of the kernel
        // image. A load writes the slab heaps over that memory from the kernel image. The
        // GPU's writes to guest memory came before, in the GPU step.
        // The stop found no runnable caller. A wait can end after the
        // check. A suspended thread cannot wait again, so the count only grows in the stop: the
        // kernel image holds at least the count before it and at most the count after it.
        auto& kernel_core = system.Kernel();
        Kernel::KProcess& game_process = *kernel_core.ApplicationProcess();
        const u32 in_call_before_capture = StopPoint::ThreadsInCall(kernel_core, game_process);
        const auto ranges = GuestMemoryRanges(system);
        const Common::SaveState::BlockSnapshot snapshot{
            system.DeviceMemory().buffer.BackingBasePointer(), ranges, SlabHeapRanges(system)};
        step_done("memory_ranges");
        progress_step(85);
        json kernel;
        bool memory_ok = true;
        double kernel_ms = 0, memory_ms = 0;
        Common::SaveState::RunWithMemoryPass(
            [&] {
                const auto begun = Clock::now();
                try {
                    memory_ok = Common::SaveState::WriteMemoryImage(
                        store_root, system.DeviceMemory().buffer.BackingBasePointer(), ranges,
                        memory_image, stats, error, &snapshot, progress);
                } catch (const std::exception& e) {
                    // A failed pass, after a refusal of the kernel image if it has one.
                    memory_ok = false;
                    error = e.what();
                }
                memory_ms = MsSince(begun);
            },
            [&] {
                const auto begun = Clock::now();
                kernel = SaveKernelImageAtStop(system, files.kernel, stop.GuestTimeNs());
                kernel_ms = MsSince(begun);
            });
        // The wall time of both, then the time of each.
        step_done("kernel_with_pass");
        steps["kernel_image"] = kernel_ms;
        steps["memory_image"] = memory_ms;
        const u32 in_call_after_capture = StopPoint::ThreadsInCall(kernel_core, game_process);
        if (kernel.value("moment", false)) {
            // The files of this save go. A state that the folder had stays.
            std::filesystem::remove_all(new_folder, ec);
            throw Refusal{Refusal::Kind::Moment, kernel["error"].get<std::string>()};
        }
        if (kernel.contains("error")) {
            throw storage(fmt::format("the kernel image was not saved: {}",
                                      kernel["error"].get<std::string>()));
        }
        report["kernel"] = {{"step_ms", kernel["step_ms"]},
                            {"slab_bytes", kernel["slab_bytes"]},
                            {"raw_bytes", kernel["raw_bytes"]},
                            {"packed_bytes", kernel["packed_bytes"]},
                            {"raw_words_asked", kernel["raw_words_asked"]}};
        if (!memory_ok) {
            throw storage(fmt::format("guest memory was not saved: {}", error));
        }
        report["step_ms"] = std::move(steps);
        // 0 for a kernel whose bit maps of free pages are whole.
        report["page_bitmaps_wrong"] = system.Kernel().CountInconsistentPageBitmaps();
        // GPU-written list words that guest memory held placeholders of. The save landed them.
        report["owed_list_words"] = placeholders.owed_words;
        report["list_qmd_grids"] = placeholders.qmd_grids;
        report["samples_counter"] = SamplesCounterJson(samples);
        report["parked_methods"] = splits.parked_methods;
        report["split_method_end"] = splits.split_method_end;
        report["stop_ms"] = stop.Report().ms;
        report["stop"] = StopPartsJson(stop.Report());
        report["stop"]["in_call_before_capture"] = in_call_before_capture;
        report["stop"]["in_call_after_capture"] = in_call_after_capture;
    }
    // After the stop the game runs again, and the call goes on until the state is in place:
    // the report says how long, up to the report. That includes the deletion of the pre-fill's
    // tables (Prefill().Drop()); the cleanup of the store runs on a thread of its own.
    after_stop = Clock::now();
    // The game runs again. The new pages are made safe on the disk, then the slot table goes
    // to the new generation.
    progress_step(100);
    {
        std::string error;
        if (!Common::SaveState::CommitMemoryImage(memory_image, files.memory, stats, error)) {
            throw storage(fmt::format("guest memory was not saved: {}", error));
        }
    }
    report["memory"] = MemoryImageJson(stats, false);
    // What the state takes on the disk: for the player's message.
    u64 file_bytes = 0;
    for (const auto* file : {&files.kernel, &files.memory, &files.gpu, &files.gpu_maps}) {
        const auto size = std::filesystem::file_size(*file, ec);
        file_bytes += ec ? 0 : size;
    }
    report["files_mib"] = static_cast<double>(file_bytes) / (1024.0 * 1024.0);
    // CommitMemoryImage already flushed memory.bin and the staging directory.
    for (const auto* path : {&files.kernel, &files.gpu, &files.gpu_maps}) {
        if (!Common::SaveState::SyncStatePath(*path)) {
            throw storage(fmt::format("cannot sync {}", path->generic_string()));
        }
    }
#ifndef _WIN32
    if (!Common::SaveState::SyncStatePath(store_root)) {
        throw storage(fmt::format("cannot sync {}", store_root.generic_string()));
    }
#endif
    // The game runs again. The new generation takes the place of the state with one rename.
    // The state that the folder had keeps the name "old" until that is done.
    const std::filesystem::path state_folder = folder / StateName;
    const std::filesystem::path old_folder = folder / OldName;
    if (std::filesystem::is_directory(state_folder, ec)) {
        std::filesystem::remove_all(old_folder, ec);
        Common::SaveState::RenameStateFolder(state_folder, old_folder, ec);
        if (ec) {
            throw storage(fmt::format("the state before cannot be moved: {}", ec.message()));
        }
    }
    Common::SaveState::RenameStateFolder(new_folder, state_folder, ec);
    if (ec) {
        throw storage(fmt::format("the new state cannot be put in place: {}", ec.message()));
    }
#ifndef _WIN32
    if (!Common::SaveState::SyncStatePath(folder)) {
        throw Refusal{Refusal::Kind::Storage,
                      "the new state is in place but the slot directory could not be synced"};
    }
#endif
    std::filesystem::remove_all(old_folder, ec);
    // The store can take out what only the old generation used.
    memory_image.Settle();
    // The slot table is in place: the tables of the pre-fill go, and the cleanup that follows
    // keeps the pages that the save found in the store. A load or a refused save keeps them.
    system.SaveStates().Prefill().Drop();
    report["after_stop_ms"] = MsSince(after_stop);
    report["ms"] = MsSince(start);
    LOG_INFO(Core, "Save state save to {}: {}", folder.generic_string(), report.dump());
    if (progress) {
        progress->Done();
    }
    return report;
}

json LoadStateFiles(System& system, const std::filesystem::path& folder,
                    const StopOptions& stop_options, Common::SaveState::Progress* progress,
                    bool any_save_folder) {
    const auto session = system.SaveStates().FileSession();
    // The share of each part in the time of a load: the stop, the checks and the maps up to
    // the memory image, its restore, and the GPU and threads after it.
    const auto progress_step = [progress](u32 end) {
        if (progress) {
            progress->Step(end);
        }
    };
    progress_step(10);
    const auto start = Clock::now();
    StopOptions options = stop_options;
    // The GPU state can be loaded only at a quiet stop (StopOptions::gpu_boundary).
    options.gpu_boundary = true;
    // A load of a slot ends the pre-fill of the store, as a save does.
    json prefill = system.SaveStates().Prefill().End("a load", true);
    SCOPE_EXIT {
        system.SaveStates().Prefill().Resume();
    };
    // The store's lock comes before the stop, as in a save.
    const StateFilePaths files = StateFilesIn(folder);
    Common::SaveState::MemoryStoreLock store_lock{files.memory};
    if (!store_lock.Usable() || StateFilesIn(folder).memory != files.memory ||
        !HasStateFiles(folder)) {
        throw Refusal{Refusal::Kind::Storage, "the state is incomplete or its store is busy"};
    }
    std::string read_error;
    if (!store_lock.ReadRanges(system.DeviceMemory().buffer.BackingSize(), read_error)) {
        throw Refusal{Refusal::Kind::Storage, read_error};
    }
    // Check the build before stopping. The remaining checks and the restore reuse this image.
    const auto read_start = Clock::now();
    const auto kernel_file = ReadKernelImage(files.kernel, read_error);
    const double kernel_read_ms = MsSince(read_start);
    if (!kernel_file) {
        throw Refusal{Refusal::Kind::Storage, read_error};
    }
    if (const auto error = kernel_file->CheckIdentity(system); !error.empty()) {
        throw Refusal{Refusal::Kind::Changed, error};
    }
    StopPoint stop{system, system.SaveStates().Gate(), options};
    RequireQuiet(stop, "load", folder);
    RequireNoRenderThread();
    RequireSaveStateRenderer(system);
    // Where the time of a load goes, in ms: each step since the step before it.
    json steps = json::object();
    auto step_start = Clock::now();
    const auto step_done = [&](const char* name) {
        steps[name] = MsSince(step_start);
        step_start = Clock::now();
    };
    // The fence thread is outside the stop. Its pending work signals kernel events and writes
    // guest memory, so it must be done before the kernel changes.
    WaitFenceWork(system, stop);

    Kernel::KProcess& game = *system.Kernel().ApplicationProcess();
    // This machine's own host map can only be listed before the load.
    const std::vector<Common::SaveState::MapRun> own_host_map = HostMap(system, game);

    // First everything that can refuse. Nothing is changed, and the stop ends as any stop does.
    VideoCore::SaveState::MapTables tables;
    try {
        std::ifstream file{files.gpu_maps, std::ios::binary};
        tables = MapTablesFromJson(json::parse(file));
    } catch (const std::exception& e) {
        throw Refusal{Refusal::Kind::Storage,
                      fmt::format("the file of the GPU map tables cannot be read: {}", e.what())};
    }
    step_done("fences_and_own_map");
    steps["kernel_read"] = kernel_read_ms;
    PreparedHostState prepared;
    const json checked =
        LoadKernelImageAtStop(system, *kernel_file, stop.GuestTimeNs(), &store_lock, true,
                              nullptr, {}, &prepared);
    step_done("check");
    if (checked.contains("error")) {
        LOG_WARNING(Core, "Save state load from {}: the state does not fit: {}",
                    folder.generic_string(), checked.dump());
        throw Refusal{Refusal::Kind::Changed, checked["error"].get<std::string>()};
    }
    // The JIT holds translations of the code that is in memory now. The hash covers the
    // content and the address of every executable page, so an equal hash after the load means
    // the same code at the same places, also when the state is of another boot.
    const u64 code_before = CodeHash(game);
    step_done("code_before");
    // The parts of the steps "plan_and_gpu_unmap" and "gpu_load", in ms.
    json part_ms = json::object();
    auto part_start = Clock::now();
    const auto part_done = [&part_ms, &part_start](const char* name) {
        part_ms[name] = MsSince(part_start);
        part_start = Clock::now();
    };
    const json file_host_map = ReadKernelImageHostMap(*kernel_file);
    if (file_host_map.is_object()) {
        throw Refusal{Refusal::Kind::Storage,
                      file_host_map.value("error", std::string{"the state has no host map"})};
    }
    auto host_map = PlanHostMapRestore(system, own_host_map, file_host_map);
    if (!host_map) {
        throw Refusal{Refusal::Kind::Changed, "the host map of the state is not usable"};
    }
    part_done("host_map_plan");
    VideoCore::SaveState::MapRestore map_restore;
    std::string gpu_refusal;
    std::shared_ptr<VideoCore::SaveState::GpuSnapshot> gpu_snapshot;
    stop.OnGpuThread([&] {
        map_restore = VideoCore::SaveState::PlanMapRestore(system, tables, host_map->changed,
                                                           OpenGpuSpaces(system));
        gpu_refusal = VideoCore::SaveState::CheckLoad(system, files.gpu, &gpu_snapshot);
    });
    part_done("gpu_plan");
    if (!map_restore.refusal.empty()) {
        throw Refusal{Refusal::Kind::Changed, map_restore.refusal};
    }
    if (!gpu_refusal.empty()) {
        throw Refusal{Refusal::Kind::Changed, gpu_refusal};
    }
    if (!any_save_folder &&
        !std::ranges::includes(
            OpenSaveFolders(system),
            kernel_file->layout.at("save_folders").get<std::set<std::string>>())) {
        throw Refusal{Refusal::Kind::SaveFolder, "the state uses another save folder"};
    }
    EndHostOnlyStateForLoad();
    try {
        // From here on the machine changes. A step that fails leaves a game that cannot run:
        // its threads stay suspended. A later load of a whole state lets it run again.
        auto damage = SCOPE_GUARD {
            stop.KeepGameSuspended();
            LOG_CRITICAL(Core,
                         "Save state load from {}: the load failed part way. The game's state is "
                         "damaged, so the game stays stopped.",
                         folder.generic_string());
        };
        VideoCore::SaveState::RetiredCaches retired;
        // The samples counter as the load finds it: the count of the time before the load.
        VideoCore::SamplesCounterState samples;
        VideoCore::SaveState::ParkedSplits splits;
        stop.OnGpuThread([&] {
            samples = VideoCore::SaveState::SamplesCounter(system);
            splits = VideoCore::SaveState::ParkedSplitsNow(system);
            VideoCore::SaveState::DropWaits(system);
            part_start = Clock::now();
            retired = VideoCore::SaveState::UnmapForRestore(system, map_restore);
            part_done("gpu_unmap");
        });
        step_done("plan_and_gpu_unmap");
        progress_step(90);
        json threads;
        const auto rebuild = [&](const json& lists) {
            const auto map_start = Clock::now();
            CommitHostMap(system, *host_map, [&] {
                const auto map_time = Clock::now() - map_start;
                step_start += map_time;
                steps["host_map"] = std::chrono::duration<double, std::milli>(map_time).count();
                threads = RebuildThreadsAfterLoad(system, lists);
                if (threads.contains("problems")) {
                    throw std::runtime_error(threads.at("problems").dump());
                }
            });
        };
        json loaded = LoadKernelImageAtStop(system, *kernel_file, stop.GuestTimeNs(), &store_lock,
                                            false, progress, rebuild, &prepared);
        progress_step(100);
        step_done("kernel_and_memory");
        if (loaded.contains("error")) {
            throw std::runtime_error(loaded["error"].get<std::string>());
        }
        system.SaveStates().Gate().RelinkHeldAfterLoad();
        // The code as the game runs it from now on: the file's memory through the file's map.
        const bool code_changed = CodeHash(game) != code_before;
        step_done("code_after");
        std::string error;
        bool gpu_ok = false;
        stop.OnGpuThread([&] {
            part_start = Clock::now();
            VideoCore::SaveState::MapForRestore(system, map_restore);
            part_done("gpu_map");
            gpu_ok = VideoCore::SaveState::Load(system, *gpu_snapshot, error);
            part_done("gpu_state");
            // Invalidate cached data for the restored ranges before restoring native order marks.
            VideoCore::SaveState::InvalidateRestored(system, GuestMemoryRanges(system));
            part_done("gpu_invalidate");
            VideoCore::SaveState::RestoreNativeOrder(system);
            part_done("gpu_native_order");
        });
        if (!gpu_ok) {
            throw std::runtime_error(error);
        }
        step_done("gpu_load");
        // Guest time goes on from the stop of the save. A machine that was paused before this
        // stop keeps its own pause of the clock, so its offset is set here.
        const s64 saved_time = loaded["timers"]["guest_time_ns"].get<s64>();
        if (stop.OwnsGuestTime()) {
            stop.SetGuestTimeNs(saved_time);
        } else {
            auto& timing = system.CoreTiming();
            timing.SetGuestTimeOffset(timing.GetGuestTimeOffset() +
                                      std::chrono::nanoseconds{stop.GuestTimeNs() - saved_time});
        }
        // No exclusive access is in progress. The JIT caches go only when the code changed: after
        // a clear the game runs slowly for seconds while the JIT translates its code again.
        for (size_t core = 0; core < Core::Hardware::NUM_CPU_CORES; ++core) {
            game.GetExclusiveMonitor().ClearExclusive(core);
            if (code_changed) {
                if (auto* interface = game.GetArmInterface(core); interface != nullptr) {
                    interface->ClearInstructionCache();
                }
            }
        }
        json report{
            {"ms", MsSince(start)},
            {"stop_ms", stop.Report().ms},
            {"stop", StopAtLoadJson(stop.Report(), threads)},
            {"step_ms", steps},
            {"gpu_part_ms", part_ms},
            // Where the time of the kernel image went: its read, its check, its load.
            {"kernel_step_ms",
             {{"read", kernel_file->step_ms},
              {"check", checked.value("step_ms", json::object())},
              {"load", loaded["step_ms"]}}},
            {"memory", loaded["guest_memory"]},
            {"jit_cleared", code_changed},
            {"code_changed", code_changed},
            {"page_bitmaps_wrong", system.Kernel().CountInconsistentPageBitmaps()},
            // GPU-written list words of the time before the load. The load dropped them.
            {"owed_list_words", retired.placeholders.owed_words},
            {"list_qmd_grids", retired.placeholders.qmd_grids},
            {"samples_counter", SamplesCounterJson(samples)},
            {"parked_methods", splits.parked_methods},
            {"split_method_end", splits.split_method_end},
            {"prefill", std::move(prefill)},
            // Words of raw blocks that the saving process marked as host pointers and that no
            // anchor gave a value for: those in a member that the capture named as the host's,
            // those outside such a member that kept this machine's own value, and those that
            // are numbers and took the file's value.
            {"host_member_words", loaded["list"]["host_words_in_host_members"]},
            {"host_words_kept", loaded["list"]["host_words_kept_from_this_machine"]},
            {"numbers_like_addresses", loaded["list"]["numbers_with_the_value_of_an_address"]},
            {"threads_at_another_slot", loaded["threads_at_another_slot_than_in_the_file"]},
            {"events_at_another_slot", loaded["events_at_another_slot_than_in_the_file"]},
            {"events_only_in_the_file", loaded["events_only_in_the_file_that_a_host_object_names"]},
            {"events_only_in_this_machine",
             loaded["events_only_in_this_machine_that_a_host_object_names"]}};
        LOG_INFO(Core, "Save state load from {}: {}", folder.generic_string(), report.dump());
        if (progress) {
            progress->Done();
        }
        damage.Cancel();
        return report;
    } catch (const std::exception& e) {
        throw std::runtime_error{
            fmt::format("the load failed part way and the game stays stopped: {}", e.what())};
    }
}

} // namespace Core::SaveState
