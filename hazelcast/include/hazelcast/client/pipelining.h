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

#include <cstddef>
#include <exception>
#include <memory>
#include <utility>
#include <vector>
#include <mutex>
#include <condition_variable>

#include <boost/iterator/transform_iterator.hpp>
#include <boost/optional.hpp>
#include <boost/thread/future.hpp>

#include "hazelcast/util/Preconditions.h"

namespace hazelcast {
namespace client {
/**
 * @Beta
 *
 * The Pipelining can be used to speed up requests. It is build on top of
 * asynchronous requests like e.g. {@link IMap#getAsync(const K&)} or any other
 * asynchronous call.
 *
 * The main purpose of the Pipelining is to control the number of concurrent
 * requests when using asynchronous invocations. This can be done by setting the
 * depth using the constructor. So you could set the depth to e.g 100 and do
 * 1000 calls. That means that at any given moment, there will only be 100
 * concurrent requests.
 *
 * It depends on the situation what the optimal depth (number of invocations in
 * flight) should be. If it is too high, you can run into memory related
 * problems. If it is too low, it will provide little or no performance
 * advantage at all. In most cases a Pipelining and a few hundred map/cache
 * puts/gets should not lead to any problems. For testing purposes we frequently
 * have a Pipelining of 1000 or more concurrent requests to be able to saturate
 * the system.
 *
 * The Pipelining can't be used for transaction purposes. So you can't create a
 * Pipelining, add a set of asynchronous request and then not call {@link
 * #results()} to prevent executing these requests. Invocations can be executed
 * before the
 * {@link #results()} is called.
 *
 *
 * The Pipelining isn't threadsafe. So only a single thread should add requests
 * to the Pipelining and wait for results.
 *
 * Currently the results of all calls are stored in the Pipelining. So be
 * careful executing a huge number of request with a single Pipelining because
 * it can lead to a huge memory bubble. In this cases it is better to
 * periodically, after waiting for completion, to replace the Pipelining by a
 * new one. In the future we might provide this as an out of the box experience,
 * but currently we do not.
 *
 * {@link #add()} reads, and so deserializes, the results which are there
 * already when it has to wait for capacity. What fails is reported by {@link
 * #results()}.
 *
 * A Pipelining provides its own backpressure on the system. So there will not
 * be more in flight invocations than the depth of the Pipelining. This means
 * that the Pipelining will work fine when backpressure on the client/member is
 * disabled (default). Also when it is  enabled it will work fine, but keep in
 * mind that the number of concurrent invocations in the Pipelining could be
 * lower than the configured number of invocation of the Pipelining because the
 * backpressure on the client/member is leading.
 *
 * The Pipelining has been marked as Beta since we need to see how the API needs
 * to evolve. But there is no problem using it in production. We use similar
 * techniques to achieve high performance.
 *
 * @param <E>
 */
template<typename E>
class pipelining : public std::enable_shared_from_this<pipelining<E>>
{
public:
    /**
     * Creates a Pipelining with the given depth.
     *
     * We use this factory create method and hide the constructor from the user,
     * because the private
     * {@link up()} and {@link down()} methods of this class may be called from
     * the executor thread, and we need to make sure that the `Pipelining`
     * instance is not destructed when these methods are accessed.
     *
     * @param depth the maximum number of concurrent calls allowed in this
     * Pipelining.
     * @throws illegal_argument if depth smaller than 1. But if you use depth 1,
     * it means that every call is sync and you will not benefit from pipelining
     * at all.
     */
    static std::shared_ptr<pipelining> create(int depth)
    {
        util::Preconditions::check_positive(depth, "depth must be positive");

        return std::shared_ptr<pipelining>(new pipelining(depth));
    }

