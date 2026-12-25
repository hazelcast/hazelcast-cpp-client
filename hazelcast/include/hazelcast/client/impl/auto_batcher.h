/*
 * Copyright (c) 2008-2026, Hazelcast, Inc. All Rights Reserved.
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
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>

#include <boost/smart_ptr/atomic_shared_ptr.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>
#include <boost/thread/future.hpp>

#include "hazelcast/client/impl/id_batch.h"
#include "hazelcast/client/spi/impl/invocation_result.h"
#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {
class hz_thread_pool;
}
namespace client {
namespace impl {

/**
 * Serves IDs from an {@link id_batch} one by one, fetching a new batch when
 * the current one is spent or expired.
 *
 * This is the C++ analogue of com.hazelcast.flakeidgen.impl.AutoBatcher. The
 * Java client's {@code AutoBatcher.newId()} is synchronous: it holds a lock
 * across a blocking batch fetch and loops until it has an ID. The C++ client
 * exposes an async API, so the equivalent guarantees are achieved without
 * blocking the caller or an IO thread:
 *
 *  - lock-free fast path while the current batch has IDs;
 *  - single-flight batch fetch: concurrent callers that hit an exhausted
 *    batch wait for one outstanding request (no thundering herd);
 *  - the thread which receives the batch hands its IDs to the waiting callers
 *    in the order of their calls, and only then offers the rest to new
 *    callers. A waiting caller never competes for an ID, so it cannot starve;
 *  - Always returns a valid id (different from INT64_MIN)
 *
 * The batch supplier is injected, mirroring Java's IdBatchSupplier "separate
 * class due to testability" so the logic is unit-testable without a cluster.
 */
class HAZELCAST_API auto_batcher
{
public:
    using batch_handler = std::function<void(id_batch)>;
    using exception_handler = std::function<void(const boost::exception_ptr&)>;
    /**
     * Fetches a batch of the given size and calls one of the handlers, once
     * and on any thread. The handlers do not block. An exception which the
     * supplier throws counts as a call of the exception handler.
     */
    using id_batch_supplier =
      std::function<void(int32_t, batch_handler, exception_handler)>;
    using owner_getter = std::function<std::shared_ptr<void>()>;

    /**
     * @param get_owner returns what this batcher is a part of. The batcher
     * keeps it while a fetch is under way, since the application can drop it
     * meanwhile. Without it the caller keeps the batcher.
     */
    auto_batcher(int32_t batch_size,
                 std::chrono::milliseconds validity,
                 std::shared_ptr<util::hz_thread_pool> executor,
                 id_batch_supplier supplier,
                 owner_getter get_owner = nullptr);

    /// The callers which still wait get a broken promise
    ~auto_batcher();

    /**
     * Returns the next ID from the current batch, or fetches a new batch from
     * the supplier if the current batch is spent or expired. Never resolves
     * to INT64_MIN.
     */
    boost::future<int64_t> new_id();

private:
    class block
    {
    public:
        block(id_batch batch, std::chrono::milliseconds validity);

        /**
         * Returns the next ID, or INT64_MIN if this block is exhausted or
         * expired.
         */
        int64_t next();

        /**
         * Non-consuming check: true if the block is not expired and still has
         * at least one unreturned ID. Used by the fetch loop to decide
         * whether a freshly fetched batch is worth installing.
         */
        bool usable() const;

    private:
        id_batch id_batch_;
        std::chrono::steady_clock::time_point invalid_since_;
        std::atomic<int32_t> num_returned_;
    };

    using waiter = boost::shared_ptr<spi::impl::direct_state<int64_t>>;

    /// Called by the one thread which set fetching_
    void fetch();

    /**
     * Serves the waiting callers from the batch. If there are more of them
     * than IDs, the next fetch starts on the executor: not from here, since a
     * supplier which calls its handler right away would nest the calls. Only a
     * closed executor runs it here; the fetch then fails and ends that.
     */
    void batch_arrived(id_batch batch);

    void fetch_failed(const boost::exception_ptr& exception);

    /// Runs the continuations of the user on the executor
    template<typename F>
    void complete(F set);

    const int32_t batch_size_;
    const std::chrono::milliseconds validity_;
    const std::shared_ptr<util::hz_thread_pool> executor_;
    id_batch_supplier supplier_;
    owner_getter get_owner_;

    boost::atomic_shared_ptr<block> block_;

    /// Guards the fields below and the replacement of block_
    std::mutex mutex_;
    std::deque<waiter> waiters_;
    bool fetching_;
    /// Set while fetching_ is
    std::shared_ptr<void> owner_;
};

} // namespace impl
} // namespace client
} // namespace hazelcast
