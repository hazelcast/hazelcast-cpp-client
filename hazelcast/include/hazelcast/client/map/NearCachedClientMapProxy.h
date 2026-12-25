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

#include <memory>

#include "hazelcast/client/imap.h"
#include "hazelcast/client/client_config.h"
#include "hazelcast/client/config/near_cache_config.h"
#include "hazelcast/client/map/impl/nearcache/InvalidationAwareWrapper.h"
#include "hazelcast/client/internal/nearcache/impl/KeyStateMarkerImpl.h"
#include "hazelcast/client/internal/nearcache/NearCacheManager.h"
#include "hazelcast/client/internal/nearcache/NearCache.h"
#include "hazelcast/client/protocol/codec/codecs.h"
#include "hazelcast/client/protocol/codec/codecs.h"
#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/client/spi/impl/ClientPartitionServiceImpl.h"
#include "hazelcast/client/impl/BaseEventHandler.h"
#include "hazelcast/client/entry_event.h"
#include "hazelcast/client/execution_callback.h"
#include "hazelcast/client/spi/impl/ClientExecutionServiceImpl.h"
#include "hazelcast/logger.h"

namespace hazelcast {
namespace client {
namespace map {
/**
 * A Client-side {@code IMap} implementation which is fronted by a near-cache.
 *
 * @param <K> the key type for this {@code IMap} proxy.
 * @param <V> the value type for this {@code IMap} proxy.
 */
template<typename K = serialization::pimpl::data,
         typename V = serialization::pimpl::data>
class NearCachedClientMapProxy
  : public imap
  , public std::enable_shared_from_this<NearCachedClientMapProxy<K, V>>
{
public:
    NearCachedClientMapProxy(const std::string& instance_name,
                             spi::ClientContext* context)
      : imap(instance_name, context)
      , cache_local_entries_(false)
      , invalidate_on_change_(false)
      , key_state_marker_(NULL)
      , near_cache_config_(
          *context->get_client_config().get_near_cache_config(instance_name))
      , logger_(context->get_logger())
    {
    }

    boost::future<protocol::ClientMessage> clear_data() override
    {
        try {
            return with_clear_on_user_executor(imap::clear_data());
        } catch (exception::iexception&) {
            near_cache_->clear();
            throw;
        }
    }

    boost::future<protocol::ClientMessage> evict_all() override
    {
        try {
            return with_clear_on_user_executor(imap::evict_all());
        } catch (exception::iexception&) {
            near_cache_->clear();
            throw;
        }
    }

protected:
    void on_initialize() override
    {
        imap::on_initialize();

        internal::nearcache::NearCacheManager& nearCacheManager =
          this->get_context().get_near_cache_manager();
        cache_local_entries_ = near_cache_config_.is_cache_local_entries();
        int partitionCount =
          this->get_context().get_partition_service().get_partition_count();
        near_cache_ =
          nearCacheManager
            .get_or_create_near_cache<K, V, serialization::pimpl::data>(
              spi::ClientProxy::get_name(), near_cache_config_);

        near_cache_ = impl::nearcache::InvalidationAwareWrapper<
          serialization::pimpl::data,
          V>::as_invalidation_aware(near_cache_, partitionCount);

        key_state_marker_ = get_key_state_marker();

        invalidate_on_change_ = near_cache_->is_invalidated_on_change();
        if (invalidate_on_change_) {
            std::shared_ptr<client::impl::BaseEventHandler> invalidationHandler(
              new ClientMapAddNearCacheEventHandler(logger_, near_cache_));
            add_near_cache_invalidate_listener(invalidationHandler);
        }

        local_map_stats_ =
          monitor::impl::LocalMapStatsImpl(near_cache_->get_near_cache_stats());
    }

    void post_destroy() override
    {
        try {
            remove_near_cache_invalidation_listener();
            spi::ClientProxy::get_context()
              .get_near_cache_manager()
              .destroy_near_cache(spi::ClientProxy::get_name());
            spi::ClientProxy::post_destroy();
        } catch (exception::iexception&) {
            spi::ClientProxy::post_destroy();
        }
    }

    void on_destroy() override
    {
        remove_near_cache_invalidation_listener();
        spi::ClientProxy::get_context()
          .get_near_cache_manager()
          .destroy_near_cache(spi::ClientProxy::get_name());

        imap::on_shutdown();
    }

    boost::future<bool> contains_key_internal(
      const serialization::pimpl::data& key_data) override
    {
        auto key = std::make_shared<serialization::pimpl::data>(key_data);
        std::shared_ptr<V> cached = near_cache_->get(key);
        if (cached) {
            return boost::make_ready_future(
              internal::nearcache::NearCache<K, V>::NULL_OBJECT != cached);
        }

        return imap::contains_key_internal(*key);
    }

    boost::future<boost::optional<serialization::pimpl::data>> get_internal(
      const serialization::pimpl::data& key_data) override
    {
        auto key = std::make_shared<serialization::pimpl::data>(key_data);
        auto cached = near_cache_->get(key);
        if (cached) {
            if (internal::nearcache::NearCache<K, V>::NULL_OBJECT == cached) {
                return boost::make_ready_future(
                  boost::optional<serialization::pimpl::data>());
            }
            return boost::make_ready_future(boost::make_optional(*cached));
        }

        bool marked = key_state_marker_->try_mark(*key);

        try {
            auto future = imap::get_internal(*key);
            // The client may drop its proxies before the call completes
            auto self = this->shared_from_this();
            if (marked) {
                return future.then(
                  boost::launch::sync,
                  [self, key](
                    boost::future<boost::optional<serialization::pimpl::data>>
                      f) {
                      boost::optional<serialization::pimpl::data> data;
                      try {
                          data = f.get();
                      } catch (...) {
                          self->reset_to_unmarked_state(key);
                          throw;
                      }
                      auto cachedValue =
                        data
                          ? std::make_shared<serialization::pimpl::data>(*data)
                          : internal::nearcache::NearCache<K, V>::NULL_OBJECT;
                      self->try_to_put_near_cache(key, cachedValue);
                      return data;
                  });
            }
            // What follows this future uses the map
            return future.then(
              boost::launch::sync,
              [self](
                boost::future<boost::optional<serialization::pimpl::data>> f) {
                  return f.get();
              });
        } catch (exception::iexception&) {
            if (marked) {
                reset_to_unmarked_state(key);
            }
            throw;
        }
    }

    boost::future<bool> remove_internal(
      const serialization::pimpl::data& key,
      const serialization::pimpl::data& value) override
    {
        try {
            return with_invalidation(imap::remove_internal(key, value), key);
        } catch (exception::iexception&) {
            invalidate_near_cache(key);
            throw;
        }
    }

    boost::future<boost::optional<serialization::pimpl::data>> remove_internal(
      const serialization::pimpl::data& key_data) override
    {
        try {
            return with_invalidation(imap::remove_internal(key_data), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<protocol::ClientMessage> remove_all_internal(
      const serialization::pimpl::data& predicate_data) override
    {
        try {
            return with_clear(imap::remove_all_internal(predicate_data));
        } catch (exception::iexception&) {
            near_cache_->clear();
            throw;
        }
    }

    boost::future<protocol::ClientMessage> delete_internal(
      const serialization::pimpl::data& key) override
    {
        try {
            return with_invalidation(imap::delete_internal(key), key);
        } catch (exception::iexception&) {
            invalidate_near_cache(key);
            throw;
        }
    }

    boost::future<bool> try_remove_internal(
      const serialization::pimpl::data& key_data,
      std::chrono::milliseconds timeout) override
    {
        try {
            return with_invalidation(
              imap::try_remove_internal(key_data, timeout), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<bool> try_put_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& value_data,
      std::chrono::milliseconds timeout) override
    {
        try {
            return with_invalidation(
              imap::try_put_internal(key_data, value_data, timeout), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<boost::optional<serialization::pimpl::data>> put_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& value_data,
      std::chrono::milliseconds ttl) override
    {
        try {
            return with_invalidation(
              imap::put_internal(key_data, value_data, ttl), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<protocol::ClientMessage> try_put_transient_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& value_data,
      std::chrono::milliseconds ttl) override
    {
        try {
            return with_invalidation(
              imap::try_put_transient_internal(key_data, value_data, ttl),
              key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<boost::optional<serialization::pimpl::data>>
    put_if_absent_internal(const serialization::pimpl::data& key_data,
                           const serialization::pimpl::data& value_data,
                           std::chrono::milliseconds ttl) override
    {
        try {
            return with_invalidation(
              imap::put_if_absent_data(key_data, value_data, ttl), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<bool> replace_if_same_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& value_data,
      const serialization::pimpl::data& new_value_data) override
    {
        try {
            return with_invalidation(
              proxy::IMapImpl::replace(key_data, value_data, new_value_data),
              key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<boost::optional<serialization::pimpl::data>> replace_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& value_data) override
    {
        try {
            return with_invalidation(
              proxy::IMapImpl::replace_data(key_data, value_data), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<protocol::ClientMessage> set_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& value_data,
      std::chrono::milliseconds ttl) override
    {
        try {
            return with_invalidation(
              proxy::IMapImpl::set(key_data, value_data, ttl), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<bool> evict_internal(
      const serialization::pimpl::data& key_data) override
    {
        try {
            return with_invalidation(proxy::IMapImpl::evict(key_data),
                                     key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<EntryVector> get_all_internal(
      int partition_id,
      const std::vector<serialization::pimpl::data>& partition_keys) override
    {
        EntryVector result;
        std::vector<serialization::pimpl::data> remaining_keys;
        for (auto& key : partition_keys) {
            auto cached = near_cache_->get(
              std::make_shared<serialization::pimpl::data>(key));
            if (cached &&
                internal::nearcache::NearCache<K, V>::NULL_OBJECT != cached) {
                result.emplace_back(key, *cached);
            } else {
                remaining_keys.push_back(key);
            }
        }

        if (remaining_keys.empty()) {
            return boost::make_ready_future(result);
        }

        // The keys are of one partition and share its mark
        auto key_of_mark = remaining_keys.front();
        bool marked = key_state_marker_->try_mark(key_of_mark);
        try {
            auto future = imap::get_all_internal(partition_id, remaining_keys);
            // As in get_internal
            auto self = this->shared_from_this();
            return future.then(
              boost::launch::sync,
              [self, result, marked, key_of_mark](
                boost::future<EntryVector> f) {
                  EntryVector all_entries;
                  std::vector<std::shared_ptr<serialization::pimpl::data>> keys;
                  try {
                      all_entries = result;
                      for (auto& entry : f.get()) {
                          // As in get_internal: without the mark an
                          // invalidation could go unnoticed
                          if (marked) {
                              keys.push_back(
                                std::make_shared<serialization::pimpl::data>(
                                  entry.first));
                              self->near_cache_->put(
                                keys.back(),
                                std::make_shared<serialization::pimpl::data>(
                                  entry.second));
                          }
                          all_entries.push_back(std::move(entry));
                      }
                  } catch (...) {
                      if (marked) {
                          self->reset_to_unmarked_state(key_of_mark, keys);
                      }
                      throw;
                  }
                  if (marked) {
                      self->reset_to_unmarked_state(key_of_mark, keys);
                  }
                  return all_entries;
              });
        } catch (exception::iexception&) {
            if (marked) {
                key_state_marker_->force_unmark(key_of_mark);
            }
            throw;
        }
    }

    boost::future<boost::optional<serialization::pimpl::data>>
    execute_on_key_internal(
      const serialization::pimpl::data& key_data,
      const serialization::pimpl::data& processor) override
    {
        try {
            return with_invalidation(
              imap::execute_on_key_data(key_data, processor), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<boost::optional<serialization::pimpl::data>>
    submit_to_key_internal(const serialization::pimpl::data& key_data,
                           const serialization::pimpl::data& processor) override
    {
        try {
            return with_invalidation(
              imap::submit_to_key_internal(key_data, processor), key_data);
        } catch (exception::iexception&) {
            invalidate_near_cache(key_data);
            throw;
        }
    }

    boost::future<EntryVector> execute_on_keys_data(
      const std::vector<serialization::pimpl::data>& keys,
      const serialization::pimpl::data& processor) override
    {
        std::vector<std::shared_ptr<serialization::pimpl::data>> shared_keys;
        for (const auto& key : keys) {
            shared_keys.push_back(
              std::make_shared<serialization::pimpl::data>(key));
        }
        try {
            return with_invalidation(
              imap::execute_on_keys_data(keys, processor), shared_keys);
        } catch (exception::iexception&) {
            for (const auto& key : shared_keys) {
                invalidate_near_cache(key);
            }
            throw;
        }
    }

    // The result does not name all entries that the processor changed
    boost::future<EntryVector> execute_on_entries_data(
      const serialization::pimpl::data& processor) override
    {
        try {
            return with_clear(imap::execute_on_entries_data(processor));
        } catch (exception::iexception&) {
            near_cache_->clear();
            throw;
        }
    }

    boost::future<EntryVector> execute_on_entries_data(
      const serialization::pimpl::data& processor,
      const serialization::pimpl::data& predicate) override
    {
        try {
            return with_clear(
              imap::execute_on_entries_data(processor, predicate));
        } catch (exception::iexception&) {
            near_cache_->clear();
            throw;
        }
    }

    boost::future<protocol::ClientMessage> put_all_internal(
      int partition_id,
      const EntryVector& entries) override
    {
        try {
            std::vector<std::shared_ptr<serialization::pimpl::data>> keys;
            for (const auto& entry : entries) {
                keys.push_back(
                  std::make_shared<serialization::pimpl::data>(entry.first));
            }
            return with_invalidation(
              imap::put_all_internal(partition_id, entries), std::move(keys));
        } catch (exception::iexception&) {
            invalidate_entries(entries);
            throw;
        }
    }

    void invalidate_entries(const EntryVector& entries)
    {
        for (auto& entry : entries) {
            invalidate_near_cache(
              std::make_shared<serialization::pimpl::data>(entry.first));
        }
    }

private:
    /**
     * Removes what a write makes old from the near cache, twice:
     * - Now, when the request is on its way: a read that the caller sends
     *   without waiting for the write has to go to the member too.
     * - When the write has completed or failed: a read in between can have
     *   cached the old value. The returned future is ready after that.
     *
     * @param remove must hold this proxy: the client may drop its proxies
     * before the call completes
     */
    template<typename T, typename Remove>
    static boost::future<T> remove_now_and_on_completion(boost::future<T> call,
                                                         Remove remove)
    {
        remove();
        return call.then(boost::launch::sync,
                         [remove = std::move(remove)](boost::future<T> f) {
                             remove();
                             return f.get();
                         });
    }

    template<typename T>
    boost::future<T> with_invalidation(boost::future<T> call,
                                       const serialization::pimpl::data& key)
    {
        auto self = this->shared_from_this();
        auto shared_key = std::make_shared<serialization::pimpl::data>(key);
        return remove_now_and_on_completion(
          std::move(call),
          [self, shared_key]() { self->invalidate_near_cache(shared_key); });
    }

    template<typename T>
    boost::future<T> with_invalidation(
      boost::future<T> call,
      std::vector<std::shared_ptr<serialization::pimpl::data>> keys)
    {
        auto self = this->shared_from_this();
        return remove_now_and_on_completion(
          std::move(call), [self, keys = std::move(keys)]() {
              for (const auto& key : keys) {
                  self->invalidate_near_cache(key);
              }
          });
    }

    template<typename T>
    boost::future<T> with_clear(boost::future<T> call)
    {
        auto self = this->shared_from_this();
        return remove_now_and_on_completion(
          std::move(call), [self]() { self->near_cache_->clear(); });
    }

    /**
     * For a future that goes to the application as it is: its then() without a
     * launch policy uses the user executor, as without a near cache.
     */
    boost::future<protocol::ClientMessage> with_clear_on_user_executor(
      boost::future<protocol::ClientMessage> call)
    {
        near_cache_->clear();
        auto self = this->shared_from_this();
        auto clear_again = [self](boost::future<protocol::ClientMessage> f) {
            self->near_cache_->clear();
            return f.get();
        };
        auto& executor = this->get_context()
                           .get_client_execution_service()
                           .get_user_executor();
        if (executor.closed()) {
            return call.then(boost::launch::sync, std::move(clear_again));
        }
        return call.then(executor, std::move(clear_again));
    }

    impl::nearcache::KeyStateMarker* get_key_state_marker()
    {
        return std::static_pointer_cast<
                 impl::nearcache::
                   InvalidationAwareWrapper<serialization::pimpl::data, V>>(
                 near_cache_)
          ->get_key_state_marker();
    }

    void add_near_cache_invalidate_listener(
      std::shared_ptr<client::impl::BaseEventHandler>& handler)
    {
        try {
            invalidation_listener_id_ =
              proxy::ProxyImpl::register_listener(
                create_near_cache_entry_listener_codec(), handler)
                .get();
        } catch (exception::iexception& e) {
            HZ_LOG(
              logger_,
              severe,
              boost::str(boost::format("Near Cache is not initialized!!! %1%") %
                         e.what()));
        }
    }

    void remove_near_cache_invalidation_listener()
    {
        if (invalidation_listener_id_.is_nil()) {
            return;
        }

        proxy::ProxyImpl::deregister_listener(invalidation_listener_id_).get();
    }

    class ClientMapAddNearCacheEventHandler
      : public protocol::codec::map_addnearcacheinvalidationlistener_handler
    {
    public:
        // TODO: implement RepairingTask as in Java client
        ClientMapAddNearCacheEventHandler(
          logger& logger,
          const std::shared_ptr<
            internal::nearcache::NearCache<serialization::pimpl::data, V>>&
            cache)
          : protocol::codec::map_addnearcacheinvalidationlistener_handler(
              logger)
          , near_cache_(cache)
        {
        }

        void before_listener_register() override { near_cache_->clear(); }

        void on_listener_register() override { near_cache_->clear(); }

        void handle_imapinvalidation(
          const boost::optional<serialization::pimpl::data>& key,
          boost::uuids::uuid /* source_uuid */,
          boost::uuids::uuid /* partition_uuid */,
          int64_t /* sequence */) override
        {
            // null key means Near Cache has to remove all entries in it (see
            // MapAddNearCacheEntryListenerMessageTask)
            if (!key) {
                near_cache_->clear();
            } else {
                near_cache_->invalidate(
                  std::make_shared<serialization::pimpl::data>(*key));
            }
        }

        void handle_imapbatchinvalidation(
          const std::vector<serialization::pimpl::data>& keys,
          const std::vector<boost::uuids::uuid>& /* source_uuids */,
          const std::vector<boost::uuids::uuid>& /* partition_uuids */,
          const std::vector<int64_t>& /* sequences */) override
        {
            for (auto& k : keys) {
                near_cache_->invalidate(
                  std::make_shared<serialization::pimpl::data>(k));
            }
        }

    private:
        std::shared_ptr<
          internal::nearcache::NearCache<serialization::pimpl::data, V>>
          near_cache_;
    };

    class NearCacheEntryListenerMessageCodec
      : public spi::impl::ListenerMessageCodec
    {
    public:
        protocol::ClientMessage encode_add_request(
          bool local_only) const override
        {
            return protocol::codec::map_addnearcacheinvalidationlistener_encode(
              name_, static_cast<int32_t>(listener_flags_), local_only);
        }

        protocol::ClientMessage encode_remove_request(
          boost::uuids::uuid real_registration_id) const override
        {
            return protocol::codec::map_removeentrylistener_encode(
              name_, real_registration_id);
        }

        NearCacheEntryListenerMessageCodec(const std::string& name,
                                           entry_event::type listener_flags)
          : name_(name)
          , listener_flags_(listener_flags)
        {
        }

    private:
        const std::string& name_;
        entry_event::type listener_flags_;
    };

    std::shared_ptr<spi::impl::ListenerMessageCodec>
    create_near_cache_entry_listener_codec()
    {
        entry_event::type listenerFlags = entry_event::type::INVALIDATION;
        return std::shared_ptr<spi::impl::ListenerMessageCodec>(
          new NearCacheEntryListenerMessageCodec(spi::ClientProxy::get_name(),
                                                 listenerFlags));
    }

    void reset_to_unmarked_state(
      const std::shared_ptr<serialization::pimpl::data>& key)
    {
        if (key_state_marker_->try_unmark(*key)) {
            return;
        }

        invalidate_near_cache(key);
        key_state_marker_->force_unmark(*key);
    }

    /// @param keys what was put into the near cache under the mark
    void reset_to_unmarked_state(
      const serialization::pimpl::data& key_of_mark,
      const std::vector<std::shared_ptr<serialization::pimpl::data>>& keys)
    {
        if (key_state_marker_->try_unmark(key_of_mark)) {
            return;
        }
        for (const auto& key : keys) {
            invalidate_near_cache(key);
        }
        key_state_marker_->force_unmark(key_of_mark);
    }

    void try_to_put_near_cache(
      const std::shared_ptr<serialization::pimpl::data>& key_data,
      const std::shared_ptr<V>& response)
    {
        try_to_put_near_cache_internal<V>(key_data, response);
    }

    /*
                    void tryToPutNearCache(const
       std::shared_ptr<serialization::pimpl::data> &key_data, const
       std::shared_ptr<serialization::pimpl::data> &response) {
                        tryToPutNearCacheInternal<serialization::pimpl::data>(key_data,
       response);
                    }
    */

    template<typename VALUETYPE>
    void try_to_put_near_cache_internal(
      const std::shared_ptr<serialization::pimpl::data>& key_data,
      const std::shared_ptr<VALUETYPE>& response)
    {
        try {
            near_cache_->put(key_data, response);
            reset_to_unmarked_state(key_data);
        } catch (exception::iexception&) {
            reset_to_unmarked_state(key_data);
            throw;
        }
    }

    /**
     * This method modifies the key data internal pointer although it is marked
     * as const
     * @param key The key for which to invalidate the near cache
     */
    void invalidate_near_cache(const serialization::pimpl::data& key)
    {
        near_cache_->invalidate(
          std::make_shared<serialization::pimpl::data>(key));
    }

    void invalidate_near_cache(std::shared_ptr<serialization::pimpl::data> key)
    {
        near_cache_->invalidate(key);
    }

    bool cache_local_entries_;
    bool invalidate_on_change_;
    impl::nearcache::KeyStateMarker* key_state_marker_;
    const config::near_cache_config& near_cache_config_;
    std::shared_ptr<
      internal::nearcache::NearCache<serialization::pimpl::data, V>>
      near_cache_;
    boost::uuids::uuid invalidation_listener_id_;
    logger& logger_;
};
} // namespace map
} // namespace client
} // namespace hazelcast
