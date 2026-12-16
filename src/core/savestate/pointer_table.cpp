// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/loader.h>
#else
#include <fstream>
#include <sstream>
#endif

#include <fmt/format.h>

#include "common/savestate/pointer_table.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/kernel.h"
#include "core/savestate/host_capture.h"
#include "core/savestate/pointer_table.h"
#include "core/savestate/service_capture.h"

namespace Core::SaveState {

namespace {

using Common::SaveState::WordKind;

/// The memory of this process: where the emulator's module is, and what an address outside
/// guest memory points at. Memory that the process gets after the first question about its
/// range (Windows) or after the object was made (Linux) is not seen.
class ProcessMemory {
public:
    /// `inside` is an address in the emulator's module.
    explicit ProcessMemory(u64 inside) {
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void*>(inside), &info, sizeof(info)) == 0) {
            return;
        }
        exe_base = reinterpret_cast<u64>(info.AllocationBase);
        u64 end = exe_base;
        while (VirtualQuery(reinterpret_cast<void*>(end), &info, sizeof(info)) != 0 &&
               reinterpret_cast<u64>(info.AllocationBase) == exe_base) {
            end += info.RegionSize;
        }
        exe_size = end - exe_base;
#elif defined(__APPLE__)
        Dl_info info{};
        if (!dladdr(reinterpret_cast<void*>(inside), &info) || !info.dli_fbase) {
            return;
        }
        // The loaded header is at the start of __TEXT. The segment addresses omit the slide.
        const auto* header = static_cast<const mach_header_64*>(info.dli_fbase);
        if (header->magic != MH_MAGIC_64) {
            return;
        }
        const auto* command = reinterpret_cast<const load_command*>(header + 1);
        u64 text = 0, end = 0;
        for (u32 i = 0; i < header->ncmds; ++i) {
            if (command->cmd == LC_SEGMENT_64) {
                const auto* segment = reinterpret_cast<const segment_command_64*>(command);
                if (std::strncmp(segment->segname, SEG_TEXT, sizeof(segment->segname)) == 0) {
                    text = segment->vmaddr;
                }
                end = (std::max<u64>)(end, segment->vmaddr + segment->vmsize);
            }
            command = reinterpret_cast<const load_command*>(
                reinterpret_cast<const u8*>(command) + command->cmdsize);
        }
        exe_base = reinterpret_cast<u64>(header);
        if (end <= text || inside - exe_base >= end - text) {
            return;
        }
        exe_size = end - text;
        mach_vm_address_t address = 0;
        mach_vm_size_t size = 0;
        for (;;) {
            vm_region_basic_info_data_64_t region{};
            mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
            mach_port_t object = MACH_PORT_NULL;
            const auto status = mach_vm_region(mach_task_self(), &address, &size,
                                               VM_REGION_BASIC_INFO_64,
                                               reinterpret_cast<vm_region_info_t>(&region),
                                               &count, &object);
            if (object != MACH_PORT_NULL) {
                mach_port_deallocate(mach_task_self(), object);
            }
            if (status != KERN_SUCCESS || !size || address + size <= address) {
                break;
            }
            if (region.protection != VM_PROT_NONE) {
                regions.push_back({address, address + size, {}});
            }
            address += size;
        }
#else
        std::ifstream maps{"/proc/self/maps"};
        std::string line;
        while (std::getline(maps, line)) {
            std::istringstream fields{line};
            std::string range, permissions, offset, device, inode, path;
            fields >> range >> permissions >> offset >> device >> inode >> path;
            const size_t dash = range.find('-');
            if (dash == std::string::npos) {
                continue;
            }
            regions.push_back({std::stoull(range.substr(0, dash), nullptr, 16),
                               std::stoull(range.substr(dash + 1), nullptr, 16), std::move(path)});
        }
        const Region* const own = Find(inside);
        if (own == nullptr || own->path.empty()) {
            return;
        }
        exe_path = own->path;
        u64 end = 0;
        exe_base = ~u64{0};
        for (const Region& region : regions) {
            if (region.path == exe_path) {
                exe_base = (std::min)(exe_base, region.begin);
                end = (std::max)(end, region.end);
            }
        }
        exe_size = end - exe_base;
#endif
    }

