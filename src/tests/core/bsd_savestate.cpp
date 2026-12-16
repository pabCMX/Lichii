// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

#ifdef __linux__
#include <sys/resource.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/internal_network/network.h"
#include "core/savestate/host_capture.h"
#include "core/savestate/host_only.h"
#include "core/savestate/service_capture.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/savestate_packed_entries.h"

namespace {

struct Reply {
    s32 ret;
    u32 bsd_errno;
};

} // namespace

TEST_CASE("A saved poll can return to a session that has replied", "[sockets][savestate]") {
    using namespace Core::SaveState;
    Test::PackedEntries entries;
    HostCapture capture{entries};
    const IdlePolls poll{{8, {176, {1, 0, 0, 0}}}};
    CaptureIdlePolls(capture, poll, {});
    entries.loading = true;
    u64 queued{};
    const PollRestorers sessions{{8, [&](u64 thread) { queued = thread; }}};
    CaptureIdlePolls(capture, {}, sessions);
    REQUIRE(entries.ok);
    CHECK(queued == 176);
    entries.next = 0;
    queued = 0;
    CaptureIdlePolls(capture, {{8, {177, {1, 0, 0, 0}}}}, sessions);
    CHECK_FALSE(entries.ok);
    CHECK(queued == 0);
}

TEST_CASE("A save state puts back the socket descriptors of an idle game", "[sockets][savestate]") {
    Network::NetworkInstance network_instance;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    std::shared_ptr<Service::Sockets::BSD_USA> service;
    kernel
        .RunOnHostCoreProcess("bsd-savestate-notifier",
                              [&] {
                                  service = std::make_shared<Service::Sockets::BSD_USA>(
                                      context.system, "bsd:s", false,
                                      Service::Sockets::BSD_USA::CreateSelectNotifier(
                                          context.system, server));
                              })
        .join();
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("bsd-savestate-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    manager->SetSessionHandler(service);

    constexpr u64 InAddress = SysmixTests::Context::Base;
    constexpr u64 OutAddress = SysmixTests::Context::Base + 0x100;
    u8* const out_bytes = context.backing + 0x100;
    const auto prepare = [&](Service::HLERequestContext& request, u32 command,
                             std::span<const u32> raw, std::span<const u8> in, u32 out_size) {
        std::copy(in.begin(), in.end(), context.backing);
        std::fill_n(out_bytes, 0x100, u8{0xa5});

        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.num_buf_a_descriptors.Assign(1);
        header.num_buf_b_descriptors.Assign(1);
        header.data_size.Assign(5 + static_cast<u32>(raw.size()));
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handles, sizeof(handles));
        const auto buffer = [&](std::size_t offset, std::size_t size, u64 address) {
            IPC::BufferDescriptorABW descriptor{};
            descriptor.size_bits_0_31 = static_cast<u32>(size);
            descriptor.address_bits_0_31 = static_cast<u32>(address);
            std::memcpy(words.data() + offset, &descriptor, sizeof(descriptor));
        };
        buffer(5, in.size(), InAddress);
        buffer(8, out_size, OutAddress);
        words[12] = 0x49434653;
        words[14] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + 16);

        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
    };
    const auto call = [&](u32 command, std::span<const u32> raw, std::span<const u8> in,
                          u32 out_size) {
        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        prepare(request, command, raw, in, out_size);
        service->InvokeRequest(request);
        REQUIRE(request.CommandBuffer()[4] == 0x4f434653);
        REQUIRE(request.CommandBuffer()[6] == ResultSuccess.raw);
        return Reply{static_cast<s32>(request.CommandBuffer()[8]), request.CommandBuffer()[9]};
    };

    constexpr u32 Socket = 2, Bind = 13, Shutdown = 22, Write = 24, Read = 25, Close = 26,
                  EventFd = 31;
    constexpr u32 Inet = 2, Dgram = 2, Udp = 17;
    constexpr u32 NonBlock = 4;
    const auto read_counter = [&](u32 fd) {
        const Reply reply = call(Read, std::array{fd}, {}, 8);
        u64 value = 0;
        std::memcpy(&value, out_bytes, sizeof(value));
        return reply.ret == 8 ? std::optional<u64>{value} : std::nullopt;
    };
    const auto write_counter = [&](u32 fd, u64 value) {
        std::array<u8, 8> bytes{};
        std::memcpy(bytes.data(), &value, sizeof(value));
        return call(Write, std::array{fd}, bytes, 0).ret;
    };

    // An idle poll survives a load and wakes on the restored eventfd.
    {
        const Reply event = call(EventFd, std::array<u32, 4>{6, 0, 0, 0}, {}, 0);
        REQUIRE(event.ret == 0);
        const std::array<u8, 8> pollfd{0, 0, 0, 0, 1, 0, 0, 0};
        Service::HLERequestContext poll{kernel, context.Memory(), nullptr, &client};
        prepare(poll, 6, std::array<u32, 2>{1, 0xffffffff}, pollfd, 8);
        service->InvokeRequest(poll);
        REQUIRE(poll.GetIsDeferred());
        Core::SaveState::Test::PackedEntries entries;
        Core::SaveState::HostCapture capture{entries};
        const auto visit = [&](u64 place) {
            Service::Sockets::BSD_USA::CaptureDescriptors(capture);
            Core::SaveState::CaptureDeferredRequest(capture, place, poll);
        };
        visit(8);
        REQUIRE(write_counter(0, 1) == 8);
        entries.loading = true;
        visit(8);
        REQUIRE(entries.ok);
        poll.SetIsDeferred(false);
        service->InvokeRequest(poll);
        REQUIRE(poll.GetIsDeferred());
        entries.next = 0;
        visit(16);
        CHECK_FALSE(entries.ok);
        REQUIRE(write_counter(0, 1) == 8);
        poll.SetIsDeferred(false);
        service->InvokeRequest(poll);
        CHECK_FALSE(poll.GetIsDeferred());
        CHECK(poll.CommandBuffer()[8] == 1);
        CHECK(out_bytes[6] == 1);
        REQUIRE(call(Close, std::array{0u}, {}, 0).ret == 0);
    }
    const Reply blocking = call(EventFd, std::array<u32, 4>{}, {}, 0);
    REQUIRE(blocking.ret >= 0);
    const u32 blocking_fd = static_cast<u32>(blocking.ret);
    Service::HLERequestContext pending{kernel, context.Memory(), nullptr, &client};
    prepare(pending, Read, std::array{blocking_fd}, {}, 8);
    service->InvokeRequest(pending);
    REQUIRE(pending.GetIsDeferred());
    auto& checks = Core::SaveState::HostOnlyChecks::Get();
    CHECK_FALSE(checks.FirstReason().has_value());
    CHECK_FALSE(checks.EndForLoad().has_value());
    Core::SaveState::Test::PackedEntries waiting;
    Core::SaveState::HostCapture wait_capture{waiting};
    const auto visit_wait = [&] {
        Service::Sockets::BSD_USA::CaptureDescriptors(wait_capture);
        Core::SaveState::CaptureDeferredRequest(wait_capture, 8, pending);
    };
    visit_wait();
    REQUIRE(write_counter(blocking_fd, 2) == 8);
    waiting.loading = true;
    visit_wait();
    REQUIRE(waiting.ok);
    pending.SetIsDeferred(false);
    service->InvokeRequest(pending);
    REQUIRE(pending.GetIsDeferred());
    REQUIRE(write_counter(blocking_fd, 1) == 8);
    pending.SetIsDeferred(false);
    service->InvokeRequest(pending);
    CHECK_FALSE(pending.GetIsDeferred());
    CHECK(pending.CommandBuffer()[8] == 8);
    CHECK_FALSE(checks.FirstReason().has_value());
    REQUIRE(call(Close, std::array{blocking_fd}, {}, 0).ret == 0);

    const Reply event = call(EventFd, std::array<u32, 4>{NonBlock, 0, 3, 0}, {}, 0);
    REQUIRE(event.ret >= 0);
    const u32 event_fd = static_cast<u32>(event.ret);
    const Reply socket = call(Socket, std::array{Inet, Dgram, Udp}, {}, 0);
    REQUIRE(socket.ret >= 0);
    const u32 socket_fd = static_cast<u32>(socket.ret);
    SCOPE_EXIT {
        call(Close, std::array{event_fd}, {}, 0);
        call(Close, std::array{socket_fd}, {}, 0);
    };
    CHECK_FALSE(Core::SaveState::HostOnlyChecks::Get().FirstReason().has_value());

    Core::SaveState::Test::PackedEntries saved;
    Core::SaveState::HostCapture capture{saved};
    Service::Sockets::BSD_USA::CaptureDescriptors(capture);
    // The time after the save: the counter moves, an eventfd opens, the socket closes.
    REQUIRE(write_counter(event_fd, 5) == 8);
    const Reply later = call(EventFd, std::array<u32, 4>{NonBlock, 0, 1, 0}, {}, 0);
    REQUIRE(later.ret >= 0);
    REQUIRE(call(Close, std::array{socket_fd}, {}, 0).ret == 0);
    REQUIRE(static_cast<u32>(later.ret) != event_fd);
    REQUIRE(static_cast<u32>(later.ret) != socket_fd);

