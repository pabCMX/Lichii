// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "core/hle/service/audio/hardware_opus_decoder.h"

namespace Core {
class System;
}

namespace Service {
class HLERequestContext;
class SessionRequestHandler;
class SessionRequestManager;
} // namespace Service

namespace Core::SaveState {

class HostCapture;

/// Gives the host-side state of the services that a save state holds: the nvdrv syncpoint
/// counters, and what the service object of each session gives
/// (SessionRequestHandler::CaptureHostState).
void CaptureServices(System& system, HostCapture& capture);

/// Each session's manager by its place, in the order of CaptureServices.
using SessionsByPlace = std::vector<std::pair<u64, Service::SessionRequestManager*>>;

using IdlePolls = std::map<u64, std::pair<u64, std::vector<u8>>>;
using PollRestorers = std::map<u64, std::function<void(u64)>>;
void CaptureIdlePolls(HostCapture& capture, const IdlePolls& live, const PollRestorers& sessions);

void CaptureDeferredRequest(HostCapture& capture, u64 place, Service::HLERequestContext& context);

void CaptureSessionModes(const SessionsByPlace& sessions, HostCapture& capture);

/// The save folders that the game has open. A load keeps this machine's open folders, so a
/// state of another user profile makes the game write into the folder of this one.
[[nodiscard]] std::set<std::string> OpenSaveFolders(const SessionsByPlace& sessions);
[[nodiscard]] std::set<std::string> OpenSaveFolders(System& system);

/// An Opus decoder that a hwopus domain holds open: its session by place (the offset of the
/// session's kernel object in the KSession slab heap, the lowest of the sessions that share
/// the domain), its slot, and its setup.
struct OpusDecoderRecord {
    static constexpr bool plain_data = true;
    u64 session{};
    u32 slot{};
    u32 reserved{};
    Service::Audio::IHardwareOpusDecoder::Setup setup{};
};

/// A hwopus session: its place as in OpusDecoderRecord, and whether it is a domain (1) or not.
struct OpusSessionRecord {
    static constexpr bool plain_data = true;
    u64 session{};
    u32 domain{};
    u32 reserved{};
};

/// Makes a decoder from its setup for the domain of a hwopus session (Remake of the session's
/// IHardwareOpusDecoderManager). Null when it cannot be made.
using MakeOpusDecoder = std::function<std::shared_ptr<Service::SessionRequestHandler>(
    Service::SessionRequestManager&, const Service::Audio::IHardwareOpusDecoder::Setup&)>;

/// Replace a decoder returned as the root of a moved session. A clone uses the same manager.
void RestoreOpusRoot(Service::SessionRequestManager& manager,
                     const Service::Audio::IHardwareOpusDecoder::Setup& setup,
                     const MakeOpusDecoder& make);

/// A load from a file keeps this machine's service objects, and the domains' objects are host
/// objects that the file does not hold. A domain object the game held at the save and this
/// machine lacks at that id answers the game's next request with nothing. So
/// CaptureServices calls this at a load from a file: the hwopus sessions of the file
/// (`file_sessions`) become domains or plain sessions as they were, the Opus decoders of the file
/// (`records`) are made again with their setups at their ids, in the domain of the session at the
/// file's place, and this machine's decoders that the file does not hold are closed. All hwopus
/// domains share the hardware's 24 decoders: every domain closes first, then the missing ones are
/// made. A decoder starts with no history: the next packet of its stream decodes as after a lost
/// one.
void RebuildOpusDecoders(const SessionsByPlace& sessions,
                         const std::vector<OpusSessionRecord>& file_sessions,
                         const std::vector<OpusDecoderRecord>& records,
                         const MakeOpusDecoder& make);

} // namespace Core::SaveState
