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

#include <string>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdint.h>
#include <vector>
#include <boost/uuid/uuid.hpp>

#include "hazelcast/util/export.h"

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(push)
#pragma warning(disable : 4251) // for dll export
#endif

namespace hazelcast {
namespace client {
namespace impl {

/**
 * Vector clock consisting of distinct replica logical clocks.
 * <p>
 * See https://en.wikipedia.org/wiki/Vector_clock
 * There is no guarantee for concurrent updates.
 */
class HAZELCAST_API vector_clock
{
public:
    typedef std::vector<std::pair<boost::uuids::uuid, int64_t>>
      timestamp_vector;
    vector_clock();

    explicit vector_clock(timestamp_vector replica_logical_timestamps);

    /** Returns a set of replica logical timestamps for this vector clock. */
    const timestamp_vector& entry_set() const;

    /**
     * Returns {@code true} if this vector clock is causally strictly after the
     * provided vector clock. This means that it the provided clock is neither
     * equal to, greater than or concurrent to this vector clock.
     */
    bool is_after(const vector_clock& other) const;

private:
    /// There is one per replica, few enough to look through them
    timestamp_vector replica_timestamps_;
};

/**
 * The vector clock that all callers of a counter have observed. Every call
 * reads it, with its request and again with its response, and most of the
 * calls do not change it. So a reader writes nothing that another thread needs:
 * it copies the clock and looks whether the version has changed meanwhile.
 */
class HAZELCAST_API observed_vector_clock
{
public:
    observed_vector_clock();

    vector_clock::timestamp_vector get() const;

    /// Takes the received clock, unless the current one is after it
    void update(const vector_clock::timestamp_vector& received);

    void reset();

private:
    struct entry
    {
        /// The bytes of the UUID
        std::atomic<uint64_t> high{ 0 };
        std::atomic<uint64_t> low{ 0 };
        std::atomic<int64_t> timestamp{ 0 };
    };

    struct entries
    {
        explicit entries(size_t capacity);

        const size_t capacity;
        std::atomic<size_t> size{ 0 };
        std::unique_ptr<entry[]> values;
    };

    /// @return whether the version stayed the same while read ran
    template<typename Read>
    bool try_read(Read read) const;

    static vector_clock::timestamp_vector copy(const entries& from);
    static bool are_equal(const entries& current,
                          const vector_clock::timestamp_vector& other);

    /// Called with the mutex held
    void write(const vector_clock::timestamp_vector& timestamps);

    /// Odd while the entries change
    std::atomic<uint64_t> version_{ 0 };
    std::atomic<entries*> current_;
    /// For the threads which write
    mutable std::mutex mutex_;
    /// Every block that was the current one. A reader may still look at it, so
    /// they are freed with the clock. Each has twice the room of the last.
    std::vector<std::unique_ptr<entries>> blocks_;
};
} // namespace impl
} // namespace client
} // namespace hazelcast

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(pop)
#endif
