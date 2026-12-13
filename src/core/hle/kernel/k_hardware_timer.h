// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/kernel/k_hardware_timer_base.h"

namespace Core::Timing {
struct EventType;
} // namespace Core::Timing

namespace Kernel {

class KHardwareTimer : /* public KInterruptTask, */ public KHardwareTimerBase {
public:
    explicit KHardwareTimer(KernelCore& kernel) : KHardwareTimerBase{kernel} {}

    // Public API.
    void Initialize();
    void Finalize();

    s64 GetTick() const;

    void RegisterAbsoluteTask(KTimerTask* task, s64 task_time) {
        KScopedDisableDispatch dd{m_kernel};
        KScopedSpinLock lk{this->GetLock()};

        if (this->RegisterAbsoluteTaskImpl(task, task_time)) {
            if (task_time <= m_wakeup_time) {
                this->EnableInterrupt(task_time);
            }
        }
    }

    /// The member that belongs to the host process (see KThread::ForEachHostMember).
    template <typename F>
    void ForEachHostMember(F&& each) {
        each(std::addressof(m_event_type), sizeof(m_event_type));
    }
    /// The core timing event of the timer, for a save state (HostCapture::Timer).
    [[nodiscard]] const std::shared_ptr<Core::Timing::EventType>& TimerEvent() const {
        return m_event_type;
    }

    /// The time of the next wake-up, a number on the guest clock. A save state takes it as
    /// plain data after the raw copy of this object.
    s64& WakeupTimeForSaveState() {
        return m_wakeup_time;
    }

private:
    void EnableInterrupt(s64 wakeup_time);
    void DisableInterrupt();
    bool GetInterruptEnabled();
    void DoTask();

private:
    // Absolute time in nanoseconds
    s64 m_wakeup_time{(std::numeric_limits<s64>::max)()};
    std::shared_ptr<Core::Timing::EventType> m_event_type{};
};

} // namespace Kernel
