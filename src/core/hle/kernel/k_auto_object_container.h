// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>

#include <boost/intrusive/rbtree.hpp>

#include "common/common_funcs.h"
#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/kernel/k_spin_lock.h"

namespace Kernel {

class KernelCore;
class KProcess;

class KAutoObjectWithListContainer {
public:
    LICHII_NON_COPYABLE(KAutoObjectWithListContainer);
    LICHII_NON_MOVEABLE(KAutoObjectWithListContainer);

    using ListType = boost::intrusive::rbtree<KAutoObjectWithList>;

    KAutoObjectWithListContainer(KernelCore& kernel) : m_lock(), m_object_list() {}

    void Initialize() {}
    void Finalize() {}

    void Register(KAutoObjectWithList* obj);
    void Unregister(KAutoObjectWithList* obj);
    size_t GetOwnedCount(KProcess* owner);

    /// Calls func for each registered object, under the list lock.
    void ForEachObject(const std::function<void(KAutoObjectWithList&)>& func);

private:
    KSpinLock m_lock;
    /// The bytes between m_lock and the list, as a member so that they are zero. As padding they
    /// keep what the memory held before, and a save state load reads the word as a host pointer
    /// when that is the upper half of an address.
    [[maybe_unused]] u32 m_reserved{};
    ListType m_object_list;
};

} // namespace Kernel
