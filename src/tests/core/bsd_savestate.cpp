// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/internal_network/network.h"
#include "core/savestate/host_capture.h"
#include "core/savestate/host_only.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/savestate_packed_entries.h"

namespace {

struct Reply {
    s32 ret;
    u32 bsd_errno;
};

} // namespace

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
    std::optional<Service::Sockets::BSD_USA> service;
    kernel
        .RunOnHostCoreProcess("bsd-savestate-notifier",
                              [&] {
                                  service.emplace(context.system, "bsd:s", false,
                                                  Service::Sockets::BSD_USA::CreateSelectNotifier(
                                                      context.system, server));
                              })
        .join();
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("bsd-savestate-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    constexpr u64 InAddress = SysmixTests::Context::Base;
    constexpr u64 OutAddress = SysmixTests::Context::Base + 0x100;
    u8* const out_bytes = context.backing + 0x100;
    const auto call = [&](u32 command, std::span<const u32> raw, std::span<const u8> in,
                          u32 out_size) {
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

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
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

    saved.loading = true;
    Service::Sockets::BSD_USA::CaptureDescriptors(capture);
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