    [[nodiscard]] u64 ExeBase() const {
        return exe_base;
    }
    [[nodiscard]] u64 ExeSize() const {
        return exe_size;
    }

    /// Exe, Module or Host for an address in committed memory, else Number.
    [[nodiscard]] WordKind Classify(u64 address) const {
        if (address - exe_base < exe_size) {
            return WordKind::Exe;
        }
#ifdef _WIN32
        // One question to the OS for each range, not for each word: a raw block can have
        // millions of words that are numbers in the range of user addresses.
        if (const auto known = seen.Find(address)) {
            return *known;
        }
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) == 0) {
            return WordKind::Number;
        }
        const WordKind kind = info.State != MEM_COMMIT ? WordKind::Number
                              : info.Type == MEM_IMAGE ? WordKind::Module
                                                       : WordKind::Host;
        const u64 begin = reinterpret_cast<u64>(info.BaseAddress);
        seen.Add(begin, begin + info.RegionSize, kind);
        return kind;
#else
        const Region* const region = Find(address);
        if (region == nullptr) {
            return WordKind::Number;
        }
        // A file that is not a memfd is a library.
        const bool library = region->path.starts_with('/') && !region->path.starts_with("/memfd:");
        return library ? WordKind::Module : WordKind::Host;
#endif
    }

private:
    u64 exe_base{};
    u64 exe_size{};
#ifdef _WIN32
    /// The answers of the OS so far. They are as old as this object, so an object lives for
    /// one block or one scan.
    mutable Common::SaveState::SeenRanges seen;
#else
    struct Region {
        u64 begin;
        u64 end;
        std::string path;
    };

    [[nodiscard]] const Region* Find(u64 address) const {
        const auto it = std::ranges::upper_bound(regions, address, {}, &Region::begin);
        if (it == regions.begin() || address >= std::prev(it)->end) {
            return nullptr;
        }
        return std::addressof(*std::prev(it));
    }

    std::vector<Region> regions; ///< In address order, as the kernel lists them
    std::string exe_path;
#endif
};

} // Anonymous namespace

KernelScan ScanKernelObjects(System& system) {
    const auto& buffer = system.DeviceMemory().buffer;
    const ProcessMemory process{reinterpret_cast<u64>(&ScanKernelObjects)};
    KernelScan scan{
        .ranges = {reinterpret_cast<u64>(buffer.BackingBasePointer()), buffer.BackingSize(),
                   reinterpret_cast<u64>(buffer.VirtualBasePointer()), buffer.VirtualSize()},
        .exe_base = process.ExeBase(),
        .exe_size = process.ExeSize(),
        .heaps = {},
    };
    system.Kernel().ForEachSlabHeap([&scan](const Kernel::KernelCore::SlabHeapInfo& info) {
        if (info.slot_count != 0) {
            scan.heaps.push_back({.info = info, .free = {}, .list_ok = true, .live = 0, .fields = {}});
        }
    });
    for (HeapScan& heap : scan.heaps) {
        const auto& info = heap.info;
        // The free slots, by the free list. A slot that was never used is in it too.
        heap.free.resize(info.slot_count);
        for (const void* node = info.free_head; node != nullptr;) {
            const u64 offset = reinterpret_cast<u64>(node) - info.start;
            const u64 slot = offset / info.object_size;
            if (offset >= info.object_size * info.slot_count || offset % info.object_size != 0 ||
                heap.free[slot]) {
                heap.list_ok = false;
                break;
            }
            heap.free[slot] = true;
            std::memcpy(std::addressof(node), node, sizeof(node));
        }
        const size_t words = info.object_size / sizeof(u64);
        heap.fields.resize(words);
        for (size_t slot = 0; slot < info.slot_count; ++slot) {
            if (heap.free[slot]) {
                continue;
            }
            ++heap.live;
            const u8* const object =
                reinterpret_cast<const u8*>(info.start) + slot * info.object_size;
            for (size_t word = 0; word < words; ++word) {
                u64 value;
                std::memcpy(std::addressof(value), object + word * sizeof(u64), sizeof(value));
                const auto by_range = Common::SaveState::KindByRange(value, scan.ranges);
                const WordKind kind = by_range ? *by_range : process.Classify(value);
                heap.fields[word].Add(kind);
            }
        }
    }
    return scan;
}

