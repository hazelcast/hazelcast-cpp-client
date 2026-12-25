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

#include <stdint.h>

#include "hazelcast/client/internal/eviction/Evictable.h"
#include "hazelcast/client/internal/nearcache/impl/SampleableNearCacheRecordMap.h"
#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/util/SampleableConcurrentHashMap.h"
#include "hazelcast/client/internal/eviction/EvictionCandidate.h"
#include "hazelcast/client/internal/eviction/EvictionListener.h"

namespace hazelcast {
namespace client {
namespace internal {
namespace nearcache {
namespace impl {
namespace store {
/**
 * @param R A type that extends NearCacheRecord
 */
template<typename K, typename V, typename KS, typename R>
class HeapNearCacheRecordMap
  : public util::SampleableConcurrentHashMap<K, V, KS, R>
  , public SampleableNearCacheRecordMap<K, V, KS, R>
{
public:
    typedef eviction::EvictionCandidate<K, V, KS, R> C;

    HeapNearCacheRecordMap(serialization::pimpl::SerializationService& ss,
                           int32_t initial_capacity)
      : util::SampleableConcurrentHashMap<K, V, KS, R>(initial_capacity)
      , serialization_service_(ss)
    {
    }

    ~HeapNearCacheRecordMap() override = default;

    class NearCacheEvictableSamplingEntry : public C
    {
    public:
        NearCacheEvictableSamplingEntry(
          const typename util::SampleableConcurrentHashMap<K, V, KS, R>::
            sample_type& sample,
          serialization::pimpl::SerializationService& ss)
          : key_(sample.first)
          , value_(sample.second)
          , serialization_service_(ss)
        {
        }

        ~NearCacheEvictableSamplingEntry() override = default;

        void keep() override
        {
            kept_key_ = get_accessor();
            kept_value_ = *value_;
            key_ = nullptr;
            value_ = &kept_value_;
        }

        /// A new key each time, unless the entry is kept
        std::shared_ptr<KS> get_accessor() const override
        {
            return key_ ? key_->get() : kept_key_;
        }

        const std::shared_ptr<R>& get_evictable() const override
        {
            return *value_;
        }

        std::shared_ptr<K> get_key() const override
        {
            return serialization_service_.to_shared_object<K>(get_accessor());
        }

        std::shared_ptr<V> get_value() const override
        {
            return std::shared_ptr<V>(
              serialization_service_.to_shared_object<V>(
                (*value_)->get_value()));
        }

        int64_t get_creation_time() const override
        {
            return (*value_)->get_creation_time();
        }

        int64_t get_last_access_time() const override
        {
            return (*value_)->get_last_access_time();
        }

        int64_t get_access_hit() const override
        {
            return (*value_)->get_access_hit();
        }

    private:
        /// In the map until keep is called: a copy of each candidate would
        /// write to memory that the threads share, and the map has no key
        /// that could be shared. Null when the entry is kept.
        const serialization::pimpl::stored_key* key_;
        const std::shared_ptr<R>* value_;
        std::shared_ptr<KS> kept_key_;
        std::shared_ptr<R> kept_value_;
        serialization::pimpl::SerializationService& serialization_service_;
    };

    int evict(std::vector<std::shared_ptr<C>>* eviction_candidates,
              eviction::EvictionListener<KS, R>* eviction_listener) override
    {
        if (eviction_candidates == NULL) {
            return 0;
        }
        int actualEvictedCount = 0;
        for (typename std::vector<std::shared_ptr<C>>::const_iterator it =
               eviction_candidates->begin();
             it != eviction_candidates->end();
             ++it) {
            const std::shared_ptr<C>& evictionCandidate = *it;
            // The key may have got another record since it was chosen
            auto key = evictionCandidate->get_accessor();
            auto removed = this->remove(key);
            if (removed) {
                actualEvictedCount++;
                if (eviction_listener != NULL) {
                    eviction_listener->on_evict(key, removed, false);
                }
            }
        }
        return actualEvictedCount;
    }

    std::unique_ptr<util::Iterable<C>> sample(int32_t sample_count) const
    {
        return std::unique_ptr<util::Iterable<C>>(
          new candidates(*this, sample_count, serialization_service_));
    }

private:
    /**
     * All in one block: an eviction looks at each only for a moment. They may
     * be used as long as this object exists, by the thread that created it, and
     * after that if they are kept.
     */
    class candidates
      : public util::Iterable<C>
      , public util::Iterator<C>
    {
    public:
        candidates(const HeapNearCacheRecordMap& map,
                   int32_t sample_count,
                   serialization::pimpl::SerializationService& ss)
        {
            auto samples = map.get_random_samples(sample_count);
            entries_->reserve(samples.size());
            for (auto& sample : samples) {
                entries_->emplace_back(sample, ss);
            }
        }

        util::Iterator<C>* iterator() override { return this; }

        bool has_next() override { return next_ < entries_->size(); }

        std::shared_ptr<C> next() override
        {
            if (!has_next()) {
                BOOST_THROW_EXCEPTION(exception::no_such_element(
                  "No more elements in the iterated collection"));
            }
            return std::shared_ptr<C>(entries_, &(*entries_)[next_++]);
        }

        void remove() override
        {
            BOOST_THROW_EXCEPTION(
              exception::unsupported_operation("Removing is not supported"));
        }

    private:
        util::read_section section_;
        std::shared_ptr<std::vector<NearCacheEvictableSamplingEntry>> entries_ =
          std::make_shared<std::vector<NearCacheEvictableSamplingEntry>>();
        std::size_t next_{ 0 };
    };

    serialization::pimpl::SerializationService& serialization_service_;
};
} // namespace store
} // namespace impl
} // namespace nearcache
} // namespace internal
} // namespace client
} // namespace hazelcast
