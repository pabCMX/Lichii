// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/server_manager.h"
#include "core/savestate/service_capture.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {

using Setup = Service::Audio::IHardwareOpusDecoder::Setup;

/// A service object by name only. A real decoder needs the audio core, which a test System
/// does not have.
class Named final : public Service::SessionRequestHandler {
public:
    Named(Kernel::KernelCore& kernel, const char* name, Setup setup_ = {})
        : SessionRequestHandler{kernel, name}, setup{setup_} {}

    Result HandleSyncRequest(Kernel::KServerSession&, Service::HLERequestContext&) override {
        return ResultSuccess;
    }

    const Setup setup;
};

Setup Decoder(u32 sample_rate, u32 channel_count) {
    return {.sample_rate = sample_rate, .channel_count = channel_count};
}

} // Anonymous namespace

TEST_CASE("A load from a file makes the game's Opus decoders that this machine lacks",
          "[core][savestate]") {
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::ServerManager server{context.system};
    server.SkipLoop();
    // The hwopus domain has two sessions, the service at ID 1 and client sessions at
    // IDs 2 and 3. It lacks the saved decoders at IDs 2, 3 and 23.
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    manager->SetSessionHandler(std::make_shared<Named>(kernel, "hwopus"));
    manager->ConvertToDomain();
    manager->SetDomainHandler(1, std::make_shared<Named>(kernel, "IClientSession"));
    manager->SetDomainHandler(2, std::make_shared<Named>(kernel, "IClientSession"));
    // A hwopus session that the game made a domain before the save, with no decoder open, one
    // that was no domain at the save but is one here, and a domain the file does not hold.
    auto other = std::make_shared<Service::SessionRequestManager>(kernel, server);
    other->SetSessionHandler(std::make_shared<Named>(kernel, "hwopus"));
    auto plain = std::make_shared<Service::SessionRequestManager>(kernel, server);
    plain->SetSessionHandler(std::make_shared<Named>(kernel, "hwopus"));
    plain->ConvertToDomain();
    plain->SetDomainHandler(1, std::make_shared<Named>(kernel, "IClientSession"));
    auto unsaved = std::make_shared<Service::SessionRequestManager>(kernel, server);
    unsaved->SetSessionHandler(std::make_shared<Named>(kernel, "hwopus"));
    unsaved->ConvertToDomain();
    const Core::SaveState::SessionsByPlace sessions{{0x40, manager.get()},
                                                    {0x80, manager.get()},
                                                    {0xc0, other.get()},
                                                    {0x100, plain.get()},
                                                    {0x140, unsaved.get()}};

    // The file: decoders in the domain of the session at 0x40, at ids 2, 3 and 23. The one at
    // id 3 cannot be made here.
    const std::vector<Core::SaveState::OpusSessionRecord> file_sessions{
        {.session = 0x40, .domain = 1}, {.session = 0xc0, .domain = 1}, {.session = 0x100}};
    const std::vector<Core::SaveState::OpusDecoderRecord> records{
        {.session = 0x40, .slot = 1, .setup = Decoder(48000, 1)},
        {.session = 0x40, .slot = 2, .setup = Decoder(8000, 1)},
        {.session = 0x40, .slot = 22, .setup = Decoder(24000, 2)}};
    Core::SaveState::RebuildOpusDecoders(
        sessions, file_sessions, records,
        [&](Service::SessionRequestManager& in, const Setup& setup) {
            CHECK(&in == manager.get());
            return setup == Decoder(8000, 1)
                       ? nullptr
                       : std::make_shared<Named>(kernel, "IHardwareOpusDecoder", setup);
        });

    // A request to object id 23 finds a live decoder with the file's setup, as one to id 2.
    REQUIRE(manager->DomainHandlerCount() == 23);
    const auto id23 = std::static_pointer_cast<Named>(manager->DomainHandler(22).lock());
    REQUIRE(id23 != nullptr);
    CHECK(id23->setup == Decoder(24000, 2));
    const auto id2 = std::static_pointer_cast<Named>(manager->DomainHandler(1).lock());
    REQUIRE(id2 != nullptr);
    CHECK(id2->setup == Decoder(48000, 1));
    // No other object answers at id 3, whose decoder could not be made.
    CHECK(manager->DomainHandler(2).lock() == nullptr);
    CHECK(other->IsDomain());
    CHECK_FALSE(plain->IsDomain());
    CHECK(plain->DomainHandlerCount() == 0);
    CHECK(unsaved->IsDomain());
}
