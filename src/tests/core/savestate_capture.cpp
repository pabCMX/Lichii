// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "common/savestate/plain_pack.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/service/nx2_gsv.h"
#include "core/hle/service/psc/time/system_clock.h"
#include "core/savestate/host_capture.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/core/savestate_packed_entries.h"

namespace {

using namespace Core::SaveState;

/// Notes the form of each entry.
struct Forms final : CaptureVisitor {
    void Raw(void*, size_t size) override {
        forms.emplace_back("raw", size);
    }
    void Value(void*, size_t size) override {
        forms.emplace_back("value", size);
    }
    void Pointers(const PointerList&) override {}
    void Packed(const PackedValue&) override {}
    void Timer(const std::shared_ptr<Core::Timing::EventType>&) override {}
    void NoFileForm(std::string_view) override {}

    std::vector<std::pair<std::string_view, size_t>> forms;
};

} // Anonymous namespace

// A reader asks each packed entry if the file's bytes are a value of it before it changes the
// machine. The lists of two machines can have other entries at a place: a load step has no
// bytes, a value has its own.
TEST_CASE("A packed entry says if bytes fit it, and changes nothing", "[savestate]") {
    struct Ask final : CaptureVisitor {
        void Raw(void*, size_t) override {}
        void Value(void*, size_t) override {}
        void Pointers(const PointerList&) override {}
        void Packed(const PackedValue& value) override {
            answers.push_back(value.fits(bytes));
        }
        void Timer(const std::shared_ptr<Core::Timing::EventType>&) override {}
        void NoFileForm(std::string_view) override {}
        void Named(std::string_view what) override {
            names.emplace_back(what);
        }

        std::span<const u8> bytes;
        std::vector<bool> answers;
        std::vector<std::string> names;
    };
    std::vector<u32> numbers{7, 8, 9};
    u32 steps = 0;
    u32 sets = 0;
    const auto walk = [&](std::span<const u8> bytes) {
        Ask ask;
        ask.bytes = bytes;
        HostCapture capture{ask};
        capture.OnLoad([&steps] { ++steps; });
        capture.State([&numbers] { return numbers; }, [&sets](const std::vector<u32>&) { ++sets; });
        return ask;
    };
    // The bytes of the value: a count of 3 and three numbers.
    Common::SaveState::Packer packed;
    Pack(packed, numbers);

    const Ask none = walk({});
    CHECK(none.answers == std::vector<bool>{true, false});
    // Each entry has a name for the file: the step's, and the type of the value.
    REQUIRE(none.names.size() == 2);
    CHECK(none.names[0] == "a load step");
    CHECK(none.names[1].find("vector") != std::string::npos);
    const Ask whole = walk(packed.bytes);
    CHECK(whole.answers == std::vector<bool>{false, true});
    const Ask cut = walk(std::span{packed.bytes}.first(packed.bytes.size() - 1));
    CHECK(cut.answers == std::vector<bool>{false, false});
    // No question ran a step or set a value.
    CHECK(steps == 0);
    CHECK(sets == 0);
}

// A save rejects a packed value that cannot be unpacked. A video decoder image cannot
// be saved because its mutex belongs to the active video session.
TEST_CASE("The images of nx2:gsv read back from their bytes, but not with a decoder image",
          "[savestate]") {
    using Image = Service::Nx2NativeObjects::Image;
    std::map<u32, Image> images;
    images[1].size = 0x1000;
    images[1].count = 3;
    // What a save asks: do the bytes of the value read back whole.
    const auto reads_back = [&images](std::map<u32, Image>& read) {
        Common::SaveState::Packer out;
        Pack(out, images);
        Common::SaveState::Unpacker in{out.bytes};
        return Unpack(in, read) && in.Done();
    };
    std::map<u32, Image> read;
    REQUIRE(reads_back(read));
    REQUIRE(read.size() == 1);
    CHECK(read.begin()->second.count == 3);
    images[2].decoder = true;
    CHECK(!reads_back(read));
}

