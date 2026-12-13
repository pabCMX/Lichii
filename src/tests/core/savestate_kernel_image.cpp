// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/savestate/memory_image.h"
#include "common/savestate/state_file.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/k_auto_object_container.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_memory_layout.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_thread_queue.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/savestate/guest_memory.h"
#include "core/savestate/kernel_image.h"
#include "core/savestate/pointer_table.h"
#include "tests/common/temp_file.h"
#include "tests/core/savestate_census.h"
#include "tests/core/system_test_context.h"

namespace {

/// A machine with a kernel and no game. `heap_space`: its game process is made from the
/// default program metadata, as a game is, so that it has a heap region.
struct Machine {
    explicit Machine(bool heap_space = false) {
        // A boot starts with no event names (System::Impl::InitializeKernel). The
        // names are one table for the whole process, and the tests run in a random order.
        Service::KernelHelpers::ResetDebugEventNames();
        system.Initialize();
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        Enter();
        auto& kernel = system.Kernel();
        kernel.Initialize();
        // Each machine starts its game process, as a boot of the same game does.
        process = Kernel::KProcess::Create(kernel);
        if (heap_space) {
            REQUIRE(process
                        ->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000,
                                           {}, 0)
                        .IsSuccess());
        } else {
            REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                        kernel.GetSystemResourceLimit(), false)
                        .IsSuccess());
        }
        Kernel::KProcess::Register(kernel, process);
        kernel.SetApplicationProcess(process);
        if (!heap_space) {
            REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
        }
    }
    ~Machine() {
        Enter();
        system.CoreTiming().ClearPendingEvents();
        system.Kernel().Shutdown();
        system.Kernel().SetCurrentEmuThread(nullptr);
        system.Kernel().UnregisterKernelObject(&bootstrap);
    }
    /// The test's thread works in this machine from now on.
    void Enter() {
        system.Kernel().SetCurrentEmuThread(&bootstrap);
    }
    [[nodiscard]] u64 GuestBase() {
        return Core::SaveState::ScanKernelObjects(system).ranges.guest_base;
    }
    [[nodiscard]] nlohmann::json HostMapJson() {
        auto rows = nlohmann::json::array();
        for (const auto& run : Core::SaveState::HostMap(system, *process)) {
            rows.push_back(nlohmann::json::array({run.address, run.size, run.target, run.tag}));
        }
        return rows;
    }
    [[nodiscard]] u32 LiveEvents() {
        for (const auto& heap : Core::SaveState::ScanKernelObjects(system).heaps) {
            if (std::string_view{heap.info.name} == "KEvent") {
                REQUIRE(heap.list_ok);
                return heap.live;
            }
        }
        FAIL("the kernel has no KEvent heap");
        return 0;
    }

    Core::System system;
    Kernel::KThread bootstrap{system.Kernel()};
    Kernel::KProcess* process{};
};

Kernel::KEvent* MakeEvent(Kernel::KernelCore& kernel) {
    Kernel::KEvent* const event = Kernel::KEvent::Create(kernel);
    REQUIRE(event != nullptr);
    event->Initialize(kernel, nullptr);
    Kernel::KEvent::Register(kernel, event);
    return event;
}

void CloseEvent(Kernel::KernelCore& kernel, Kernel::KEvent* event) {
    event->GetReadableEvent().Close(kernel);
    event->Close(kernel);
}

/// A process with a name, as a service has one.
Kernel::KProcess* MakeProcess(Kernel::KernelCore& kernel, std::string_view name) {
    Kernel::Svc::CreateProcessParameter parameter{};
    std::memcpy(parameter.name.data(), name.data(), (std::min)(name.size(), parameter.name.size() - 1));
    Kernel::KProcess* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process != nullptr);
    REQUIRE(process->Initialize(kernel, parameter, kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    return process;
}

/// The thread of a host thread of that process.
Kernel::KThread* MakeHostThread(Core::System& system, Kernel::KProcess* process) {
    Kernel::KThread* const thread = Kernel::KThread::Create(system.Kernel());
    REQUIRE(thread != nullptr);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
    Kernel::KThread::Register(system.Kernel(), thread);
    return thread;
}

} // Anonymous namespace