std::vector<bool> HostPointerWords(const KernelScan& scan, const u8* data, size_t size,
                                   u64* asked) {
    const ProcessMemory process{reinterpret_cast<u64>(&ScanKernelObjects)};
    std::vector<bool> host(size / sizeof(u64));
    u64 count = 0;
    for (size_t word = 0; word < host.size(); ++word) {
        u64 value;
        std::memcpy(std::addressof(value), data + word * sizeof(u64), sizeof(value));
        if (!Common::SaveState::KindByRange(value, scan.ranges)) {
            const WordKind kind = process.Classify(value);
            host[word] = kind == WordKind::Host || kind == WordKind::Module;
            ++count;
        }
    }
    if (asked != nullptr) {
        *asked += count;
    }
    return host;
}

NamedAnchors HostAnchorsAtStop(System& system, const Common::SaveState::GuestRanges& ranges) {
    NamedAnchors out;
    const auto add = [&out](std::string name, const void* base, size_t size) {
        out.names.push_back(std::move(name));
        out.anchors.push_back({reinterpret_cast<u64>(base), size});
    };
    auto& kernel = system.Kernel();
    add("KernelCore", std::addressof(kernel), 0);
    add("System", std::addressof(system), 0);
    add("DeviceMemory", std::addressof(system.DeviceMemory()), 0);
    // The two system resources of the kernel, and the three managers of each: a process, its
    // page table and a page group point at them.
    for (auto* const resource :
         {std::addressof(kernel.GetAppSystemResource()),
          std::addressof(kernel.GetSystemSystemResource())}) {
        const char* const which =
            resource == std::addressof(kernel.GetAppSystemResource()) ? "app" : "system";
        add(fmt::format("{} system resource", which), resource, 0);
        add(fmt::format("{} block info manager", which), resource->GetBlockInfoManagerPointer(), 0);
        add(fmt::format("{} memory block manager", which),
            resource->GetMemoryBlockSlabManagerPointer(), 0);
        add(fmt::format("{} page table manager", which), resource->GetPageTableManagerPointer(), 0);
    }

    // The kernel's capture has the blocks of every process in it. Nothing is copied.
    struct Blocks final : CaptureVisitor {
        void Raw(void* data, size_t size) override {
            blocks.emplace_back(data, size);
        }
        void Value(void*, size_t) override {}
        void Pointers(const PointerList&) override {}
        void Packed(const PackedValue&) override {}
        void Timer(const std::shared_ptr<Timing::EventType>&) override {}
        void NoFileForm(std::string_view) override {}
        std::vector<std::pair<const void*, size_t>> blocks;
    } visitor;
    {
        HostCapture capture{visitor};
        kernel.CaptureHostState(capture);
    }
    const size_t kernel_blocks = visitor.blocks.size();
    // The blocks of the services, for example the work buffer of the audio renderer, which
    // the renderer's own object points into.
    {
        HostCapture capture{visitor};
        CaptureServices(system, capture);
    }
    for (size_t index = 0; index < visitor.blocks.size(); ++index) {
        const auto& [base, size] = visitor.blocks[index];
        // A block in guest memory comes with the memory image.
        if (Common::SaveState::KindByRange(reinterpret_cast<u64>(base), ranges) !=
            Common::SaveState::WordKind::Guest) {
            add(index < kernel_blocks ? fmt::format("capture block {}", index)
                                      : fmt::format("service block {}", index - kernel_blocks),
                base, size);
        }
    }
    return out;
}

std::vector<std::pair<size_t, size_t>> ArenaPointerFields(System& system, const KernelScan& scan) {
    std::vector<std::pair<size_t, size_t>> fields;
    Kernel::KProcess* const game = system.Kernel().ApplicationProcess();
    if (game == nullptr) {
        return fields;
    }
    const u64 address =
        reinterpret_cast<u64>(std::addressof(game->GetPageTable().GetImpl().fastmem_arena));
    for (size_t index = 0; index < scan.heaps.size(); ++index) {
        const auto& info = scan.heaps[index].info;
        const u64 offset = address - info.start;
        if (offset < info.object_size * info.slot_count) {
            fields.emplace_back(index, offset % info.object_size / sizeof(u64));
        }
    }
    return fields;
}

} // namespace Core::SaveState
