// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <numeric>
#include <optional>
#include <span>

#include "common/common_types.h"

namespace VideoCommon {

/// After the fence drain, the last scan's sum and the slots since it form one count.
/// A reset after the scan leaves only the slots after that reset.
template <typename Pool, typename Query>
std::optional<u64> ResolveSamplesWindow(Pool& pool, const Query* live, u64 tick, u64 amend,
                                        bool has_carry, std::span<const size_t> resets) {
    const bool use_carry = has_carry && resets.empty();
    if (!live && !use_carry) {
        return std::nullopt;
    }
    u64 total = use_carry ? amend : 0;
    if (live) {
        pool.ForEachBankOf(*live, [&](auto* bank, size_t start, size_t count) {
            bank->Sync(start, count, tick);
            const auto first = bank->GetResults().begin() + start;
            total = std::accumulate(first, first + count, total);
        });
    }
    return total;
}

template <typename Query, typename GetReport, typename Resolve>
void ResolveSamplesQueryRanges(std::span<const size_t> reports, std::span<const size_t> resets,
                               const Query* live_query, bool has_carry, GetReport&& get_report,
                               Resolve&& resolve) {
    size_t packed_offset = 0;
    const auto resolve_range = [&](std::span<const size_t> range, const Query* live) {
        if (range.empty() && !live) {
            return;
        }
        const auto& longest_prefix = live ? *live : get_report(range.back());
        const bool scan = live || has_carry || longest_prefix.size_slots > 1;
        resolve(range, longest_prefix, packed_offset, has_carry, scan);
        packed_offset += longest_prefix.size_slots;
    };

    size_t first_report = 0;
    for (const size_t reset : resets) {
        resolve_range(reports.subspan(first_report, reset - first_report), nullptr);
        first_report = reset;
        has_carry = false;
    }
    resolve_range(reports.subspan(first_report), live_query);
}

} // namespace VideoCommon