// A save runs its kernel image while its memory pass runs. The pass reads the slab heaps from
// a copy made before (BlockSnapshot), as the save does. Beside passes again and again until it
// is done, the kernel image is the same file as alone, every pass gives a slot table of guest
// memory, and the kernel image leaves guest memory as it was.
TEST_CASE("Save state kernel image is the same beside a memory pass", "[core][savestate]") {
    ScopedSystemTestContext environment;
    const TestTempFile alone_file{"lichii-test-kernel-alone.lxstate"};
    const TestTempFile beside_file{"lichii-test-kernel-beside.lxstate"};
    const TestTempFolder store{"kernel-with-pass"};
    Machine a;
    MakeEvent(a.system.Kernel());
    auto& buffer = a.system.DeviceMemory().buffer;
    u8* const base = buffer.BackingBasePointer();
    REQUIRE(base != nullptr);
    constexpr u64 Page = 4096;
    u64 first = ~u64{0}, last = 0;
    for (const Core::SaveState::HeapScan& heap : Core::SaveState::ScanKernelObjects(a.system).heaps) {
        const u64 at = heap.info.start - reinterpret_cast<uintptr_t>(base);
        first = (std::min)(first, at);
        last = (std::max)(last, at + heap.info.object_size * heap.info.slot_count);
    }
    REQUIRE(first < last);
    REQUIRE(last <= buffer.BackingSize());
    const u64 begin = first / Page * Page;
    const std::vector<Common::SaveState::MemoryRange> ranges{
        {0, (last + Page - 1) / Page * Page - begin}};
    const std::vector<u8> memory_before(base + begin, base + begin + ranges[0].size);
    const Common::SaveState::BlockSnapshot snapshot{base + begin, ranges, ranges};
    REQUIRE(snapshot.Blocks() > 0);
    // The pass writes the store; the result is checked on this thread.
    const auto save_memory = [&](const std::string& slot) {
        std::filesystem::create_directories(store.path / slot);
        Common::SaveState::MemoryImageStats stats;
        std::string error;
        Common::SaveState::PendingImage pending;
        const bool ok =
            Common::SaveState::WriteMemoryImage(store.path, base + begin, ranges, pending, stats,
                                                error, &snapshot) &&
            Common::SaveState::CommitMemoryImage(pending, store.path / slot / "memory.bin", stats,
                                                 error);
        pending.Settle();
        return ok;
    };
    const s64 stop_time = a.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json alone =
        Core::SaveState::SaveKernelImageAtStop(a.system, alone_file.path, stop_time);
    REQUIRE(alone.value("error", std::string{}).empty());
    REQUIRE(save_memory("alone"));
    nlohmann::json beside;
    std::atomic<bool> kernel_done{false};
    bool memory_ok = true;
    int passes = 0;
    Common::SaveState::RunWithMemoryPass(
        [&] {
            // At least one pass, and passes for as long as the kernel image runs.
            do {
                memory_ok = memory_ok && save_memory(fmt::format("beside-{}", passes));
                ++passes;
            } while (!kernel_done.load() && passes < 1000);
        },
        [&] {
            beside = Core::SaveState::SaveKernelImageAtStop(a.system, beside_file.path, stop_time);
            kernel_done.store(true);
        });
    REQUIRE(memory_ok);
    REQUIRE(beside.value("error", std::string{}).empty());
    const auto bytes = [](const std::filesystem::path& path) {
        std::ifstream file{path, std::ios::binary};
        return std::vector<char>{std::istreambuf_iterator<char>{file}, {}};
    };
    CHECK(bytes(alone_file.path) == bytes(beside_file.path));
    std::vector<std::string> slots{"alone"};
    for (int pass = 0; pass < passes; ++pass) {
        slots.push_back(fmt::format("beside-{}", pass));
    }
    for (const std::string& slot : slots) {
        INFO(slot);
        std::vector<u8> restored(memory_before.size(), 0x5a);
        Common::SaveState::MemoryImageStats stats;
        std::string error;
        REQUIRE(Common::SaveState::RestoreMemoryImage(store.path / slot / "memory.bin",
                                                      restored.data(), restored.size(), stats,
                                                      error));
        CHECK(stats.pages == memory_before.size() / Page);
        CHECK(restored == memory_before);
    }
    CHECK(std::memcmp(memory_before.data(), base + begin, memory_before.size()) == 0);
    Common::SaveState::ForgetMemoryStores();
}

