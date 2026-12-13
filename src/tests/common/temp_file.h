// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <random>
#include <string_view>
#include <system_error>

#include <fmt/format.h>

/// A file in the temp directory for one test run, removed at the end. Two runs of a test at the
/// same time (two build folders, a parallel ctest) must not read each other's files: a kernel
/// image of another process loads, and the test then hangs or crashes.
struct TestTempFile {
    explicit TestTempFile(std::string_view name)
        : path{std::filesystem::temp_directory_path() /
               fmt::format("lichii-test-{:08x}-{}", std::random_device{}(), name)} {}
    ~TestTempFile() {
        std::error_code error;
        std::filesystem::remove(path, error);
    }
    TestTempFile(const TestTempFile&) = delete;
    TestTempFile& operator=(const TestTempFile&) = delete;

    std::filesystem::path path;
};

/// A folder in the temp directory for one test run, removed with all it holds at the end.
struct TestTempFolder {
    explicit TestTempFolder(std::string_view name)
        : path{std::filesystem::temp_directory_path() /
               fmt::format("lichii-test-{:08x}-{}", std::random_device{}(), name)} {
        std::filesystem::create_directories(path);
    }
    ~TestTempFolder() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    TestTempFolder(const TestTempFolder&) = delete;
    TestTempFolder& operator=(const TestTempFolder&) = delete;

    std::filesystem::path path;
};
