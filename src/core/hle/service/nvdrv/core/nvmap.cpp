// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2022 Skyline Team and Contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <set>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/heap_mapper.h"
#include "core/hle/service/nvdrv/core/nvmap.h"
#include "core/memory.h"
#include "core/savestate/host_capture.h"
#include "video_core/host1x/host1x.h"

using Core::Memory::LICHII_PAGESIZE;
constexpr size_t BIG_PAGE_SIZE = LICHII_PAGESIZE * 16;

namespace Service::Nvidia::NvCore {
NvMap::Handle::Handle(Kernel::KernelCore& kernel, u64 size_, Id id_)
    : size(size_), aligned_size(size), orig_size(size), id(id_), owner{kernel} {
    flags.raw = 0;
}

NvMap::Handle::~Handle() {
    if (device_shared) {
        const auto result = owner->GetPageTable().UnlockForDeviceAddressSpace(address, size);
        ASSERT(result.IsSuccess());
    }
}

NvResult NvMap::Handle::Alloc(Flags pFlags, u32 pAlign, u8 pKind, u64 pAddress,
                              const NvCore::Session& session) {
    std::scoped_lock lock(mutex);
    // Handles cannot be allocated twice
    if (allocated) {
        return NvResult::AccessDenied;
    }

    flags = pFlags;
    kind = pKind;
    align = pAlign < LICHII_PAGESIZE ? LICHII_PAGESIZE : pAlign;
    owner.SetObject(session.process);
    registration = session.registration;
    session_heap = session.mapper;
    // The creator's reference passes to the session that allocates; only an allocated handle can
    // be duplicated, so there is no other yet.
    session_dupes.clear();
    session_dupes[session.id.id] = dupes;

    // This flag is only applicable for handles with an address passed
    if (pAddress) {
        flags.keep_uncached_after_free.Assign(0);
    } else {
        LOG_CRITICAL(Service_NVDRV,
                     "Mapping nvmap handles without a CPU side address is unimplemented!");
    }

    size = Common::AlignUp(size, LICHII_PAGESIZE);
    aligned_size = Common::AlignUp(size, align);
    address = pAddress;
    allocated = true;

    return NvResult::Success;
}

NvResult NvMap::Handle::Duplicate(bool internal_session,
                                  std::optional<NvCore::SessionId> holder) {
    std::scoped_lock lock(mutex);
    // Unallocated handles cannot be duplicated as duplication requires memory accounting (in HOS)
    if (!allocated) [[unlikely]] {
        return NvResult::BadValue;
    }

    // Internal references belong to no guest session.
    if (internal_session) {
        internal_dupes++;
    } else {
        dupes++;
        if (holder) {
            ++session_dupes[holder->id];
        }
    }

    return NvResult::Success;
}

NvMap::NvMap(Container& core_, Tegra::Host1x::Host1x& host1x_) : host1x{host1x_}, core{core_} {}

namespace {
struct SavedPin {
    static constexpr bool plain_data = true;
    DAddr address;
    s64 count;
    s32 references;
    u32 in_heap;

    bool Valid() const {
        return references >= 0 && count >= 0 && (address || (!count && !in_heap));
    }
    bool Pending() const {
        return address && !count;
    }
};
static_assert(sizeof(SavedPin) == 24);

struct SavedHandle {
    SavedPin pin{};
    std::map<u64, s32> holders; ///< The guest references of each session (Handle::session_dupes)