// Two machines in one process have guest memory, their kernels and every host object at other
// addresses. So a kernel that goes from one into the other is a load in another boot.
TEST_CASE("Save state kernel image of one machine loads in another", "[core][savestate]") {
    ScopedSystemTestContext environment;
    const TestTempFile path_file{"lichii-test-kernel.lxstate"};
    const auto& path = path_file.path;

    Machine a;
    const u32 events_at_start = a.LiveEvents();
    std::array<Kernel::KEvent*, 3> events;
    for (auto*& event : events) {
        event = MakeEvent(a.system.Kernel());
    }
    REQUIRE(events[1]->Signal(a.system.Kernel()).IsSuccess());
    // The game of machine a holds a handle to the third event.
    Kernel::Handle handle{};
    REQUIRE(a.process->GetHandleTable()
                .Add(a.system.Kernel(), &handle, &events[2]->GetReadableEvent())
                .IsSuccess());
    // A thread of the game that only machine a has: machine b has no thread at its slot.
    Kernel::KThread* const extra = Kernel::KThread::Create(a.system.Kernel());
    REQUIRE(extra != nullptr);
    REQUIRE(Kernel::KThread::InitializeDummyThread(a.system, extra, a.process).IsSuccess());
    Kernel::KThread::Register(a.system.Kernel(), extra);

    // A page of the game's own memory, far from the slab heaps, with a mark of machine a.
    const TestTempFolder image_folder{"lichii-test-kernel-memory"};
    const auto image_path = image_folder.path / "state" / "memory.bin";
    std::filesystem::create_directories(image_path.parent_path());
    const u64 mark_at = Core::SaveState::GuestMemoryRanges(a.system).back().offset + 0x40;
    const u64 mark = 0x6d61726b6f662061;
    std::memcpy(reinterpret_cast<void*>(a.GuestBase() + mark_at), &mark, sizeof(mark));
    // A part of guest memory that only the kernel of machine a handed out, with the mark too.
    auto& buffer_a = a.system.DeviceMemory().buffer;
    size_t far_granule = buffer_a.NumGranules() - 1;
    while (buffer_a.IsGranuleUsed(far_granule)) {
        REQUIRE(far_granule != 0);
        --far_granule;
    }
    const u64 far_at = far_granule * buffer_a.GranuleSize;
    buffer_a.MarkUsed(far_at, buffer_a.GranuleSize);
    std::memcpy(reinterpret_cast<void*>(a.GuestBase() + far_at), &mark, sizeof(mark));
    {
        Common::SaveState::MemoryImageStats stats;
        std::string image_error;
        Common::SaveState::PendingImage pending;
        REQUIRE(Common::SaveState::WriteMemoryImage(
            image_folder.path, reinterpret_cast<const u8*>(a.GuestBase()),
            Core::SaveState::GuestMemoryRanges(a.system), pending, stats, image_error));
        REQUIRE(Common::SaveState::CommitMemoryImage(pending, image_path, stats, image_error));
    }
    // The kernel's preemption timer, due in machine a at another time than in machine b.
    const auto preemption = [](Core::System& system) {
        std::vector<Core::Timing::CoreTiming::PendingEvent> events;
        for (auto& event : system.CoreTiming().ListPendingEvents()) {
            if (event.name == "PreemptionCallback") {
                events.push_back(std::move(event));
            }
        }
        return events;
    };
    {
        auto scheduled = a.system.CoreTiming().ListPendingEvents();
        for (auto& event : scheduled) {
            event.time_ns += 12345;
        }
        a.system.CoreTiming().SetPendingEvents(scheduled);
    }
    const auto preemption_a = preemption(a.system);
    REQUIRE(preemption_a.size() == 1);
    const s64 stop_time = a.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json saved =
        Core::SaveState::SaveKernelImageAtStop(a.system, path, stop_time);
    INFO(saved.dump());
    REQUIRE(saved.value("error", std::string{}).empty());
    const nlohmann::json census_a = Core::SaveState::KernelCensusAtStop(a.system);
    const u64 base_a = a.GuestBase();

    Machine b;
    const u64 base_b = b.GuestBase();
    REQUIRE(base_a != base_b);
    // The host code of machine b made the same three events: an event that is not the game's
    // must be on both sides.
    for (size_t i = 0; i < events.size(); ++i) {
        MakeEvent(b.system.Kernel());
    }
    REQUIRE(b.LiveEvents() == events_at_start + events.size());
    const auto host_map_b = Core::SaveState::HostMap(b.system, *b.process);
    // Machine b does not have the mark yet.
    u64 mark_b{};
    std::memcpy(&mark_b, reinterpret_cast<const void*>(base_b + mark_at), sizeof(mark_b));
    REQUIRE(mark_b != mark);
    auto& buffer_b = b.system.DeviceMemory().buffer;
    REQUIRE(!buffer_b.IsGranuleUsed(far_granule));
    const auto preemption_b = preemption(b.system);
    REQUIRE(preemption_b.size() == 1);
    REQUIRE(preemption_a[0].time_ns != preemption_b[0].time_ns);
    const s64 stop_time_b = b.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json loaded =
        Core::SaveState::LoadKernelImageAtStop(b.system, path, stop_time_b, image_path);
    INFO(loaded.dump());
    REQUIRE(loaded.value("error", std::string{}).empty());
    // The kernel names its timers in the list: machine b's own type has the due time of
    // machine a, and guest time is to go on from machine a's stop.
    CHECK(loaded["timers"]["guest_time_ns"] == stop_time);
    const auto preemption_loaded = preemption(b.system);
    REQUIRE(preemption_loaded.size() == 1);
    CHECK(preemption_loaded[0].time_ns == preemption_a[0].time_ns);
    CHECK(preemption_loaded[0].type == preemption_b[0].type);
    CHECK(loaded["objects"]["host_words_with_no_rule"] == 0);
    // The bit maps of free pages are plain data in the list, and they are whole after the load.
    CHECK(b.system.Kernel().CountInconsistentPageBitmaps() == 0);
    // Guest memory of machine a came with the load.
    std::memcpy(&mark_b, reinterpret_cast<const void*>(base_b + mark_at), sizeof(mark_b));
    CHECK(mark_b == mark);
    CHECK(loaded["guest_memory"]["blocks"].get<u64>() > 0);
    // The part that only machine a's kernel had handed out is in machine b's record now: a
    // save of machine b takes it, and machine b's kernel clears it before it hands it out.
    std::memcpy(&mark_b, reinterpret_cast<const void*>(base_b + far_at), sizeof(mark_b));
    CHECK(mark_b == mark);
    CHECK(buffer_b.IsGranuleUsed(far_granule));
    buffer_b.ClearBackingRegion(far_at, buffer_b.GranuleSize, 0);
    std::memcpy(&mark_b, reinterpret_cast<const void*>(base_b + far_at), sizeof(mark_b));
    CHECK(mark_b == 0);
    // The kernel's own threads are at the same slots in both machines. Each one keeps the host
    // stack that this machine made for it.
    CHECK(loaded["threads_with_this_machine's_host_stack"].get<u64>() > 0);
    // The thread that only machine a had is in machine b now, with host members of its own:
    // it can go away as any thread does.
    CHECK(loaded["threads_with_no_host_stack"] == 1);
    CHECK(loaded["objects"]["fixed_guest"].get<u64>() > 0);
    CHECK(loaded["list"]["pointers_from_the_file"].get<u64>() >= 3);
    // Every host pointer of the kernel's raw blocks that no anchor moves is in a member that
    // the capture named as the host's. A kept word outside such a member is a field that
    // nobody named: a number there would keep this machine's value.
    CHECK(loaded["list"]["host_words_in_host_members"].get<u64>() > 0);
    CHECK(loaded["list"]["host_words_kept_from_this_machine"] == 0);

    // Machine b has the three events now, at the places of the file.
    auto& kernel_b = b.system.Kernel();
    CHECK(b.LiveEvents() == events_at_start + 3);
    std::array<Kernel::KEvent*, 3> moved;
    for (size_t index = 0; index < events.size(); ++index) {
        moved[index] =
            reinterpret_cast<Kernel::KEvent*>(reinterpret_cast<u64>(events[index]) - base_a + base_b);
        // The pointer from the readable event back to its event moved with it.
        CHECK(moved[index]->GetReadableEvent().GetParent() == moved[index]);
    }
    {
        Kernel::KScopedSchedulerLock lock{kernel_b};
        CHECK(!moved[0]->GetReadableEvent().IsSignaled(kernel_b));
        CHECK(moved[1]->GetReadableEvent().IsSignaled(kernel_b));
    }
    // A census of the loaded kernel walks its threads, its handles, its object list and the
    // game's memory map. It gives what machine a gave: the same objects at the same places.
    const nlohmann::json census_b = Core::SaveState::KernelCensusAtStop(b.system);
    CHECK(census_b["objects"]["all"] == census_a["objects"]["all"]);
    CHECK(census_b["objects"]["places"] == census_a["objects"]["places"]);
    CHECK(census_b["handles"]["by_type"] == census_a["handles"]["by_type"]);
    CHECK(census_b["threads"] == census_a["threads"]);
    CHECK(census_b["memory_map"] == census_a["memory_map"]);

    // The host page table step: the table of machine b becomes the one of the file. A run of
    // the file that is not on a page is refused.
    CHECK(Core::SaveState::ApplyLoadedHostMap(b.system, host_map_b, loaded["host_map"]).empty());
    CHECK(b.HostMapJson() == loaded["host_map"]);
    const nlohmann::json bad_map =
        nlohmann::json::array({nlohmann::json::array({0x1001, 0x1000, 0, 1})});
    CHECK_FALSE(Core::SaveState::ApplyLoadedHostMap(b.system, host_map_b, bad_map).empty());

    // The process of machine b is at the slot of machine a's process, with the handle table
    // of the file: the handle names the third event. Its host parts are still machine b's.
    CHECK(loaded["objects"]["fields_with_no_rule"].empty());
    auto& table_b = b.process->GetHandleTable();
    CHECK(table_b.GetCount() == 1);
    {
        const auto object = table_b.GetObject<Kernel::KReadableEvent>(kernel_b, handle);
        REQUIRE(object.IsNotNull());
        CHECK(object.GetPointerUnsafe() == &moved[2]->GetReadableEvent());
    }
    CHECK(&b.process->GetMemory() != &a.process->GetMemory());
    REQUIRE(table_b.Remove(kernel_b, handle));

    reinterpret_cast<Kernel::KThread*>(reinterpret_cast<u64>(extra) - base_a + base_b)
        ->Close(kernel_b);

    // The kernel's lists know them: a close finds each one and gives its slot back. A new
    // event then takes a slot from the free list of the file.
    for (auto* event : moved) {
        CloseEvent(kernel_b, event);
    }
    CHECK(b.LiveEvents() == events_at_start);
    Kernel::KEvent* const fresh = MakeEvent(kernel_b);
    CHECK(b.LiveEvents() == events_at_start + 1);
    CloseEvent(kernel_b, fresh);

    // Machine a is as it was.
    a.Enter();
    CHECK(a.LiveEvents() == events_at_start + 3);
    {
        Kernel::KScopedSchedulerLock lock{a.system.Kernel()};
        CHECK(events[1]->GetReadableEvent().IsSignaled(a.system.Kernel()));
    }
    extra->Close(a.system.Kernel());
    REQUIRE(a.process->GetHandleTable().Remove(a.system.Kernel(), handle));
    for (auto* event : events) {
        CloseEvent(a.system.Kernel(), event);
    }
    CHECK(a.LiveEvents() == events_at_start);
    b.Enter();
}

