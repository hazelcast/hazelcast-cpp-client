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

#include <chrono>
#include <shared_mutex>

#include <boost/asio/thread_pool.hpp>
#include <boost/thread/executors/work.hpp>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {
class HAZELCAST_API hz_thread_pool
{
public:
    explicit hz_thread_pool();

    explicit hz_thread_pool(size_t num_threads);

    ~hz_thread_pool();

    void close();

    bool closed();

    /** Runs the closure on the calling thread if the pool is closed. */
    void submit(boost::executors::work&& closure);

    /** Runs the closure after the delay, or like submit() on a closed pool. */
    void submit_after(const std::chrono::milliseconds& delay,
                      boost::executors::work&& closure);

    bool try_executing_one();

    boost::asio::thread_pool::executor_type get_executor() const;

    /** If the calling thread is one of this pool. */
    bool running_in_this_thread() const;

private:
    std::unique_ptr<boost::asio::thread_pool> pool_;
    std::atomic<bool> closed_{ false };
    // a closed pool never runs new work, so handing it over must not race
    // close()
    std::shared_timed_mutex close_mutex_;
};
} // namespace util
} // namespace hazelcast
