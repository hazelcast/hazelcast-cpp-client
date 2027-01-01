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
#include <assert.h>

#include <memory>

#include "hazelcast/client/config/in_memory_format.h"
#include "hazelcast/util/export.h"
#include "hazelcast/util/Clearable.h"
#include "hazelcast/util/Destroyable.h"
#include "hazelcast/client/spi/InitializingObject.h"

namespace hazelcast {
namespace client {
namespace serialization {
namespace pimpl {
class data;
class lookup_key;
}
} // namespace serialization

namespace monitor {
class near_cache_stats;
}

namespace internal {
namespace adapter {
template<typename K, typename V>
class DataStructureAdapter;
}

namespace nearcache {
class HAZELCAST_API BaseNearCache
  : public spi::InitializingObject
  , public util::Clearable
  , public util::Destroyable
{
public:
    /**
     * Gets the {@link com.hazelcast.monitor.NearCacheStats} instance to monitor
     * this store.
     *
     * @return the {@link com.hazelcast.monitor.NearCacheStats} instance to
     * monitor this store
     */
    virtual std::shared_ptr<monitor::near_cache_stats> get_near_cache_stats()
      const = 0;

    /**
     * Gets the name of this {@link NearCache} instance.
     *
     * @return the name of this {@link NearCache} instance
     */
    virtual const std::string& get_name() const = 0;
};

/**
 * {@link NearCache} is the contract point to store keys and values in
 * underlying
 * {@link com.hazelcast.cache.impl.nearcache.NearCacheRecordStore}.
 *
 * @param <K> the type of the key
 * @param <V> the type of the value
 *
 * This is a no-op interface class. See InvalidationAwareNearCache for the
 * actual implementation
 */
template<typename K, typename V>
class NearCache : public BaseNearCache
{
public:
    /**
     * NULL Object
     */
    static std::shared_ptr<V> NULL_OBJECT;

    ~NearCache() override = default;

    void initialize() override { assert(0); }

    /**
     * Default expiration task initial delay time as seconds
     */
    static const int DEFAULT_EXPIRATION_TASK_INITIAL_DELAY_IN_SECONDS;

    /**
     * Default expiration task delay time as seconds
     */
    static const int DEFAULT_EXPIRATION_TASK_DELAY_IN_SECONDS;

    /**
     * Gets the value associated with the given <code>key</code>.
     *
     * @param key the key of the requested value
     * @return the value associated with the given <code>key</code>
     */
    virtual std::shared_ptr<V> get(const std::shared_ptr<K>& /* key */)
    {
        assert(0);
        return std::shared_ptr<V>();
    }

    /**
     * Like get, but counts no reference. The caller must have a
     * util::read_section and may use the result until that ends.
     *
     * @return null if there is no value for the key
     */
    virtual const std::shared_ptr<V>* find(
      const serialization::pimpl::lookup_key& /* key */)
    {
        assert(0);
        return nullptr;
    }

    /**
     * Puts (associates) a value with the given <code>key</code>.
     *
     * @param key   the key of the value will be stored
     * @param value the value will be stored
     */
    virtual void put(const std::shared_ptr<K>& /* key */,
                     const std::shared_ptr<V>& /* value */)
    {
        assert(0);
    }

    /**
     * Puts (associates) a value with the given <code>key</code>.
     *
     * @param key   the key of the value will be stored
     * @param value the value as data which will be stored
     */
    /*
                        virtual void put(const std::shared_ptr<K> &key,
                                         const
       std::shared_ptr<serialization::pimpl::data> &value) { assert(0);
                        }
    */

    /**
     * Removes the value associated with the given {@code key}
     * and increases the invalidation statistics.
     *
     * @param key the key of the value will be invalidated
     */
    virtual bool invalidate(const std::shared_ptr<K>& /* key */)
    {
        assert(0);
        return false;
    }

    /**
     * @return
     */
    virtual bool is_invalidated_on_change() const
    {
        assert(0);
        return false;
    }

    /**
     * Gets the {@link com.hazelcast.config.InMemoryFormat} of the storage for
     * internal records.
     *
     * @return the {@link com.hazelcast.config.InMemoryFormat} of the storage
     * for internal records
     */
    virtual client::config::in_memory_format get_in_memory_format() const
    {
        assert(0);
        return client::config::BINARY;
    }

    /**
     * Gets the count of stored records.
     *
     * @return the count of stored records
     */
    virtual int size() const
    {
        assert(0);
        return -1;
    }
};

template class HAZELCAST_API
  NearCache<serialization::pimpl::data, serialization::pimpl::data>;

template<typename K, typename V>
std::shared_ptr<V> NearCache<K, V>::NULL_OBJECT(new V);

template<typename K, typename V>
const int NearCache<K, V>::DEFAULT_EXPIRATION_TASK_INITIAL_DELAY_IN_SECONDS = 5;

template<typename K, typename V>
const int NearCache<K, V>::DEFAULT_EXPIRATION_TASK_DELAY_IN_SECONDS = 5;
} // namespace nearcache
} // namespace internal
} // namespace client
} // namespace hazelcast
