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

#include <vector>
#include <memory>

#include "hazelcast/client/internal/eviction/EvictableStore.h"
#include "hazelcast/client/internal/eviction/EvictionCandidate.h"
#include "hazelcast/client/internal/eviction/impl/strategy/AbstractEvictionStrategy.h"

namespace hazelcast {
namespace client {
namespace internal {
namespace eviction {
namespace impl {
namespace strategy {
namespace sampling {
/**
 * Sampling based {@link EvictionStrategy} implementation.
 * This strategy select sample {@link Evictable} entries from {@link
 * SampleableEvictableStore}.
 */
template<typename MAPKEY, typename MAPVALUE, typename A, typename E, typename S>
class SamplingBasedEvictionStrategy
  : public AbstractEvictionStrategy<MAPKEY, MAPVALUE, A, E, S>
{
protected:
    /**
     * Processes sampling based eviction logic on {@link
     * SampleableEvictableStore}.
     *
     * @param sampleableEvictableStore  {@link SampleableEvictableStore} that
     * holds {@link Evictable} entries
     * @param evictionPolicyEvaluator   {@link EvictionPolicyEvaluator} to
     * evaluate
     * @param evictionListener          {@link EvictionListener} to listen
     * evicted entries
     *
     * @return evicted entry count
     */
    int evict_internal(S* sampleable_evictable_store,
                       EvictionPolicyEvaluator<MAPKEY, MAPVALUE, A, E>*
                         eviction_policy_evaluator,
                       EvictionListener<A, E>* eviction_listener) override
    {
        // Another thread may evict the selected entry first: then no room was
        // made for the entry of this one
        int evicted = 0;
        for (int i = 0; i < MAX_ATTEMPTS && evicted == 0; ++i) {
            auto samples = sampleable_evictable_store->sample(SAMPLE_COUNT);
            auto candidates = eviction_policy_evaluator->evaluate(*samples);
            if (candidates) {
                for (auto& candidate : *candidates) {
                    candidate->keep();
                }
            }
            // As long as the samples exist nothing that is removed can be
            // freed, by whatever thread
            samples.reset();
            evicted = sampleable_evictable_store->evict(candidates.get(),
                                                        eviction_listener);
        }
        return evicted;
    }

private:
    static const int SAMPLE_COUNT = 15;
    static const int MAX_ATTEMPTS = 3;
};
} // namespace sampling
} // namespace strategy
} // namespace impl
} // namespace eviction
} // namespace internal
} // namespace client
}; // namespace hazelcast
