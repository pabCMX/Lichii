// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "core/savestate/host_capture.h"

namespace Core::SaveState::Test {

/// Keeps the packed entries of one walk and gives them to the next walk, as a file does.
struct PackedEntries final : CaptureVisitor {
    void Named(std::string_view name) override {
        names.emplace_back(name);
    }
    void Raw(void*, size_t) override {}
    void Value(void*, size_t) override {}
    void Pointers(const PointerList&) override {}
    void Packed(const PackedValue& value) override {
        if (preparing) {
            if (value.prepare) {
                prepared = value.prepare(entries.at(next));
            }
            ++next;
        } else if (loading) {
            ok = ok && value.set(entries.at(next++));
        } else {
            entries.push_back(value.get());
            ok = ok && (!value.fits || value.fits(entries.back()));
        }
    }
    void Timer(const std::shared_ptr<Core::Timing::EventType>&) override {}
    void NoFileForm(std::string_view) override {
        ++no_file_form;
    }

    std::vector<std::string> names;
    std::vector<std::vector<u8>> entries;
    size_t next{};
    bool loading{};
    bool preparing{};
    std::function<void()> prepared;
    bool ok{true};
    u32 no_file_form{};
};

} // namespace Core::SaveState::Test
