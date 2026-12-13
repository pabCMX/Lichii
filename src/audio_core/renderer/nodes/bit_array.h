// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <vector>

#include "common/common_types.h"

namespace AudioCore::Renderer {
/**
 * Represents an array of bits used for nodes and edges for the mixing graph.
 */
struct BitArray {
    void reset() {
        buffer.assign(buffer.size(), false);
    }

    /// The member that belongs to the host process (see Kernel::KThread::ForEachHostMember).
    template <typename F>
    void ForEachHostMember(F&& each) {
        each(std::addressof(buffer), sizeof(buffer));
    }

    /// Bits
    std::vector<bool> buffer{};
    /// Size of the buffer
    u32 size{};
};

} // namespace AudioCore::Renderer
