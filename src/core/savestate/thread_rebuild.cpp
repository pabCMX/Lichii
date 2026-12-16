// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "common/fiber.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_condition_variable.h"
#include "core/hle/kernel/k_handle_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_session_request.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_thread_queue.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/physical_core.h"
#include "core/hle/kernel/svc_common.h"
#include "core/hle/kernel/svc_results.h"
#include "core/savestate/thread_rebuild.h"

namespace Core::SaveState {

namespace {

using json = nlohmann::json;

/// The words that a system call gives the game in x0 and x1.
struct Outputs {
    u32 count{};
    std::array<u64, 2> words{};
};

/// What one thread gets.
struct Plan {
    Kernel::KThread* thread{};
    std::string kind;
    /// The new queue object of a waiting thread. The thread's new start function keeps it
    /// alive: the wait ends before that function runs, and nothing uses the queue after.
    std::shared_ptr<Kernel::KThreadQueue> queue;
    /// What the system call does after its wait, in the order of the kernel function and of
    /// its wrapper in svc.cpp. It runs on the new stack as the thread, and it can wait.
    std::function<Outputs()> tail;
    /// The thread is in a system call that must be marked as left.
    bool in_svc{};
    std::shared_ptr<Common::Fiber> stack;
};

/// The new list nodes of a planned wait on objects that are in no list yet: after a load from
/// another boot the lists come from the file.
struct LooseWait {
    Kernel::KThread* thread{};
    Kernel::KSynchronizationObject** objects{};
    s32 count{};
    Kernel::KSynchronizationObject::ThreadListNode* nodes{};
    std::vector<bool> linked;
};

constexpr u32 SvcSleepThread = 0x0b;
constexpr u32 SvcWaitSynchronization = 0x18;
constexpr u32 SvcArbitrateLock = 0x1a;
constexpr u32 SvcWaitProcessWideKeyAtomic = 0x1c;
constexpr u32 SvcSendSyncRequest = 0x21;
constexpr u32 SvcWaitForAddress = 0x34;

/// The tail of a system call that gives only its wait result.
std::function<Outputs()> WaitResultTail(Kernel::KThread* thread) {
    return [thread] { return Outputs{1, {thread->GetWaitResult().raw}}; };
}

/// Each function below makes the plan of one kind of wait that holds references on the old
/// stack. The plan's tail gives them back. It returns why the thread must keep its stack, or
/// an empty text.

/// svc 0x18, Svc::WaitSynchronization with KSynchronizationObject::Wait. The objects are in
/// the thread object. Only the list nodes are on the stack.
/// The wait lists of the objects are not read: the new nodes go to `loose`.
std::string PlanWaitOnObjects(Kernel::KernelCore& kernel, Plan& plan,
                              std::vector<LooseWait>& loose) {
    Kernel::KThread* const thread = plan.thread;
    const s32 count = static_cast<s32>(thread->GetContext().r[2]);
    if (count < 0 || count > Kernel::Svc::ArgumentHandleCountMax) {
        return "a count of objects out of range";
    }
    Kernel::KSynchronizationObject** const objects =
        thread->GetSynchronizationObjectBuffer().data();
    auto wait = Kernel::KSynchronizationObject::MakeWait(kernel, thread, objects, count);
    if (wait.queue == nullptr) {
        return "a wait list without the thread";
    }
    loose.push_back({thread, objects, count, wait.nodes.get(),
                     std::vector<bool>(static_cast<size_t>(count))});
    plan.kind = "wait_on_objects";
    plan.queue = std::move(wait.queue);
    using Node = Kernel::KSynchronizationObject::ThreadListNode;
    plan.tail = [&kernel, thread, count, nodes = std::shared_ptr<Node[]>{std::move(wait.nodes)}] {
        const s32 index = thread->GetSyncedIndex();
        Result result = thread->GetWaitResult();
        const auto objects = thread->GetSynchronizationObjectBuffer();
        for (s32 i = 0; i < count; ++i) {
            objects[static_cast<size_t>(i)]->Close(kernel);
        }
        if (result == Kernel::ResultSessionClosed) {
            result = ResultSuccess;
        }
        return Outputs{2, {result.raw, static_cast<u32>(index)}};
    };
    return {};
}

/// svc 0x1a, Svc::ArbitrateLock with KConditionVariable::WaitForAddress. The stack holds a
/// reference to the thread that the handle in x0 named when the call started.
std::string PlanLockWait(Kernel::KernelCore& kernel, Kernel::KProcess& game, Plan& plan) {
    Kernel::KThread* const thread = plan.thread;
    // After its wait the call closes its reference, and that can wait for a kernel lock.
    if (thread->GetWaitingLockInfo() == nullptr || thread->GetIsKernelAddressKey()) {
        return "not the wait for the lock of the game";
    }
    const auto handle = static_cast<Kernel::Handle>(thread->GetContext().r[0]);
    Kernel::KThread* const owner =
        game.GetHandleTable().GetObjectWithoutPseudoHandle<Kernel::KThread>(kernel, handle)
            .GetPointerUnsafe();
    if (owner == nullptr) {
        return "no thread for the owner handle";
    }
    plan.kind = "lock_wait";
    plan.queue = Kernel::KConditionVariable::MakeLockWaitQueue(kernel);
    plan.tail = [&kernel, thread, owner] {
        owner->Close(kernel);
        return Outputs{1, {thread->GetWaitResult().raw}};
    };
    return {};
}

/// svc 0x21, Svc::SendSyncRequest with KClientSession::SendSyncRequest and
/// KServerSession::OnRequest. The stack holds references to the client session, to its
/// parent and to the request. A thread without a request in the session is past that wait:
/// it sleeps in KThread::WaitForStartupThreads.
std::string PlanServiceCall(Kernel::KernelCore& kernel, Kernel::KProcess& game, Plan& plan) {
    Kernel::KThread* const thread = plan.thread;
    const auto handle = static_cast<Kernel::Handle>(thread->GetContext().r[0]);
    Kernel::KClientSession* const session =
        game.GetHandleTable().GetObject<Kernel::KClientSession>(kernel, handle).GetPointerUnsafe();
    if (session == nullptr) {
        return "no session for the handle";
    }
    Kernel::KSession* const parent = session->GetParent();
    Kernel::KSessionRequest* const request = parent->GetServerSession().FindSyncRequest(thread);
    if (request == nullptr) {
        return "no request of the thread";
    }
    plan.kind = "service_call";
    plan.queue = std::make_shared<Kernel::KThreadQueue>(kernel);
    plan.tail = [&kernel, thread, session, parent, request] {
        const Result result = thread->GetWaitResult();
        request->Close(kernel);
        if (R_SUCCEEDED(result)) {
            thread->WaitForStartupThreads(kernel);
        }
        parent->Close(kernel);
        session->Close(kernel);
        return Outputs{1, {result.raw}};
    };
    return {};
}

/// What each thread of the game is, and what it gets.
struct Planned {
    std::vector<Plan> plans;
    std::map<std::string, u32> kept;
    std::vector<LooseWait> loose;
};

/// Decides it for every thread of the game. A thread that gets a plan here must get its new
/// stack from PrepareStacks: the plan of a wait on objects has put its new nodes into
/// Planned::loose.
Planned PlanThreads(System& system, Kernel::KProcess& game) {
    Planned planned;
    std::vector<Plan>& plans = planned.plans;
    std::map<std::string, u32>& kept = planned.kept;
    auto& kernel = system.Kernel();
    {
        Kernel::KScopedLightLock list_lock{game.GetListLock()};
        for (Kernel::KThread& thread : game.GetThreadList()) {
            const auto state = thread.GetRawState() & Kernel::ThreadState::Mask;
            const u32 svc_plus_one = thread.GetCurrentSvcPlusOne();
            if (state == Kernel::ThreadState::Initialized) {
                plans.push_back({.thread = std::addressof(thread), .kind = "not_started"});
                continue;
            }
            if (state == Kernel::ThreadState::Runnable && svc_plus_one == 0) {
                plans.push_back({.thread = std::addressof(thread), .kind = "guest_code"});
                continue;
            }
            const u32 svc = svc_plus_one - 1;
            if (state == Kernel::ThreadState::Runnable) {
                ++kept[fmt::format("svc {:#x}, the wait is over", svc)];
                continue;
            }
            // After a load a waiting thread has no queue object yet.
            if (state != Kernel::ThreadState::Waiting || svc_plus_one == 0) {
                ++kept[state == Kernel::ThreadState::Waiting ? "a wait outside a system call"
                                                              : "ended"];
                continue;
            }
            Plan plan{.thread = std::addressof(thread), .in_svc = true};
            std::string why_kept;
            switch (svc) {
            case SvcSleepThread:
                plan.kind = "sleep";
                plan.queue = Kernel::KThread::MakeSleepWaitQueue(kernel);
                break;
            case SvcWaitForAddress:
                plan.kind = "wait_for_address";
                plan.queue = game.MakeAddressArbiterWaitQueue(kernel);
                plan.tail = WaitResultTail(plan.thread);
                break;
            case SvcWaitProcessWideKeyAtomic:
                plan.kind = "wait_condition_variable";
                plan.queue = game.MakeConditionVariableWaitQueue(kernel);
                plan.tail = WaitResultTail(plan.thread);
                break;
            case SvcWaitSynchronization:
                why_kept = PlanWaitOnObjects(kernel, plan, planned.loose);
                break;
            case SvcArbitrateLock:
                why_kept = PlanLockWait(kernel, game, plan);
                break;
            case SvcSendSyncRequest:
                why_kept = PlanServiceCall(kernel, game, plan);
                break;
            default:
                ++kept[fmt::format("svc {:#x}", svc)];
                continue;
            }
            if (!why_kept.empty()) {
                ++kept[fmt::format("svc {:#x}, {}", svc, why_kept)];
                continue;
            }
            plans.push_back(std::move(plan));
        }
    }

    return planned;
}

/// Allocate every stack before replacing one or publishing any queue.
std::map<std::string, u32> PrepareStacks(System& system, std::vector<Plan>& plans) {
    auto& kernel = system.Kernel();
    std::map<std::string, u32> rebuilt;
    for (Plan& plan : plans) {
        Kernel::KThread* const thread = plan.thread;
        if (plan.kind == "not_started") {
            plan.stack = std::make_shared<Common::Fiber>(
                system.GetCpuManager().GetGuestThreadFunc(kernel));
            ++rebuilt[plan.kind];
            continue;
        }
        // On the new stack, when the scheduler runs the thread again: the last part of the
        // system call, as its wrapper does it, then guest code.
        auto after_start = [&system, thread, queue = plan.queue, tail = std::move(plan.tail),
                            in_svc = plan.in_svc] {
            if (tail) {
                const Outputs outputs = tail();
                // The tail can wait, and the thread can then be on another core.
                auto& core = system.Kernel().CurrentPhysicalCore();
                std::array<u64, 8> args;
                core.SaveSvcArguments(*thread->GetOwnerProcess(), args);
                std::copy_n(outputs.words.begin(), outputs.count, args.begin());
                core.LoadSvcArguments(*thread->GetOwnerProcess(), args);
            }
            if (in_svc) {
                thread->SetCurrentSvcPlusOne(0);
                // As PhysicalCore::RunThread does at the end of a system call: the stop point
                // can arm a thread whose wait ended while the stop held it.
                thread->OnSvcExit(system.Kernel());
            }
        };
        plan.stack = std::make_shared<Common::Fiber>(
            system.GetCpuManager().GetRebuiltGuestThreadFunc(kernel, std::move(after_start)));
        ++rebuilt[plan.kind];
    }
    return rebuilt;
}

} // Anonymous namespace

nlohmann::json WaitListsAtStop(System& system) {
    auto& kernel = system.Kernel();
    json lists = json::array();
    Kernel::KProcess* const game = kernel.ApplicationProcess();
    if (game == nullptr) {
        return lists;
    }
    const u64 base = reinterpret_cast<u64>(system.DeviceMemory().buffer.BackingBasePointer());
    const auto offset = [base](const void* object) {
        return fmt::format("{:#x}", reinterpret_cast<u64>(object) - base);
    };
    std::vector<Kernel::KSynchronizationObject*> objects;
    {
        Kernel::KScopedLightLock list_lock{game->GetListLock()};
        for (Kernel::KThread& thread : game->GetThreadList()) {
            const auto state = thread.GetRawState() & Kernel::ThreadState::Mask;
            if (state != Kernel::ThreadState::Waiting ||
                thread.GetCurrentSvcPlusOne() != SvcWaitSynchronization + 1) {
                continue;
            }
            const s32 count = static_cast<s32>(thread.GetContext().r[2]);
            if (count < 0 || count > Kernel::Svc::ArgumentHandleCountMax) {
                continue;
            }
            for (s32 i = 0; i < count; ++i) {
                auto* const object = thread.GetSynchronizationObjectBuffer()[static_cast<size_t>(i)];
                if (std::ranges::find(objects, object) == objects.end()) {
                    objects.push_back(object);
                }
            }
        }
    }
    for (Kernel::KSynchronizationObject* const object : objects) {
        json threads = json::array();
        for (const Kernel::KThread* const thread : object->GetWaitingThreadsForDebugging(kernel)) {
            if (thread->GetOwnerProcess() == game) {
                threads.push_back(offset(thread));
            }
        }
        lists.push_back({{"object", offset(object)}, {"threads", std::move(threads)}});
    }
    return lists;
}

nlohmann::json RebuildThreadsAfterLoad(System& system, const nlohmann::json& wait_lists) {
    json report = json::object();
    if (!system.IsMulticore()) {
        report["problems"] = {"the new thread start is for multicore timing only"};
        return report;
    }
    auto& kernel = system.Kernel();
    Kernel::KProcess& game = *kernel.ApplicationProcess();
    Planned planned = PlanThreads(system, game);

    // The wait lists of the file, in terms of the new nodes. Nothing is linked before every
    // list fits the waits that the threads themselves name.
    using Node = Kernel::KSynchronizationObject::ThreadListNode;
    const u64 base = reinterpret_cast<u64>(system.DeviceMemory().buffer.BackingBasePointer());
    std::vector<std::pair<Kernel::KSynchronizationObject*, std::vector<Node*>>> lists;
    json problems = json::array();
    try {
        for (const json& item : wait_lists) {
            const u64 object_at =
                base + std::stoull(item.at("object").get<std::string>(), nullptr, 16);
            Kernel::KSynchronizationObject* object = nullptr;
            std::vector<Node*> nodes;
            for (const json& thread_item : item.at("threads")) {
                const u64 thread_at =
                    base + std::stoull(thread_item.get<std::string>(), nullptr, 16);
                // The first node of this thread for this object that no list has yet.
                Node* node = nullptr;
                for (LooseWait& wait : planned.loose) {
                    if (reinterpret_cast<u64>(wait.thread) != thread_at) {
                        continue;
                    }
                    for (s32 i = 0; i < wait.count && node == nullptr; ++i) {
                        const size_t index = static_cast<size_t>(i);
                        if (reinterpret_cast<u64>(wait.objects[index]) == object_at &&
                            !wait.linked[index]) {
                            wait.linked[index] = true;
                            object = wait.objects[index];
                            node = wait.nodes + index;
                        }
                    }
                }
                if (node == nullptr) {
                    problems.push_back(fmt::format(
                        "the file has a waiter {} of the object {} that no waiting thread names",
                        thread_item.get<std::string>(), item.at("object").get<std::string>()));
                } else {
                    nodes.push_back(node);
                }
            }
            if (object != nullptr) {
                lists.emplace_back(object, std::move(nodes));
            }
        }
    } catch (const std::exception& e) {
        problems.push_back(fmt::format("the wait lists of the file cannot be read: {}", e.what()));
    }
    u64 nodes_linked = 0, nodes_total = 0;
    for (const LooseWait& wait : planned.loose) {
        nodes_total += wait.linked.size();
        nodes_linked += static_cast<u64>(std::ranges::count(wait.linked, true));
    }
    if (nodes_linked != nodes_total) {
        problems.push_back(fmt::format("{} of {} waits of the threads are in no list of the file",
                                       nodes_total - nodes_linked, nodes_total));
    }
    report["wait_lists"] = lists.size();
    report["wait_nodes"] = nodes_total;
    report["kept"] = planned.kept;
    for (const auto& [why, count] : planned.kept) {
        if (why != "ended") {
            problems.push_back(fmt::format("{} threads cannot be rebuilt: {}", count, why));
        }
    }
    if (!problems.empty()) {
        report["problems"] = std::move(problems);
        return report;
    }
    report["rebuilt"] = PrepareStacks(system, planned.plans);
    report["threads_rebuilt"] = planned.plans.size();
    for (auto& plan : planned.plans) {
        plan.thread->GetHostContext() = std::move(plan.stack);
        plan.thread->SetWaitQueueAfterLoad(plan.queue.get());
    }
    // The load left each list empty, or with the waits of threads that are not the game's
    // (LoadKernelImageAtStop): the game's waits come after them.
    for (const auto& [object, nodes] : lists) {
        object->AppendWaiters(nodes);
    }

    return report;
}

} // namespace Core::SaveState
