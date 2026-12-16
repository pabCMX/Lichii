// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <utility>
#include <catch2/catch_test_macros.hpp>
#ifdef _WIN32
#include <stdexcept>
#include <string_view>
#include <windows.h>
#include "common/dynamic_library.h"
#elif defined(HAS_NCE)
#include <unistd.h>
#endif

#include "common/host_memory.h"
#include "tests/common/host_memory_test_access.h"

namespace {
#if defined(__OPENORBIS__) || defined(__managarm__)
constexpr size_t FastmemAttemptsPerAllocation = 0;
#else
constexpr size_t FastmemAttemptsPerAllocation = 1;
#endif

#ifdef _WIN32
void CheckMemoryState(void* address, DWORD expected) {
    MEMORY_BASIC_INFORMATION info{};
    REQUIRE(VirtualQuery(address, &info, sizeof(info)) == sizeof(info));
    REQUIRE(info.State == expected);
}
#endif
} // namespace

TEST_CASE("Host memory allocation failure permits a successful retry", "[host_memory_failure]") {
    Common::HostMemoryTestAccess allocations;
    {
        Common::HostMemory memory{0x10000, 0x400000};
        CHECK(memory.BackingBasePointer() == nullptr);
        CHECK(memory.VirtualBasePointer() == nullptr);
        CHECK(allocations.FastmemAttempts() == FastmemAttemptsPerAllocation);
        CHECK(allocations.FallbackAttempts() == 1);
    }

    allocations.AllowFallback();
    {
        Common::HostMemory memory{0x10000, 0x400000};
        REQUIRE(memory.BackingBasePointer() != nullptr);
        CHECK(memory.VirtualBasePointer() == nullptr);
#ifdef HAS_NCE
        CHECK_FALSE(memory.EnableDirectMappedAddress());
#endif
        memory.BackingBasePointer()[0] = 42;
        memory.BackingBasePointer()[0xffff] = 99;
        CHECK(memory.BackingBasePointer()[0] == 42);
        CHECK(memory.BackingBasePointer()[0xffff] == 99);
    }
    CHECK(allocations.FastmemAttempts() == 2 * FastmemAttemptsPerAllocation);
    CHECK(allocations.FallbackAttempts() == 2);
}

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__managarm__)
TEST_CASE("POSIX shared backing resize failure uses the non-fastmem fallback",
          "[host_memory_failure]") {
    Common::HostMemoryTestAccess allocations{false};
    allocations.AllowFastmem();
    allocations.FailPosixBackingResize();

    Common::HostMemory memory{0x10000, 0x400000};
    REQUIRE(allocations.PosixBackingResizeAttempts() == 1);
    CHECK(allocations.FastmemAttempts() == 1);
    CHECK(allocations.FallbackAttempts() == 1);
    REQUIRE(memory.BackingBasePointer() != nullptr);
    CHECK(memory.VirtualBasePointer() == nullptr);
    memory.Map(0, 0, 0x1000, Common::MemoryPermission::ReadWrite, false);
    memory.BackingBasePointer()[0] = 42;
    CHECK(memory.BackingBasePointer()[0] == 42);
}
#endif

#ifdef HAS_NCE
TEST_CASE("Native and JIT fastmem reuse the same arena without sharing address mode",
          "[host_memory_failure]") {
    if (sysconf(_SC_PAGESIZE) != 0x1000) {
        SKIP("Identity mapping requires 4 KiB host pages");
    }

    constexpr size_t virtual_size = 1ULL << 38;
    constexpr size_t page_size = 0x1000;
    Common::HostMemory memory{0x10000, virtual_size};
    if (!memory.EnableDirectMappedAddress()) {
        SKIP("No executable shared reservation within the 39-bit host window");
    }

    const auto base = reinterpret_cast<size_t>(memory.VirtualBasePointer());
    constexpr size_t offset = virtual_size - page_size;
    constexpr auto perms = Common::MemoryPermission::ReadWrite;
    CHECK(memory.VirtualSize() == virtual_size);
    REQUIRE(base <= (1ULL << 39) - virtual_size);
    memory.Map(base + offset, page_size, page_size, perms, false);
    memory.VirtualBasePointer()[offset] = 17;
    CHECK(memory.BackingBasePointer()[page_size] == 17);

    memory.ResetVirtualMappings();
    REQUIRE_FALSE(memory.IsDirectMapped());
    memory.Map(offset, 2 * page_size, page_size, perms, false);
    memory.VirtualBasePointer()[offset] = 23;
    CHECK(memory.BackingBasePointer()[2 * page_size] == 23);
    CHECK(memory.BackingBasePointer()[page_size] == 17);
}
#endif