// The kernel image holds the memory manager as raw bytes. A number that shares its 8 bytes
// with padding keeps in the padding what the memory held before, and a load from a file reads
// such a word as a host pointer when that is the upper half of an address.
TEST_CASE("The kernel's memory manager leaves no old bytes beside a number", "[core][savestate]") {
    ScopedSystemTestContext environment;
    Machine a;
    constexpr u8 Old = 0x7f;
    std::vector<u8> memory(sizeof(Kernel::KMemoryManager), Old);
    auto* const manager = new (memory.data()) Kernel::KMemoryManager{a.system};
    std::vector<size_t> beside_a_number;
    for (size_t offset = 0; offset + sizeof(u64) <= memory.size(); offset += sizeof(u64)) {
        const auto old = [&](size_t begin) {
            return std::all_of(memory.begin() + begin, memory.begin() + begin + sizeof(u32),
                               [](u8 byte) { return byte == Old; });
        };
        if (old(offset + sizeof(u32)) && !old(offset)) {
            beside_a_number.push_back(offset);
        }
    }
    CHECK(beside_a_number == std::vector<size_t>{});
    manager->~KMemoryManager();
}

// The same for the list of the kernel's objects: its lock is a 32 bit number, and the list
// after it starts at the next 8 bytes.
TEST_CASE("The kernel's object list leaves no old bytes beside its lock", "[core][savestate]") {
    ScopedSystemTestContext environment;
    Machine a;
    constexpr u8 Old = 0x7f;
    using Container = Kernel::KAutoObjectWithListContainer;
    alignas(Container) std::array<u8, sizeof(Container)> memory;
    memory.fill(Old);
    auto* const container = new (memory.data()) Container{a.system.Kernel()};
    // The lock is at the start, free: its 4 bytes are 0. The 4 bytes after it must be 0 too.
    const auto old = [&](size_t begin) {
        return std::all_of(memory.begin() + begin, memory.begin() + begin + sizeof(u32),
                           [](u8 byte) { return byte == Old; });
    };
    CHECK_FALSE(old(0));
    CHECK_FALSE(old(sizeof(u32)));
    container->~Container();
}

// In the saving boot, the host pointers already match the file. The load must still
// preserve the host members of kernel objects.
TEST_CASE("Save state kernel image loads in the machine that made it", "[core][savestate]") {
    ScopedSystemTestContext environment;
    const TestTempFile path_file{"lichii-test-kernel-same.lxstate"};
    const auto& path = path_file.path;

    Machine a;
    Kernel::KEvent* const event = MakeEvent(a.system.Kernel());
    const auto host_members = [&a] {
        std::vector<std::vector<u8>> members;
        a.process->ForEachHostMember([&members](void* at, size_t size) {
            const u8* const begin = static_cast<const u8*>(at);
            members.emplace_back(begin, begin + size);
        });
        return members;
    };
    const auto members_before = host_members();
    const s64 stop_time = a.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json saved =
        Core::SaveState::SaveKernelImageAtStop(a.system, path, stop_time);
    INFO(saved.dump());
    REQUIRE(saved.value("error", std::string{}).empty());

    // A file whose list has another entry at one place than this machine's list, as after a
    // service opened or closed a session: the load refuses it and names the place, before it
    // changes the machine. The event is signaled after the save, and a load would clear it.
    {
        std::string error;
        auto file = Common::SaveState::StateFile::Read(path, error);
        REQUIRE(file.has_value());
        const Common::SaveState::Chunk layout_chunk = *file->Find("kernel_layout");
        nlohmann::json layout =
            nlohmann::json::parse(layout_chunk.bytes.begin(), layout_chunk.bytes.end());
        nlohmann::json& entries = layout["entries"];
        size_t changed = entries.size();
        for (size_t index = entries.size(); index-- > 0;) {
            if (!entries[index]["what"].get<std::string>().empty()) {
                entries[index]["what"] = "another type";
                changed = index;
                break;
            }
        }
        REQUIRE(changed < entries.size());
        const std::string text = layout.dump();
        file->Set("kernel_layout", layout_chunk.version, {text.begin(), text.end()});
        const TestTempFile other_file{"lichii-test-kernel-other-list.lxstate"};
        REQUIRE(file->Write(other_file.path, error));

        REQUIRE(event->Signal(a.system.Kernel()).IsSuccess());
        const nlohmann::json refused =
            Core::SaveState::LoadKernelImageAtStop(a.system, other_file.path, stop_time, {});
        INFO(refused.dump());
        CHECK(refused.value("error", std::string{})
                  .starts_with("entry " + std::to_string(changed) +
                               " of the list: this machine has "));
        CHECK(refused.value("error", std::string{}).ends_with("the file has another type"));
        Kernel::KScopedSchedulerLock lock{a.system.Kernel()};
        CHECK(event->GetReadableEvent().IsSignaled(a.system.Kernel()));
    }
    const nlohmann::json loaded =
        Core::SaveState::LoadKernelImageAtStop(a.system, path, stop_time, {});
    INFO(loaded.dump());
    REQUIRE(loaded.value("error", std::string{}).empty());
    {
        // The load of the whole file takes the event back to the save.
        Kernel::KScopedSchedulerLock lock{a.system.Kernel()};
        CHECK(!event->GetReadableEvent().IsSignaled(a.system.Kernel()));
    }
    CHECK(host_members() == members_before);
    CHECK(loaded["objects"]["host_words_with_no_rule"] == 0);
    CloseEvent(a.system.Kernel(), event);
}

// The slot of an event is not the same in two boots, and neither is the order in which all
// the events of one name were made. What a service context makes is the same in every boot:
// its events of a name, in the order of its code.
TEST_CASE("An event of a service context has an identity by its context and its place in it",
          "[core][savestate]") {
    // A copy would give the number of its context back a second time.
    static_assert(!std::is_copy_constructible_v<Service::KernelHelpers::ServiceContext>);
    ScopedSystemTestContext environment;
    Machine a;
    using Service::KernelHelpers::DebugEventIdentity;
    Service::KernelHelpers::ResetDebugEventNames();
    const auto identity = [](Kernel::KEvent* event) {
        return DebugEventIdentity(&event->GetReadableEvent());
    };
    {
        Service::KernelHelpers::ServiceContext first{a.system, "service"};
        Service::KernelHelpers::ServiceContext second{a.system, "service"};
        Kernel::KEvent* const first_0 = first.CreateEvent("Event");
        Kernel::KEvent* const first_1 = first.CreateEvent("Event");
        Kernel::KEvent* const second_0 = second.CreateEvent("Event");
        CHECK(identity(first_0) == "service#0:Event#0");
        CHECK(identity(first_1) == "service#0:Event#1");
        CHECK(identity(second_0) == "service#1:Event#0");
        // A number does not depend on what was made and closed before.
        first.CloseEvent(first_0);
        Kernel::KEvent* const again = first.CreateEvent("Event");
        CHECK(identity(again) == "service#0:Event#0");
        first.CloseEvent(again);
        first.CloseEvent(first_1);
        second.CloseEvent(second_0);
    }
    // A context that goes gives its number back.
    Service::KernelHelpers::ServiceContext third{a.system, "service"};
    Kernel::KEvent* const third_0 = third.CreateEvent("Event");
    CHECK(identity(third_0) == "service#0:Event#0");

    // An event that came with a state of another boot has no name here. With the identity of
    // its boot it is known as there, and the context's next event of the name does not take
    // its number.
    Kernel::KEvent* const came = MakeEvent(a.system.Kernel());
    CHECK(identity(came).empty());
    Service::KernelHelpers::AdoptDebugEventIdentity(&came->GetReadableEvent(), "",
                                                    "service#0:Event#1");
    CHECK(identity(came) == "service#0:Event#1");
    Kernel::KEvent* const third_2 = third.CreateEvent("Event");
    CHECK(identity(third_2) == "service#0:Event#2");
    // The number is free again when the event is gone.
    CloseEvent(a.system.Kernel(), came);
    Kernel::KEvent* const third_1 = third.CreateEvent("Event");
    CHECK(identity(third_1) == "service#0:Event#1");
    third.CloseEvent(third_0);
    third.CloseEvent(third_1);
    third.CloseEvent(third_2);

    // The same for a name with no context, also when this boot gave the name before to
    // events that are gone.
    for (int i = 0; i < 2; ++i) {
        Kernel::KEvent* const gone = MakeEvent(a.system.Kernel());
        Service::KernelHelpers::SetDebugEventName(&gone->GetReadableEvent(), "test:free");
        CloseEvent(a.system.Kernel(), gone);
    }
    Kernel::KEvent* const free_name = MakeEvent(a.system.Kernel());
    Service::KernelHelpers::AdoptDebugEventIdentity(&free_name->GetReadableEvent(), "",
                                                    "test:free#0 of 1");
    CHECK(identity(free_name) == "test:free#0 of 1");
    CloseEvent(a.system.Kernel(), free_name);
}

// The kernel puts its linear region at a random place in each boot. The address of a secure
// system resource's memory is in that region, and the kernel frees the memory by the physical
// address that this boot's offset gives.
TEST_CASE("A kernel image moves the address of a secure system resource to this boot's region",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    const TestTempFile path_file{"lichii-test-kernel-linear.lxstate"};
    const auto& path = path_file.path;
    const auto make_resource = [](Kernel::KernelCore& kernel) {
        auto* const resource = Kernel::KSecureSystemResource::Create(kernel);
        REQUIRE(resource != nullptr);
        REQUIRE(resource
                    ->Initialize(kernel, 0x200000, kernel.GetSystemResourceLimit(),
                                 Kernel::KMemoryManager::Pool::Application)
                    .IsSuccess());
        return resource;
    };
    const auto physical = [](Kernel::KernelCore& kernel,
                             const Kernel::KSecureSystemResource* resource) {
        return GetInteger(
            kernel.MemoryLayout().GetLinearPhysicalAddress(resource->GetResourceAddress()));
    };

    Machine a;
    auto* const resource_a = make_resource(a.system.Kernel());
    const u64 physical_a = physical(a.system.Kernel(), resource_a);
    const s64 stop_time = a.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json saved =
        Core::SaveState::SaveKernelImageAtStop(a.system, path, stop_time);
    INFO(saved.dump());
    REQUIRE(saved.value("error", std::string{}).empty());

    // A second machine whose linear region is at another place: the place is random, and by
    // chance two machines can have one.
    const auto linear_offset = [](Machine& machine) {
        return GetInteger(machine.system.Kernel().MemoryLayout().GetLinearVirtualAddress(
            Kernel::KPhysicalAddress{0}));
    };
    const u64 offset_a = linear_offset(a);
    auto b = std::make_unique<Machine>();
    for (int tries = 0; tries < 8 && linear_offset(*b) == offset_a; ++tries) {
        b.reset();
        b = std::make_unique<Machine>();
    }
    REQUIRE(linear_offset(*b) != offset_a);
    auto* const resource_b = make_resource(b->system.Kernel());
    const nlohmann::json loaded =
        Core::SaveState::LoadKernelImageAtStop(b->system, path, stop_time, {});
    INFO(loaded.dump());
    REQUIRE(loaded.value("error", std::string{}).empty());
    CHECK(loaded["secure_memory_addresses_moved"] == 1);
    // The memory is at the physical place that the file names.
    REQUIRE(physical(b->system.Kernel(), resource_b) == physical_a);
    // The kernel of machine b frees it there.
    resource_b->Close(b->system.Kernel());

    a.Enter();
    resource_a->Close(a.system.Kernel());
    b->Enter();
}

