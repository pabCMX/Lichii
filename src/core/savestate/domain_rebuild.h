// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <map>
#include <utility>
#include <vector>

namespace Core::SaveState {

/// One slot of a service domain on this machine, for PlanDomainRebuild.
template <typename Setup>
struct DomainSlot {
    enum class Kind {
        Empty, ///< No object, or a closed one
        Ours,  ///< An object of the kind that a load makes again, with its setup
        Other, ///< An object of another kind, replaced only at a slot of the file's objects
    };
    Kind kind{Kind::Empty};
    Setup setup{};
};

/// What a load from a file does to one domain for the objects of a kind that it makes again
/// first close `close`, then make `make` at its slot with its setup.
template <typename Setup>
struct DomainRebuildPlan {
    std::vector<std::size_t> close;
    std::vector<std::pair<std::size_t, Setup>> make;
};

/// `live` is this machine's domain by slot, `saved` the file's objects of the kind by slot.
/// This machine's objects of the kind that the file does not hold at their slot, or holds with
/// another setup, are closed. The file's objects that this machine does not have at their slot
/// are made, also past the domain's end and over an object of another kind: the game holds the
/// slot as the file's object. Other slots with an object of another kind are left as they are.
template <typename Setup>
[[nodiscard]] DomainRebuildPlan<Setup> PlanDomainRebuild(
    const std::vector<DomainSlot<Setup>>& live, const std::map<std::size_t, Setup>& saved) {
    using Kind = typename DomainSlot<Setup>::Kind;
    DomainRebuildPlan<Setup> plan;
    for (std::size_t slot = 0; slot < live.size(); ++slot) {
        if (live[slot].kind != Kind::Ours) {
            continue;
        }
        const auto it = saved.find(slot);
        if (it == saved.end() || !(it->second == live[slot].setup)) {
            plan.close.push_back(slot);
        }
    }
    for (const auto& [slot, setup] : saved) {
        if (slot >= live.size() || live[slot].kind != Kind::Ours || !(live[slot].setup == setup)) {
            plan.make.emplace_back(slot, setup);
        }
    }
    return plan;
}

} // namespace Core::SaveState
