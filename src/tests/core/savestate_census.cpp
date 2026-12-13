// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/common_types.h"
#include "common/host_memory.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_auto_object_container.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_memory_block.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/savestate/stop_point.h"
#include "tests/core/savestate_census.h"

namespace Core::SaveState {

namespace {

using json = nlohmann::json;

std::string Hex(u64 value) {
    return fmt::format("{:#x}", value);
}

const char* WaitReasonName(u32 reason) {
    switch (static_cast<Kernel::ThreadWaitReasonForDebugging>(reason)) {
    case Kernel::ThreadWaitReasonForDebugging::None:
        return "none";
    case Kernel::ThreadWaitReasonForDebugging::Sleep:
        return "sleep";
    case Kernel::ThreadWaitReasonForDebugging::IPC:
        return "ipc";
    case Kernel::ThreadWaitReasonForDebugging::Synchronization:
        return "synchronization";
    case Kernel::ThreadWaitReasonForDebugging::ConditionVar:
        return "condition_variable";
    case Kernel::ThreadWaitReasonForDebugging::Arbitration:
        return "arbitration";
    case Kernel::ThreadWaitReasonForDebugging::Suspended:
        return "suspended";
    }
    return "unknown";
}

const char* StateName(u16 raw_state) {
    switch (static_cast<Kernel::ThreadState>(raw_state) & Kernel::ThreadState::Mask) {
    case Kernel::ThreadState::Initialized:
        return "initialized";
    case Kernel::ThreadState::Waiting:
        return "waiting";
    case Kernel::ThreadState::Runnable:
        return "runnable";
    case Kernel::ThreadState::Terminated:
        return "terminated";
    default:
        return "unknown";
    }
}

json ThreadsJson(const std::vector<ThreadAtStop>& threads) {
    std::map<std::string, u32> by_place;
    // The kinds of wait: the system call and the class of the wait queue object. A state for a
    // later boot must build each kind again.
    std::map<std::string, u32> by_wait;
    json list = json::array();
    for (const ThreadAtStop& thread : threads) {
        const std::string state = StateName(thread.raw_state);
        std::string place;
        if (state == "terminated" || state == "initialized") {
            place = state;
        } else if (!thread.in_svc) {
            place = "guest_code";
        } else if (state == "waiting") {
            place = fmt::format("wait_{}", WaitReasonName(thread.wait_reason));
        } else {
            place = "kernel_code";
        }
        ++by_place[place];
        json entry = {{"id", thread.id},
                      {"priority", thread.priority},
                      {"core", thread.core},
                      {"state", state},
                      {"place", place},
                      {"pc", Hex(thread.pc)}};
        if (thread.in_svc) {
            entry["svc"] = Hex(thread.svc);
        }
        if (thread.wait_queue_class != 0) {
            entry["wait_queue_class"] = Hex(thread.wait_queue_class);
            ++by_wait[fmt::format("svc {} queue {}", thread.in_svc ? Hex(thread.svc) : "none",
                                  Hex(thread.wait_queue_class))];
        }
        list.push_back(std::move(entry));
    }
    return {{"count", threads.size()},
            {"by_place", by_place},
            {"by_wait", by_wait},
            {"list", std::move(list)}};
}

json HandlesJson(System& system, Kernel::KProcess& game) {
    auto& kernel = system.Kernel();
    auto& table = game.GetHandleTable();
    std::map<std::string, u32> by_type;
    for (size_t index = 0; index < table.GetTableSize(); ++index) {
        Kernel::Handle handle{};
        Kernel::KScopedAutoObject object = table.GetObjectByIndex(kernel, &handle, index);
        if (object.IsNull()) {
            continue;
        }
        const std::string type = object->GetTypeObj().GetName();
        ++by_type[type];
    }
    return {{"count", table.GetCount()}, {"by_type", by_type}};
}

json ObjectsJson(System& system, Kernel::KProcess& game) {
    std::map<std::string, u32> all;
    std::map<std::string, u32> owned;
    // Where each object is: its class, its offset in guest memory (the slab place, the same
    // number in every boot for the same place) and the name of its process. Two boots with the
    // same list have their kernel objects at the same places.
    json places = json::array();
    const auto& buffer = system.DeviceMemory().buffer;
    const u8* const base = buffer.BackingBasePointer();
    system.Kernel().ObjectListContainer().ForEachObject([&](Kernel::KAutoObjectWithList& object) {
        const std::string type = object.GetTypeObj().GetName();
        ++all[type];
        if (object.GetOwner() == &game) {
            ++owned[type];
        }
        const u8* const address = reinterpret_cast<const u8*>(std::addressof(object));
        const bool in_guest = address >= base && address < base + buffer.BackingSize();
        const Kernel::KProcess* process = object.DynamicCast<const Kernel::KProcess*>();
        if (process == nullptr) {
            if (const auto* thread = object.DynamicCast<const Kernel::KThread*>()) {
                process = thread->GetOwnerProcess();
            } else {
                process = object.GetOwner();
            }
        }
        places.push_back({type,
                          in_guest ? fmt::format("{:#x}", static_cast<u64>(address - base))
                                   : std::string{"host"},
                          process != nullptr ? std::string{process->GetName()} : std::string{}});
    });
    return {{"all", all}, {"owned_by_game", owned}, {"places", std::move(places)}};
}

json MemoryMapJson(Kernel::KProcess& game) {
    auto& page_table = game.GetPageTable();
    const u64 start = GetInteger(page_table.GetAddressSpaceStart());
    const u64 end = start + page_table.GetAddressSpaceSize();
    std::map<std::string, std::pair<u32, u64>> by_state;
    u32 blocks = 0;
    u64 mapped = 0;
    for (u64 address = start; address < end;) {
        Kernel::KMemoryInfo info{};
        Kernel::Svc::PageInfo page_info{};
        if (page_table.QueryInfo(&info, &page_info, address).IsError() || info.m_size == 0) {
            break;
        }
        const auto svc_info = info.GetSvcMemoryInfo();
        const u32 state = static_cast<u32>(svc_info.state);
        if (state != 0) {
            ++blocks;
            mapped += info.m_size;
            auto& entry = by_state[fmt::format("{:#x}", state)];
            ++entry.first;
            entry.second += info.m_size;
        }
        const u64 next = info.m_address + info.m_size;
        if (next <= address) {
            break;
        }
        address = next;
    }
    json states = json::object();
    for (const auto& [state, entry] : by_state) {
        states[state] = {{"blocks", entry.first}, {"mib", static_cast<double>(entry.second) / (1 << 20)}};
    }
    return {{"blocks", blocks},
            {"mapped_mib", static_cast<double>(mapped) / (1 << 20)},
            {"by_state", std::move(states)}};
}

} // Anonymous namespace

nlohmann::json KernelCensusAtStop(System& system) {
    Kernel::KProcess& game = *system.Kernel().ApplicationProcess();
    return {{"threads", ThreadsJson(StopPoint::ThreadsOf(game))},
            {"handles", HandlesJson(system, game)},
            {"objects", ObjectsJson(system, game)},
            {"memory_map", MemoryMapJson(game)}};
}

} // namespace Core::SaveState
