// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>

#include "common/common_types.h"

namespace Core {
class System;
}

namespace Kernel {
class KernelCore;
class KEvent;
class KProcess;
class KReadableEvent;
} // namespace Kernel

namespace Service::KernelHelpers {

class ServiceContext {
public:
    ServiceContext(Core::System& system_, std::string name_);
    ~ServiceContext();

    /// A context has its number among the contexts of its name, and gives it back at its end.
    ServiceContext(const ServiceContext&) = delete;
    ServiceContext& operator=(const ServiceContext&) = delete;

    Kernel::KEvent* CreateEvent(std::string&& name);

    void CloseEvent(Kernel::KEvent* event);
    /// Drops the host names of an event that is gone: destroyed, or replaced by a load.
    static void ForgetEvent(const Kernel::KEvent* event, const Kernel::KReadableEvent* readable);

    /// Name an event was created with (debugger handle listing); empty when unknown.
    static std::string GetEventName(const Kernel::KEvent* event);

    Kernel::KernelCore& kernel;
    Kernel::KProcess* process{};
    bool process_created{false};

private:
    /// "<name>#<number>": the number is the lowest one that no live context of this name in a
    /// process of this name had when this one was made.
    std::string identity;
    std::string number_key;
    u32 number{};
};

/// The name a service gave an event (EDEN_NX2_SVC_TRACE shows the handles a thread waits on).
std::string DebugEventName(const Kernel::KReadableEvent* event);

/// Gives a name to an event that was not made by a ServiceContext. A save state for a later
/// boot knows an event by its owner and its name: the slot of an event is not the same in two
/// boots. The name goes away when the event is destroyed (KEvent::Finalize).
void SetDebugEventName(const Kernel::KReadableEvent* event, std::string name);
void ClearDebugEventName(const Kernel::KReadableEvent* event);

/// "<name of the process of this thread>:<what>", a name for an event with no owner process.
std::string CurrentProcessEventName(Kernel::KernelCore& kernel, std::string_view what);

/// What an event with a name is in every boot. Empty for an event with no name.
///
/// An event of a ServiceContext: "<context name>#<context number>:<event name>#<event number>".
/// The event number is the lowest one that no live event of this name of this context had
/// when the event was made, and the context number is the same among the live contexts of
/// this name in processes of one name. So two boots give one identity to an event when the
/// code made the same contexts, and in each context the same events of a name, in the same
/// order. That holds for members that a constructor makes one after the other, and for the
/// service objects of sessions that the game opens in one order. A maker that has a number
/// of its own that the game or the GPU state knows (a stream id, a channel id) puts it into
/// the name.
///
/// An event that SetDebugEventName named: "<name>#<number> of <count>". The count is how many
/// events got this name since the boot, and the number is the place in the order in which they
/// were made. Only "#0 of 1" is a sure identity.
std::string DebugEventIdentity(const Kernel::KReadableEvent* event);

/// A number for one of several live things of one kind (`key`): the lowest one that no live
/// one has. For a maker that must fix the identity of a context before it makes the context:
/// a service object that makes its event at the first use takes the number at its own start,
/// so the identity follows from the order of the objects and not of the requests.
u32 TakeLiveNumber(const std::string& key);
void GiveLiveNumber(const std::string& key, u32 number);

/// Gives an event that came with a save state of another boot the identity that it had there:
/// `identity` is what DebugEventIdentity gave in that boot, and `owner` the name of the event's
/// owner process. A later save then names the event as its own boot did, and the number is
/// taken while the event lives. An identity that is not of one of the two forms changes nothing.
void AdoptDebugEventIdentity(const Kernel::KReadableEvent* event, std::string_view owner,
                             std::string_view identity);

/// A new boot has no named events and counts from zero.
void ResetDebugEventNames();

/// Identifies one run of the event name counters.
std::string DebugEventEpoch();

} // namespace Service::KernelHelpers
