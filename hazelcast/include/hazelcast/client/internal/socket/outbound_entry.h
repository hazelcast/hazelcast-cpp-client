/*
 * Copyright (c) 2008-2025, Hazelcast, Inc. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace hazelcast {
namespace client {
namespace protocol {
class ClientMessage;
}
namespace spi {
namespace impl {
class ClientInvocation;
}
} // namespace spi
namespace internal {
namespace socket {

/**
 * A request in the write queue of a socket. An invocation carries one entry
 * for its request, so that a write allocates nothing; an entry which is not
 * part of an invocation is on the heap.
 */
struct OutboundEntry
{
    /// The entry pushed before this one; used by the queue
    OutboundEntry* next{ nullptr };
    std::shared_ptr<protocol::ClientMessage> message;
    std::shared_ptr<spi::impl::ClientInvocation> invocation;
    /// Whether the entry is a member of its invocation
    bool embedded{ false };
    /// Whether an embedded entry is in a write queue
    std::atomic<bool> in_use{ false };

    /// Called by the writer when it is done with the entry.
    static void release(OutboundEntry* entry)
    {
        if (!entry->embedded) {
            delete entry;
            return;
        }
        // The invocation holds the entry, so it is dropped last. Once the
        // entry is free, the invocation may put it into a queue again.
        auto message = std::move(entry->message);
        auto invocation = std::move(entry->invocation);
        entry->in_use.store(false, std::memory_order_release);
    }
};

/**
 * The write queue of a socket. Any thread pushes, and one thread at a time,
 * the writer, takes all entries at once. The queue also knows whether there is
 * a writer, so a push changes one word that the pushing threads share and
 * nothing else.
 */
class outbound_queue
{
public:
    /**
     * Pushes one entry, or several at once.
     * @param newest linked through next up to the oldest one
     * @return true if there was no writer; then the calling thread is the
     * writer, or has to start one
     */
    bool push(OutboundEntry* newest, OutboundEntry* oldest)
    {
        auto* head = head_.entry.load(std::memory_order_relaxed);
        // Releases the entry to the writer. Acquires as well: a thread that
        // becomes the writer here goes on with what the writer before it left,
        // which that one released in stop_writer.
        do {
            oldest->next = head == no_writer() ? nullptr : head;
        } while (!head_.entry.compare_exchange_weak(
          head, newest, std::memory_order_acq_rel, std::memory_order_relaxed));
        return head == no_writer();
    }

    /**
     * Makes the calling thread the writer without an entry.
     * @return false if there is a writer
     */
    bool start_writer()
    {
        auto* expected = no_writer();
        // Acquires for the reason given in push
        return head_.entry.compare_exchange_strong(expected,
                                                   nullptr,
                                                   std::memory_order_acquire,
                                                   std::memory_order_relaxed);
    }

    /**
     * Called by the writer, and by a thread which discards the entries of a
     * closed socket.
     * @return the entries in the order they were pushed, linked through next,
     * or null if there are none
     */
    OutboundEntry* take_all()
    {
        auto* head = head_.entry.load(std::memory_order_relaxed);
        do {
            if (head == nullptr || head == no_writer()) {
                return nullptr;
            }
        } while (!head_.entry.compare_exchange_weak(
          head, nullptr, std::memory_order_acquire, std::memory_order_relaxed));
        OutboundEntry* first = nullptr;
        while (head) {
            auto* next = head->next;
            head->next = first;
            first = head;
            head = next;
        }
        return first;
    }

    /**
     * Called by the writer when it has nothing left to write.
     * @return true if the writer stops; false if entries arrived meanwhile,
     * and the writer has to go on
     */
    bool stop_writer()
    {
        OutboundEntry* expected = nullptr;
        return head_.entry.compare_exchange_strong(expected,
                                                   no_writer(),
                                                   std::memory_order_release,
                                                   std::memory_order_relaxed);
    }

private:
    static OutboundEntry* no_writer()
    {
        return reinterpret_cast<OutboundEntry*>(std::uintptr_t(1));
    }

    // On a cache line of its own, because every pushing thread writes it.
    struct padded_head
    {
        char padding_before[64];
        std::atomic<OutboundEntry*> entry{ no_writer() };
        char padding_after[64 - sizeof(std::atomic<OutboundEntry*>)];
    };

    // The last entry pushed, null if a writer took all entries, or no_writer.
    padded_head head_;
};

} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast
