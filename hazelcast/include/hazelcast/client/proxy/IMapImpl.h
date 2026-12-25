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

#include <hazelcast/client/entry_event.h>
#include "hazelcast/client/query/paging_predicate.h"
#include "hazelcast/client/query/predicates.h"
#include "hazelcast/util/Util.h"
#include "hazelcast/client/proxy/ProxyImpl.h"
#include "hazelcast/client/map/data_entry_view.h"
#include "hazelcast/client/protocol/codec/codecs.h"

namespace hazelcast {
namespace client {
namespace impl {
class ClientLockReferenceIdGenerator;
}

namespace config {
struct index_config;
}
namespace proxy {
class HAZELCAST_API IMapImpl : public ProxyImpl
{
public:
    /**
     * If this map has a MapStore this method flushes
     * all the local dirty entries by calling MapStore.storeAll() and/or
     * MapStore.deleteAll()
     */
    boost::future<protocol::ClientMessage> flush();

    /**
     * Removes the given interceptor for this map. So it will not intercept
     * operations anymore.
     *
     * @param id registration id of map interceptor
     */
    boost::future<protocol::ClientMessage> remove_interceptor(
      const std::string& id);

    /**
     * Evicts all keys from this map except locked ones.
     * <p/>
     * If a <tt>MapStore</tt> is defined for this map, deleteAll is
     * <strong>not</strong> called by this method. If you do want to deleteAll
     * to be called use the #clear() method. <p/> The EVICT_ALL event is fired
     * for any registered listeners. See EntryListener#map_evicted(MapEvent)}.
     *
     * @see #clear()
     */
    boost::future<protocol::ClientMessage> evict_all();

    /**
     * Removes the specified entry listener
     * Returns silently if there is no such listener added before.
     *
     *
     * @param registrationId id of registered listener
     *
     * @return true if registration is removed, false otherwise
     */
    boost::future<bool> remove_entry_listener(
      boost::uuids::uuid registration_id);

    /**
     * Returns the number of key-value mappings in this map.  If the
     * map contains more than <tt>Integer.MAX_VALUE</tt> elements, returns
     * <tt>Integer.MAX_VALUE</tt>.
     *
     * @return the number of key-value mappings in this map
     */
    boost::future<int> size();

    /**
     * Returns <tt>true</tt> if this map contains no key-value mappings.
     *
     * @return <tt>true</tt> if this map contains no key-value mappings
     */
    boost::future<bool> is_empty();

    /**
     * Removes all of the mappings from this map (optional operation).
     * The map will be empty after this call returns.
     */
    boost::future<void> clear_data();

protected:
    /// @return the near cache of this map, null if there is none
    virtual std::shared_ptr<near_cache_write::near_cache_type> get_near_cache()
      const
    {
        return nullptr;
    }

    /// invoke_and_get_future for a request which changes the entry of the key
    template<typename T>
    boost::future<T> invoke_write_and_get_future(
      protocol::ClientMessage& request,
      const serialization::pimpl::data& key)
    {
        auto result = make_result<T>();
        invoke(request, near_cache_write(get_near_cache(), key), key, result);
        return spi::impl::future_of(std::move(result));
    }

    /// Invokes a request which may change any entry
    template<typename R, typename Decoder>
    boost::future<R> invoke_and_clear_near_cache(
      Decoder decoder,
      protocol::ClientMessage& request)
    {
        auto near_cache = get_near_cache();
        if (!near_cache) {
            return invoke_and_decode<R>(std::move(decoder), request);
        }
        using clearing_decoder =
          map::impl::nearcache::near_cache_clearing_decoder<Decoder>;
        auto result = spi::impl::make_decoded_result<R>(
          clearing_decoder{ near_cache, std::move(decoder) },
          invocation_anchors_->guard_of_this_thread());
        try {
            invoke(
              request,
              boost::make_shared<map::impl::nearcache::near_cache_clear_result>(
                near_cache, result));
        } catch (...) {
            near_cache->clear();
            throw;
        }
        near_cache->clear();
        return spi::impl::future_of(std::move(result));
    }

    IMapImpl(const std::string& instance_name, spi::ClientContext* context);

    boost::future<bool> contains_key(const serialization::pimpl::data& key);

    boost::future<bool> contains_value(const serialization::pimpl::data& value);

    protocol::ClientMessage get_request(const serialization::pimpl::data& key);

    protocol::ClientMessage put_request(const serialization::pimpl::data& key,
                                        const serialization::pimpl::data& value,
                                        std::chrono::milliseconds ttl);

