// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>

#include "common/common_types.h"
#include "core/savestate/service_gate.h"
#include "core/savestate/stop_point.h"

namespace Core {
class System;
}

namespace Core::SaveState {

class StorePrefill;

/// At a stop, before a save or a load reads or changes anything: waits until the GPU's fence
/// thread ran its pending work and the pending read downloads landed (downloads and query
/// reports to guest memory, syncpoint signals to kernel events). The fence thread is outside
/// the stop: without the wait its work can write guest memory while a save reads it or after
/// a load wrote it. The fence and present waits share a five second budget. A submitted driver
/// call can delay the Busy refusal until it returns.
double WaitFenceWork(System& system, StopPoint& stop);

/// A save or a load that was refused for a reason that a frontend tells the player. The other
/// refusals are plain std::runtime_error.
class Refusal : public std::runtime_error {
public:
    enum class Kind {
        Busy,    ///< The machine did not reach a quiet stop in time. A later try can work
        Changed, ///< A load: the machine changed since the save in a way a load cannot put back
        Storage, ///< A state file could not be written or read
        /// The game holds something now that a state cannot hold, for example the images of
        /// a movie that plays at a save, or a Joy-Con 2 mouse session. Another moment can work
        Moment,
        /// A load: the game would write its saves into another folder than at the save. The
        /// player can allow it.
        SaveFolder,
    };

    Refusal(Kind kind_, const std::string& text) : std::runtime_error{text}, kind{kind_} {}

    Kind kind;
};

/// The save state module of one System: the service gate, one save or load at a time, and the
/// pre-fill of the store. It lives as long as the System, because the service loops use its
/// gate from their start to their end. The saves and loads are SaveStateFiles and
/// LoadStateFiles (file_state.h).
class Manager {
public:
    explicit Manager(System& system_);
    ~Manager();

    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;

    /// A game has loaded: the kernel is up.
    void Start();
    /// The game shuts down. Opens the gate, so no service loop is held while the services close.
    /// It waits for a save or a load that runs, and each later one is refused until the next
    /// Start.
    void Stop();
    /// After the kernel shut down: the gate forgets the loop threads that ended with it.
    void AfterShutdown();

    [[nodiscard]] ServiceGate& Gate() {
        return gate;
    }

    /// Held by a save or a load of state files (SaveStateFiles, LoadStateFiles) for its whole
    /// run: Stop, at the shutdown of the game, waits for it. Throws std::runtime_error when no
    /// game runs, and with single-core emulation: a load rebuilds the game's threads for
    /// multicore timing only.
    /// Throws a Refusal (Busy) while HoldThreads is held.
    [[nodiscard]] std::pair<std::unique_lock<std::mutex>, std::unique_lock<std::mutex>>
    FileSession();

    /// Held by code outside the game that keeps references on the game's threads (a bug report):
    /// a save would store the references, and a load puts the saved counts back, so the close
    /// after it would take one that is not there. Not locked while a save or a load runs. Stop
    /// does not wait for it.
    [[nodiscard]] std::unique_lock<std::mutex> HoldThreads() {
        return std::unique_lock{threads, std::try_to_lock};
    }

    /// The pre-fill of the store of the game's slots.
    [[nodiscard]] StorePrefill& Prefill() {
        return *prefill;
    }

private:
    System& system;
    ServiceGate gate;
    /// One save state operation at a time.
    std::mutex operation;
    /// References on the game's threads: a save or a load, or HoldThreads. Taken after operation.
    std::mutex threads;
    /// Between Start and Stop. Needs operation.
    bool started{};
    std::unique_ptr<StorePrefill> prefill;
};

} // namespace Core::SaveState