#ifdef __linux__
    // Exhaust host descriptors for the restore. It must leave the live table intact.
    {
        rlimit original{};
        REQUIRE(getrlimit(RLIMIT_NOFILE, &original) == 0);
        const rlimit limit{0, original.rlim_max};
        saved.preparing = true;
        {
            REQUIRE(setrlimit(RLIMIT_NOFILE, &limit) == 0);
            SCOPE_EXIT {
                setrlimit(RLIMIT_NOFILE, &original);
            };
            REQUIRE_THROWS_AS(Service::Sockets::BSD_USA::CaptureDescriptors(capture),
                              std::runtime_error);
        }
        CHECK(read_counter(event_fd) == std::optional<u64>{8});
        CHECK(read_counter(static_cast<u32>(later.ret)) == std::optional<u64>{1});
        saved.next = 0;
        Service::Sockets::BSD_USA::CaptureDescriptors(capture);
        REQUIRE(saved.prepared);
        REQUIRE(write_counter(event_fd, 6) == 8);
        CHECK(read_counter(event_fd) == std::optional<u64>{6});
        // No descriptor is available to open a second socket during installation.
        REQUIRE(setrlimit(RLIMIT_NOFILE, &limit) == 0);
        SCOPE_EXIT {
            setrlimit(RLIMIT_NOFILE, &original);
        };
        saved.prepared();
        saved.prepared = {};
    }
