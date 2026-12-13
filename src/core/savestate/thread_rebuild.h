// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <nlohmann/json.hpp>

namespace Core {
class System;
}

namespace Core::SaveState {

/// The wait lists of the objects that the game's threads wait on (svc 0x18), as data for the
/// file of a state for a later boot: for each object its waiting threads in their order, all
/// as offsets in guest memory. A wait list is a linked list of nodes on host stacks, so its
/// order is in no kernel object. The machine must be stopped.
[[nodiscard]] nlohmann::json WaitListsAtStop(System& system);

/// After the kernel of another boot was put into this machine (LoadKernelImageAtStop): gives
/// each thread of the game a host stack and a wait queue object by its kind, and makes the wait
/// lists of the objects from `wait_lists` (of WaitListsAtStop in the saving boot). The kinds: a
/// thread in guest code, a sleep (svc 0x0b), a wait for an address (0x34), a wait on a
/// condition variable (0x1c), a wait on objects (0x18), a wait for a lock (0x1a) and a service
/// call (0x21). A thread of another kind keeps its state. When its wait ends, a rebuilt thread
/// starts on its new stack, does what its system call would do after the wait, and goes on in
/// guest code. The wait lists are data of a file: an object or a thread in it must be one that a
/// waiting thread of this machine names, or the report has a problem and no thread is
/// changed. The machine must be stopped. It makes no stop of its own.
[[nodiscard]] nlohmann::json RebuildThreadsAfterLoad(System& system,
                                                     const nlohmann::json& wait_lists);

} // namespace Core::SaveState
