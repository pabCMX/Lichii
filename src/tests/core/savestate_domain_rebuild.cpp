// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <set>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/fsp/fs_i_filesystem.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/server_manager.h"
#include "core/savestate/service_capture.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/savestate_packed_entries.h"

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

TEST_CASE("A shared service manager restores both plain and domain dispatch", "[core][savestate]") {
    using namespace Core::SaveState;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::ServerManager server{context.system};
    server.SkipLoop();
    Service::SessionRequestManager manager{kernel, server};
    manager.SetSessionHandler(std::make_shared<Named>(kernel, "service"));
    const SessionsByPlace sessions{{4, &manager}, {8, &manager}};
    Test::PackedEntries plain, domain;
    HostCapture first{plain};
    HostCapture second{domain};
    CaptureSessionModes(sessions, first);
    manager.ConvertToDomain();
    manager.SetIsInitializedForSm();
    CaptureSessionModes(sessions, second);
    plain.loading = true;
    CaptureSessionModes(sessions, first);
    REQUIRE(plain.ok);
    CHECK_FALSE(manager.IsDomain());
    CHECK_FALSE(manager.GetIsInitializedForSm());
    CHECK(manager.DomainHandlerCount() == 0);
    domain.loading = true;
    CaptureSessionModes(sessions, second);
    REQUIRE(domain.ok);
    CHECK(manager.IsDomain());
    CHECK(manager.GetIsInitializedForSm());
    REQUIRE(manager.DomainHandlerCount() == 1);
    CHECK(manager.DomainHandler(0).lock().get() == &manager.SessionHandler());
}

TEST_CASE("Closed domain slots rewind the next object ID across repeated loads",
          "[core][savestate]") {
    using namespace Core::SaveState;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::ServerManager server{context.system};
    server.SkipLoop();
    Service::SessionRequestManager manager{kernel, server};
    manager.SetSessionHandler(std::make_shared<Named>(kernel, "prepo:u"));
    manager.ConvertToDomain();
    const SessionsByPlace sessions{{15648, &manager}};
    const auto append = [&] {
        return manager.AppendDomainHandler(std::make_shared<Named>(kernel, "context"));
    };
    const auto close_four = [&] {
        for (int i = 0; i < 4; ++i) {
            manager.CloseDomainHandler(append() - 1);
        }
    };
    close_four();
    Test::PackedEntries early, late;
    HostCapture first{early}, second{late};
    CaptureSessionModes(sessions, first);
    close_four();
    CaptureSessionModes(sessions, second);
    early.loading = true;
    CaptureSessionModes(sessions, first);
    REQUIRE(early.ok);
    REQUIRE(append() == 6);
    manager.CloseDomainHandler(5);
    late.loading = true;
    CaptureSessionModes(sessions, second);
    REQUIRE(late.ok);
    REQUIRE(append() == 10);
    // The game of the earlier file holds no ID for the child that is open now. It stays.
    early.next = 0;
    CaptureSessionModes(sessions, first);
    CHECK(early.ok);
    CHECK_FALSE(manager.DomainHandler(9).expired());
    CHECK(append() == 11);
}

TEST_CASE("A moved Opus decoder releases its old setup before replacement", "[core][savestate]") {
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::ServerManager server{context.system};
    server.SkipLoop();
    Service::SessionRequestManager manager{kernel, server};
    auto old = std::make_shared<Named>(kernel, "IHardwareOpusDecoder", Decoder(8000, 1));
    std::weak_ptr<Named> released = old;
    manager.SetSessionHandler(std::move(old));
    SECTION("An open domain root follows the moved interface") {
        manager.ConvertToDomain();
    }
    SECTION("An ordinary session stays plain") {}
    const bool domain = manager.IsDomain();
    const auto wanted = Decoder(48000, 2);
    Core::SaveState::RestoreOpusRoot(manager, wanted, [&](auto&, const Setup& setup) {
        CHECK(released.expired());
        return std::make_shared<Named>(kernel, "IHardwareOpusDecoder", setup);
    });
    REQUIRE(manager.HasSessionHandler());
    CHECK(static_cast<Named&>(manager.SessionHandler()).setup == wanted);
    CHECK(manager.IsDomain() == domain);
    if (domain) {
        CHECK(manager.DomainHandler(0).lock().get() == &manager.SessionHandler());
    }
}

