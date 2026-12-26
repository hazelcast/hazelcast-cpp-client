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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {

/**
 * A counter which many threads increment and few read, like the LongAdder of
 * Java: each thread increments one of several numbers, so that the threads do
 * not take the cache line of one number from each other.
 */
class HAZELCAST_API striped_counter
{
public:
    void increment()
    {
        stripes_[stripe_of_this_thread()].value.fetch_add(
          1, std::memory_order_relaxed);
    }

    int64_t sum() const
    {
        int64_t result = 0;
        for (auto& stripe : stripes_) {
            result += stripe.value.load(std::memory_order_relaxed);
        }
        return result;
    }

    /// Not atomic with increments of other threads
    void set(int64_t value)
    {
        for (auto& stripe : stripes_) {
            stripe.value.store(0, std::memory_order_relaxed);
        }
        stripes_[0].value.store(value, std::memory_order_relaxed);
    }

private:
    static constexpr std::size_t STRIPES = 32;

    struct stripe_type
    {
        std::atomic<int64_t> value{ 0 };
        char padding[120];
    };

    static std::size_t stripe_of_this_thread();

    std::array<stripe_type, STRIPES> stripes_;
};

} // namespace util
} // namespace hazelcast
