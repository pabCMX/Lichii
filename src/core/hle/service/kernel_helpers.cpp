// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <charconv>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include "common/uuid.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/service/kernel_helpers.h"

namespace Service::KernelHelpers {

namespace {
// Event names for the debugger's handle listing.
std::mutex event_names_mutex;
std::unordered_map<const Kernel::KEvent*, std::string> event_names;
} // namespace

namespace {
struct DebugName {
    std::string name;
    /// The name that is counted, and the number of this event among the events that have it.
    std::string counted;
    u32 number{};
    /// Made by a ServiceContext: "<context name>#<context number>:<event name>". `counted` is
    /// this with the process name before it, and the number is the place among the live events
    /// of this name of that context. Empty for a name with no context.
    std::string in_context;
};
std::mutex debug_names_mutex;
Common::UUID name_epoch{};
std::unordered_map<const Kernel::KReadableEvent*, DebugName> debug_names;
/// For a name with no context: how many events got it since the boot.
std::unordered_map<std::string, u32> debug_name_counts;
/// For the contexts of one name and for the events of one name of a context: the numbers that
/// a live one has. A new one takes the lowest free number, so a number does not depend on what
/// was made and closed before.
std::unordered_map<std::string, std::vector<bool>> live_numbers;

/// With debug_names_mutex held.
u32 TakeNumber(const std::string& key) {
    auto& used = live_numbers[key];
    const auto free = std::ranges::find(used, false);
    if (free == used.end()) {
        used.push_back(true);
        return static_cast<u32>(used.size() - 1);
    }
    *free = true;
    return static_cast<u32>(free - used.begin());
}

/// With debug_names_mutex held. A key that a reset took away has no number to give back.
void GiveNumber(const std::string& key, u32 number) {
    if (const auto used = live_numbers.find(key);
        used != live_numbers.end() && number < used->second.size()) {
        used->second[number] = false;
    }
}

/// With debug_names_mutex held.
void ForgetName(const Kernel::KReadableEvent* event) {
    const auto it = debug_names.find(event);
    if (it == debug_names.end()) {
        return;
    }
    if (!it->second.in_context.empty()) {
        GiveNumber(it->second.counted, it->second.number);
    }
    debug_names.erase(it);
}

void SetName(const Kernel::KReadableEvent* event, std::string name, std::string counted) {
    std::scoped_lock lk{debug_names_mutex};
    ForgetName(event);
    const u32 number = debug_name_counts[counted]++;
    debug_names[event] = {std::move(name), std::move(counted), number, {}};
}

std::string_view NameOf(const Kernel::KProcess* process) {
    return process != nullptr ? process->GetName() : std::string_view{};
}
} // Anonymous namespace

ServiceContext::ServiceContext(Core::System& system_, std::string name_)
    : kernel(system_.Kernel())
{
    if (process = Kernel::GetCurrentProcessPointer(kernel); process == nullptr) {
        // Create the process.
        process = Kernel::KProcess::Create(kernel);
        ASSERT(R_SUCCEEDED(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{}, kernel.GetSystemResourceLimit(), false)));

        // Register the process.
        Kernel::KProcess::Register(kernel, process);
        process_created = true;
    }
    std::scoped_lock lk{debug_names_mutex};
    number_key = fmt::format("context {}:{}", NameOf(process), name_);
    number = TakeNumber(number_key);
    identity = fmt::format("{}#{}", name_, number);
}

ServiceContext::~ServiceContext() {
    {
        std::scoped_lock lk{debug_names_mutex};
        GiveNumber(number_key, number);
    }
    if (process_created) {
        process->Close(kernel);
        process = nullptr;
    }
}

void SetDebugEventName(const Kernel::KReadableEvent* event, std::string name) {
    std::string counted = name;
    SetName(event, std::move(name), std::move(counted));
}

void ClearDebugEventName(const Kernel::KReadableEvent* event) {
    std::scoped_lock lk{debug_names_mutex};
    ForgetName(event);
}

std::string CurrentProcessEventName(Kernel::KernelCore& kernel, std::string_view what) {
    return fmt::format("{}:{}", NameOf(Kernel::GetCurrentProcessPointer(kernel)), what);
}

std::string DebugEventName(const Kernel::KReadableEvent* event) {
    std::scoped_lock lk{debug_names_mutex};
    const auto it = debug_names.find(event);
    return it != debug_names.end() ? it->second.name : std::string{"?"};
}

std::string DebugEventIdentity(const Kernel::KReadableEvent* event) {
    std::scoped_lock lk{debug_names_mutex};
    const auto it = debug_names.find(event);
    if (it == debug_names.end()) {
        return {};
    }
    if (!it->second.in_context.empty()) {
        return fmt::format("{}#{}", it->second.in_context, it->second.number);
    }
    return fmt::format("{}#{} of {}", it->second.name, it->second.number,
                       debug_name_counts[it->second.counted]);
}

