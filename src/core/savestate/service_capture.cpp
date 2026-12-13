// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The host-side state of services, for a save state. See
// core/savestate/kernel_capture.cpp for the rules. The member functions here are declared in the
// headers of their classes.

#include <algorithm>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

#include "common/logging.h"
#include "core/core.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/audio/hardware_opus_decoder.h"
#include "core/hle/service/audio/hardware_opus_decoder_manager.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/savestate/domain_rebuild.h"
#include "core/savestate/host_capture.h"
#include "core/savestate/service_capture.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host1x/host1x.h"
#include "video_core/nx2.h"

namespace Service::Nvidia::NvCore {

void SyncpointManager::CaptureHostState(Core::SaveState::HostCapture& capture) {
    // The least and greatest value of each syncpoint, and which ones are reserved. The game got
    // fences from these counters, so they must fit the game's memory after a load.
    // Counters and flags: plain data.
    capture.PlainObject(syncpoints);
}

} // namespace Service::Nvidia::NvCore

namespace Core::SaveState {

namespace {

bool HandlerNamed(const Service::SessionRequestHandler& handler, std::string_view name) {
    const char* const own = handler.GetHandlerName();
    return own != nullptr && std::string_view{own} == name;
}

/// The managers of hwopus sessions, each once, with the place of its first session.
SessionsByPlace OpusManagers(const SessionsByPlace& sessions) {
    SessionsByPlace managers;
    std::set<Service::SessionRequestManager*> seen;
    for (const auto& [place, manager] : sessions) {
        if (manager->HasSessionHandler() && HandlerNamed(manager->SessionHandler(), "hwopus") &&
            seen.insert(manager).second) {
            managers.emplace_back(place, manager);
        }
    }
    return managers;
}

/// The hwopus sessions now, each domain once, and whether each is a domain.
std::vector<OpusSessionRecord> OpusSessionsNow(const SessionsByPlace& managers) {
    std::vector<OpusSessionRecord> records;
    for (const auto& [place, manager] : managers) {
        records.push_back({.session = place, .domain = manager->IsDomain() ? 1u : 0u});
    }
    return records;
}

/// The Opus decoders that the hwopus domains hold open now.
std::vector<OpusDecoderRecord> OpusDecodersNow(const SessionsByPlace& managers) {
    std::vector<OpusDecoderRecord> records;
    for (const auto& [place, manager] : managers) {
        if (!manager->IsDomain()) {
            continue;
        }
        for (u32 slot = 0; slot < manager->DomainHandlerCount(); ++slot) {
            const auto handler = manager->DomainHandler(slot).lock();
            if (handler != nullptr && HandlerNamed(*handler, "IHardwareOpusDecoder")) {
                records.push_back(
                    {.session = place,
                     .slot = slot,
                     .setup =
                         static_cast<Service::Audio::IHardwareOpusDecoder&>(*handler).GetSetup()});
            }
        }
    }
    return records;
}

} // Anonymous namespace

void RebuildOpusDecoders(const SessionsByPlace& sessions,
                         const std::vector<OpusSessionRecord>& file_sessions,
                         const std::vector<OpusDecoderRecord>& records,
                         const MakeOpusDecoder& make) {
    using OpusSetup = Service::Audio::IHardwareOpusDecoder::Setup;
    using Slot = DomainSlot<OpusSetup>;
    // This machine's hwopus manager at a place of the file, or null.
    const auto manager_at = [&sessions](u64 place) -> Service::SessionRequestManager* {
        const auto it =
            std::ranges::find(sessions, place, [](const auto& session) { return session.first; });
        if (it == sessions.end() || !it->second->HasSessionHandler() ||
            !HandlerNamed(it->second->SessionHandler(), "hwopus")) {
            return nullptr;
        }
        return it->second;
    };
    struct Saved {
        std::optional<bool> domain; ///< Empty when the file has no hwopus session here
        std::map<std::size_t, OpusSetup> decoders;
    };
    // The file's domains and decoders by this machine's manager at the file's place.
    std::map<Service::SessionRequestManager*, Saved> saved;
    for (const auto& [place, manager] : OpusManagers(sessions)) {
        saved[manager];
    }
    for (const OpusSessionRecord& record : file_sessions) {
        if (auto* const manager = manager_at(record.session)) {
            saved[manager].domain = record.domain != 0;
        }
    }
    for (const OpusDecoderRecord& record : records) {
        auto* const manager = manager_at(record.session);
        if (manager == nullptr) {
            LOG_WARNING(Core,
                        "Save state load: no hwopus session at the place of the file's "
                        "Opus decoder at object id {}: not made",
                        record.slot + 1);
            continue;
        }
        saved[manager].domain = true;
        saved[manager].decoders.emplace(record.slot, record.setup);
    }
    struct Work {
        Service::SessionRequestManager* manager;
        DomainRebuildPlan<OpusSetup> plan;
    };
    std::vector<Work> work;
    for (const auto& [manager, file] : saved) {
        if (file.domain == false && manager->IsDomain()) {
            // The save was before the game made the session a domain, and this boot made it one.
            manager->ConvertFromDomain();
            LOG_INFO(Core, "Save state load: a hwopus session is no domain again");
            continue;
        }
        if (!manager->IsDomain()) {
            if (file.domain != true) {
                continue;
            }
            // The game made the session a domain before the save, this boot not yet.
            manager->ConvertToDomain();
        }
        std::vector<Slot> live(manager->DomainHandlerCount());
        for (std::size_t slot = 0; slot < live.size(); ++slot) {
            const auto handler = manager->DomainHandler(slot).lock();
            if (handler == nullptr) {
                continue;
            }
            if (HandlerNamed(*handler, "IHardwareOpusDecoder")) {
                live[slot] = {
                    Slot::Kind::Ours,
                    static_cast<Service::Audio::IHardwareOpusDecoder&>(*handler).GetSetup()};
            } else {
                live[slot].kind = Slot::Kind::Other;
            }
        }
        auto plan = PlanDomainRebuild(live, file.decoders);
        if (!plan.close.empty() || !plan.make.empty()) {
            work.push_back({manager, std::move(plan)});
        }
    }
    for (const Work& item : work) {
        for (const std::size_t slot : item.plan.close) {
            item.manager->CloseDomainHandler(slot);
        }
    }
    for (const Work& item : work) {
        std::size_t made = 0;
        for (const auto& [slot, setup] : item.plan.make) {
            if (auto decoder = make(*item.manager, setup)) {
                item.manager->SetDomainHandler(slot, std::move(decoder));
                ++made;
            } else {
                // No other object may answer the game's requests to its decoder.
                if (slot < item.manager->DomainHandlerCount()) {
                    item.manager->CloseDomainHandler(slot);
                }
                LOG_WARNING(Core,
                            "Save state load: the Opus decoder of object id {} cannot be "
                            "made again",
                            slot + 1);
            }
        }
        LOG_INFO(Core,
                 "Save state load: a hwopus domain: {} Opus decoders closed, {} of {} made "
                 "again",
                 item.plan.close.size(), made, item.plan.make.size());
    }
}

void CaptureServices(System& system, HostCapture& capture) {
    // The service objects of every session, each one once. The order is the same in two boots
    // that have their sessions at the same places: by the place of the session's kernel object
    // (the slab heaps have one layout in every boot), then the session's own object, then the
    // objects of its domain by slot. A state for a later boot reads the list in that order.
    std::vector<std::pair<u64, std::shared_ptr<Service::SessionRequestManager>>> sessions;
    system.Kernel().ForEachServerManager([&](Service::ServerManager& manager) {
        manager.ForEachSession([&](const Service::ServerManager::SessionView& view) {
            if (view.manager != nullptr) {
                sessions.emplace_back(reinterpret_cast<u64>(view.server_session), view.manager);
            }
        });
    });
    std::ranges::stable_sort(sessions, {}, [](const auto& session) { return session.first; });
    std::set<Service::SessionRequestHandler*> seen;
    const auto give = [&](Service::SessionRequestHandler* handler) {
        if (handler != nullptr && seen.insert(handler).second) {
            handler->CaptureHostState(capture);
        }
    };
    for (const auto& [place, manager] : sessions) {
        if (manager->HasSessionHandler()) {
            give(&manager->SessionHandler());
        }
        for (const auto& handler : manager->CopyHostState().domain_handlers) {
            give(handler.get());
        }
    }
    // The device address allocator, and the blocks of the sparse regions that were written.
    system.Host1x().MemoryManager().CaptureHostState(capture);
    {
        std::scoped_lock lk{Tegra::g_nx2_sparse_state_mutex};
        capture.Copy(Tegra::g_nx2_sparse_state);
    }
    capture.Atomic(Tegra::g_nx2_sparse_low);
    capture.Atomic(Tegra::g_nx2_sparse_high);
    // The socket descriptors, which bsd:s, bsd:u and bsd:a share.
    Service::Sockets::BSD_USA::CaptureDescriptors(capture);
    if (const auto nvdrv =
            system.ServiceManager().GetService<Service::Nvidia::NVDRV>("nvdrv", false)) {
        // The syncpoint counters, the heap mappers, the open devices and the registry of GPU
        // memory.
        nvdrv->GetModule()->CaptureHostState(capture);
    }
    // The Opus decoders that the game holds open, made again at a load from a file
    // (RebuildOpusDecoders). A session's place is its offset in the KSession slab heap, which has
    // one layout in every boot. In the boot of the save the domains come back whole, so nothing
    // is to do there.
    u64 session_slab = 0;
    system.Kernel().ForEachSlabHeap([&](const Kernel::KernelCore::SlabHeapInfo& info) {
        if (std::string_view{info.name} == "KSession") {
            session_slab = info.start;
        }
    });
    SessionsByPlace by_place;
    for (const auto& [place, manager] : sessions) {
        by_place.emplace_back(place >= session_slab ? place - session_slab : place, manager.get());
    }
    auto opus_sessions = std::make_shared<std::vector<OpusSessionRecord>>();
    auto saved = std::make_shared<std::vector<OpusDecoderRecord>>();
    capture.State([&by_place] { return OpusSessionsNow(OpusManagers(by_place)); },
                  [opus_sessions](const std::vector<OpusSessionRecord>& records) {
                      *opus_sessions = records;
                  });
    capture.State([&by_place] { return OpusDecodersNow(OpusManagers(by_place)); },
                  [saved](const std::vector<OpusDecoderRecord>& records) { *saved = records; });
    capture.OnLoad([&by_place, opus_sessions, saved] {
        RebuildOpusDecoders(by_place, *opus_sessions, *saved,
                            [](Service::SessionRequestManager& manager, const auto& setup) {
                                return static_cast<Service::Audio::IHardwareOpusDecoderManager&>(
                                           manager.SessionHandler())
                                    .Remake(setup);
                            });
    });
}

} // namespace Core::SaveState
