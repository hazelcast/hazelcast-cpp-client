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
#include <utility>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/io_context_strand.hpp>
#include <boost/asio/steady_timer.hpp>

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
 * Decides whether a short pause is worth it. On a machine whose timers are
 * late, for instance a virtual one or one that saves power, a pause would take
 * many times as long as it should. So it looks at how long the pauses took, and
 * allows none for some time when they are late.
 */
class HAZELCAST_API pause_meter
{
public:
    using clock = std::chrono::steady_clock;

    /// What a pause should take
    static constexpr std::chrono::microseconds PAUSE{ 8 };

    bool allows_pause(clock::time_point now) const { return now >= resume_at_; }

    /// To be called after each pause
    void paused(clock::time_point start, clock::time_point end);

private:
    /// Three times the pause and what it takes to wake up
    static constexpr std::chrono::microseconds LONGEST_AVERAGE{ 32 };
    static constexpr int WEIGHT = 16;

    /// Of the last pauses
    clock::duration average_{ PAUSE };
    clock::time_point resume_at_{};
    clock::duration next_stop_{ std::chrono::seconds(1) };
};

/**
 * A writer which finds new requests right after a write could send them at
 * once. On a busy connection these are only a few, so every few requests would
 * cost a system call here and a packet on both sides. It waits for some
 * microseconds instead, and sends what has come together until then.
 *
 * A connection which has nothing to write after a write is not busy: its next
 * request does not wait. Nor do the other connections of the thread, since it
 * is not the thread that waits.
 */
class write_pause
{
public:
    explicit write_pause(boost::asio::io_context& io)
#if defined(BOOST_ASIO_HAS_TIMERFD)
      : timer_(io)
#endif
    {
        (void)io;
    }

    /**
     * To be called by the writer on its strand, right after a write.
     * @param go_on called on the strand after the pause
     * @return false if there is no pause: then go_on is not called
     */
    template<typename F>
    bool start(boost::asio::io_context::strand& strand, F go_on)
    {
#if defined(BOOST_ASIO_HAS_TIMERFD)
        auto now = pause_meter::clock::now();
        if (!meter_.allows_pause(now)) {
            return false;
        }
        timer_.expires_at(now + pause_meter::PAUSE);
        timer_.async_wait(boost::asio::bind_executor(
          strand, [this, now, go_on](const boost::system::error_code&) mutable {
              meter_.paused(now, pause_meter::clock::now());
              go_on();
          }));
        return true;
#else
        // Other timers of asio are not made for so short a time
        (void)strand;
        (void)go_on;
        return false;
#endif
    }

private:
#if defined(BOOST_ASIO_HAS_TIMERFD)
    boost::asio::steady_timer timer_;
    pause_meter meter_;
#endif
};
} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
