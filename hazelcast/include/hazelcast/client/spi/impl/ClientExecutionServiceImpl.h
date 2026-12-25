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

#include <mutex>

#include <boost/asio/steady_timer.hpp>
#include <boost/asio/post.hpp>

#include "hazelcast/client/spi/lifecycle_service.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/util/hz_thread_pool.h"

namespace hazelcast {
class logger;

namespace client {
class client_properties;

namespace spi {
namespace impl {
class HAZELCAST_API ClientExecutionServiceImpl
  : public std::enable_shared_from_this<ClientExecutionServiceImpl>
{
public:
    ClientExecutionServiceImpl(const std::string& name,
                               const client_properties& properties,
                               int32_t user_pool_size,
                               spi::lifecycle_service& service);

    ~ClientExecutionServiceImpl();

    /**
     * The number of threads of the user executor
     * @param configured the number the application set, or none if it is not
     * positive
     * @param core_count the cores that the process may use, 0 if not known
     */
    static int32_t find_user_pool_size(int32_t configured, int core_count);

    void start();

    void shutdown();

    template<typename CompletionToken>
    void execute(CompletionToken token)
    {
        internal_executor_->submit(token);
    }

    template<typename CompletionToken>
    void schedule(CompletionToken token, const std::chrono::milliseconds& delay)
    {
        internal_executor_->submit_after(delay, token);
    }

    template<typename CompletionToken>
    std::shared_ptr<boost::asio::steady_timer> schedule_with_repetition(
      CompletionToken token,
      const std::chrono::milliseconds& delay,
      const std::chrono::milliseconds& period)
    {
        auto timer = std::make_shared<boost::asio::steady_timer>(
          internal_executor_->get_executor());
        return schedule_with_repetition_internal(token, delay, period, timer);
    }

    /**
     * Cancels a timer returned by schedule_with_repetition().
     * Use it instead of the timer's own cancel(): a repeating timer is armed
     * again on the thread pool, and a timer is not safe to use from two
     * threads at once. A task that runs now, or whose wait has already ended,
     * completes and is not repeated.
     */
    void cancel(const std::shared_ptr<boost::asio::steady_timer>& timer)
    {
        std::lock_guard<std::mutex> guard(timers_mutex_);
        // Ends the wait, and marks the timer as cancelled for a running task
        timer->expires_at((boost::asio::steady_timer::time_point::min)());
    }

    static void shutdown_thread_pool(hazelcast::util::hz_thread_pool* pool);

    util::hz_thread_pool& get_user_executor();

    /// For the futures which the application gets: they can outlive the client
    const std::shared_ptr<util::hz_thread_pool>& share_user_executor() const
    {
        return user_executor_;
    }

    util::hz_thread_pool& get_schema_replication_executor();

    bool running_in_this_thread() const;

private:
    std::unique_ptr<util::hz_thread_pool> internal_executor_;
    std::shared_ptr<util::hz_thread_pool> user_executor_;
    std::unique_ptr<util::hz_thread_pool> schema_replication_executor_;
    spi::lifecycle_service& lifecycle_service_;
    const client_properties& client_properties_;
    int32_t user_pool_size_;
    // guards arming a repeating timer again against cancel()
    std::mutex timers_mutex_;

    template<typename CompletionToken>
    std::shared_ptr<boost::asio::steady_timer>
    schedule_with_repetition_internal(
      CompletionToken token,
      const std::chrono::milliseconds& delay,
      const std::chrono::milliseconds& period,
      std::shared_ptr<boost::asio::steady_timer> timer)
    {
        if (delay.count() > 0) {
            timer->expires_after(delay);
        } else {
            timer->expires_after(period);
        }

        timer->async_wait([=](boost::system::error_code ec) {
            if (ec) {
                return;
            }

            try {
                token();
            } catch (std::exception&) {
                assert(false);
            }

            if (period.count()) {
                std::lock_guard<std::mutex> guard(timers_mutex_);
                bool cancelled = timer->expiry() ==
                                 (boost::asio::steady_timer::time_point::min)();
                if (!cancelled && lifecycle_service_.is_running()) {
                    schedule_with_repetition_internal(
                      token, std::chrono::seconds(-1), period, timer);
                }
            }
        });
        return timer;
    }
};
} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