u32 TakeLiveNumber(const std::string& key) {
    std::scoped_lock lk{debug_names_mutex};
    return TakeNumber(key);
}

void GiveLiveNumber(const std::string& key, u32 number) {
    std::scoped_lock lk{debug_names_mutex};
    GiveNumber(key, number);
}

void AdoptDebugEventIdentity(const Kernel::KReadableEvent* event, std::string_view owner,
                             std::string_view identity) {
    // "<name>#<number>" of a context, or "<name>#<number> of <count>".
    const size_t hash = identity.rfind('#');
    if (hash == std::string_view::npos) {
        return;
    }
    const std::string_view tail = identity.substr(hash + 1);
    const size_t of = tail.find(" of ");
    const auto number_of = [](std::string_view digits) -> std::optional<u32> {
        // A number from a file: no table grows past this.
        constexpr u32 limit = 0x10000;
        u32 value{};
        const auto [end, error] =
            std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (error != std::errc{} || end != digits.data() + digits.size() || value >= limit) {
            return std::nullopt;
        }
        return value;
    };
    const auto number = number_of(tail.substr(0, of));
    const auto count = of != std::string_view::npos ? number_of(tail.substr(of + 4))
                                                    : std::optional<u32>{0};
    if (!number || !count) {
        return;
    }
    std::string name{identity.substr(0, hash)};
    std::scoped_lock lk{debug_names_mutex};
    ForgetName(event);
    if (of == std::string_view::npos) {
        std::string counted = fmt::format("{}:{}", owner, name);
        auto& used = live_numbers[counted];
        used.resize((std::max)(used.size(), size_t{*number} + 1));
        used[*number] = true;
        debug_names[event] = {name, std::move(counted), *number, name};
    } else {
        // No live event of this boot has the name: the loader would have paired it. So the
        // count of the event's own boot stands, also when this boot gave the name before.
        debug_name_counts[name] = *count;
        debug_names[event] = {name, name, *number, {}};
    }
}

std::string DebugEventEpoch() {
    std::scoped_lock lk{debug_names_mutex};
    if (name_epoch.IsInvalid()) {
        name_epoch = Common::UUID::MakeRandom();
    }
    return name_epoch.RawString();
}

void ResetDebugEventNames() {
    std::scoped_lock lk{debug_names_mutex};
    name_epoch = {};
    debug_names.clear();
    debug_name_counts.clear();
    live_numbers.clear();
}

Kernel::KEvent* ServiceContext::CreateEvent(std::string&& name) {
    // Reserve a new event from the process resource limit
    Kernel::KScopedResourceReservation event_reservation(kernel, process,
                                                         Kernel::LimitableResource::EventCountMax);
    if (!event_reservation.Succeeded()) {
        LOG_CRITICAL(Service, "Resource limit reached!");
        return {};
    }

    // Create a new event.
    auto* event = Kernel::KEvent::Create(kernel);
    if (!event) {
        LOG_CRITICAL(Service, "Unable to create event!");
        return {};
    }

    // Initialize the event.
    event->Initialize(kernel, process);

    // Commit the thread reservation.
    event_reservation.Commit();

    // Register the event.
    Kernel::KEvent::Register(kernel, event);

    // The number of the event among the live events of this name of this context.
    {
        std::scoped_lock lk{debug_names_mutex};
        ForgetName(&event->GetReadableEvent());
        std::string in_context = fmt::format("{}:{}", identity, name);
        std::string counted = fmt::format("{}:{}", NameOf(process), in_context);
        const u32 event_number = TakeNumber(counted);
        debug_names[&event->GetReadableEvent()] = {name, std::move(counted), event_number,
                                                   std::move(in_context)};
    }
    {
        std::scoped_lock lk{event_names_mutex};
        event_names[event] = std::move(name);
    }
    return event;
}

void ServiceContext::ForgetEvent(const Kernel::KEvent* event,
                                 const Kernel::KReadableEvent* readable) {
    {
        std::scoped_lock lk{event_names_mutex};
        event_names.erase(event);
    }
    ClearDebugEventName(readable);
}

void ServiceContext::CloseEvent(Kernel::KEvent* event) {
    if (event) {
        ForgetEvent(event, &event->GetReadableEvent());
        event->GetReadableEvent().Close(kernel);
        event->Close(kernel);
    }
}

std::string ServiceContext::GetEventName(const Kernel::KEvent* event) {
    std::scoped_lock lk{event_names_mutex};
    const auto it = event_names.find(event);
    return it == event_names.end() ? std::string{} : it->second;
}

} // namespace Service::KernelHelpers
