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
#include <cstddef>

#include "hazelcast/util/export.h"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251) // for dll export
#endif

namespace hazelcast {
namespace client {
namespace test {
class map_response_processing_test;
}
namespace spi {
namespace impl {
/**
 * Decides who delivers the responses of a connection to the callers: the thread
 * that reads them, or the response threads. To hand them over costs a thread
 * switch, and the caller gets its response later. So the reading thread does it
 * itself until it has hardly any time left for reading.
 *
 * How much of a processor it uses tells when that is. It does not tell when it
 * is over, since the thread has less to do once it hands over. It is over when
 * the number of responses goes down. And the thread may have been busy for a
 * moment only, with as many responses after it. So it tries again after a
 * while, and later each time that it is busy again soon.
 *
 * Only for the thread which reads the connection.
 */
class HAZELCAST_API response_delivery
{
public:
    using clock = std::chrono::steady_clock;

    /**
     * The reading thread delivers at most so many responses of one read. The
     * read of a burst can bring hundreds, and the other connections of the
     * thread would wait for all of them: too short a time to make it busy.
     */
    static constexpr std::size_t MOST_OF_ONE_READ = 16;

    response_delivery();

    bool by_response_threads() const { return by_response_threads_; }

    /// To be called after each read with the number of its responses
    void on_read(clock::time_point now, std::size_t responses)
    {
        count(responses);
        if (now - window_start_ >= WINDOW) {
            end_window(now, used_by_this_thread());
        }
    }

    void count(std::size_t responses) { responses_ += responses; }

    /// @param used the processor time which the thread has used so far
    void end_window(clock::time_point now, std::chrono::nanoseconds used);

private:
    friend class ::hazelcast::client::test::map_response_processing_test;

    static constexpr std::chrono::milliseconds WINDOW{ 100 };
    // A try that fails costs one window, so at most a tenth of the time, and
    // hardly any once the pause has grown
    static constexpr std::chrono::seconds FIRST_PAUSE{ 1 };
    static constexpr std::chrono::seconds LONGEST_PAUSE{ 60 };

    static std::chrono::nanoseconds used_by_this_thread();

    /// Always where the system does not tell how much a thread uses
    bool by_response_threads_;
    std::size_t responses_{ 0 };
    clock::time_point window_start_{};
    std::chrono::nanoseconds used_before_{ 0 };
    clock::time_point changed_at_{};
    /// Responses per second when the response threads took over
    double rate_at_change_{ 0 };
    /// The reading thread tries again when the others have delivered so long
    std::chrono::seconds pause_{ FIRST_PAUSE };
    bool is_try_{ false };
};
} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