// A GameChat camera image (1211) has a mutex of its own, which picks the camera path of
// 426/428. A load gives it a new one, with the mapping state of the save.
TEST_CASE("A camera image of nx2:gsv reads back with a mutex and its GPU mappings",
          "[savestate]") {
    using Image = Service::Nx2NativeObjects::Image;
    std::map<u32, Image> images;
    images[1].decoder_mutex = std::make_shared<std::mutex>();
    images[1].primary = Image::Primary::Borrowed;
    images[1].alias_gpu_vas = {0xB000000000ULL};
    images[2].size = 0x1000;
    Common::SaveState::Packer out;
    Pack(out, images);
    Common::SaveState::Unpacker in{out.bytes};
    std::map<u32, Image> read;
    REQUIRE(Unpack(in, read));
    REQUIRE(in.Done());
    CHECK(read[1].decoder_mutex != nullptr);
    CHECK(read[1].decoder_mutex != images[1].decoder_mutex);
    CHECK(read[1].primary == Image::Primary::Borrowed);
    CHECK(read[1].alias_gpu_vas == images[1].alias_gpu_vas);
    CHECK(read[2].decoder_mutex == nullptr);
}

// A raw block is searched for words that look like addresses of the saving process. A buffer
// of counts or bits must not be: a number can have the value of an address.
TEST_CASE("A buffer with no address in it goes to a file as plain bytes", "[savestate]") {
    // A word with the value of an address of this process, as a bit map can have one.
    std::vector<u64> bits{0, reinterpret_cast<u64>(&bits), ~u64{0}};
    std::vector<u64> pointers{reinterpret_cast<u64>(&bits)};
    Forms forms;
    {
        HostCapture capture{forms};
        capture.PlainBuffer(bits);
        capture.Buffer(pointers);
    }
    REQUIRE(forms.forms.size() == 2);
    CHECK(forms.forms[0] == std::pair<std::string_view, size_t>{"value", 24});
    CHECK(forms.forms[1] == std::pair<std::string_view, size_t>{"raw", 8});
}

TEST_CASE("A capture restores plain state from packed bytes", "[savestate]") {
    std::vector<u32> ranges{1, 2, 3};
    std::map<u64, u64> table{{4, 5}};
    const auto walk = [&](HostCapture& capture) {
        capture.State([&] { return ranges; },
                      [&](const std::vector<u32>& saved) { ranges = saved; });
        capture.Copy(table);
    };

    // A save to bytes, and a load of them into state that changed.
    Core::SaveState::Test::PackedEntries keep;
    {
        HostCapture capture{keep};
        walk(capture);
    }
    REQUIRE(keep.entries.size() == 2);
    CHECK(keep.no_file_form == 0);
    ranges = {7, 7};
    table = {{1, 1}, {2, 2}};
    keep.loading = true;
    {
        HostCapture capture{keep};
        walk(capture);
    }
    CHECK(keep.ok);
    CHECK(ranges == std::vector<u32>{1, 2, 3});
    CHECK(table == std::map<u64, u64>{{4, 5}});

    // Bytes that are not a whole value change nothing.
    keep.entries[0].pop_back();
    keep.next = 0;
    ranges = {8};
    {
        HostCapture capture{keep};
        walk(capture);
    }
    CHECK_FALSE(keep.ok);
    CHECK(ranges == std::vector<u32>{8});
}

TEST_CASE("A restored clock signals only subscribed operation events", "[core][savestate]") {
    using namespace Service::PSC::Time;
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    StandardSteadyClockCore steady{context.system};
    SystemClockCore core{steady};
    EphemeralNetworkSystemClockContextWriter writer{context.system};
    SystemClock clock{context.system, core, false, false};
    Test::PackedEntries before, after;
    HostCapture unsubscribed{before};
    HostCapture subscribed{after};
    clock.CaptureHostState(unsubscribed);
    Kernel::KReadableEvent* event{};
    REQUIRE(clock.GetOperationEventReadableHandle(&event).IsSuccess());
    clock.CaptureHostState(subscribed);
    before.loading = after.loading = true;
    SECTION("The writer exists at load") {
        core.SetContextWriter(writer);
        clock.CaptureHostState(subscribed);
    }
    SECTION("The writer is installed after load") {
        clock.CaptureHostState(subscribed);
        core.SetContextWriter(writer);
    }
    writer.SignalAllNodes(kernel);
    REQUIRE(event->IsSignaled(kernel));
    REQUIRE(event->Reset(kernel).IsSuccess());
    after.next = 0;
    clock.CaptureHostState(unsubscribed);
    writer.SignalAllNodes(kernel);
    CHECK_FALSE(event->IsSignaled(kernel));
    clock.CaptureHostState(subscribed);
    after.next = 0;
    clock.CaptureHostState(subscribed);
    writer.SignalAllNodes(kernel);
    CHECK(event->IsSignaled(kernel));
    REQUIRE(event->Reset(kernel).IsSuccess());
    before.next = 0;
    clock.CaptureHostState(unsubscribed);
    writer.SignalAllNodes(kernel);
    CHECK_FALSE(event->IsSignaled(kernel));
}