#if defined(_WIN32) && defined(MEM_PRESERVE_PLACEHOLDER)
static bool Mapped(Common::HostMemory& memory, size_t offset) {
    MEMORY_BASIC_INFORMATION info{};
    return VirtualQuery(memory.VirtualBasePointer() + offset, &info, sizeof(info)) == sizeof(info) &&
           info.State == MEM_COMMIT && info.Type == MEM_MAPPED;
}

TEST_CASE("A failed Windows map does not publish a backing offset", "[host_memory_failure]") {
    Common::HostMemory memory{0x40000, 0x400000};
    auto* const base = memory.VirtualBasePointer();
    REQUIRE(base != nullptr);
    constexpr auto perms = Common::MemoryPermission::ReadWrite;
    memory.Map(0x80000, 0, 0x10000, perms, false);

    // A single view cannot replace two placeholders. Split the reservation inside the
    // requested range without changing the arena's records.
    REQUIRE(VirtualFreeEx(GetCurrentProcess(), base + 0x20000, 0x10000,
                          MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    memory.Map(0x10000, 0x10000, 0x20000, perms, false);
    CHECK_FALSE(Mapped(memory, 0x10000));
    CHECK(memory.MappedViews(0x10000, 0x20000).empty());
    memory.Map(0x10000, 0x10000, 0x20000, perms, false);
    CHECK(Mapped(memory, 0x10000));
    CHECK(Mapped(memory, 0x80000));
}

TEST_CASE("A failed Windows map can retry across a whole fragmented gap",
          "[host_memory_failure]") {
    Common::HostMemory memory{0x40000, 0x400000};
    auto* const base = memory.VirtualBasePointer();
    REQUIRE(base != nullptr);
    constexpr auto perms = Common::MemoryPermission::ReadWrite;
    memory.Map(0x10000, 0, 0x10000, perms, false);
    memory.Map(0x40000, 0x30000, 0x10000, perms, false);

    // The arena sees one free gap between the two views. Windows sees two placeholders.
    REQUIRE(VirtualFreeEx(GetCurrentProcess(), base + 0x20000, 0x10000,
                          MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER));
    {
        const Common::HostMemory::MappingRestore restoring{memory};
        CHECK_THROWS_AS(memory.Map(0x20000, 0x10000, 0x20000, perms, false), std::runtime_error);
    }
    REQUIRE_FALSE(Mapped(memory, 0x20000));
    memory.Map(0x20000, 0x10000, 0x20000, perms, false);
    CHECK(Mapped(memory, 0x20000));
    CHECK(Mapped(memory, 0x30000));
}

TEST_CASE("A failed partial unmap stops a Windows restore before remapping either end",
          "[host_memory_failure]") {
    Common::HostMemory memory{0x40000, 0x400000};
    REQUIRE(memory.VirtualBasePointer() != nullptr);
    constexpr size_t offset = 0x20000;
    constexpr size_t size = 0x30000;
    memory.Map(offset, 0, size, Common::MemoryPermission::ReadWrite, false);
    REQUIRE(Mapped(memory, offset));

    // Replace the view with committed private pages. Both ends still have protections
    // to query, but UnmapViewOfFile2 must fail because these pages are no longer a view.
    Common::DynamicLibrary library{"Kernelbase"};
    BOOL(WINAPI * unmap)(HANDLE, PVOID, ULONG){};
    PVOID(WINAPI * allocate)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG){};
    REQUIRE(library.GetSymbol("UnmapViewOfFile2", &unmap));
    REQUIRE(library.GetSymbol("VirtualAlloc2", &allocate));
    auto* const base = memory.VirtualBasePointer() + offset;
    REQUIRE(unmap(GetCurrentProcess(), base, MEM_PRESERVE_PLACEHOLDER));
    REQUIRE(allocate(GetCurrentProcess(), base, size,
                     MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr,
                     0) == base);
    {
        const Common::HostMemory::MappingRestore restoring{memory};
        try {
            memory.Unmap(offset + 0x10000, 0x10000, false);
            FAIL("The failed unmap did not stop the restore");
        } catch (const std::runtime_error& error) {
            CHECK(std::string_view{error.what()}.find("Windows error") != std::string_view::npos);
        }
    }
    // Give the private pages back as a placeholder, so that the arena can join and release its
    // reservation. With MEM_PRESERVE_PLACEHOLDER the call takes the size of the range.
    const BOOL released = VirtualFree(base, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    const DWORD release_error = released ? ERROR_SUCCESS : GetLastError();
    CAPTURE(release_error);
    CHECK(released);
}
#endif

#ifdef _WIN32
TEST_CASE("Fallback backing memory is released on Windows", "[host_memory_failure]") {
    Common::HostMemoryTestAccess allocations{false};
    void* backing{};
    {
        Common::HostMemory memory{0x10000, 0x400000};
        backing = memory.BackingBasePointer();
        REQUIRE(backing != nullptr);
    }
    CheckMemoryState(backing, MEM_FREE);
}
#endif

TEST_CASE("Moving fallback memory transfers ownership", "[host_memory_failure]") {
    Common::HostMemoryTestAccess allocations{false};
    std::optional<Common::HostMemory> destination;
    u8* backing{};
    {
        Common::HostMemory source{0x10000, 0x400000};
        backing = source.BackingBasePointer();
        REQUIRE(backing != nullptr);
        backing[0] = 42;
        destination.emplace(std::move(source));
#ifdef _WIN32
        CHECK(source.BackingBasePointer() == nullptr);
#else
        REQUIRE(source.BackingBasePointer() == nullptr);
#endif
        REQUIRE(destination->BackingBasePointer() == backing);
    }
#ifdef _WIN32
    CheckMemoryState(backing, MEM_COMMIT);
#endif
    CHECK(destination->BackingBasePointer()[0] == 42);
    destination.reset();
#ifdef _WIN32
    CheckMemoryState(backing, MEM_FREE);
#endif
}

TEST_CASE("Move assignment releases replaced fallback memory", "[host_memory_failure]") {
    Common::HostMemoryTestAccess allocations{false};
    Common::HostMemory destination{0x10000, 0x400000};
    [[maybe_unused]] u8* replaced = destination.BackingBasePointer();
    REQUIRE(replaced != nullptr);
    u8* backing{};
    {
        Common::HostMemory source{0x10000, 0x400000};
        backing = source.BackingBasePointer();
        REQUIRE(backing != nullptr);
        backing[0] = 99;
        destination = std::move(source);
#ifdef _WIN32
        CHECK(source.BackingBasePointer() == nullptr);
#else
        REQUIRE(source.BackingBasePointer() == nullptr);
#endif
        REQUIRE(destination.BackingBasePointer() == backing);
#ifdef _WIN32
        CheckMemoryState(replaced, MEM_FREE);
#endif
    }
#ifdef _WIN32
    CheckMemoryState(backing, MEM_COMMIT);
#endif
    CHECK(destination.BackingBasePointer()[0] == 99);
    auto& self = destination;
    destination = std::move(self);
    REQUIRE(destination.BackingBasePointer() == backing);
    CHECK(destination.BackingBasePointer()[0] == 99);
}