// A service thread outside the save state gate waits on an event with a list node and a queue
// object on its own stack. After a load from another boot the event must still wake it.
TEST_CASE("A kernel image keeps the wait of a thread that is not the game's",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    const TestTempFile path_file{"lichii-test-kernel-waits.lxstate"};
    const auto& path = path_file.path;

    // A machine with a service thread that waits on a named event.
    struct Waiter {
        explicit Waiter(Machine& machine) {
            auto& kernel = machine.system.Kernel();
            Service::KernelHelpers::ResetDebugEventNames();
            event = MakeEvent(kernel);
            Service::KernelHelpers::SetDebugEventName(&event->GetReadableEvent(), "test:waited");
            thread = MakeHostThread(machine.system, MakeProcess(kernel, "service"));
            objects[0] = &event->GetReadableEvent();
            wait = Kernel::KSynchronizationObject::MakeWait(kernel, thread, objects.data(), 1);
            const std::array nodes{wait.nodes.get()};
            Kernel::KScopedSchedulerLock lock{kernel};
            thread->BeginWait(kernel, wait.queue.get());
            objects[0]->LinkWaiters(nodes);
        }
        Kernel::KEvent* event{};
        Kernel::KThread* thread{};
        std::array<Kernel::KSynchronizationObject*, 1> objects{};
        Kernel::KSynchronizationObject::RebuiltWait wait;
    };

    Machine a;
    Waiter waiter_a{a};
    const s64 stop_time = a.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json saved =
        Core::SaveState::SaveKernelImageAtStop(a.system, path, stop_time);
    INFO(saved.dump());
    REQUIRE(saved.value("error", std::string{}).empty());

    Machine b;
    Waiter waiter_b{b};
    const nlohmann::json loaded =
        Core::SaveState::LoadKernelImageAtStop(b.system, path, stop_time, {});
    INFO(loaded.dump());
    REQUIRE(loaded.value("error", std::string{}).empty());
    auto& kernel_b = b.system.Kernel();
    CHECK(loaded["waits_kept_of_threads_that_are_not_the_game's"] == 1);
    CHECK(waiter_b.event->GetReadableEvent().CountWaiters() == 1);
    CHECK(waiter_b.thread->GetWaitQueue() == waiter_b.wait.queue.get());
    // The event wakes the thread of machine b.
    REQUIRE(waiter_b.event->Signal(kernel_b).IsSuccess());
    CHECK(waiter_b.event->GetReadableEvent().CountWaiters() == 0);
    CHECK((waiter_b.thread->GetRawState() & Kernel::ThreadState::Mask) ==
          Kernel::ThreadState::Runnable);

    // Machine a ends with no thread in a wait.
    a.Enter();
    REQUIRE(waiter_a.event->Signal(a.system.Kernel()).IsSuccess());
    b.Enter();
}

