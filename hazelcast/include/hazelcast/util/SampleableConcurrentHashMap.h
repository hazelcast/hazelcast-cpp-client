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
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "hazelcast/client/serialization/pimpl/lookup_key.h"
#include "hazelcast/util/sharded_map.h"
#include "hazelcast/util/Iterator.h"
#include "hazelcast/util/Iterable.h"

namespace hazelcast {
namespace util {
/**
 * ConcurrentHashMap to extend iterator capability.
 *
 * @param <K> Type of the key
 * @param <V> Type of the value
 */
template<typename K, typename V, typename KS, typename VS>
class SampleableConcurrentHashMap
  : public sharded_map<std::shared_ptr<KS>,
                       VS,
                       std::hash<std::shared_ptr<KS>>,
                       client::serialization::pimpl::stored_key>
{
public:
    /// The key and the value of an entry, in the map
    using sample_type =
      std::pair<const std::shared_ptr<KS>*, const std::shared_ptr<VS>*>;

    explicit SampleableConcurrentHashMap(int32_t /* initial_capacity */) {}

    /**
     * The entries which follow a random place: where an entry is depends on the
     * hash of its key only. No lock is taken and nothing is written.
     *
     * The caller must have a read_section: the samples may be used until that
     * ends.
     *
     * @param sample_count Count of samples
     * @return different entries; less than sample_count only if there are not
     * more. Beside a thread that removes the key of a sample and puts it again
     * there may be both entries.
     */
    std::vector<sample_type> get_random_samples(int32_t sample_count) const
    {
        if (sample_count < 0) {
            BOOST_THROW_EXCEPTION(client::exception::illegal_argument(
              "Sample count cannot be a negative value."));
        }
        auto count = static_cast<std::size_t>(sample_count);
        std::vector<sample_type> samples;
        samples.reserve(count);
        if (count > 0) {
            this->visit_from(random(),
                             [&](const std::shared_ptr<KS>& key,
                                 const std::shared_ptr<VS>& value) {
                                 samples.emplace_back(&key, &value);
                                 return samples.size() < count;
                             });
        }
        if (!samples.empty()) {
            // An entry which follows many empty places is more often the first
            // one, and that is what the RANDOM policy evicts
            std::swap(samples.front(), samples[random() % samples.size()]);
        }
        return samples;
    }

private:
    /// Not the id of the thread: a new thread often gets the one of a thread
    /// that has ended, and would take the same samples
    static std::uint64_t seed_of_next_thread()
    {
        static std::atomic<std::uint64_t> threads{ 0 };
        // xorshift must not start with 0
        return (++threads * UINT64_C(0x9E3779B97F4A7C15)) | 1;
    }

    static std::uint64_t random()
    {
        // xorshift
        static thread_local std::uint64_t state = seed_of_next_thread();
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
};
} // namespace util
} // namespace hazelcast
