// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The host-side state of kernel classes, for a save state. Each function here is a
// member of a kernel class, declared in that class's header. The lists of members are kept in
// this file, so the kernel files have one declaration each.
//
// The rule for each member:
// - Plain data, pointers to objects that stay, and locks that nobody holds at a stop point are
//   copied as bytes (Object).
// - A buffer on the host heap that keeps its size has its contents copied (Buffer).
// - A container that can grow is copied as a value (Copy).

#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

#include "common/fiber.h"
#include "core/hle/kernel/global_scheduler_context.h"
#include "core/hle/kernel/k_dynamic_page_manager.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_page_heap.h"
#include "core/hle/kernel/k_page_table_slab_heap.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/savestate/host_capture.h"

namespace Kernel {

void KPageHeap::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // The bitmaps of free pages. The blocks hold pointers into this buffer. Its words are
    // bits, and a word of bits can have the value of an address: plain data.
    capture.PlainBuffer(m_management_data);
}

void KMemoryManager::Impl::CaptureHostState(Core::SaveState::HostCapture& capture) {
    m_heap.CaptureHostState(capture);
    capture.PlainBuffer(m_page_reference_counts);
}

void KMemoryManager::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // The address of each manager's management region is in the kernel's linear region, which
    // is at another place in each boot. The kernel turns it into a physical address with this
    // boot's offset. The region is at one physical place in every boot, so at a load from a
    // file this boot's address stays.
    auto regions = std::make_shared<std::vector<KVirtualAddress>>();
    capture.OnLoad([this, regions] {
        for (size_t i = 0; i < m_num_managers; ++i) {
            regions->push_back(m_managers[i].GetManagementRegion());
        }
    });
    // The whole object: the pool locks, the heaps with their block tables and random state.
    ForEachHostMember([&capture](void* at, size_t size) { capture.HostMember(at, size); });
    capture.Object(*this);
    capture.OnLoad([this, regions] {
        for (size_t i = 0; i < m_num_managers && i < regions->size(); ++i) {
            m_managers[i].SetManagementRegionAfterLoad((*regions)[i]);
        }
    });
    for (size_t i = 0; i < m_num_managers; ++i) {
        m_managers[i].CaptureHostState(capture);
    }
}

void KPageTableSlabHeap::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // The reference counts of the page table pages.
    capture.PlainBuffer(m_ref_counts);
}

void KDynamicPageManager::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // The whole object, then the pages it hands out: memory blocks, block infos and page table
    // pages of every process live in them.
    capture.Object(*this);
    // Memory blocks, block infos and page table pages. Their pointers are to each other, in
    // this buffer, which is an anchor. Their other words are numbers: addresses of the game,
    // page counts, table entries.
    capture.ClosedBuffer(m_backing_memory);
    // The tail of those pages is the bit map of free pages: bits, not addresses. It comes again
    // as plain bytes, over what the raw block left there.
    const auto [bitmap_at, bitmap_size] = ManagementRange();
    capture.Plain(m_backing_memory.data() + bitmap_at, bitmap_size);
}

void GlobalSchedulerContext::CaptureHostState(Core::SaveState::HostCapture& capture) {
    capture.Object(m_priority_queue);
    capture.Copy(m_woken_dummy_threads);
    capture.Copy(m_thread_list);
    capture.PlainObject(m_has_starved_workers);
}

void KScheduler::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // At a stop point the core runs its idle thread, at the save and at the load. These members
    // name threads and a time on the guest clock, so they go back with the rest.
    capture.Object(m_state);
    capture.PlainObject(m_last_context_switch_time);
    capture.Object(m_switch_cur_thread);
    capture.Object(m_switch_highest_priority_thread);
    capture.Object(m_switch_from_schedule);
}

bool KThread::ReadWaitObjects(const u8* slot, std::vector<u64>& objects) {
    // Read bytes only. The pointers and host members belong to the saving process.
    ThreadState state{};
    u32 svc_plus_one{};
    static_assert(sizeof(state) == sizeof(m_thread_state));
    static_assert(sizeof(svc_plus_one) == sizeof(m_current_svc_plus_one));
    std::memcpy(&state, slot + offsetof(KThread, m_thread_state), sizeof(state));
    std::memcpy(&svc_plus_one, slot + offsetof(KThread, m_current_svc_plus_one), sizeof(svc_plus_one));
    objects.clear();
    if ((state & ThreadState::Mask) != ThreadState::Waiting || svc_plus_one != 0x18 + 1) {
        return true;
    }
    u64 count{};
    std::memcpy(&count, slot + offsetof(KThread, m_thread_context) +
                            offsetof(Svc::ThreadContext, r) + 2 * sizeof(u64), sizeof(count));
    if (static_cast<u32>(count) > Svc::ArgumentHandleCountMax) {
        return false;
    }
    objects.resize(static_cast<u32>(count));
    if (!objects.empty()) {
        std::memcpy(objects.data(), slot + offsetof(KThread, m_sync_object_buffer),
                    objects.size() * sizeof(u64));
    }
    return true;
}

void KThread::DetachHostState() {
    std::destroy_at(std::addressof(m_host_context));
    std::destroy_at(std::addressof(m_pending_started_threads));
    std::destroy_at(std::addressof(m_wait_objects_for_debugging));
}

void KThread::MakeHostMembers() {
    std::construct_at(std::addressof(m_host_context));
    std::construct_at(std::addressof(m_pending_started_threads));
    std::construct_at(std::addressof(m_wait_objects_for_debugging));
    std::construct_at(std::addressof(m_nx2_stats));
    m_native_execution_parameters.native_context = nullptr;
    std::construct_at(std::addressof(m_context_guard));
    std::construct_at(std::addressof(m_dummy_thread_mutex));
    std::construct_at(std::addressof(m_dummy_thread_cv));
}

void KProcess::CaptureHostState(Core::SaveState::HostCapture& capture) {
    if (m_system_resource != nullptr && m_system_resource->IsSecureResource()) {
        static_cast<KSecureSystemResource*>(m_system_resource)->CaptureHostState(capture);
    }
}

bool KProcess::HasConsistentPageBitmap() const {
    return m_system_resource == nullptr || !m_system_resource->IsSecureResource() ||
           static_cast<const KSecureSystemResource*>(m_system_resource)
               ->GetDynamicPageManager()
               .HasConsistentBitmap();
}

} // namespace Kernel