    /**
     * Returns the results.
     * <p>
     * The results are returned in the order the requests were done.
     * <p>
     * This call waits till all requests have completed.
     *
     * @return the List of results.
     * @throws IException if something fails getting the results.
     */
    std::vector<boost::optional<E>> results()
    {
        std::vector<boost::optional<E>> result;
        result.reserve(results_.size());
        read_completed();
        while (!outstanding_.empty()) {
            // The results are copied while there is still a call to wait for
            copy_results(result, outstanding_.front().position);
            outstanding_.front().future.wait();
            take_completed();
            read_completed();
        }
        if (failure_) {
            std::rethrow_exception(failure_);
        }
        copy_results(result, results_.size());
        return result;
    }

    /**
     * Adds a future to this Pipelining or blocks until there is capacity to add
     * the future to the Pipelining. <p> This call blocks until there is space
     * in the Pipelining, but it doesn't mean that the invocation that returned
     * the ICompletableFuture got blocked.
     *
     * @param future the future to add.
     * @throws null_pointer if future is null.
     */
    void add(boost::future<boost::optional<E>> future)
    {
        down();

        results_.emplace_back();
        outstanding_.push_back(call{ std::move(future), results_.size() - 1 });
    }

private:
    pipelining(int depth)
      : permits_(
          util::Preconditions::check_positive(depth, "depth must be positive"))
    {
    }

    struct call
    {
        boost::future<boost::optional<E>> future;
        /// Of its result
        std::size_t position;
    };

    void down()
    {
        if (outstanding_.size() < permits_) {
            return;
        }
        take_completed();
        if (outstanding_.size() < permits_) {
            return;
        }
        // As many calls as allowed are under way, so this is the time to read
        // the ones before them. At the end nothing would be under way
        // meanwhile.
        read_while_waiting();
        take_completed();
        if (outstanding_.size() < permits_) {
            return;
        }
        // Most calls complete in the order they were made. To wait for the
        // oldest one costs a single wait, to wait for any of them a
        // registration with each.
        if (outstanding_.front().future.wait_for(
              boost::chrono::milliseconds(1)) != boost::future_status::ready) {
            auto future_of = [](call& c) -> boost::future<boost::optional<E>>& {
                return c.future;
            };
            boost::wait_for_any(
              boost::make_transform_iterator(outstanding_.begin(), future_of),
              boost::make_transform_iterator(outstanding_.end(), future_of));
        }
        take_completed();
    }

    /// Moves the completed calls out of the outstanding ones
    void take_completed()
    {
        auto kept = outstanding_.begin();
        for (auto& each : outstanding_) {
            if (each.future.is_ready()) {
                completed_.push_back(std::move(each));
            } else {
                if (&*kept != &each) {
                    *kept = std::move(each);
                }
                ++kept;
            }
        }
        outstanding_.erase(kept, outstanding_.end());
    }

    /// Reads the completed calls until there probably is capacity again
    void read_while_waiting()
    {
        while (!completed_.empty()) {
            read(completed_.back());
            completed_.pop_back();
            // At the end nothing is under way, so not too many are left for it
            if (completed_.size() < permits_ &&
                outstanding_.front().future.is_ready()) {
                return;
            }
        }
    }

    /// Reads all completed calls
    void read_completed()
    {
        for (auto& each : completed_) {
            read(each);
        }
        completed_.clear();
    }

    /// Keeps the result, or the exception for results()
    void read(call& completed)
    {
        try {
            auto result = completed.future.get();
            if (result) {
                results_[completed.position].emplace(std::move(*result));
            }
        } catch (...) {
            if (!failure_ || completed.position < failed_position_) {
                failure_ = std::current_exception();
                failed_position_ = completed.position;
            }
        }
    }

    /// Appends the results before the given position which are missing
    void copy_results(std::vector<boost::optional<E>>& to, std::size_t end)
    {
        while (to.size() < end) {
            to.push_back(results_[to.size()]);
        }
    }

    std::size_t permits_;
    /// Of all calls, in the order they were added
    std::vector<boost::optional<E>> results_;
    /// The calls which were not completed when they were last looked at, the
    /// oldest first
    std::vector<call> outstanding_;
    /// The calls which are completed and not read yet
    std::vector<call> completed_;
    /// Of the first call that failed
    std::exception_ptr failure_;
    std::size_t failed_position_{ 0 };
};
} // namespace client
} // namespace hazelcast