#else
    saved.loading = true;
    Service::Sockets::BSD_USA::CaptureDescriptors(capture);
#endif
    REQUIRE(saved.ok);
    CHECK(read_counter(event_fd) == std::optional<u64>{3});
    CHECK(read_counter(event_fd) == std::nullopt);
    // The eventfd of the time after the save is gone.
    CHECK(call(Close, std::array{static_cast<u32>(later.ret)}, {}, 0).ret == -1);
    // The socket is a working host socket again.
    const std::array<u8, 16> loopback{16, 2, 0, 0, 127, 0, 0, 1};
    CHECK(call(Bind, std::array{socket_fd}, loopback, 0).ret == 0);
    CHECK(call(Close, std::array{socket_fd}, {}, 0).ret == 0);

    // A bound socket is refused.
    const Reply bound = call(Socket, std::array{Inet, Dgram, Udp}, {}, 0);
    REQUIRE(bound.ret >= 0);
    const u32 bound_fd = static_cast<u32>(bound.ret);
    REQUIRE(call(Bind, std::array{bound_fd}, loopback, 0).ret == 0);
    CHECK(Core::SaveState::HostOnlyChecks::Get().FirstReason().has_value());
    REQUIRE(call(Close, std::array{bound_fd}, {}, 0).ret == 0);
    CHECK_FALSE(Core::SaveState::HostOnlyChecks::Get().FirstReason().has_value());

    // So is a socket with a side shut down, also when the shutdown failed.
    const Reply shut = call(Socket, std::array{Inet, Dgram, Udp}, {}, 0);
    REQUIRE(shut.ret >= 0);
    const u32 shut_fd = static_cast<u32>(shut.ret);
    call(Shutdown, std::array<u32, 2>{shut_fd, 1}, {}, 0);
    CHECK(Core::SaveState::HostOnlyChecks::Get().FirstReason().has_value());
    REQUIRE(call(Close, std::array{shut_fd}, {}, 0).ret == 0);
}
