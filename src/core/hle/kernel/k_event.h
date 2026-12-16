// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

#include <functional>

#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/slab_helpers.h"

namespace Kernel {

class KernelCore;
class KReadableEvent;
class KProcess;

class KEvent final : public KAutoObjectWithSlabHeapAndContainer<KEvent, KAutoObjectWithList> {
    KERNEL_AUTOOBJECT_TRAITS(KEvent, KAutoObject);

public:
    explicit KEvent(KernelCore& kernel);
    ~KEvent() override;

    void Initialize(KernelCore& kernel, KProcess* owner);

    void Finalize(KernelCore& kernel) override;

    bool IsInitialized() const override {
        return m_initialized;
    }

    uintptr_t GetPostDestroyArgument() const override {
        return reinterpret_cast<uintptr_t>(m_owner);
    }

    KProcess* GetOwner() const override {
        return m_owner;
    }

    static constexpr bool IsWaitObjectOffset(size_t offset) {
        return offset == offsetof(KEvent, m_readable_event);
    }

    KReadableEvent& GetReadableEvent() {
        return m_readable_event;
    }

    static void PostDestroy(KernelCore& kernel, uintptr_t arg);

    Result Signal(KernelCore& kernel);
    Result Clear(KernelCore& kernel);

    /// Runs after every Signal, outside the scheduler lock, until the event is finalized. A
    /// service that hands this event's writable side to a client learns of each signal this way,
    /// as the bsd sysmodule does for its NoSfEventFd triggers. Set before the event is shared.
    void SetSignalCallback(std::function<void()> callback) {
        m_signal_callback = std::move(callback);
    }

    void OnReadableEventDestroyed() {
        m_readable_event_destroyed = true;
    }

    /// A number that no other event made in this run of Lichii has. A save state compares it:
    /// an object is known by its address, and after a destroyed event the slot of an event of
    /// the save can hold another event.
    [[nodiscard]] u64 Serial() const {
        return m_serial;
    }
    /// A kernel image of another run brought events with the serial numbers of that run: the
    /// next event gets a number over `serial`.
    static void KeepSerialsOver(u64 serial) {
        u64 last = s_last_serial.load(std::memory_order_relaxed);
        while (last < serial &&
               !s_last_serial.compare_exchange_weak(last, serial, std::memory_order_relaxed)) {
        }
    }

private:
    /// The last serial number that was given.
    static inline std::atomic<u64> s_last_serial{};

    KReadableEvent m_readable_event;
    KProcess* m_owner{};
    std::function<void()> m_signal_callback;
    u64 m_serial{};
    bool m_initialized{};
    bool m_readable_event_destroyed{};
};

} // namespace Kernel