    protocol::ClientMessage remove_request(
      const serialization::pimpl::data& key);

    protocol::ClientMessage put_if_absent_request(
      const serialization::pimpl::data& key,
      const serialization::pimpl::data& value,
      std::chrono::milliseconds ttl);

    protocol::ClientMessage replace_request(
      const serialization::pimpl::data& key,
      const serialization::pimpl::data& value);

    boost::future<bool> remove(const serialization::pimpl::data& key,
                               const serialization::pimpl::data& value);

    boost::future<void> remove_all(
      const serialization::pimpl::data& predicate_data);

    boost::future<void> delete_entry(const serialization::pimpl::data& key);

    boost::future<bool> try_remove(const serialization::pimpl::data& key,
                                   std::chrono::milliseconds timeout);

    boost::future<bool> try_put(const serialization::pimpl::data& key,
                                const serialization::pimpl::data& value,
                                std::chrono::milliseconds timeout);

    boost::future<void> put_transient(const serialization::pimpl::data& key,
                                      const serialization::pimpl::data& value,
                                      std::chrono::milliseconds ttl);

    boost::future<bool> replace(const serialization::pimpl::data& key,
                                const serialization::pimpl::data& old_value,
                                const serialization::pimpl::data& new_value);

    boost::future<void> set(const serialization::pimpl::data& key,
                            const serialization::pimpl::data& value,
                            std::chrono::milliseconds ttl);

    boost::future<void> lock(const serialization::pimpl::data& key);

    boost::future<void> lock(const serialization::pimpl::data& key,
                             std::chrono::milliseconds lease_time);

    boost::future<bool> is_locked(const serialization::pimpl::data& key);

    boost::future<bool> try_lock(const serialization::pimpl::data& key,
                                 std::chrono::milliseconds timeout);

    boost::future<bool> try_lock(const serialization::pimpl::data& key,
                                 std::chrono::milliseconds timeout,
                                 std::chrono::milliseconds lease_time);

    boost::future<void> unlock(const serialization::pimpl::data& key);

    boost::future<void> force_unlock(const serialization::pimpl::data& key);

    boost::future<std::string> add_interceptor(
      const serialization::pimpl::data& interceptor);

    boost::future<boost::uuids::uuid> add_entry_listener(
      std::shared_ptr<impl::BaseEventHandler> entry_event_handler,
      bool include_value,
      int32_t listener_flags);

    boost::future<boost::uuids::uuid> add_entry_listener(
      std::shared_ptr<impl::BaseEventHandler> entry_event_handler,
      serialization::pimpl::data&& predicate,
      bool include_value,
      int32_t listener_flags);

    boost::future<boost::uuids::uuid> add_entry_listener(
      std::shared_ptr<impl::BaseEventHandler> entry_event_handler,
      bool include_value,
      serialization::pimpl::data&& key,
      int32_t listener_flags);

    protocol::ClientMessage get_entry_view_request(
      const serialization::pimpl::data& key);

    boost::future<bool> evict(const serialization::pimpl::data& key);

    void get_all_data(
      int partition_id,
      const std::vector<serialization::pimpl::data>& keys,
      const boost::shared_ptr<spi::impl::invocation_result>& result);

    protocol::ClientMessage key_set_request();

    protocol::ClientMessage key_set_request(
      const serialization::pimpl::data& predicate);

    protocol::ClientMessage key_set_request(
      protocol::codec::holder::paging_predicate_holder const& predicate);

    protocol::ClientMessage entry_set_request();

    protocol::ClientMessage entry_set_request(
      const serialization::pimpl::data& predicate);

    protocol::ClientMessage entry_set_request(
      protocol::codec::holder::paging_predicate_holder const& predicate);

    protocol::ClientMessage values_request();

    protocol::ClientMessage values_request(
      const serialization::pimpl::data& predicate);

    protocol::ClientMessage values_request(
      protocol::codec::holder::paging_predicate_holder const& predicate);

    boost::future<void> add_index_data(const config::index_config& config);

    void put_all_data(
      int partition_id,
      const EntryVector& entries,
      const boost::shared_ptr<spi::impl::invocation_result>& result);

    protocol::ClientMessage execute_on_key_request(
      const serialization::pimpl::data& key,
      const serialization::pimpl::data& processor);

    protocol::ClientMessage submit_to_key_request(
      const serialization::pimpl::data& key,
      const serialization::pimpl::data& processor);

    protocol::ClientMessage execute_on_keys_request(
      const std::vector<serialization::pimpl::data>& keys,
      const serialization::pimpl::data& processor);