    friend void Pack(Common::SaveState::Packer& out, const SavedHandle& handle) {
        Pack(out, handle.pin);
        Pack(out, handle.holders);
    }
    friend bool Unpack(Common::SaveState::Unpacker& in, SavedHandle& handle) {
        return Unpack(in, handle.pin) && Unpack(in, handle.holders);
    }
};
} // namespace

void NvMap::CapturePins(Core::SaveState::HostCapture& capture) {
    // The handles keep references to this boot's process. Low pins also have
    // a mapping in the Host1x address space. The GPU and SMMU maps load separately.
    std::scoped_lock lock{handles_lock, unmap_queue_lock};
    std::map<Handle::Id, std::array<u64, 12>> backing;
    const auto describe = [](const Handle& handle) {
        // FreeHandle clears the pins on the last guest release. Display owners
        // can still unpin the detached handle before the last display release.
        const bool in_heap = handle.heap != nullptr;
        const bool detached = !handle.d_address && !handle.dupes && !in_heap;
        const auto pins = detached && handle.pins < 0 ? 0 : handle.pins;
        return SavedPin{handle.d_address, pins, handle.dupes, in_heap};
    };
    bool valid = true;
    size_t pending_count{};
    for (const auto& [id, handle] : handles) {
        const auto pin = describe(*handle);
        valid &= pin.Valid() && pin.Pending() == handle->unmap_queue_entry.has_value();
        pending_count += pin.Pending();
        const auto* owner = handle->owner.GetPointerUnsafe();
        backing[id] = {handle->device_shared, handle->address, handle->size, handle->aligned_size,
                       handle->pin_virt_address, owner ? owner->GetProcessId() : 0,
                       handle->allocated, handle->orig_size, handle->align, handle->kind,
                       handle->flags.raw, static_cast<u64>(handle->internal_dupes)};
    }
    for (auto it = unmap_queue.begin(); it != unmap_queue.end(); ++it) {
        valid &= (*it)->unmap_queue_entry == it && handles.contains((*it)->id);
    }
    capture.Require("NVMap pin counts and unmap queue",
                    valid && pending_count == unmap_queue.size());
    capture.RequireSame("NVMap backing memory", backing);
    capture.State([&] { return next_handle_id.load(std::memory_order_relaxed); },
                  [&](u32 next) { next_handle_id.store(next, std::memory_order_relaxed); });

    using State = std::pair<std::map<Handle::Id, SavedHandle>, std::vector<Handle::Id>>;
    capture.PreparedState(
        [&] {
            State state;
            for (const auto& [id, handle] : handles) {
                state.first[id] = {describe(*handle), {handle->session_dupes.begin(),
                                                       handle->session_dupes.end()}};
            }
            for (const auto& handle : unmap_queue) {
                state.second.push_back(handle->id);
            }
            return state;
        },
        [&](State state) -> std::function<void()> {
            if (state.first.size() != handles.size()) {
                return {};
            }
            std::set<Handle::Id> pending;
            std::map<Handle::Id, std::shared_ptr<HeapMapper>> heaps;
            for (const auto& [id, saved] : state.first) {
                const auto& pin = saved.pin;
                if (!backing.contains(id) || !pin.Valid()) {
                    return {};
                }
                if (pin.in_heap && !(heaps[id] = handles.at(id)->session_heap.lock())) {
                    return {};
                }
                if (pin.Pending()) {
                    pending.insert(id);
                }
            }
            std::list<std::shared_ptr<Handle>> queue;
            for (const auto id : state.second) {
                if (!pending.erase(id)) {
                    return {};
                }
                queue.push_back(handles.at(id));
            }
            if (!pending.empty()) {
                return {};
            }
            // The caller holds both locks again when it installs this entry.
            return [this, saved = std::move(state.first), heaps = std::move(heaps),
                    queue = std::move(queue)]() mutable {
                for (auto& [id, handle] : handles) {
                    handle->unmap_queue_entry.reset();
                    const auto& [pin, holders] = saved.at(id);
                    handle->dupes = pin.references;
                    handle->d_address = pin.address;
                    handle->pins = pin.count;
                    handle->heap = heaps[id];
                    handle->session_dupes = {holders.begin(), holders.end()};
                }
                unmap_queue.swap(queue);
                for (auto it = unmap_queue.begin(); it != unmap_queue.end(); ++it) {
                    (*it)->unmap_queue_entry = it;
                }
            };
        });
}

void NvMap::AddHandle(std::shared_ptr<Handle> handle_description) {
    std::scoped_lock lock(handles_lock);

    handles.emplace(handle_description->id, std::move(handle_description));
}

void NvMap::UnmapHandle(Handle& handle_description) {
    // Remove pending unmap queue entry if needed
    if (handle_description.unmap_queue_entry) {
        unmap_queue.erase(*handle_description.unmap_queue_entry);
        handle_description.unmap_queue_entry.reset();
    }

    // Free and unmap the handle from Host1x GMMU
    if (handle_description.pin_virt_address) {
        host1x.gmmu_manager.Unmap(static_cast<GPUVAddr>(handle_description.pin_virt_address),
                            handle_description.aligned_size);
        host1x.Allocator().Free(handle_description.pin_virt_address,
                                static_cast<u32>(handle_description.aligned_size));
        handle_description.pin_virt_address = 0;
    }

    // Free and unmap the handle from the SMMU
    const size_t map_size = handle_description.aligned_size;
    if (!handle_description.heap) {
        auto& smmu = host1x.MemoryManager();
        size_t aligned_up = Common::AlignUp(map_size, BIG_PAGE_SIZE);
        smmu.Unmap(handle_description.d_address, map_size);
        smmu.Free(handle_description.d_address, static_cast<size_t>(aligned_up));
        handle_description.d_address = 0;
        return;
    }
    handle_description.heap->Unmap(handle_description.address, map_size);
    handle_description.heap.reset();
    handle_description.d_address = 0;
}

bool NvMap::TryRemoveHandle(const Handle& handle_description) {
    // No dupes left, we can remove from handle map
    if (handle_description.dupes == 0 && handle_description.internal_dupes == 0) {
        std::scoped_lock lock(handles_lock);

        auto it{handles.find(handle_description.id)};
        if (it != handles.end()) {
            handles.erase(it);
        }

        return true;
    } else {
        return false;
    }
}

NvResult NvMap::CreateHandle(u64 size, std::shared_ptr<NvMap::Handle>& result_out) {
    if (!size) [[unlikely]] {
        return NvResult::BadValue;
    }

    u32 id{next_handle_id.fetch_add(HandleIdIncrement, std::memory_order_relaxed)};
    auto handle_description{std::make_shared<Handle>(host1x.System().Kernel(), size, id)};
    AddHandle(handle_description);

    result_out = handle_description;
    return NvResult::Success;
}

std::shared_ptr<NvMap::Handle> NvMap::GetHandle(Handle::Id handle) {
    std::scoped_lock lock(handles_lock);
    try {
        return handles.at(handle);
    } catch (std::out_of_range&) {
        return nullptr;
    }
}

DAddr NvMap::GetHandleAddress(Handle::Id handle) {
    std::scoped_lock lock(handles_lock);
    try {
        return handles.at(handle)->d_address;
    } catch (std::out_of_range&) {
        return 0;
    }
}

DAddr NvMap::PinHandle(NvMap::Handle::Id handle, bool low_area_pin) {
    auto handle_description{GetHandle(handle)};
    if (!handle_description) [[unlikely]] {
        return 0;
    }

    std::scoped_lock lock(handle_description->mutex);
    if (!handle_description->registration) {
        LOG_ERROR(Service_NVDRV, "Handle {} can't be mapped before it is allocated", handle);
        return 0;
    }
    const auto map_low_area = [&] {
        if (handle_description->pin_virt_address == 0) {
            u32 address = host1x.Allocator().Allocate(u32(handle_description->aligned_size));
            if (address == 0) {
                LOG_ERROR(Service_NVDRV, "Handle {} doesn't fit in the low area", handle);
                return false;
            }
            host1x.gmmu_manager.Map(GPUVAddr(address), handle_description->d_address, handle_description->aligned_size);
            handle_description->pin_virt_address = address;
        }
        return true;
    };
    if (!handle_description->pins) {
        // If we're in the unmap queue we can just remove ourselves and return since we're already
        // mapped
        {
            // Lock now to prevent our queue entry from being removed for allocation in-between the
            // following check and erase
            std::scoped_lock queueLock(unmap_queue_lock);
            if (handle_description->unmap_queue_entry) {
                if (low_area_pin && !map_low_area()) {
                    return 0;
                }
                unmap_queue.erase(*handle_description->unmap_queue_entry);
                handle_description->unmap_queue_entry.reset();

                if (low_area_pin) {
                    handle_description->pins++;
                    return static_cast<DAddr>(handle_description->pin_virt_address);
                }

                handle_description->pins++;
                return handle_description->d_address;
            }
        }

        using namespace std::placeholders;
        // If not then allocate some space and map it
        DAddr address{};
        auto& smmu = host1x.MemoryManager();
        const VAddr vaddress = handle_description->address;
        const size_t map_size = handle_description->aligned_size;
        if (auto heap = handle_description->session_heap.lock();
            heap && heap->IsInBounds(vaddress, map_size)) {
            handle_description->d_address = heap->Map(vaddress, map_size);
            handle_description->heap = std::move(heap);
        } else {
            size_t aligned_up = Common::AlignUp(map_size, BIG_PAGE_SIZE);
            while ((address = smmu.Allocate(aligned_up)) == 0) {
                // Free handles until the allocation succeeds
                std::scoped_lock queueLock(unmap_queue_lock);
                if (auto freeHandleDesc{unmap_queue.front()}) {
                    // Handles in the unmap queue are guaranteed not to be pinned so don't bother
                    // checking if they are before unmapping
                    std::scoped_lock freeLock(freeHandleDesc->mutex);
                    if (handle_description->d_address)
                        UnmapHandle(*freeHandleDesc);
                } else {
                    LOG_CRITICAL(Service_NVDRV, "Ran out of SMMU address space!");
                }
            }

            handle_description->d_address = address;
            smmu.Map(address, vaddress, map_size, *handle_description->registration, true);
        }
    }

    if (low_area_pin && !map_low_area()) {
        if (!handle_description->pins) {
            std::scoped_lock queueLock(unmap_queue_lock);
            UnmapHandle(*handle_description);
        }
        return 0;
    }

    handle_description->pins++;
    if (low_area_pin) {
        return static_cast<DAddr>(handle_description->pin_virt_address);
    }
    return handle_description->d_address;
}

void NvMap::UnpinHandle(Handle::Id handle) {
    auto handle_description{GetHandle(handle)};
    if (!handle_description) {
        return;
    }

    std::scoped_lock lock(handle_description->mutex);
    if (--handle_description->pins < 0) {
        LOG_WARNING(Service_NVDRV, "Pin count imbalance detected!");
    } else if (!handle_description->pins) {
        std::scoped_lock queueLock(unmap_queue_lock);

        // Add to the unmap queue allowing this handle's memory to be freed if needed
        unmap_queue.push_back(handle_description);
        handle_description->unmap_queue_entry = std::prev(unmap_queue.end());
    }
}

void NvMap::DuplicateHandle(Handle::Id handle, bool internal_session) {
    auto handle_description{GetHandle(handle)};
    if (!handle_description) {
        LOG_CRITICAL(Service_NVDRV, "Unregistered handle!");
        return;
    }

    auto result = handle_description->Duplicate(internal_session);
    if (result != NvResult::Success) {
        LOG_CRITICAL(Service_NVDRV, "Could not duplicate handle!");
    }
}

std::optional<NvMap::FreeInfo> NvMap::FreeHandle(Handle::Id handle, bool internal_session,
                                                 std::optional<NvCore::SessionId> holder) {
    if (auto handle_description = GetHandle(handle)) {
        std::scoped_lock lock(handle_description->mutex);

        if (internal_session) {
            if (--handle_description->internal_dupes < 0)
                LOG_WARNING(Service_NVDRV, "Internal duplicate count imbalance detected!");
        } else {
            if (holder) {
                auto& held = handle_description->session_dupes;
                const auto it = held.find(holder->id);
                if (it == held.end()) {
                    LOG_WARNING(Service_NVDRV, "Session {} frees handle {}, which it does not hold",
                                holder->id, handle);
                    return std::nullopt;
                }
                if (--it->second <= 0) {
                    held.erase(it);
                }
            }
            if (--handle_description->dupes < 0) {
                LOG_WARNING(Service_NVDRV, "User duplicate count imbalance detected!");
            } else if (handle_description->dupes == 0) {
                // Force unmap the handle
                if (handle_description->d_address) {
                    std::scoped_lock queueLock(unmap_queue_lock);
                    UnmapHandle(*handle_description);
                }

                handle_description->pins = 0;
            }
        }

        // Try to remove the shared ptr to the handle from the map, if nothing else is using the
        // handle then it will now be freed when `handle_description` goes out of scope
        if (TryRemoveHandle(*handle_description)) {
            LOG_DEBUG(Service_NVDRV, "Removed nvmap handle: {}", handle);
        } else {
            LOG_DEBUG(Service_NVDRV,
                      "Tried to free nvmap handle: {} but didn't as it still has duplicates",
                      handle);
        }

        return FreeInfo{
            .address = handle_description->address,
            .size = handle_description->size,
            .was_uncached = handle_description->flags.map_uncached.Value() != 0,
        };
    }
    return std::nullopt;
}

std::vector<std::shared_ptr<NvMap::Handle>> NvMap::UnmapAllHandles(NvCore::SessionId session_id) {
    auto handles_copy = [&] {
        std::scoped_lock lk{handles_lock};
        return handles;
    }();
    const auto session_heap = core.GetSession(session_id)->mapper;

    std::vector<std::shared_ptr<Handle>> released;
    for (auto& [id, handle] : handles_copy) {
        {
            std::scoped_lock lk{handle->mutex};
            const auto it = handle->session_dupes.find(session_id.id);
            const s32 held = it != handle->session_dupes.end() ? it->second : 0;
            if (it != handle->session_dupes.end()) {
                handle->session_dupes.erase(it);
            }
            if (handle->heap && handle->heap == session_heap && handle->pins <= 0) {
                // Mapped with nobody using it: not worth keeping the session's whole heap area.
                std::scoped_lock queue_lock{unmap_queue_lock};
                UnmapHandle(*handle);
            }
            if (held <= 0 || handle->dupes <= 0) {
                continue;
            }
            // The process is gone, and with it the references it took with FromId and never freed
            // (a library applet exits with the system shared buffer's imported). One left here
            // kept the handle, its process and all of the process's memory for good. Other
            // sessions' references stay; FreeHandle drops this session's last one.
            handle->dupes = (std::max)(handle->dupes - held, 0) + 1;
        }
        FreeHandle(id, false);
        released.push_back(std::move(handle));
    }
    return released;
}

} // namespace Service::Nvidia::NvCore
