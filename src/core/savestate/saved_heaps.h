// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/common_types.h"
#include "core/savestate/pointer_table.h"

namespace Core::SaveState {

/// One heap as the file has it.
struct SavedHeap {
    std::string name;
    u64 offset{}; ///< Of slot 0 in guest memory
    u64 object_size{};
    u64 slot_count{};
    std::string free;  ///< One character for each slot: '1' free
    std::string kinds; ///< Two hex digits for each word: FieldTally::KindMask
    u64 bytes_at{};       ///< Of slot 0 in the chunk "slabs"
};

/// Why a heap of the file's layout cannot be used with `bytes` bytes of slab memory and
/// `guest_size` bytes of guest memory. Empty when it can. Every later read of the heap's bytes
/// and strings is inside what this checked.
inline std::string HeapProblem(const SavedHeap& heap, u64 bytes, u64 guest_size) {
    if (heap.object_size == 0 || heap.object_size % sizeof(u64) != 0 || heap.slot_count == 0) {
        return "its object size or slot count is not usable";
    }
    if (heap.bytes_at > bytes || heap.slot_count > (bytes - heap.bytes_at) / heap.object_size) {
        return "its bytes are not in the file";
    }
    if (heap.offset > guest_size ||
        heap.slot_count > (guest_size - heap.offset) / heap.object_size) {
        return "it is not inside guest memory";
    }
    if (heap.free.size() != heap.slot_count ||
        heap.free.find_first_not_of("01") != std::string::npos) {
        return "its list of free slots is not usable";
    }
    if (heap.kinds.size() != heap.object_size / sizeof(u64) * 2 ||
        heap.kinds.find_first_not_of("0123456789abcdef") != std::string::npos) {
        return "its list of kinds is not usable";
    }
    // A mask has no bit for Null and none above the last kind.
    for (size_t at = 0; at < heap.kinds.size(); at += 2) {
        if ((std::stoul(heap.kinds.substr(at, 2), nullptr, 16) & 0x81) != 0) {
            return "its list of kinds has a kind that does not exist";
        }
    }
    return {};
}

/// The heaps of a scan for a file's layout. The memory of each heap is added to `slabs`.
inline nlohmann::json SavedHeapsToJson(const KernelScan& scan, std::vector<u8>& slabs) {
    nlohmann::json heaps = nlohmann::json::array();
    for (const HeapScan& heap : scan.heaps) {
        const auto& info = heap.info;
        std::string free(info.slot_count, '0');
        for (size_t slot = 0; slot < info.slot_count; ++slot) {
            free[slot] = heap.free[slot] ? '1' : '0';
        }
        std::string kinds;
        for (const Common::SaveState::FieldTally& field : heap.fields) {
            kinds += fmt::format("{:02x}", field.KindMask());
        }
        heaps.push_back({{"name", info.name},
                         {"offset", fmt::format("{:#x}", info.start - scan.ranges.guest_base)},
                         {"object_size", info.object_size},
                         {"slot_count", info.slot_count},
                         {"free", std::move(free)},
                         {"kinds", std::move(kinds)},
                         {"bytes_at", slabs.size()}});
        const u8* const begin = reinterpret_cast<const u8*>(info.start);
        slabs.insert(slabs.end(), begin, begin + info.object_size * info.slot_count);
    }
    return heaps;
}

/// The heaps of a file's layout. It throws when the layout cannot be read. HeapProblem must
/// pass for each heap before any of it is used.
inline std::vector<SavedHeap> SavedHeapsFromJson(const nlohmann::json& heaps) {
    std::vector<SavedHeap> out;
    for (const nlohmann::json& item : heaps) {
        out.push_back({item.at("name").get<std::string>(),
                       std::stoull(item.at("offset").get<std::string>(), nullptr, 16),
                       item.at("object_size").get<u64>(), item.at("slot_count").get<u64>(),
                       item.at("free").get<std::string>(), item.at("kinds").get<std::string>(),
                       item.at("bytes_at").get<u64>()});
    }
    return out;
}

} // namespace Core::SaveState