TEST_CASE("A load needs each open child of the file and keeps the others", "[core][savestate]") {
    using namespace Core::SaveState;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Service::ServerManager server{context.system};
    server.SkipLoop();
    Service::SessionRequestManager manager{kernel, server};
    manager.SetSessionHandler(std::make_shared<Named>(kernel, "service"));
    const auto save = [&] {
        Test::PackedEntries entries;
        HostCapture capture{entries};
        CaptureSessionModes({{4, &manager}}, capture);
        return entries;
    };
    const auto loads = [&](Test::PackedEntries entries) {
        entries.loading = true;
        HostCapture capture{entries};
        CaptureSessionModes({{4, &manager}}, capture);
        return entries.ok;
    };
    const auto plain = save();
    manager.ConvertToDomain();
    const auto root_only = save();
    auto child = std::make_shared<Named>(kernel, "child");
    manager.SetDomainHandler(2, child);
    const auto with_child = save();
    manager.SetDomainHandler(2, std::make_shared<Named>(kernel, "replacement"));
    CHECK_FALSE(loads(with_child));
    manager.CloseDomainHandler(2);
    CHECK_FALSE(loads(with_child));
    // Slot 1 is open here and closed in the file.
    manager.SetDomainHandler(1, child);
    CHECK(loads(root_only));
    CHECK(manager.DomainHandler(1).lock() == child);
    manager.SetDomainHandler(2, child);
    CHECK(loads(with_child));
    CHECK(manager.DomainHandler(1).lock() == child);
    // The file's session is no domain: it has no children.
    CHECK(loads(plain));
    CHECK_FALSE(manager.IsDomain());

    manager.SetSessionHandler(std::make_shared<Named>(kernel, "hwopus"));
    manager.ConvertToDomain();
    const auto empty = save();
    manager.SetDomainHandler(1, std::make_shared<Named>(kernel, "IHardwareOpusDecoder"));
    const auto decoder = save();
    manager.CloseDomainHandler(1);
    // A load makes the decoders again (RebuildOpusDecoders).
    CHECK(loads(decoder));
    manager.SetDomainHandler(2, std::make_shared<Named>(kernel, "IClientSession"));
    const auto client = save();
    manager.CloseDomainHandler(2);
    manager.SetDomainHandler(3, std::make_shared<Named>(kernel, "IClientSession"));
    CHECK_FALSE(loads(client));
    CHECK(loads(empty));
    CHECK_FALSE(manager.DomainHandler(3).expired());
}

TEST_CASE("The open save folders name the profile", "[core][savestate]") {
    using namespace Core::SaveState;
    using namespace FileSys;
    namespace FS = Service::FileSystem;
    SysmixTests::Context context;
    auto& system = context.system;
    Service::ServerManager server{system};
    server.SkipLoop();
    const auto save_of = [](u64 user) {
        return FS::SaveFolderName(SaveDataSpaceId::User,
                                  SaveDataAttribute::Make(0, SaveDataType::Account, {user, 0}, 0));
    };
    const auto mount = [&](std::string save) {
        return std::make_shared<FS::IFileSystem>(system, std::make_shared<VectorVfsDirectory>(),
                                                 FS::SizeGetter{}, std::move(save));
    };
    using Folders = std::set<std::string>;
    CHECK(save_of(1) != save_of(2));

    // One folder is a child of a domain, the other is a session of its own.
    Service::SessionRequestManager domain{system.Kernel(), server};
    domain.SetSessionHandler(std::make_shared<Named>(system.Kernel(), "fsp-srv"));
    domain.ConvertToDomain();
    Service::SessionRequestManager plain{system.Kernel(), server};
    plain.SetSessionHandler(std::make_shared<Named>(system.Kernel(), "service"));
    const SessionsByPlace sessions{{4, &domain}, {8, &domain}, {12, &plain}};
    CHECK(OpenSaveFolders(sessions).empty());
    domain.SetDomainHandler(2, mount(save_of(1)));
    CHECK(OpenSaveFolders(sessions) == Folders{save_of(1)});
    plain.SetSessionHandler(mount(save_of(2)));
    CHECK(OpenSaveFolders(sessions) == Folders{save_of(1), save_of(2)});
    domain.CloseDomainHandler(2);
    CHECK(OpenSaveFolders(sessions) == Folders{save_of(2)});
    // Another folder of the game, for example the SD card, holds no save data.
    plain.SetSessionHandler(mount({}));
    CHECK(OpenSaveFolders(sessions).empty());
}