    protocol::ClientMessage execute_on_entries_request(
      const serialization::pimpl::data& entry_processor);

    protocol::ClientMessage execute_on_entries_request(
      const serialization::pimpl::data& entry_processor,
      const serialization::pimpl::data& predicate);

    template<typename K, typename V>
    std::pair<size_t, size_t> update_anchor(
      std::vector<std::pair<K, boost::optional<V>>>& entries,
      query::paging_predicate<K, V>& predicate,
      query::iteration_type iteration_type)
    {
        if (0 == entries.size()) {
            return std::pair<size_t, size_t>(0, 0);
        }

        const std::pair<size_t, std::pair<K*, V*>>* nearestAnchorEntry =
          predicate.getNearestAnchorEntry();
        int nearestPage =
          (NULL == nearestAnchorEntry ? -1 : (int)nearestAnchorEntry->first);
        size_t page = predicate.getPage();
        size_t pageSize = predicate.getPageSize();
        size_t begin = pageSize * (page - nearestPage - 1);
        size_t size = entries.size();
        if (begin > size) {
            return std::pair<size_t, size_t>(0, 0);
        }
        size_t end = begin + pageSize;
        if (end > size) {
            end = size;
        }

        setAnchor(entries, predicate, nearestPage);

        return std::make_pair(begin, end);
    }

    template<typename K, typename V>
    static void set_anchor(
      std::vector<std::pair<K, boost::optional<V>>>& entries,
      query::paging_predicate<K, V>& predicate,
      int nearest_page)
    {
        if (0 == entries.size()) {
            return;
        }

        size_t size = entries.size();
        size_t pageSize = (size_t)predicate.getPageSize();
        int page = (int)predicate.getPage();
        for (size_t i = pageSize; i <= size && nearest_page < page;
             i += pageSize) {
            V* value = entries[i - 1].second
                         ? new V(entries[i - 1].second.value())
                         : nullptr;
            std::pair<K*, V*> anchor(new K(entries[i - 1].first), value);
            nearest_page++;
            predicate.setAnchor((size_t)nearest_page, anchor);
        }
    }

    void on_initialize() override;

private:
    std::shared_ptr<impl::ClientLockReferenceIdGenerator>
      lock_reference_id_generator_;

    class MapEntryListenerWithPredicateMessageCodec
      : public spi::impl::ListenerMessageCodec
    {
    public:
        MapEntryListenerWithPredicateMessageCodec(
          std::string name,
          bool include_value,
          int32_t listener_flags,
          serialization::pimpl::data&& predicate);

        protocol::ClientMessage encode_add_request(
          bool local_only) const override;

        protocol::ClientMessage encode_remove_request(
          boost::uuids::uuid real_registration_id) const override;

    private:
        std::string name_;
        bool include_value_;
        int32_t listener_flags_;
        serialization::pimpl::data predicate_;
    };

    class MapEntryListenerMessageCodec : public spi::impl::ListenerMessageCodec
    {
    public:
        MapEntryListenerMessageCodec(std::string name,
                                     bool include_value,
                                     int32_t listener_flags);

        protocol::ClientMessage encode_add_request(
          bool local_only) const override;

        protocol::ClientMessage encode_remove_request(
          boost::uuids::uuid real_registration_id) const override;

    private:
        std::string name_;
        bool include_value_;
        int32_t listener_flags_;
    };

    class MapEntryListenerToKeyCodec : public spi::impl::ListenerMessageCodec
    {
    public:
        MapEntryListenerToKeyCodec(std::string name,
                                   bool include_value,
                                   int32_t listener_flags,
                                   serialization::pimpl::data key);

        protocol::ClientMessage encode_add_request(
          bool local_only) const override;

        protocol::ClientMessage encode_remove_request(
          boost::uuids::uuid real_registration_id) const override;

    private:
        std::string name_;
        bool include_value_;
        int32_t listener_flags_;
        serialization::pimpl::data key_;
    };

    std::shared_ptr<spi::impl::ListenerMessageCodec>
    create_map_entry_listener_codec(bool include_value, int32_t listener_flags);

    std::shared_ptr<spi::impl::ListenerMessageCodec>
    create_map_entry_listener_codec(bool include_value,
                                    serialization::pimpl::data&& predicate,
                                    int32_t listener_flags);

    std::shared_ptr<spi::impl::ListenerMessageCodec>
    create_map_entry_listener_codec(bool include_value,
                                    int32_t listener_flags,
                                    serialization::pimpl::data&& key);
};
} // namespace proxy
} // namespace client
} // namespace hazelcast