// A service makes its helper threads while other services start, so the same thread has
// another slot in another boot. Host code of this boot names its own slot.
TEST_CASE("A thread of a kernel image goes to the slot of this machine's thread of its role",
          "[core][savestate]") {
    ScopedSystemTestContext environment;
    const TestTempFile path_file{"lichii-test-kernel-roles.lxstate"};
    const auto& path = path_file.path;

    Machine a;
    Kernel::KProcess* const one_a = MakeProcess(a.system.Kernel(), "one");
    Kernel::KProcess* const two_a = MakeProcess(a.system.Kernel(), "two");
    Kernel::KThread* const thread_one_a = MakeHostThread(a.system, one_a);
    Kernel::KThread* const thread_two_a = MakeHostThread(a.system, two_a);
    const u64 id_one = thread_one_a->GetThreadId();
    const u64 id_two = thread_two_a->GetThreadId();
    // Two events with names, as a service gives them. The first one is signaled, and it has
    // the first slot of the heap. Each machine is a boot: it starts with no names. Machine a
    // needs its names only for its save.
    using Service::KernelHelpers::ClearDebugEventName;
    using Service::KernelHelpers::ResetDebugEventNames;
    using Service::KernelHelpers::SetDebugEventName;
    ResetDebugEventNames();
    Kernel::KEvent* const first_a = MakeEvent(a.system.Kernel());
    Kernel::KEvent* const second_a = MakeEvent(a.system.Kernel());
    SetDebugEventName(&first_a->GetReadableEvent(), "test:first");
    SetDebugEventName(&second_a->GetReadableEvent(), "test:second");
    REQUIRE(first_a->Signal(a.system.Kernel()).IsSuccess());
    const u64 base_a = a.GuestBase();
    const nlohmann::json saved = Core::SaveState::SaveKernelImageAtStop(
        a.system, path, a.system.CoreTiming().GetGlobalTimeNs().count());
    REQUIRE(saved.value("error", std::string{}).empty());

    // Machine b makes the two threads in the other order.
    Machine b;
    Kernel::KProcess* const one_b = MakeProcess(b.system.Kernel(), "one");
    Kernel::KProcess* const two_b = MakeProcess(b.system.Kernel(), "two");
    Kernel::KThread* const thread_two_b = MakeHostThread(b.system, two_b);
    Kernel::KThread* const thread_one_b = MakeHostThread(b.system, one_b);
    // And the two events in the other order: the service of machine b holds these pointers.
    // The services of a boot make their first events side by side, so the event at the first
    // slot is not the same in every boot.
    ResetDebugEventNames();
    Kernel::KEvent* const second_b = MakeEvent(b.system.Kernel());
    Kernel::KEvent* const first_b = MakeEvent(b.system.Kernel());
    SetDebugEventName(&first_b->GetReadableEvent(), "test:first");
    SetDebugEventName(&second_b->GetReadableEvent(), "test:second");
    const u64 base_b = b.GuestBase();
    REQUIRE(reinterpret_cast<u64>(first_a) - base_a == reinterpret_cast<u64>(second_b) - base_b);
    const uintptr_t event_heap_b = Kernel::KEvent::GetSlabHeapAddress(b.system.Kernel());
    REQUIRE(reinterpret_cast<uintptr_t>(second_b) == event_heap_b);
    // The slots are swapped between the machines: where machine a has the thread of "one",
    // machine b has the thread of "two". Without a placement by role the load would put the
    // file's thread of "two" into the object that machine b holds for "one".
    REQUIRE(reinterpret_cast<u64>(thread_one_a) - base_a ==
            reinterpret_cast<u64>(thread_two_b) - base_b);
    REQUIRE(reinterpret_cast<u64>(thread_two_a) - base_a ==
            reinterpret_cast<u64>(thread_one_b) - base_b);

    const nlohmann::json loaded = Core::SaveState::LoadKernelImageAtStop(
        b.system, path, b.system.CoreTiming().GetGlobalTimeNs().count());
    INFO(loaded.dump());
    REQUIRE(loaded.value("error", std::string{}).empty());
    CHECK(loaded["threads_at_another_slot_than_in_the_file"] == 2);
    // The thread object that machine b's code holds for "one" is the file's thread of "one".
    CHECK(thread_one_b->GetThreadId() == id_one);
    CHECK(thread_one_b->GetOwnerProcess() == one_b);
    CHECK(thread_two_b->GetThreadId() == id_two);
    CHECK(thread_two_b->GetOwnerProcess() == two_b);
    CHECK(thread_one_b->IsDummyThread());
    // The event that machine b's service holds as "first" has the state of the file's first.
    CHECK(loaded["events_at_another_slot_than_in_the_file"] == 2);
    {
        Kernel::KScopedSchedulerLock lock{b.system.Kernel()};
        CHECK(first_b->GetReadableEvent().IsSignaled(b.system.Kernel()));
        CHECK(!second_b->GetReadableEvent().IsSignaled(b.system.Kernel()));
    }
    CHECK(first_b->GetReadableEvent().GetParent() == first_b);
    // The object at the first slot moved, and the heap is where it was: it gives a slot and
    // takes it back.
    CHECK(Kernel::KEvent::GetSlabHeapAddress(b.system.Kernel()) == event_heap_b);
    CloseEvent(b.system.Kernel(), MakeEvent(b.system.Kernel()));
    // The kernel's lists follow: a census walks every thread and every object.
    const nlohmann::json census = Core::SaveState::KernelCensusAtStop(b.system);
    CHECK(census["objects"]["all"]["KThread"] ==
          Core::SaveState::KernelCensusAtStop(a.system)["objects"]["all"]["KThread"]);
    // Each one can go away as any thread does.
    thread_one_b->Close(b.system.Kernel());
    thread_two_b->Close(b.system.Kernel());

    // A machine with no thread for "two" and with no events: the thread object of the file
    // would have no host thread here, and no host code would signal the events. The load
    // refuses and names them, and nothing changes.
    Machine c;
    Kernel::KProcess* const one_c = MakeProcess(c.system.Kernel(), "one");
    MakeProcess(c.system.Kernel(), "two");
    Kernel::KThread* const thread_one_c = MakeHostThread(c.system, one_c);
    const u64 id_one_c = thread_one_c->GetThreadId();
    const nlohmann::json refused = Core::SaveState::LoadKernelImageAtStop(
        c.system, path, c.system.CoreTiming().GetGlobalTimeNs().count());
    CHECK(refused.value("error", std::string{}) ==
          "the file and this machine do not have the same threads and events");
    CHECK(refused.value("only_in_the_file", nlohmann::json{}) ==
          nlohmann::json{"KEvent :test:first#0 of 1", "KEvent :test:second#0 of 1",
                         "KThread two#0"});
    CHECK(refused.value("only_in_this_machine", nlohmann::json{}) == nlohmann::json::array());
    // Two events of one name: the order in which they were made is no sure identity.
    ResetDebugEventNames();
    Kernel::KEvent* const twin_one = MakeEvent(c.system.Kernel());
    Kernel::KEvent* const twin_two = MakeEvent(c.system.Kernel());
    SetDebugEventName(&twin_one->GetReadableEvent(), "test:twin");
    SetDebugEventName(&twin_two->GetReadableEvent(), "test:twin");
    CHECK(Core::SaveState::LoadKernelImageAtStop(
              c.system, path, c.system.CoreTiming().GetGlobalTimeNs().count())
              .value("events_with_a_repeated_name", nlohmann::json{}) ==
          nlohmann::json{":test:twin#0 of 2", ":test:twin#1 of 2"});
    CHECK(thread_one_c->GetThreadId() == id_one_c);
    thread_one_c->Close(c.system.Kernel());
    for (Kernel::KEvent* const event :
         {first_a, second_a, first_b, second_b, twin_one, twin_two}) {
        ClearDebugEventName(&event->GetReadableEvent());
    }
    a.Enter();
    thread_one_a->Close(a.system.Kernel());
    thread_two_a->Close(a.system.Kernel());
    b.Enter();
}

