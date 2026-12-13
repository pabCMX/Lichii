// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "common/common_types.h"

namespace Core::SaveState {

/// State that a service holds on the host only, which no save state keeps: a movie that
/// decodes, buffers that the display releases through fences. A service registers a check
/// while it can hold such state. A save refuses while a check gives a reason. A load replaces
/// the machine: it ends such state where the service can (its End), and refuses where it cannot
/// (RequireNoHostOnlyState, EndHostOnlyStateForLoad).
class HostOnlyChecks {
public:
    /// Gives the reason, or nothing when the service holds no such state now. It runs at a
    /// stop, on the thread of the save or the load, and takes the service's own locks.
    using Check = std::function<std::optional<std::string>()>;
    /// Ends the state for a load, at its stop, before the load changes anything. Returns false
    /// when it could not: the load refuses then. Empty: the state cannot be ended.
    using End = std::function<bool()>;

    /// Registers a check until Unregister with the returned id.
    [[nodiscard]] u64 Register(Check check, End end = {}) {
        std::scoped_lock lock{mutex};
        checks.emplace(++last_id, Entry{std::move(check), std::move(end)});
        return last_id;
    }

    void Unregister(u64 id) {
        std::scoped_lock lock{mutex};
        checks.erase(id);
    }

    /// The reason of the first check that gives one.
    [[nodiscard]] std::optional<std::string> FirstReason() {
        std::scoped_lock lock{mutex};
        for (const auto& [id, entry] : checks) {
            if (auto reason = entry.check()) {
                return reason;
            }
        }
        return std::nullopt;
    }

    /// For a load: the reason of the first state that cannot be ended, and else ends each state
    /// that gives a reason and returns the reason of the first one that is left. A load that
    /// refuses ends nothing for a state that cannot be ended.
    [[nodiscard]] std::optional<std::string> EndForLoad() {
        std::scoped_lock lock{mutex};
        for (const auto& [id, entry] : checks) {
            if (!entry.end) {
                if (auto reason = entry.check()) {
                    return reason;
                }
            }
        }
        for (const auto& [id, entry] : checks) {
            auto reason = entry.check();
            if (reason && entry.end && entry.end()) {
                reason = entry.check();
            }
            if (reason) {
                return reason;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] static HostOnlyChecks& Get() {
        static HostOnlyChecks instance;
        return instance;
    }

private:
    struct Entry {
        Check check;
        End end;
    };

    std::mutex mutex;
    std::map<u64, Entry> checks;
    u64 last_id{};
};

/// A registration for the lifetime of its owner.
class HostOnlyCheck {
public:
    explicit HostOnlyCheck(HostOnlyChecks::Check check, HostOnlyChecks::End end = {})
        : id{HostOnlyChecks::Get().Register(std::move(check), std::move(end))} {}
    ~HostOnlyCheck() {
        HostOnlyChecks::Get().Unregister(id);
    }
    HostOnlyCheck(const HostOnlyCheck&) = delete;
    HostOnlyCheck& operator=(const HostOnlyCheck&) = delete;

private:
    u64 id;
};

} // namespace Core::SaveState
