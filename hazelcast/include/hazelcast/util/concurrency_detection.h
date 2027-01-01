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
#include <chrono>
#include <cstdint>

namespace hazelcast {
namespace util {

/**
 * Tells whether several threads used the client at the same time within the
 * last window. The client then hands writes to the IO threads, and responses
 * to the response threads if the thread that reads them has no time for them;
 * without concurrency the calling thread writes and the thread that reads
 * always completes the response, which saves the thread switches.
 *
 * Mirrors com.hazelcast.internal.util.ConcurrencyDetection of the Java client.
 */
class concurrency_detection
{
public:
    /**
     * @param window how long a detection lasts. With 0 or less nothing is ever
     * detected.
     * @param is_enabled if false, concurrency is always detected
     */
    explicit concurrency_detection(std::chrono::nanoseconds window,
                                   bool is_enabled = true)
      : window_(window.count())
      , half_window_(window.count() > 0 ? window.count() / 2 : -FOREVER)
      , expiration_(is_enabled ? now() : now() + FOREVER)
    {
    }

    bool is_detected() const { return is_detected(now()); }

    /// @param now_nanos a recent reading of now(), to save reading the clock
    bool is_detected(int64_t now_nanos) const
    {
        return now_nanos - expiration_.load(std::memory_order_relaxed) < 0;
    }

    void on_detected(int64_t now_nanos)
    {
        // Only move the expiration when half the window has passed, so that
        // threads that detect concurrency all the time rarely write to it.
        if (now_nanos -
              (expiration_.load(std::memory_order_relaxed) - half_window_) >
            0) {
            expiration_.store(now_nanos + window_, std::memory_order_relaxed);
        }
    }

    static int64_t now() { return to_nanos(std::chrono::steady_clock::now()); }

    static int64_t to_nanos(std::chrono::steady_clock::time_point time)
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                 time.time_since_epoch())
          .count();
    }

private:
    // Seventy years. Twice this and now() fit in the type together.
    static constexpr int64_t FOREVER = INT64_MAX / 4;

    const int64_t window_;
    const int64_t half_window_;
    std::atomic<int64_t> expiration_;
};

} // namespace util
} // namespace hazelcast