// The saved map places the heap at a different physical address. LoadStateFiles restores
// the images before it applies that map. Subsequent heap writes must use the saved address.
TEST_CASE("A load maps the heap to the restored pages", "[core][savestate]") {
    ScopedSystemTestContext environment;
    constexpr u64 Page = 0x1000;
    constexpr u64 HeapSize = 4 * Page;
    constexpr u64 Written = 0x77726974650000;
    const auto mark = [](u64 seed, u64 page) { return 0x6d61726b00000000 | (seed << 16) | page; };
    // The machines are made the same way, so their heaps are at the same places.
    const auto make_heap = [](Machine& machine) {
        Kernel::KProcessAddress heap{};
        REQUIRE(machine.process->GetPageTable().SetMaxHeapSize(HeapSize).IsSuccess());
        const Result heap_result = machine.process->GetPageTable().SetHeapSize(&heap, HeapSize);
        INFO(fmt::format("module {} description {}", static_cast<u32>(heap_result.GetModule()),
                         heap_result.GetDescription()));
        REQUIRE(heap_result.IsSuccess());
        return GetInteger(heap);
    };
    const auto write_heap = [&](Machine& machine, u64 heap, u64 seed) {
        for (u64 page = 0; page < HeapSize / Page; ++page) {
            machine.process->GetMemory().Write64(heap + page * Page, mark(seed, page));
        }
    };
    const auto read_heap = [](Machine& machine, u64 heap, u64 page) {
        return machine.process->GetMemory().Read64(heap + page * Page);
    };

    Machine a{true};
    const u64 heap = make_heap(a);
    write_heap(a, heap, 1);
    // A part of guest memory that the kernel did not hand out, with other data: the file's
    // host map shows the heap there.
    auto& buffer_a = a.system.DeviceMemory().buffer;
    size_t far_granule = buffer_a.NumGranules() - 1;
    while (buffer_a.IsGranuleUsed(far_granule)) {
        REQUIRE(far_granule != 0);
        --far_granule;
    }
    const u64 far_at = far_granule * buffer_a.GranuleSize;
    buffer_a.MarkUsed(far_at, buffer_a.GranuleSize);
    for (u64 page = 0; page < HeapSize / Page; ++page) {
        const u64 value = mark(2, page);
        std::memcpy(reinterpret_cast<void*>(a.GuestBase() + far_at + page * Page), &value,
                    sizeof(value));
    }
    const TestTempFolder image_folder{"lichii-test-heap-map"};
    const auto image_path = image_folder.path / "state" / "memory.bin";
    std::filesystem::create_directories(image_path.parent_path());
    {
        Common::SaveState::MemoryImageStats stats;
        std::string image_error;
        Common::SaveState::PendingImage pending;
        REQUIRE(Common::SaveState::WriteMemoryImage(
            image_folder.path, reinterpret_cast<const u8*>(a.GuestBase()),
            Core::SaveState::GuestMemoryRanges(a.system), pending, stats, image_error));
        REQUIRE(Common::SaveState::CommitMemoryImage(pending, image_path, stats, image_error));
        pending.Settle();
    }
    const TestTempFile saved_file{"lichii-test-heap-map.lxstate"};
    const s64 stop_time = a.system.CoreTiming().GetGlobalTimeNs().count();
    const nlohmann::json saved =
        Core::SaveState::SaveKernelImageAtStop(a.system, saved_file.path, stop_time);
    REQUIRE(saved.value("error", std::string{}).empty());
    // The file's host map: the heap at the far part.
    const TestTempFile path_file{"lichii-test-heap-map-moved.lxstate"};
    {
        std::string error;
        auto file = Common::SaveState::StateFile::Read(saved_file.path, error);
        REQUIRE(file.has_value());
        const Common::SaveState::Chunk layout_chunk = *file->Find("kernel_layout");
        nlohmann::json layout =
            nlohmann::json::parse(layout_chunk.bytes.begin(), layout_chunk.bytes.end());
        // The heap's pages are runs of their own in this machine's map. At the far part they
        // go on from each other, so the file has them as one run, as HostMap gives it.
        nlohmann::json runs = nlohmann::json::array();
        u64 moved = 0;
        for (const auto& run : layout["host_map"]) {
            const u64 address = run.at(0).get<u64>();
            if (address - heap >= HeapSize) {
                runs.push_back(run);
                continue;
            }
            if (moved == 0) {
                runs.push_back(nlohmann::json::array({heap, HeapSize, far_at, run.at(3)}));
            }
            moved += run.at(1).get<u64>();
        }
        REQUIRE(moved == HeapSize);
        layout["host_map"] = std::move(runs);
        const std::string text = layout.dump();
        file->Set("kernel_layout", layout_chunk.version, {text.begin(), text.end()});
        REQUIRE(file->Write(path_file.path, error));
    }
    // Guest memory at `offset` of `machine`.
    const auto at = [](Machine& machine, u64 offset) {
        u64 value{};
        std::memcpy(&value, reinterpret_cast<const void*>(machine.GuestBase() + offset),
                    sizeof(value));
        return value;
    };
    Machine b{true};
    REQUIRE(make_heap(b) == heap);
    write_heap(b, heap, 3);
    const auto own = Core::SaveState::HostMap(b.system, *b.process);
    const auto first = std::ranges::find(own, heap, &Common::SaveState::MapRun::address);
    REQUIRE(first != own.end());
    for (const auto& run : own) {
        if (run.address - heap < HeapSize) {
            REQUIRE((run.target + run.size <= far_at || run.target >= far_at + HeapSize));
        }
    }

    std::string error;
    const auto file = Core::SaveState::ReadKernelImage(path_file.path, error);
    REQUIRE(file.has_value());
    const auto file_map = Core::SaveState::ReadKernelImageHostMap(*file);
    Common::SaveState::MemoryStoreLock memory{image_path};
    const auto loaded = Core::SaveState::LoadKernelImageAtStop(
        b.system, *file, b.system.CoreTiming().GetGlobalTimeNs().count(), &memory);
    INFO(loaded.dump());
    REQUIRE(loaded.value("error", std::string{}).empty());
    REQUIRE(Core::SaveState::ApplyLoadedHostMap(b.system, own, file_map).empty());
    CHECK(b.HostMapJson() == file_map);
    for (u64 page = 0; page < HeapSize / Page; ++page) {
        CHECK(read_heap(b, heap, page) == mark(2, page));
    }

    const u64 previous = at(b, first->target);
    b.process->GetMemory().Write64(heap, Written);
    CHECK(at(b, far_at) == Written);
    CHECK(at(b, first->target) == previous);
    a.Enter();
}
