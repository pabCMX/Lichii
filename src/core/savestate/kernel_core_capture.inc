// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Included at the end of core/hle/kernel/kernel.cpp, because KernelCore::Impl is private to that
// file. The host-side state of the kernel for a save state: see
// core/savestate/kernel_capture.cpp for the rules.

#include <memory>
#include <optional>
#include <vector>

#include "core/savestate/host_capture.h"

namespace Kernel {

void KernelCore::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // The slab heaps: the free list of each kernel object class. At a load from a file a heap
    // in the slab region keeps its own start and end: it is at one place in every boot, the
    // file's start is also the address of the object at its first slot, which can go to
    // another slot in this boot, and its end can be the start of the next heap. A heap that
    // the kernel took from the page pools (the page buffers) goes to the file's place, and its
    // start and end come from the file.
    using HeapBounds = KSlabHeapBase<false>::Bounds;
    const auto bounds = std::make_shared<std::vector<std::optional<HeapBounds>>>();
    capture.OnLoad([this, bounds] {
        const auto slab_begin = reinterpret_cast<uintptr_t>(
            impl->system.DeviceMemory().GetPointer<u8>(Core::DramMemoryMap::SlabHeapBase));
        const size_t slab_size = MemoryLayout().GetSlabRegion().GetSize();
        bounds->clear();
        slab_heap_container->ForEach([&](const char*, const auto& heap) {
            const HeapBounds own = heap.GetBounds();
            bounds->push_back(own.start - slab_begin < slab_size ? std::optional{own}
                                                                 : std::nullopt);
        });
    });
    capture.Object(*slab_heap_container);
    capture.OnLoad([this, bounds] {
        size_t index = 0;
        slab_heap_container->ForEach([&bounds, &index](const char*, auto& heap) {
            if (const auto& own = (*bounds)[index++]) {
                heap.SetBoundsAfterLoad(*own);
            }
        });
    });
    capture.Object(impl->page_buffer_slab_heap);

    // Guest physical memory: the page heaps and the page reference counts.
    impl->memory_manager->CaptureHostState(capture);

    // The dynamic pages and the slab heaps on them: memory blocks, block infos, page tables.
    impl->resource_manager_page_manager->CaptureHostState(capture);
    const auto host_member = [&capture](void* at, size_t size) { capture.HostMember(at, size); };
    impl->page_table_heap->ForEachHostMember(host_member);
    capture.Object(*impl->page_table_heap);
    impl->page_table_heap->CaptureHostState(capture);
    capture.Object(*impl->app_memory_block_heap);
    capture.Object(*impl->sys_memory_block_heap);
    capture.Object(*impl->block_info_heap);

    // Lists of objects. Their nodes are inside the kernel objects.
    capture.Object(*impl->global_object_list_container);
    capture.Object(*impl->object_name_global_data);
    impl->hardware_timer->ForEachHostMember(host_member);
    capture.Object(*impl->hardware_timer);
    capture.PlainObject(impl->hardware_timer->WakeupTimeForSaveState());
    capture.Timer(impl->hardware_timer->TimerEvent());
    capture.Timer(impl->preemption_event);
    impl->global_scheduler_context->CaptureHostState(capture);
    for (auto& scheduler : impl->schedulers) {
        scheduler->CaptureHostState(capture);
    }

    // Id counters.
    capture.Object(impl->next_object_id);
    capture.Object(impl->next_kernel_process_id);
    capture.Object(impl->next_user_process_id);
    capture.Object(impl->next_thread_id);

    // The registries of objects, each under its lock.
    {
        std::scoped_lock lk{impl->registered_objects_lock};
        capture.Copy(impl->registered_objects);
    }
    {
        std::scoped_lock lk{impl->registered_in_use_objects_lock};
        capture.Copy(impl->registered_in_use_objects);
    }
    {
        std::scoped_lock lk{impl->process_list_lock};
        // The list first: a visitor that reads a file puts the file's list here, and the walk
        // below must then go over that one.
        capture.Copy(impl->process_list);
        // A process with its own system resource keeps its memory blocks in that resource's
        // dynamic pages, not in the shared ones above. Without them a load keeps the memory
        // map records of the time of the load.
        for (KProcess* process : impl->process_list) {
            process->CaptureHostState(capture);
        }
    }
}

size_t KernelCore::CountInconsistentPageBitmaps() {
    size_t count = impl->memory_manager->CountInconsistentBitmaps();
    count += impl->resource_manager_page_manager->HasConsistentBitmap() ? 0 : 1;
    std::scoped_lock lk{impl->process_list_lock};
    for (const KProcess* process : impl->process_list) {
        count += process->HasConsistentPageBitmap() ? 0 : 1;
    }
    return count;
}

} // namespace Kernel
