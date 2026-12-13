// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "common/polyfill_thread.h"
#include "common/thread.h"
#include "core/hle/result.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/os/multi_wait.h"
#include "core/hle/service/os/mutex.h"

namespace Core {
class System;
}

namespace Kernel {
class KEvent;
class KServerPort;
class KServerSession;
} // namespace Kernel

namespace Service {

class Port;
class Session;

class ServerManager {
public:
    /// Called on a server thread with the context of a request that its handler won't see again,
    /// deferred or not. Its client closed the session, and the context and session go after this.
    /// Or it is refused, for arguments it doesn't have or an object that was closed, and the
    /// session goes on. So forget the request if it waits, but not what belongs to its session.
    using DeferralCancelHandler = std::function<void(const HLERequestContext&)>;

    explicit ServerManager(Core::System& system);
    ~ServerManager();

    Result RegisterSession(Kernel::KServerSession* session,
                           std::shared_ptr<SessionRequestManager> manager);
    Result RegisterNamedService(const std::string& service_name,
                                SessionRequestHandlerFactory&& handler_factory,
                                u32 max_sessions = 64);
    Result RegisterNamedService(const std::string& service_name,
                                std::shared_ptr<SessionRequestHandler>&& handler,
                                u32 max_sessions = 64);
    Result ManageNamedPort(const std::string& service_name,
                           SessionRequestHandlerFactory&& handler_factory, u32 max_sessions = 64);
    Result ManageDeferral(Kernel::KEvent** out_event);
    /// Sets what has the handlers of deferred requests forget those not retried. To be called
    /// before any thread processes requests, StartAdditionalHostThreads included.
    void SetDeferralCancelHandler(DeferralCancelHandler&& handler);
    /// Has the handler of a request forget it, if it was deferred.
    void CancelDeferredRequest(const HLERequestContext& context) const;

    Result LoopProcess();
    /// Instead of LoopProcess, when the kernel refuses to run the server: stops the additional
    /// host threads, so nothing serves requests, and the destructor waits for no loop.
    void SkipLoop();
    void StartAdditionalHostThreads(const char* name, size_t num_threads);

    static void RunServer(std::unique_ptr<ServerManager>&& server);

    /// What a save state reads of one session.
    struct SessionView {
        const Kernel::KServerSession* server_session;
        std::shared_ptr<SessionRequestManager> manager;
        bool deferred; ///< Its request waits for a retry
        std::shared_ptr<HLERequestContext> context; ///< The request it handles or handled last
    };
    /// Calls func for each session of this server. The service loops must hold at the gate.
    void ForEachSession(const std::function<void(const SessionView&)>& func);

private:
    void LinkToDeferredList(MultiWaitHolder* holder);
    void LinkDeferred();
    MultiWaitHolder* WaitSignaled();
    Result Process(MultiWaitHolder* holder);
    bool WaitAndProcessImpl();
    Result LoopProcessImpl();

    Result OnPortEvent(Port* port);
    Result OnSessionEvent(Session* session);
    Result OnDeferralEvent();
    Result CompleteSyncRequest(Session* session);
    void RefuseDeferredRequest(Session* session);
    void RetireDeferredRequest(Session* session);

private:
    void DestroySession(Session* session);

private:
    Core::System& m_system;
    Mutex m_selection_mutex;

    // Events
    Kernel::KEvent* m_wakeup_event{};
    Kernel::KEvent* m_deferral_event{};
    DeferralCancelHandler m_deferral_cancel_handler{};

    // Deferred wait list
    std::mutex m_deferred_list_mutex{};
    MultiWait m_deferred_list{};

    // Guest state tracking
    MultiWait m_multi_wait{};
    Common::IntrusiveListBaseTraits<Port>::ListType m_servers{};
    Common::IntrusiveListBaseTraits<Session>::ListType m_sessions{};
    /// The sessions whose request waits, deferred, for a retry. They are not waited on meanwhile:
    /// each signals the deferral event once its client closes. Guarded by m_deferred_list_mutex.
    std::list<Session*> m_deferred_sessions{};
    /// Counts the deferral events handled, each of which takes the deferred session list.
    /// Guarded by m_deferred_list_mutex.
    u64 m_deferral_epoch{};
    std::optional<MultiWaitHolder> m_wakeup_holder{};
    std::optional<MultiWaitHolder> m_deferral_holder{};

    // Host state tracking
    Common::Event m_stopped{};
    std::vector<std::jthread> m_threads{};
    std::stop_source m_stop_source{};
    bool m_loop_skipped{};
    /// Wakes the waiting loop thread when the save state gate closes (core/savestate).
    u64 m_gate_waker{};
};

} // namespace Service
