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
      , near_cache_config_(
          *context->get_client_config().get_near_cache_config(instance_name))
      , logger_(context->get_logger())
    {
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
        {
            util::read_section section;
            auto* cached =
              find_near_cached(serialization::pimpl::lookup_key(key_data));
            if (cached) {
                return this->ready_future_of_thread(*cached != nullptr);
            }
        }

        return imap::contains_key_internal(key_data);
    }

    bool is_near_cached() const override { return true; }

    const std::shared_ptr<serialization::pimpl::data>* find_near_cached(
      const serialization::pimpl::lookup_key& key) override
    {
        static const std::shared_ptr<serialization::pimpl::data> no_entry;
        auto* value = near_cache_->find(key);
        return value &&
                   *value == internal::nearcache::NearCache<K, V>::NULL_OBJECT
                 ? &no_entry
                 : value;
    }

    near_cache_fill start_near_cache_fill(
      const serialization::pimpl::data& key_data) override
    {
        return near_cache_fill(get_near_cache(), key_data, true);
    }

    std::shared_ptr<near_cache_write::near_cache_type> get_near_cache()
      const override
    {
        return std::static_pointer_cast<near_cache_write::near_cache_type>(
          near_cache_);
    }

private:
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
                  std::make_shared<serialization::pimpl::data>(take(*key)));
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
                  std::make_shared<serialization::pimpl::data>(take(k)));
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

    bool cache_local_entries_;
    bool invalidate_on_change_;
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
