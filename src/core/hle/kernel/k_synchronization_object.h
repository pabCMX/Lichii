// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <span>
#include <vector>

#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/result.h"

namespace Kernel {

class KernelCore;
class Synchronization;
class KThread;
class KThreadQueue;

/// Class that represents a Kernel object that a thread can be waiting on
class KSynchronizationObject : public KAutoObjectWithList {
    KERNEL_AUTOOBJECT_TRAITS(KSynchronizationObject, KAutoObject);

public:
    struct ThreadListNode {
        ThreadListNode* next{};
        KThread* thread{};
    };

    static Result Wait(KernelCore& kernel, s32* out_index, KSynchronizationObject** objects, const s32 num_objects, s64 timeout);

    /// A wait on objects in host memory, for a save state that gives a thread a new host
    /// stack: the queue object, and one list node for each object.
    struct RebuiltWait {
        std::unique_ptr<KThreadQueue> queue;
        std::unique_ptr<ThreadListNode[]> nodes;
    };
    /// Build the queue and nodes for a wait on `objects` from another boot. The saved lists
    /// contain host pointers, so MakeWait never reads them. LinkWaiters links the new nodes.
    [[nodiscard]] static RebuiltWait MakeWait(KernelCore& kernel, KThread* thread,
                                              KSynchronizationObject** objects, s32 num_objects);
    /// The objects of a wait, for the queue object of a thread that is in the wait list of a
    /// synchronization object (Wait and MakeWait make such a queue).
    [[nodiscard]] static std::span<KSynchronizationObject* const> ObjectsOfWait(
        const KThreadQueue* queue);
    /// Makes `nodes` the wait list of this object, in their order. The list that the object
    /// had is not read. The machine must be stopped.
    void LinkWaiters(std::span<ThreadListNode* const> nodes);
    /// Puts `nodes` at the end of the wait list of this object, in their order. The machine
    /// must be stopped.
    void AppendWaiters(std::span<ThreadListNode* const> nodes) {
        for (ThreadListNode* const node : nodes) {
            node->next = nullptr;
            this->LinkNode(node);
        }
    }
    /// The nodes of the wait list of this object, in their order. For a save state load from
    /// another boot, which keeps the waits of the threads that keep their host stack. The
    /// machine must be stopped.
    [[nodiscard]] std::vector<ThreadListNode*> WaitNodes() const {
        std::vector<ThreadListNode*> nodes;
        for (ThreadListNode* node = m_thread_list_head; node != nullptr; node = node->next) {
            nodes.push_back(node);
        }
        return nodes;
    }

    void Finalize(KernelCore& kernel) override;

    virtual bool IsSignaled(KernelCore& kernel) const = 0;

    std::vector<KThread*> GetWaitingThreadsForDebugging(KernelCore& kernel) const;

    void LinkNode(ThreadListNode* node_) {
        // Link the node to the list.
        if (m_thread_list_tail == nullptr) {
            m_thread_list_head = node_;
        } else {
            m_thread_list_tail->next = node_;
        }

        m_thread_list_tail = node_;
    }

    void UnlinkNode(ThreadListNode* node_) {
        // Unlink the node from the list.
        ThreadListNode* prev_ptr =
            reinterpret_cast<ThreadListNode*>(std::addressof(m_thread_list_head));
        ThreadListNode* prev_val = nullptr;
        ThreadListNode *prev, *tail_prev;

        do {
            prev = prev_ptr;
            prev_ptr = prev_ptr->next;
            tail_prev = prev_val;
            prev_val = prev_ptr;
        } while (prev_ptr != node_);

        if (m_thread_list_tail == node_) {
            m_thread_list_tail = tail_prev;
        }

        prev->next = node_->next;
    }

protected:
    explicit KSynchronizationObject(KernelCore& kernel);
    ~KSynchronizationObject() override;

    virtual void OnFinalizeSynchronizationObject() {}

    void NotifyAvailable(KernelCore& kernel, Result result);
    void NotifyAvailable(KernelCore& kernel) {
        return this->NotifyAvailable(kernel, ResultSuccess);
    }

public:
    /// The threads that wait for this object now. Each one holds a reference to it for its wait.
    [[nodiscard]] u32 CountWaiters() const {
        u32 count = 0;
        for (const ThreadListNode* node = m_thread_list_head; node != nullptr; node = node->next) {
            ++count;
        }
        return count;
    }

private:
    ThreadListNode* m_thread_list_head{};
    ThreadListNode* m_thread_list_tail{};
};

} // namespace Kernel
