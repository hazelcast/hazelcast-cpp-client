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

#include "hazelcast/client/internal/nearcache/NearCache.h"
#include "hazelcast/client/monitor/impl/NearCacheStatsImpl.h"
#include "hazelcast/util/export.h"
#include "hazelcast/client/internal/nearcache/impl/KeyStateMarkerImpl.h"

namespace hazelcast {
namespace client {
namespace map {
namespace impl {
namespace nearcache {
/**
 * Aware of invalidations and if an invalidation for a key comes before put to
 * cache, cached value will be removed. See usages of this wrapper in proxies.
 *
 * @see KeyStateMarker
 * @see com.hazelcast.map.impl.proxy.NearCachedMapProxyImpl#get
 */
template<typename K, typename V>
class InvalidationAwareWrapper : public internal::nearcache::NearCache<K, V>
{
public:
    /**
     * Many more than the reads that are under way at a time. If two keys share
     * a mark, only one of two reads fills the near cache, and an invalidation
     * of one key keeps the value of the other one out. With one mark for each
     * partition that cost 128 threads a sixth of their throughput.
     *
     * It is a multiple of the number of partitions, so only keys of the same
     * partition share a mark. The parts of a get_all, which is one read for
     * each partition, do not keep each other out then.
     */
    static int marks_for(int partition_count)
    {
        constexpr int AT_LEAST = 16 * 1024;
        return partition_count * (1 + (AT_LEAST - 1) / partition_count);
    }

    static std::shared_ptr<internal::nearcache::NearCache<K, V>>
    as_invalidation_aware(
      std::shared_ptr<internal::nearcache::NearCache<K, V>> near_cache,
      int partition_count)
    {
        return std::make_shared<InvalidationAwareWrapper<K, V>>(
          near_cache, marks_for(partition_count));
    }

    InvalidationAwareWrapper(
      std::shared_ptr<internal::nearcache::NearCache<K, V>> cache,
      int marks)
      : near_cache_(cache)
      , key_state_marker_(
          new internal::nearcache::impl::KeyStateMarkerImpl(marks))
    {
    }

    ~InvalidationAwareWrapper() override = default;

    void initialize() override { near_cache_->initialize(); }

    const std::string& get_name() const override
    {
        return near_cache_->get_name();
    }

    const std::shared_ptr<V>* find(
      const serialization::pimpl::lookup_key& key) override
    {
        if (is_removed(key.hash())) {
            return nullptr;
        }
        return near_cache_->find(key);
    }

    void put(const std::shared_ptr<K>& key,
             const std::shared_ptr<V>& value) override
    {
        near_cache_->put(key, value);
    }

    /*
                            //@Override
                            void put(const std::shared_ptr<K> &key,
                                     const
       std::shared_ptr<serialization::pimpl::data> &value) { nearCache->put(key,
       value);
                            }
    */

    bool invalidate(const std::shared_ptr<K>& key) override
    {
        key_state_marker_->try_remove(*key);
        return near_cache_->invalidate(key);
    }

    bool is_invalidated_on_change() const override
    {
        return near_cache_->is_invalidated_on_change();
    }

    void clear() override
    {
        key_state_marker_->init();
        near_cache_->clear();
    }

    void destroy() override
    {
        key_state_marker_->init();
        near_cache_->destroy();
    }

    config::in_memory_format get_in_memory_format() const override
    {
        return near_cache_->get_in_memory_format();
    }

    std::shared_ptr<monitor::near_cache_stats> get_near_cache_stats()
      const override
    {
        return near_cache_->get_near_cache_stats();
    }

    int size() const override { return near_cache_->size(); }

    KeyStateMarker* get_key_state_marker() { return key_state_marker_.get(); }

private:
    /// A read that an invalidation has overtaken puts its value into the near
    /// cache before it finds that out and removes it again
    bool is_removed(int hash) const
    {
        if (BOOST_LIKELY(!key_state_marker_->is_removed(hash))) {
            return false;
        }
        std::static_pointer_cast<monitor::impl::NearCacheStatsImpl>(
          near_cache_->get_near_cache_stats())
          ->increment_misses();
        return true;
    }

    std::shared_ptr<internal::nearcache::NearCache<K, V>> near_cache_;
    std::unique_ptr<KeyStateMarker> key_state_marker_;
};
} // namespace nearcache
} // namespace impl
} // namespace map
} // namespace client
} // namespace hazelcast
