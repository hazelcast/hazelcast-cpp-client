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
#include <mutex>
#include <vector>

#include <boost/asio/io_context.hpp>

#include "hazelcast/util/export.h"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251) // for dll export
#endif

namespace hazelcast {
namespace client {
namespace internal {
namespace socket {
/**
 * The threads that write for the connections, each with a context of its own.
 * One thread that is mostly awake does it for less processor time than several
 * ones which have to be woken up for each write, but it can only do so much. So
 * a thread gets a few connections before the next one gets any.
 *
 * Has to live longer than the places in it.
 */
class HAZELCAST_API write_threads
{
public:
    static constexpr std::size_t CONNECTIONS_PER_THREAD = 3;
    /// The writer encrypts too, which keeps it busy with large values
    static constexpr std::size_t CONNECTIONS_PER_THREAD_WITH_TLS = 2;

    /**
     * A connection has one from its creation until it is closed, and keeps its
     * thread.
     */
    class HAZELCAST_API place
    {
    public:
        explicit place(write_threads& threads);
        ~place();

        place(const place&) = delete;
        place& operator=(const place&) = delete;

        /// Also valid after give_back
        boost::asio::io_context& context() const;

        /// Only the first call has an effect
        void give_back();

    private:
        write_threads& threads_;
        const std::size_t index_;
        std::atomic<bool> is_taken_{ true };
    };

    /**
     * @param contexts at least one
     * @param connections_per_thread how many a thread gets before the next one
     * gets any
     */
    explicit write_threads(
      std::vector<boost::asio::io_context*> contexts,
      std::size_t connections_per_thread = CONNECTIONS_PER_THREAD);

private:
    std::size_t take();
    void give_back(std::size_t index);

    const std::vector<boost::asio::io_context*> contexts_;
    const std::size_t connections_per_thread_;
    std::mutex mutex_;
    /// How many each thread has
    std::vector<std::size_t> connections_;
};
} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
