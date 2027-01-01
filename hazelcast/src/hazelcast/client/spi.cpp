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

#include <climits>
#include <utility>

#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <boost/chrono/thread_clock.hpp>
#include <boost/uuid/uuid_hash.hpp>
#include <boost/functional/hash.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>

#include "hazelcast/client/hazelcast_client.h"
#include <hazelcast/client/protocol/codec/ErrorCodec.h>
#include <hazelcast/client/spi/impl/ListenerMessageCodec.h>
#include <hazelcast/client/spi/impl/ClientClusterServiceImpl.h>
#include <hazelcast/client/spi/impl/ClientResponseHandler.h>
#include <hazelcast/client/spi/impl/listener/cluster_view_listener.h>
#include <hazelcast/client/spi/impl/listener/listener_service_impl.h>
#include <hazelcast/client/spi/impl/discovery/remote_address_provider.h>
#include <hazelcast/client/spi/impl/discovery/cloud_discovery.h>
#include <hazelcast/util/AddressUtil.h>
#include "hazelcast/client/member_selectors.h"
#include "hazelcast/client/lifecycle_event.h"
#include "hazelcast/client/initial_membership_event.h"
#include "hazelcast/client/membership_event.h"
#include "hazelcast/client/lifecycle_listener.h"
#include "hazelcast/client/spi/ProxyManager.h"
#include "hazelcast/client/spi/ClientProxy.h"
#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/client/spi/impl/ClientInvocation.h"
#include "hazelcast/client/spi/impl/ClientInvocationServiceImpl.h"
#include "hazelcast/client/impl/hazelcast_client_instance_impl.h"
#include "hazelcast/client/impl/statistics/Statistics.h"
#include "hazelcast/client/spi/impl/ClientPartitionServiceImpl.h"
#include "hazelcast/client/spi/impl/DefaultAddressProvider.h"
#include "hazelcast/client/spi/impl/sequence/CallIdSequenceWithBackpressure.h"
#include "hazelcast/client/spi/impl/sequence/CallIdSequenceWithoutBackpressure.h"
#include "hazelcast/client/spi/impl/sequence/FailFastCallIdSequence.h"
#include "hazelcast/client/spi/impl/sequence/CallIdFactory.h"
#include "hazelcast/client/connection/ClientConnectionManagerImpl.h"
#include "hazelcast/client/connection/write_group.h"
#include "hazelcast/util/AddressHelper.h"
#include "hazelcast/util/HashUtil.h"
#include "hazelcast/util/concurrent/BackoffIdleStrategy.h"
#ifdef HZ_BUILD_WITH_SSL
#include <hazelcast/util/SyncHttpsClient.h>
#endif // HZ_BUILD_WITH_SSL

namespace hazelcast {
namespace client {
const std::unordered_set<member>&
initial_membership_event::get_members() const
{
    return members_;
}

cluster&
initial_membership_event::get_cluster()
{
    return cluster_;
}

initial_membership_event::initial_membership_event(
  cluster& cluster,
  std::unordered_set<member> members)
  : cluster_(cluster)
  , members_(std::move(members))
{
}

lifecycle_event::lifecycle_event(lifecycle_state state)
  : state_(state)
{
}

lifecycle_event::lifecycle_state
lifecycle_event::get_state() const
{
    return state_;
}

namespace spi {
ProxyManager::ProxyManager(ClientContext& context)
  : client_(context)
  , cached_futures_(std::make_shared<std::atomic<std::size_t>>(0))
{
}

constexpr std::size_t ProxyManager::FUTURE_STRIPES;
constexpr std::size_t ProxyManager::MAX_CACHED_FUTURES;

ProxyManager::ready_proxy::ready_proxy(
  std::shared_ptr<ClientProxy> proxy,
  std::shared_ptr<std::atomic<std::size_t>> cached_futures)
  : proxy_(std::move(proxy))
  , cached_futures_(std::move(cached_futures))
{
}

ProxyManager::ready_proxy::~ready_proxy()
{
    std::unique_ptr<slot_type[]> slots(slots_.load(std::memory_order_relaxed));
    for (std::size_t i = 0; slots && i < FUTURE_STRIPES; ++i) {
        if (auto* cached = slots[i].load(std::memory_order_relaxed)) {
            delete cached;
            cached_futures_->fetch_sub(1, std::memory_order_relaxed);
        }
    }
}

ProxyManager::ready_proxy::slot_type*
ProxyManager::ready_proxy::slot_of_this_thread() const
{
    static std::atomic<std::size_t> next_stripe{ 0 };
    thread_local const std::size_t stripe =
      next_stripe.fetch_add(1) % FUTURE_STRIPES;
    auto* slots = slots_.load(std::memory_order_acquire);
    return slots ? slots + stripe : nullptr;
}

bool
ProxyManager::ready_proxy::has_room() const
{
    return cached_futures_->load(std::memory_order_relaxed) <
           MAX_CACHED_FUTURES;
}

bool
ProxyManager::ready_proxy::reserve_future()
{
    auto kept = cached_futures_->load(std::memory_order_relaxed);
    do {
        if (kept >= MAX_CACHED_FUTURES) {
            return false;
        }
    } while (!cached_futures_->compare_exchange_weak(
      kept, kept + 1, std::memory_order_relaxed));
    return true;
}

ProxyManager::ready_proxy::cached_future*
ProxyManager::ready_proxy::put(std::unique_ptr<cached_future> added)
{
    if (!slots_.load(std::memory_order_acquire)) {
        std::unique_ptr<slot_type[]> slots(new slot_type[FUTURE_STRIPES]);
        for (std::size_t i = 0; i < FUTURE_STRIPES; ++i) {
            slots[i].store(nullptr, std::memory_order_relaxed);
        }
        slot_type* none = nullptr;
        if (slots_.compare_exchange_strong(none,
                                           slots.get(),
                                           std::memory_order_release,
                                           std::memory_order_relaxed)) {
            slots.release();
        }
    }
    // Nothing throws from here on: the future is kept with what is reserved
    // for it, or that is given back
    if (!reserve_future()) {
        return nullptr;
    }
    cached_future* other = nullptr;
    if (slot_of_this_thread()->compare_exchange_strong(
          other,
          added.get(),
          std::memory_order_release,
          std::memory_order_acquire)) {
        return added.release();
    }
    // Another thread of the stripe was first
    cached_futures_->fetch_sub(1, std::memory_order_relaxed);
    return other;
}

void
ProxyManager::init()
{
}

void
ProxyManager::destroy()
{
    proxy_map proxies;
    {
        std::lock_guard<std::recursive_mutex> guard(lock_);
        proxies = proxies_;
    }
    for (auto& p : proxies) {
        if (!p.second.is_ready()) {
            // Still being created, there is nothing to shut down
            continue;
        }
        try {
            p.second.get()->on_shutdown();
        } catch (std::exception& se) {
            auto& lg = client_.get_logger();
            HZ_LOG(
              lg,
              finest,
              boost::str(boost::format(
                           "Proxy was not created, "
                           "hence onShutdown can be called. Exception: %1%") %
                         se.what()));
        }
    }
}

void
ProxyManager::clear()
{
    proxy_map proxies;
    {
        std::lock_guard<std::recursive_mutex> guard(lock_);
        proxies.swap(proxies_);
        ready_proxies_.clear();
    }
    // Without the lock, which a creation that fails needs
    for (auto& p : proxies) {
        p.second.wait();
    }
    std::lock_guard<std::recursive_mutex> guard(lock_);
    shut_down_proxies_.swap(proxies);
}

size_t
ProxyManager::proxy_key_hash::operator()(const proxy_key& key) const
{
    // The objects of one name are few, whatever their services are
    return std::hash<std::string>()(key.name);
}

size_t
ProxyManager::proxy_key_hash::operator()(
  const DefaultObjectNamespace& key) const
{
    return (*this)(proxy_key{ key.get_service_name(), key.get_object_name() });
}

void
ProxyManager::release_proxies()
{
    proxy_map released;
    {
        std::lock_guard<std::recursive_mutex> guard(lock_);
        released.swap(shut_down_proxies_);
    }
}

std::shared_ptr<util::hz_thread_pool>
ProxyManager::user_executor() const
{
    // Counted on the anchor of this thread, @see SerializingProxy
    auto& pool = client_.get_client_execution_service().share_user_executor();
    return { client_.get_invocation_anchors()->of_this_thread(), pool.get() };
}

boost::future<void>
ProxyManager::initialize(const std::shared_ptr<ClientProxy>& client_proxy)
{
    auto clientMessage = protocol::codec::client_createproxy_encode(
      client_proxy->get_name(), client_proxy->get_service_name());
    return spi::impl::ClientInvocation::create(
             client_, clientMessage, client_proxy->get_service_name())
      ->invoke()
      .then(boost::launch::sync, [=](boost::future<protocol::ClientMessage> f) {
          f.get();
          client_proxy->on_initialize();
      });
}

boost::future<void>
ProxyManager::destroy_proxy(ClientProxy& proxy)
{
    DefaultObjectNamespace objectNamespace(proxy.get_service_name(),
                                           proxy.get_name());
    boost::shared_future<std::shared_ptr<ClientProxy>> registered_future;
    {
        std::lock_guard<std::recursive_mutex> guard(lock_);
        auto it = proxies_.find(objectNamespace);
        if (it != proxies_.end()) {
            registered_future = it->second;
        }
    }
    std::shared_ptr<ClientProxy> registeredProxy;
    if (registered_future.valid()) {
        // It may still be created: without the lock, which a creation that
        // fails needs
        registeredProxy = registered_future.get();

        std::lock_guard<std::recursive_mutex> guard(lock_);
        auto it = proxies_.find(objectNamespace);
        if (it != proxies_.end() && it->second.has_value() &&
            it->second.get() == registeredProxy) {
            proxies_.erase(it);
            // With its futures, which count for the limit of the client
            ready_proxies_.remove(objectNamespace, true);
        } else {
            // Another thread destroyed it meanwhile, or the client shuts down
            registeredProxy.reset();
        }
    }

    try {
        if (registeredProxy) {
            try {
                proxy.destroy_locally();
                return proxy.destroy_remotely();
            } catch (exception::iexception&) {
                proxy.destroy_remotely();
                throw;
            }
        }
        if (&proxy != registeredProxy.get()) {
            // The given proxy is stale and was already destroyed, but the
            // caller may have allocated local resources in the context of this
            // stale proxy instance after it was destroyed, so we have to
            // cleanup it locally one more time to make sure there are no
            // leaking local resources.
            proxy.destroy_locally();
        }
    } catch (...) {
        if (&proxy != registeredProxy.get()) {
            // The given proxy is stale and was already destroyed, but the
            // caller may have allocated local resources in the context of this
            // stale proxy instance after it was destroyed, so we have to
            // cleanup it locally one more time to make sure there are no
            // leaking local resources.
            proxy.destroy_locally();
        }
        throw;
    }
    return impl::ready_void_future(user_executor());
}

ClientContext::ClientContext(const client::hazelcast_client& hazelcast_client)
  : hazelcast_client_(*hazelcast_client.client_impl_)
{
}

ClientContext::ClientContext(
  client::impl::hazelcast_client_instance_impl& hazelcast_client)
  : hazelcast_client_(hazelcast_client)
{
}

serialization::pimpl::SerializationService&
ClientContext::get_serialization_service()
{
    return hazelcast_client_.serialization_service_;
}

impl::ClientClusterServiceImpl&
ClientContext::get_client_cluster_service()
{
    return hazelcast_client_.cluster_service_;
}

impl::ClientInvocationServiceImpl&
ClientContext::get_invocation_service()
{
    return *hazelcast_client_.invocation_service_;
}

client_config&
ClientContext::get_client_config()
{
    return hazelcast_client_.client_config_;
}

impl::ClientPartitionServiceImpl&
ClientContext::get_partition_service()
{
    return *hazelcast_client_.partition_service_;
}

lifecycle_service&
ClientContext::get_lifecycle_service()
{
    return hazelcast_client_.lifecycle_service_;
}

spi::impl::listener::listener_service_impl&
ClientContext::get_client_listener_service()
{
    return *hazelcast_client_.listener_service_;
}

connection::ClientConnectionManagerImpl&
ClientContext::get_connection_manager()
{
    return *hazelcast_client_.connection_manager_;
}

internal::nearcache::NearCacheManager&
ClientContext::get_near_cache_manager()
{
    return *hazelcast_client_.near_cache_manager_;
}

client_properties&
ClientContext::get_client_properties()
{
    return hazelcast_client_.client_properties_;
}

cluster&
ClientContext::get_cluster()
{
    return hazelcast_client_.cluster_;
}

std::shared_ptr<impl::sequence::CallIdSequence>&
ClientContext::get_call_id_sequence() const
{
    return hazelcast_client_.call_id_sequence_;
}

std::shared_ptr<util::lifetime_guard>
ClientContext::get_lifetime_guard() const
{
    return hazelcast_client_.invocation_anchors_->guard_of_this_thread();
}

const std::shared_ptr<impl::invocation_anchors>&
ClientContext::get_invocation_anchors() const
{
    return hazelcast_client_.invocation_anchors_;
}

namespace impl {
constexpr std::size_t invocation_anchors::STRIPES;

invocation_anchors::invocation_anchors(
  const std::shared_ptr<ClientExecutionServiceImpl>& execution_service,
  const std::shared_ptr<sequence::CallIdSequence>& call_id_sequence)
{
    for (auto& stripe : stripes_) {
        stripe = std::make_shared<invocation_anchor>(execution_service,
                                                     call_id_sequence);
    }
}

const std::shared_ptr<invocation_anchor>&
invocation_anchors::of_this_thread() const
{
    static std::atomic<std::size_t> next_stripe{ 0 };
    thread_local const std::size_t stripe = next_stripe.fetch_add(1) % STRIPES;
    return stripes_[stripe];
}

std::shared_ptr<util::lifetime_guard>
invocation_anchors::guard_of_this_thread() const
{
    const auto& anchor = of_this_thread();
    return std::shared_ptr<util::lifetime_guard>(anchor, &anchor->guard);
}

void
invocation_anchors::close_guards()
{
    for (auto& stripe : stripes_) {
        stripe->guard.close();
    }
}
} // namespace impl

const protocol::ClientExceptionFactory&
ClientContext::get_client_exception_factory() const
{
    return hazelcast_client_.get_exception_factory();
}

const std::string&
ClientContext::get_name() const
{
    return hazelcast_client_.get_name();
}

impl::ClientExecutionServiceImpl&
ClientContext::get_client_execution_service() const
{
    return *hazelcast_client_.execution_service_;
}

const std::shared_ptr<client::impl::ClientLockReferenceIdGenerator>&
ClientContext::get_lock_reference_id_generator()
{
    return hazelcast_client_.get_lock_reference_id_generator();
}

std::shared_ptr<client::impl::hazelcast_client_instance_impl>
ClientContext::get_hazelcast_client_implementation()
{
    return hazelcast_client_.shared_from_this();
}

spi::ProxyManager&
ClientContext::get_proxy_manager()
{
    return hazelcast_client_.get_proxy_manager();
}

logger&
ClientContext::get_logger()
{
    return *hazelcast_client_.logger_;
}

client::impl::statistics::Statistics&
ClientContext::get_clientstatistics()
{
    return *hazelcast_client_.statistics_;
}

spi::impl::listener::cluster_view_listener&
ClientContext::get_cluster_view_listener()
{
    return *hazelcast_client_.cluster_listener_;
}

boost::uuids::uuid
ClientContext::random_uuid()
{
    return hazelcast_client_.random_uuid();
}

cp::internal::session::proxy_session_manager&
ClientContext::get_proxy_session_manager()
{
    return hazelcast_client_.proxy_session_manager_;
}

serialization::pimpl::default_schema_service&
ClientContext::get_schema_service()
{
    return hazelcast_client_.schema_service_;
}

lifecycle_service::lifecycle_service(
  ClientContext& client_context,
  const std::vector<lifecycle_listener>& listeners)
  : client_context_(client_context)
  , listeners_()
  , shutdown_completed_latch_(1)
{
    for (const auto& listener : listeners) {
        add_listener(lifecycle_listener(listener));
    }
}

bool
lifecycle_service::start()
{
    bool expected = false;
    if (!active_.compare_exchange_strong(expected, true)) {
        return false;
    }

    fire_lifecycle_event(lifecycle_event::STARTED);

    client_context_.get_client_execution_service().start();

    client_context_.get_client_listener_service().start();

    client_context_.get_invocation_service().start();

    client_context_.get_client_cluster_service().start();

    client_context_.get_cluster_view_listener().start();

    if (!client_context_.get_connection_manager().start()) {
        return false;
    }

    auto& connectionStrategyConfig =
      client_context_.get_client_config().get_connection_strategy_config();
    if (!connectionStrategyConfig.is_async_start()) {
        // The client needs to open connections to all members before any
        // services requiring internal listeners start
        wait_for_initial_membership_event();
        client_context_.get_connection_manager()
          .connect_to_all_cluster_members();
    }

    client_context_.get_invocation_service().add_backup_listener();

    client_context_.get_clientstatistics().start();

    return true;
}

void
lifecycle_service::shutdown()
{
    // The last copy of the client can go away before this function returns
    auto client = client_context_.get_hazelcast_client_implementation();

    bool expected = true;
    if (!active_.compare_exchange_strong(expected, false)) {
        shutdown_completed_latch_.wait();
        return;
    }
    shutdown_thread_ = std::this_thread::get_id();
    try {
        fire_lifecycle_event(lifecycle_event::SHUTTING_DOWN);
        client_context_.get_proxy_session_manager().shutdown();
        client_context_.get_clientstatistics().shutdown();
        client_context_.get_proxy_manager().destroy();
        client_context_.get_connection_manager().shutdown();
        client_context_.get_proxy_manager().clear();
        client_context_.get_client_cluster_service().shutdown();
        client_context_.get_invocation_service().shutdown();
        client_context_.get_client_listener_service().shutdown();
        client_context_.get_near_cache_manager().destroy_all_near_caches();
        fire_lifecycle_event(lifecycle_event::SHUTDOWN);
        client_context_.get_client_execution_service().shutdown();
        // The threads which run what follows a call have ended
        client_context_.get_proxy_manager().release_proxies();
        client_context_.get_serialization_service().dispose();
        shutdown_thread_ = std::thread::id();
        shutdown_completed_latch_.count_down();
    } catch (std::exception& e) {
        HZ_LOG(
          client_context_.get_logger(),
          info,
          boost::str(
            boost::format(
              "An exception occured during LifecycleService shutdown. %1%") %
            e.what()));
        shutdown_thread_ = std::thread::id();
        shutdown_completed_latch_.count_down();
    }
}

boost::uuids::uuid
lifecycle_service::add_listener(lifecycle_listener&& lifecycle_listener)
{
    std::lock_guard<std::mutex> lg(listener_lock_);
    const auto id = uuid_generator_();
    listeners_.emplace(id, std::move(lifecycle_listener));
    return id;
}

bool
lifecycle_service::remove_listener(const boost::uuids::uuid& registration_id)
{
    std::lock_guard<std::mutex> guard(listener_lock_);
    return listeners_.erase(registration_id) == 1;
}

void
lifecycle_service::fire_lifecycle_event(const lifecycle_event& lifecycle_event)
{
    std::lock_guard<std::mutex> guard(listener_lock_);
    logger& lg = client_context_.get_logger();

    std::function<void(lifecycle_listener&)> fire_one;

    switch (lifecycle_event.get_state()) {
        case lifecycle_event::STARTING: {
            // convert the date string from "2016-04-20" to 20160420
            std::string date(HAZELCAST_STRINGIZE(HAZELCAST_GIT_COMMIT_DATE));
            util::git_date_to_hazelcast_log_date(date);
            std::string commitId(HAZELCAST_STRINGIZE(HAZELCAST_GIT_COMMIT_ID));
            commitId.erase(std::remove(commitId.begin(), commitId.end(), '"'),
                           commitId.end());

            HZ_LOG(lg,
                   info,
                   (boost::format("(%1%:%2%) LifecycleService::LifecycleEvent "
                                  "Client (%3%) is STARTING") %
                    date % commitId %
                    client_context_.get_connection_manager().get_client_uuid())
                     .str());
            char msg[100];
            util::hz_snprintf(
              msg,
              100,
              "(%s:%s) LifecycleService::LifecycleEvent STARTING",
              date.c_str(),
              commitId.c_str());
            HZ_LOG(lg, info, msg);

            fire_one = [](lifecycle_listener& listener) {
                listener.starting_();
            };
            break;
        }
        case lifecycle_event::STARTED: {
            HZ_LOG(lg, info, "LifecycleService::LifecycleEvent STARTED");

            fire_one = [](lifecycle_listener& listener) {
                listener.started_();
            };
            break;
        }
        case lifecycle_event::SHUTTING_DOWN: {
            HZ_LOG(lg, info, "LifecycleService::LifecycleEvent SHUTTING_DOWN");

            fire_one = [](lifecycle_listener& listener) {
                listener.shutting_down_();
            };
            break;
        }
        case lifecycle_event::SHUTDOWN: {
            HZ_LOG(lg, info, "LifecycleService::LifecycleEvent SHUTDOWN");

            fire_one = [](lifecycle_listener& listener) {
                listener.shutdown_();
            };
            break;
        }
        case lifecycle_event::CLIENT_CONNECTED: {
            HZ_LOG(
              lg, info, "LifecycleService::LifecycleEvent CLIENT_CONNECTED");

            fire_one = [](lifecycle_listener& listener) {
                listener.connected_();
            };
            break;
        }
        case lifecycle_event::CLIENT_DISCONNECTED: {
            HZ_LOG(
              lg, info, "LifecycleService::LifecycleEvent CLIENT_DISCONNECTED");

            fire_one = [](lifecycle_listener& listener) {
                listener.disconnected_();
            };
            break;
        }
    }

    for (auto& item : listeners_) {
        // What a listener throws must not end what the client is doing, such
        // as to connect or to shut down
        try {
            fire_one(item.second);
        } catch (const std::exception& e) {
            HZ_LOG(lg,
                   warning,
                   (boost::format("A lifecycle listener threw an exception: "
                                  "%1%") %
                    e.what())
                     .str());
        } catch (...) {
            HZ_LOG(lg, warning, "A lifecycle listener threw an exception");
        }
    }
}

bool
lifecycle_service::is_running()
{
    return active_;
}

bool
lifecycle_service::running_in_this_thread() const
{
    return shutdown_thread_.load() == std::this_thread::get_id() ||
           client_context_.get_client_execution_service()
             .running_in_this_thread() ||
           client_context_.get_connection_manager().running_in_this_thread() ||
           client_context_.get_invocation_service().running_in_this_thread() ||
           client_context_.get_client_listener_service()
             .running_in_this_thread();
}

lifecycle_service::~lifecycle_service() = default;

void
lifecycle_service::wait_for_initial_membership_event() const
{
    client_context_.get_client_cluster_service()
      .wait_initial_member_list_fetched();
}

DefaultObjectNamespace::DefaultObjectNamespace(const std::string& service,
                                               const std::string& object)
  : service_name_(service)
  , object_name_(object)
{
}

const std::string&
DefaultObjectNamespace::get_service_name() const
{
    return service_name_;
}

const std::string&
DefaultObjectNamespace::get_object_name() const
{
    return object_name_;
}

bool
DefaultObjectNamespace::operator==(const DefaultObjectNamespace& rhs) const
{
    return service_name_ == rhs.service_name_ &&
           object_name_ == rhs.object_name_;
}

ClientProxy::ClientProxy(const std::string& name,
                         const std::string& service_name,
                         ClientContext& context)
  : name_(name)
  , service_name_(service_name)
  , context_(context)
{
}

ClientProxy::~ClientProxy() = default;

const std::string&
ClientProxy::get_name() const
{
    return name_;
}

const std::string&
ClientProxy::get_service_name() const
{
    return service_name_;
}

ClientContext&
ClientProxy::get_context()
{
    return context_;
}

void
ClientProxy::on_destroy()
{
}

boost::future<void>
ClientProxy::destroy()
{
    return get_context().get_proxy_manager().destroy_proxy(*this);
}

void
ClientProxy::destroy_locally()
{
    if (pre_destroy()) {
        try {
            on_destroy();
            post_destroy();
        } catch (exception::iexception&) {
            post_destroy();
            throw;
        }
    }
}

bool
ClientProxy::pre_destroy()
{
    return true;
}

void
ClientProxy::post_destroy()
{
}

void
ClientProxy::on_initialize()
{
}

void
ClientProxy::on_shutdown()
{
}

serialization::pimpl::SerializationService&
ClientProxy::get_serialization_service()
{
    return context_.get_serialization_service();
}

boost::future<void>
ClientProxy::destroy_remotely()
{
    auto request = protocol::codec::client_destroyproxy_encode(
      get_name(), get_service_name());
    auto result =
      impl::make_decoded_result<void>([](protocol::ClientMessage&) {}, nullptr);
    impl::ClientInvocation::invoke(
      impl::ClientInvocation::create(get_context(), request, get_name()),
      result);
    return impl::future_of(std::move(result));
}

boost::future<boost::uuids::uuid>
ClientProxy::register_listener(
  std::shared_ptr<impl::ListenerMessageCodec> listener_message_codec,
  std::shared_ptr<client::impl::BaseEventHandler> handler)
{
    return get_context().get_client_listener_service().register_listener(
      listener_message_codec, handler);
}

boost::future<bool>
ClientProxy::deregister_listener(boost::uuids::uuid registration_id)
{
    return get_context().get_client_listener_service().deregister_listener(
      registration_id);
}

namespace impl {
boost::uuids::uuid
ListenerMessageCodec::decode_add_response(protocol::ClientMessage& msg) const
{
    return msg.get_first_uuid();
}

bool
ListenerMessageCodec::decode_remove_response(protocol::ClientMessage& msg) const
{
    return msg.get_first_fixed_sized_field<bool>();
}

namespace {
bool
is_response_thread_dynamic(const client_properties& props)
{
    return props.get_boolean(
      client_property(client_properties::RESPONSE_THREAD_DYNAMIC,
                      client_properties::RESPONSE_THREAD_DYNAMIC_DEFAULT));
}
} // namespace

const client_property
  ClientInvocationServiceImpl::clean_resources_millis_property_{
      CLEAN_RESOURCES_MILLIS,
      CLEAN_RESOURCES_MILLIS_DEFAULT
  };

ClientInvocationServiceImpl::ClientInvocationServiceImpl(ClientContext& client)
  : client_(client)
  , logger_(client.get_logger())
  , invocation_timeout_(
      std::chrono::seconds(client.get_client_properties().get_integer(
        client.get_client_properties().get_invocation_timeout_seconds())))
  , invocation_retry_pause_(
      std::chrono::milliseconds(client.get_client_properties().get_long(
        client.get_client_properties().get_invocation_retry_pause_millis())))
  , smart_routing_(
      client.get_client_config().get_network_config().is_smart_routing())
  , backup_acks_enabled_(smart_routing_ &&
                         client.get_client_config().backup_acks_enabled())
  , fail_on_indeterminate_operation_state_(
      client.get_client_properties().get_boolean(
        client.get_client_properties().fail_on_indeterminate_state()))
  , backup_timeout_(
      std::chrono::milliseconds(client.get_client_properties().get_integer(
        client.get_client_properties().backup_timeout_millis())))
  , write_through_(client.get_client_properties().get_boolean(
      client_property(client_properties::IO_WRITE_THROUGH,
                      client_properties::IO_WRITE_THROUGH_DEFAULT)))
  , concurrency_detection_(
      std::chrono::milliseconds(client.get_client_properties().get_integer(
        client_property(client_properties::CONCURRENT_WINDOW_MS,
                        client_properties::CONCURRENT_WINDOW_MS_DEFAULT))),
      write_through_ ||
        is_response_thread_dynamic(client.get_client_properties()))
{
}

void
ClientInvocationServiceImpl::start_response_handler()
{
    auto& props = client_.get_client_properties();
    int response_thread_count =
      props.get_integer(props.get_response_thread_count());
    bool dynamic = is_response_thread_dynamic(props);
    auto spin = ClientResponseHandler::find_spin(
      props.get_integer(client_property(
        client_properties::RESPONSE_THREAD_SPIN_MICROS,
        client_properties::RESPONSE_THREAD_SPIN_MICROS_DEFAULT)),
      util::get_available_core_count());
    response_handler_ =
      std::make_unique<ClientResponseHandler>(*this,
                                              logger_,
                                              response_thread_count,
                                              dynamic,
                                              spin,
                                              concurrency_detection_);
    response_handler_->start();
}

void
ClientInvocationServiceImpl::start()
{
    start_response_handler();

    // Continuations of the application that wait for each other block all
    // threads without a sign
    auto check = std::make_shared<util::hz_thread_pool::busy_check>(
      std::chrono::seconds(5), std::chrono::minutes(1));
    busy_check_timer_ =
      client_.get_client_execution_service().schedule_with_repetition(
        [this, check]() {
            auto state = client_.get_client_execution_service()
                           .get_user_executor()
                           .get_frequent_work_state();
            if (check->is_due(state, std::chrono::steady_clock::now())) {
                HZ_LOG(
                  logger_,
                  warning,
                  boost::str(
                    boost::format(
                      "No thread of the user executor was free for 5 seconds, "
                      "and %1% result(s) or continuation(s) wait for one. Do "
                      "continuations wait for something that needs "
                      "another thread of it? Attach them with "
                      "boost::launch::async, or raise the number of threads "
                      "with client_config::set_executor_pool_size().") %
                    state.waiting));
            }
        },
        std::chrono::seconds(1),
        std::chrono::seconds(1));

    if (backup_acks_enabled_) {
        std::chrono::milliseconds clean_resources_millis =
          client_.get_client_properties().get_positive_millis_or_default(
            clean_resources_millis_property_);

        client_.get_client_execution_service().schedule_with_repetition(
          [this]() { check_backup_timeouts(get_backup_timeout()); },
          clean_resources_millis,
          clean_resources_millis);
    }
}

void
ClientInvocationServiceImpl::add_backup_listener()
{
    if (this->backup_acks_enabled_) {
        auto& listener_service = this->client_.get_client_listener_service();
        listener_service
          .register_listener(
            std::make_shared<BackupListenerMessageCodec>(),
            std::make_shared<noop_backup_event_handler>(logger_))
          .get();
    }
}

void
ClientInvocationServiceImpl::shutdown()
{
    is_shutdown_.store(true);
    if (busy_check_timer_) {
        // The internal executor would wait for the next check when it ends
        client_.get_client_execution_service().cancel(busy_check_timer_);
    }
    if (response_handler_) {
        response_handler_->shutdown();
    }

    // The connections are closed and the response threads have ended. What is
    // still registered, such as a call that waits for the ack of a backup,
    // would get no response any more, and the future of a call keeps the call.
    for (auto& entry : invocations_.snapshot()) {
        entry.second->notify_exception_with_owned_permission(
          std::make_exception_ptr(boost::enable_current_exception(
            exception::hazelcast_client_not_active(
              "ClientInvocationServiceImpl::shutdown",
              "Client is shut down"))));
    }
}

std::chrono::milliseconds
ClientInvocationServiceImpl::get_invocation_timeout() const
{
    return invocation_timeout_;
}

std::chrono::milliseconds
ClientInvocationServiceImpl::get_invocation_retry_pause() const
{
    return invocation_retry_pause_;
}

bool
ClientInvocationServiceImpl::is_redo_operation()
{
    return client_.get_client_config().is_redo_operation();
}

bool
ClientInvocationServiceImpl::send(
  const std::shared_ptr<impl::ClientInvocation>& invocation,
  const std::shared_ptr<connection::Connection>& connection)
{
    if (is_shutdown_) {
        BOOST_THROW_EXCEPTION(exception::hazelcast_client_not_active(
          "ClientInvocationServiceImpl::send", "Client is shut down"));
    }

    if (!connection->is_alive()) {
        return false;
    }

    // Fetched once: each fetch counts a reference
    auto message = ClientInvocation::client_message_of(invocation);
    if (backup_acks_enabled_) {
        message->add_flag(protocol::ClientMessage::BACKUP_AWARE_FLAG);
    }

    // Register in global map BEFORE writing, using the correlation ID
    // already set by invoke()/invoke_urgent() via CallIdSequence.
    // Mirrors Java: registerInvocation(invocation, connection)
    auto correlation_id = message->get_correlation_id();
    register_invocation(correlation_id, invocation);

    auto handler = invocation->get_event_handler();
    if (handler) {
        connection->add_event_handler(correlation_id, handler);
    }

    // After this is set, a second thread can notify this invocation
    // Connection could be closed. From this point on, we need to reacquire the
    // permission to notify if needed.
    invocation->set_send_connection(connection);

    // Double-check connection liveness after registration to close the
    // race window where notify_connection_closed runs between our
    // initial alive check and set_send_connection, missing this
    // invocation entirely.
    if (!connection->is_alive()) {
        invocation->notify_exception(
          correlation_id,
          std::make_exception_ptr(boost::enable_current_exception(
            exception::target_disconnected("ClientInvocationServiceImpl::send",
                                           "Connection is not alive"))));
        return true;
    }

    write_to_connection(connection, invocation, std::move(message));
    return true;
}

void
ClientInvocationServiceImpl::write_to_connection(
  const std::shared_ptr<connection::Connection>& connection,
  const std::shared_ptr<ClientInvocation>& client_invocation,
  std::shared_ptr<protocol::ClientMessage> message)
{
    connection::Connection::write(
      connection, client_invocation, std::move(message));
}

void
ClientInvocationServiceImpl::register_invocation(
  int64_t correlation_id,
  const std::shared_ptr<ClientInvocation>& invocation)
{
    invocations_.insert_or_assign(correlation_id, invocation);
}

bool
ClientInvocationServiceImpl::deregister_invocation(int64_t correlation_id)
{
    return invocations_.erase(correlation_id);
}

std::shared_ptr<ClientInvocation>
ClientInvocationServiceImpl::get_invocation(int64_t correlation_id)
{
    return invocations_.get(correlation_id);
}

spi::ClientContext&
ClientInvocationServiceImpl::get_client_context()
{
    return client_;
}

util::concurrency_detection&
ClientInvocationServiceImpl::get_concurrency_detection()
{
    return concurrency_detection_;
}

ClientResponseHandler&
ClientInvocationServiceImpl::get_response_handler()
{
    return *response_handler_;
}

void
ClientInvocationServiceImpl::notify_connection_closed(
  const std::shared_ptr<connection::Connection>& connection,
  const std::string& reason)
{
    // A call that waits only for its backup must stay registered: the ack is
    // looked up by the id. The others are removed when they are notified.
    for (auto& p : invocations_.snapshot()) {
        if (p.second->get_send_connection() != connection.get()) {
            continue;
        }
        p.second->notify_exception(
          p.first,
          std::make_exception_ptr(boost::enable_current_exception(
            exception::target_disconnected("Connection::close", reason))));
    }
}

void
ClientInvocationServiceImpl::check_backup_timeouts(
  std::chrono::milliseconds backup_timeout)
{
    // The calls are visited on a copy: one that ends removes itself
    for (auto& entry : invocations_.snapshot()) {
        entry.second->detect_and_handle_backup_timeout(backup_timeout);
    }
}

void
ClientInvocationServiceImpl::check_invocation_allowed()
{
    client_.get_connection_manager().check_invocation_allowed();
}

void
ClientInvocationServiceImpl::check_urgent_invocation_allowed(
  const ClientInvocation& invocation)
{
    if (client_.get_connection_manager().client_initialized_on_cluster()) {
        // If the client is initialized on the cluster, that means we
        // have sent all the schemas to the cluster, even if we are
        // reconnected to it
        return;
    }

    if (!client_.get_hazelcast_client_implementation()
           ->should_check_urgent_invocations()) {
        // If there were no Compact schemas to begin with, we don't need
        // to perform the check below. If the client didn't send a Compact
        // schema up until this point, the retries or listener registrations
        // could not send a schema, because if they were, we wouldn't hit
        // this line.
        return;
    }

    // We are not yet initialized on cluster, so the Compact schemas might
    // not be sent yet. This message contains some serialized classes,
    // and it is possible that it can also contain Compact serialized data.
    // In that case, allowing this invocation to go through now could
    // violate the invariant that the schema must come to cluster before
    // the data. We will retry this invocation and wait until the client
    // is initialized on the cluster, which means schemas are replicated
    // in the cluster.
    if (invocation.get_client_message()
          ->contains_serialized_data_in_request()) {
        throw exception::invocation_might_contain_compact_data{
            "ClientInvocationServiceImpl::check_urgent_invocation_allowed",
            invocation
        };
    }
}

bool
ClientInvocationServiceImpl::invoke(
  std::shared_ptr<ClientInvocation> invocation)
{
    auto connection = client_.get_connection_manager().get_random_connection();
    if (!connection) {
        HZ_LOG(logger_, finest, "No connection found to invoke");
        return false;
    }
    return send(invocation, connection);
}

bool
ClientInvocationServiceImpl::running_in_this_thread() const
{
    return response_handler_ && response_handler_->running_in_this_thread();
}

namespace {
/// Set in the threads of a response handler
thread_local const ClientResponseHandler* handler_of_this_thread = nullptr;
} // namespace

ClientResponseHandler::ClientResponseHandler(
  ClientInvocationServiceImpl& invocation_service,
  logger& lg,
  int thread_count,
  bool dynamic,
  std::chrono::microseconds spin,
  const util::concurrency_detection& detection)
  : invocation_service_(invocation_service)
  , logger_(lg)
  , thread_count_(thread_count)
  , dynamic_(dynamic)
  , detection_(detection)
  , spin_(spin)
{
    util::Preconditions::check_not_negative(
      thread_count_,
      client_properties::RESPONSE_THREAD_COUNT + " must not be negative");
    util::Preconditions::check_not_negative(
      static_cast<int>(spin_.count()),
      client_properties::RESPONSE_THREAD_SPIN_MICROS +
        " must not be negative, except for -1");
}

std::chrono::microseconds
ClientResponseHandler::find_spin(int configured_micros, int core_count)
{
    if (configured_micros != -1) {
        return std::chrono::microseconds(configured_micros);
    }
    // With 8 cores the wait still pays for itself with 32 calling threads
    constexpr int cores_without_wait = 4;
    return std::chrono::microseconds(
      core_count > 0 && core_count <= cores_without_wait ? 0 : 100);
}

void
ClientResponseHandler::start()
{
    running_.store(true);
    queues_.reserve(thread_count_);
    for (int i = 0; i < thread_count_; ++i) {
        queues_.push_back(std::make_unique<ResponseQueue>());
    }
    threads_.reserve(thread_count_);
    for (int i = 0; i < thread_count_; ++i) {
        threads_.emplace_back([this, i]() { run(i); });
    }
}

void
ClientResponseHandler::shutdown()
{
    running_.store(false);
    for (auto& q : queues_) {
        std::lock_guard<std::mutex> lock(q->mutex);
        q->cv.notify_all();
    }
    for (auto& t : threads_) {
        if (t.joinable()) {
            t.join();
        }
    }
    threads_.clear();
    queues_.clear();
}

bool
ClientResponseHandler::offloads(bool busy) const
{
    return !queues_.empty() &&
           (!dynamic_ || (busy && detection_.is_detected()));
}

constexpr std::chrono::milliseconds response_delivery::WINDOW;
constexpr std::chrono::seconds response_delivery::FIRST_PAUSE;
constexpr std::chrono::seconds response_delivery::LONGEST_PAUSE;
constexpr std::size_t response_delivery::MOST_OF_ONE_READ;

response_delivery::response_delivery()
#if defined(BOOST_CHRONO_HAS_THREAD_CLOCK)
  : by_response_threads_(false)
#else
  : by_response_threads_(true)
  // The reading thread never tries
  , pause_(
      std::chrono::duration_cast<std::chrono::seconds>(clock::duration::max()))
#endif
{
}

std::chrono::nanoseconds
response_delivery::used_by_this_thread()
{
#if defined(BOOST_CHRONO_HAS_THREAD_CLOCK)
    boost::system::error_code ignored;
    return std::chrono::nanoseconds(
      boost::chrono::thread_clock::now(ignored).time_since_epoch().count());
#else
    return std::chrono::nanoseconds(0);
#endif
}

void
response_delivery::end_window(clock::time_point now,
                              std::chrono::nanoseconds used)
{
    // More than this leaves hardly any time for reading
    constexpr double busy = 0.85;
    // A try has to leave more. Just below the limit the thread is busy again
    // soon, and until then the client makes fewer calls.
    constexpr double busy_in_try = 0.75;
    // Of the responses when it was busy. Fewer are no work for two threads.
    constexpr double fewer = 0.7;
    constexpr std::chrono::seconds between_changes{ 1 };

    auto seconds = std::chrono::duration<double>(now - window_start_).count();
    auto rate = static_cast<double>(responses_) / seconds;
    auto share =
      std::chrono::duration<double>(used - used_before_).count() / seconds;
    bool is_first = window_start_ == clock::time_point();
    window_start_ = now;
    used_before_ = used;
    responses_ = 0;
    auto lasted = now - changed_at_;
    bool is_try = is_try_;
    is_try_ = false;
    if (is_first || (lasted < between_changes && !is_try)) {
        return;
    }
    if (by_response_threads_) {
        bool are_fewer = rate < rate_at_change_ * fewer;
        if (!are_fewer && lasted < pause_) {
            return;
        }
        is_try_ = !are_fewer;
    } else {
        if (share <= (is_try ? busy_in_try : busy)) {
            return;
        }
        pause_ =
          lasted < pause_ ? std::min(2 * pause_, LONGEST_PAUSE) : FIRST_PAUSE;
    }
    by_response_threads_ = !by_response_threads_;
    rate_at_change_ = rate;
    changed_at_ = now;
}

ResponseEntry::ResponseEntry(std::shared_ptr<protocol::ClientMessage> response)
  : correlation_id(response->get_correlation_id())
  , message_type(response->get_message_type())
  , flags(response->get_header_flags())
  , number_of_backups(response->get_number_of_backups())
  , message(std::move(response))
{
}

bool
ClientResponseHandler::process(std::shared_ptr<protocol::ClientMessage> message,
                               bool may_leave)
{
    return process_response(ResponseEntry{ std::move(message) }, may_leave);
}

void
ClientResponseHandler::enqueue(
  std::vector<std::shared_ptr<protocol::ClientMessage>>& messages)
{
    bool awake = false;
    auto& q = *queues_[pick_queue(awake)];
    if (dynamic_ && !awake && messages.size() == 1 &&
        process(messages.front(), true)) {
        // Waking a thread for one response costs this thread as much as
        // waking the caller, and the response one more thread switch.
        messages.clear();
        return;
    }
    q.add(std::make_move_iterator(messages.begin()),
          std::make_move_iterator(messages.end()));
    messages.clear();
}

size_t
ClientResponseHandler::pick_queue(bool& awake)
{
    // A thread which is awake takes the responses without a system call, and
    // the responses it gets keep it awake. So the first thread that is awake
    // and has taken what it was given gets them: the client uses as few
    // threads as keep up, and the others sleep.
    for (size_t index = 0; index < queues_.size(); ++index) {
        auto& q = *queues_[index];
        if (!q.pending.load(std::memory_order_relaxed) &&
            !q.sleeping.load(std::memory_order_relaxed)) {
            awake = true;
            return index;
        }
    }
    for (size_t index = 0; index < queues_.size(); ++index) {
        if (!queues_[index]->pending.load(std::memory_order_relaxed)) {
            return index;
        }
    }
    // Every thread has responses waiting
    return next_queue_.fetch_add(1, std::memory_order_relaxed) % queues_.size();
}

namespace {
inline void
cpu_relax()
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

// A response thread waits awake only if its responses come, on average,
// closer together than the wait divided by this
constexpr int SPINS_PER_GAP = 10;
} // namespace

bool
ClientResponseHandler::waits_awake(std::chrono::microseconds spin,
                                   std::chrono::nanoseconds elapsed,
                                   int64_t taken,
                                   int64_t pushed_off)
{
    // Divided as nanoseconds: in whole microseconds a wait of less than ten
    // would leave no gap at all
    return pushed_off == 0 &&
           elapsed < taken * (std::chrono::nanoseconds(spin) / SPINS_PER_GAP);
}

void
ClientResponseHandler::run(int thread_index)
{
    handler_of_this_thread = this;
    auto& q = *queues_[thread_index];
    std::vector<ResponseEntry> batch;
    // Whether the responses of this thread came close together lately and it
    // kept its processor, found over a few milliseconds
    const std::chrono::nanoseconds window = std::chrono::milliseconds(4);
    bool close_together = false;
    int64_t taken = 0;
    auto pushed_off_before = util::times_pushed_off_its_processor();
    auto window_start = std::chrono::steady_clock::now();
    while (true) {
        // Waits awake first, but only while the responses come close
        // together. A sleeping thread costs its waker a system call and the
        // response the time to wake it, which is then more than the wait
        // costs. When the responses come far apart the wait would only use
        // CPU time, and when all processors are in use it would take that
        // time from the callers.
        if (close_together) {
            auto spin_until = std::chrono::steady_clock::now() + spin_;
            while (!q.pending.load(std::memory_order_acquire) &&
                   running_.load(std::memory_order_relaxed) &&
                   std::chrono::steady_clock::now() < spin_until) {
                cpu_relax();
            }
        }
        {
            std::unique_lock<std::mutex> lock(q.mutex);
            q.sleeping.store(true, std::memory_order_relaxed);
            q.cv.wait(lock,
                      [&]() { return !q.entries.empty() || !running_.load(); });
            q.sleeping.store(false, std::memory_order_relaxed);
            if (q.entries.empty()) {
                // Not running and nothing left
                return;
            }
            // The queue gets back the capacity of the processed batch
            batch.swap(q.entries);
            q.pending.store(false, std::memory_order_relaxed);
        }
        taken += static_cast<int64_t>(batch.size());
        auto now = std::chrono::steady_clock::now();
        auto elapsed = now - window_start;
        if (elapsed >= window) {
            auto pushed_off = util::times_pushed_off_its_processor();
            close_together = waits_awake(
              spin_, elapsed, taken, pushed_off - pushed_off_before);
            pushed_off_before = pushed_off;
            taken = 0;
            window_start = now;
        }
        for (auto& entry : batch) {
            process_response(entry, false);
        }
        batch.clear();
    }
}

bool
ClientResponseHandler::running_in_this_thread() const
{
    return handler_of_this_thread == this;
}

bool
ClientResponseHandler::process_response(const ResponseEntry& entry,
                                        bool may_leave)
{
    try {
        auto flags = entry.flags;

        // Handle backup events first — the header correlation ID belongs to
        // the backup listener registration which may no longer be in the
        // global invocation map.  The source invocation's correlation ID is
        // in the payload.
        if (protocol::ClientMessage::is_flag_set(
              flags, protocol::ClientMessage::BACKUP_EVENT_FLAG)) {
            entry.message->rd_ptr(protocol::ClientMessage::EVENT_HEADER_LEN);
            auto source_correlation_id = entry.message->get<int64_t>();
            auto source_invocation =
              invocation_service_.get_invocation(source_correlation_id);
            if (source_invocation) {
                source_invocation->notify_backup();
            }
            return true;
        }

        auto invocation =
          invocation_service_.get_invocation(entry.correlation_id);
        if (!invocation) {
            HZ_LOG(
              logger_,
              warning,
              boost::str(
                boost::format(
                  "No invocation for correlationId: %1%. Dropping response.") %
                entry.correlation_id));
            return true;
        }

        if (may_leave && invocation->is_costly_to_deliver()) {
            return false;
        }

        if (protocol::codec::ErrorCodec::EXCEPTION_MESSAGE_TYPE ==
            entry.message_type) {
            auto error_holder =
              protocol::codec::ErrorCodec::decode(*entry.message);
            invocation->notify_exception(
              entry.correlation_id,
              invocation_service_.get_client_context()
                .get_client_exception_factory()
                .create_exception(error_holder));
        } else {
            invocation->notify(
              entry.message, entry.correlation_id, entry.number_of_backups);
        }
    } catch (std::exception& e) {
        HZ_LOG(logger_,
               severe,
               boost::str(
                 boost::format(
                   "Failed to process response for correlationId %1%. %2%") %
                 entry.correlation_id % e.what()));
    }
    return true;
}

DefaultAddressProvider::DefaultAddressProvider(
  config::client_network_config& network_config)
  : network_config_(network_config)
{
}

std::vector<address>
DefaultAddressProvider::load_addresses()
{
    std::vector<address> addresses = network_config_.get_addresses();
    if (addresses.empty()) {
        addresses.emplace_back("127.0.0.1", 5701);
    }

    // TODO Implement AddressHelper to add alternative ports for the same
    // address

    return addresses;
}

boost::optional<address>
DefaultAddressProvider::translate(const address& addr)
{
    return addr;
}

bool
DefaultAddressProvider::is_default_provider()
{
    return true;
}

const boost::shared_ptr<ClientClusterServiceImpl::member_list_snapshot>
  ClientClusterServiceImpl::EMPTY_SNAPSHOT(
    new ClientClusterServiceImpl::member_list_snapshot{ -1 });

constexpr boost::chrono::milliseconds
  ClientClusterServiceImpl::INITIAL_MEMBERS_TIMEOUT;
const endpoint_qualifier ClientClusterServiceImpl::CLIENT{ 1, "" };
const endpoint_qualifier ClientClusterServiceImpl::MEMBER{ 0, "" };

ClientClusterServiceImpl::ClientClusterServiceImpl(
  hazelcast::client::spi::ClientContext& client)
  : client_(client)
  , member_list_snapshot_(EMPTY_SNAPSHOT)
  , labels_(client.get_client_config().get_labels())
  , initial_list_fetched_latch_(1)
{
}

boost::uuids::uuid
ClientClusterServiceImpl::add_membership_listener_without_init(
  membership_listener&& listener)
{
    std::lock_guard<std::mutex> g(listeners_lock_);
    auto id = client_.random_uuid();
    listeners_.emplace(id, std::move(listener));
    return id;
}

boost::optional<member>
ClientClusterServiceImpl::get_member(boost::uuids::uuid uuid) const
{
    assert(!uuid.is_nil());
    auto members_view_ptr = member_list_snapshot_.load();
    const auto it = members_view_ptr->members.find(uuid);
    if (it == members_view_ptr->members.end()) {
        return boost::none;
    }
    return boost::optional<member>(it->second);
}

std::vector<member>
ClientClusterServiceImpl::get_member_list() const
{
    auto members_view_ptr = member_list_snapshot_.load();
    std::vector<member> result;
    result.reserve(members_view_ptr->members.size());
    for (const auto& e : members_view_ptr->members) {
        result.emplace_back(e.second);
    }
    return result;
}

void
ClientClusterServiceImpl::start()
{
    for (auto& listener :
         client_.get_client_config().get_membership_listeners()) {
        add_membership_listener(membership_listener(listener));
    }
}

void
ClientClusterServiceImpl::fire_initial_membership_event(
  const initial_membership_event& event)
{
    std::lock_guard<std::mutex> g(listeners_lock_);

    for (auto& item : listeners_) {
        membership_listener& listener = item.second;
        if (listener.init_) {
            listener.init_(event);
        }
    }
}

void
ClientClusterServiceImpl::shutdown()
{
    initial_list_fetched_latch_.try_count_down();
}

boost::uuids::uuid
ClientClusterServiceImpl::add_membership_listener(
  membership_listener&& listener)
{
    std::lock_guard<std::mutex> cluster_view_g(cluster_view_lock_);

    auto id = add_membership_listener_without_init(std::move(listener));

    std::lock_guard<std::mutex> listeners_g(listeners_lock_);
    auto added_listener = listeners_[id];

    if (added_listener.init_) {
        auto& cluster = client_.get_cluster();
        auto members_ptr = member_list_snapshot_.load();
        if (!members_ptr->members.empty()) {
            std::unordered_set<member> members;
            for (const auto& e : members_ptr->members) {
                members.insert(e.second);
            }
            added_listener.init_(initial_membership_event(cluster, members));
        }
    }

    return id;
}

bool
ClientClusterServiceImpl::remove_membership_listener(
  boost::uuids::uuid registration_id)
{
    std::lock_guard<std::mutex> g(listeners_lock_);
    return listeners_.erase(registration_id) == 1;
}

std::vector<member>
ClientClusterServiceImpl::get_members(const member_selector& selector) const
{
    std::vector<member> result;
    for (auto&& member : get_member_list()) {
        if (selector.select(member)) {
            result.emplace_back(std::move(member));
        }
    }

    return result;
}

local_endpoint
ClientClusterServiceImpl::get_local_client() const
{
    connection::ClientConnectionManagerImpl& cm =
      client_.get_connection_manager();
    auto connection = cm.get_random_connection();
    auto inetSocketAddress =
      connection ? connection->get_local_socket_address() : boost::none;
    auto uuid = cm.get_client_uuid();
    return local_endpoint(
      uuid, std::move(inetSocketAddress), client_.get_name(), labels_);
}

void
ClientClusterServiceImpl::clear_member_list_version()
{
    std::lock_guard<std::mutex> g(cluster_view_lock_);
    auto& lg = client_.get_logger();
    HZ_LOG(lg, finest, "Resetting the member list version ");
    auto cluster_view_snapshot = member_list_snapshot_.load();
    // This check is necessary so that `clear_member_list_version` when handling
    // auth response will not intervene with client failover logic
    if (cluster_view_snapshot != EMPTY_SNAPSHOT) {
        member_list_snapshot_.store(boost::shared_ptr<member_list_snapshot>(
          new member_list_snapshot{ 0, cluster_view_snapshot->members }));
    }
}

std::vector<membership_event>
ClientClusterServiceImpl::clear_member_list_and_return_events()
{
    std::lock_guard<std::mutex> g(cluster_view_lock_);

    auto& lg = client_.get_logger();
    HZ_LOG(lg, finest, "Resetting the member list");

    auto previous_list = member_list_snapshot_.load()->members;

    member_list_snapshot_.store(
      boost::shared_ptr<member_list_snapshot>(new member_list_snapshot{ 0 }));

    return detect_membership_events(
      previous_list,
      std::unordered_map<boost::uuids::uuid,
                         member,
                         boost::hash<boost::uuids::uuid>>());
}

void
ClientClusterServiceImpl::clear_member_list()
{
    auto events = clear_member_list_and_return_events();
    fire_events(std::move(events));
}

void
ClientClusterServiceImpl::handle_event(int32_t version,
                                       const std::vector<member>& member_infos)
{
    auto& lg = client_.get_logger();
    HZ_LOG(
      lg,
      finest,
      boost::str(
        boost::format("Handling new snapshot with membership version: %1%, "
                      "membersString %2%") %
        version % members_string(create_snapshot(version, member_infos))));
    auto cluster_view_snapshot = member_list_snapshot_.load();
    if (cluster_view_snapshot == EMPTY_SNAPSHOT) {
        std::lock_guard<std::mutex> g(cluster_view_lock_);
        cluster_view_snapshot = member_list_snapshot_.load();
        if (cluster_view_snapshot == EMPTY_SNAPSHOT) {
            // this means this is the first time client connected to cluster
            apply_initial_state(version, member_infos);
            initial_list_fetched_latch_.count_down();
            return;
        }
    }

    std::vector<membership_event> events;
    if (version >= cluster_view_snapshot->version) {
        std::lock_guard<std::mutex> g(cluster_view_lock_);
        cluster_view_snapshot = member_list_snapshot_.load();
        if (version >= cluster_view_snapshot->version) {
            auto prev_members = cluster_view_snapshot->members;
            auto snapshot = boost::make_shared<member_list_snapshot>(
              create_snapshot(version, member_infos));
            member_list_snapshot_.store(snapshot);
            events = detect_membership_events(prev_members, snapshot->members);
        }
    }

    fire_events(std::move(events));
}

ClientClusterServiceImpl::member_list_snapshot
ClientClusterServiceImpl::create_snapshot(int32_t version,
                                          const std::vector<member>& members)
{
    member_list_snapshot result;
    result.version = version;
    for (auto& m : members) {
        auto const& address_map = m.address_map();
        if (address_map.empty()) {
            result.members.insert({ m.get_uuid(), m });
        } else {
            auto found = address_map.find(CLIENT);
            address member_address;
            if (found != address_map.end()) {
                member_address = found->second;
            } else {
                found = address_map.find(MEMBER);
                assert(found != address_map.end());
                member_address = found->second;
            }
            member new_member(member_address,
                              m.get_uuid(),
                              m.is_lite_member(),
                              m.get_attributes(),
                              m.address_map(),
                              m.get_version());
            result.members.emplace(new_member.get_uuid(),
                                   std::move(new_member));
        }
    }

    return result;
}

std::string
ClientClusterServiceImpl::members_string(
  const ClientClusterServiceImpl::member_list_snapshot& snapshot)
{
    std::stringstream out;
    auto const& members = snapshot.members;
    out << std::endl << std::endl << "Members [" << members.size() << "]  {";
    for (auto const& e : members) {
        out << std::endl << "\t" << e.second;
    }
    out << std::endl << "}" << std::endl;
    return out.str();
}

void
ClientClusterServiceImpl::apply_initial_state(
  int32_t version,
  const std::vector<member>& member_infos)
{
    auto snapshot = boost::make_shared<member_list_snapshot>(
      create_snapshot(version, member_infos));
    member_list_snapshot_.store(snapshot);
    HZ_LOG(client_.get_logger(), info, members_string(*snapshot));
    std::unordered_set<member> members;
    for (auto const& e : snapshot->members) {
        members.insert(e.second);
    }
    std::lock_guard<std::mutex> g(listeners_lock_);
    for (auto& item : listeners_) {
        membership_listener& listener = item.second;
        if (listener.init_) {
            listener.init_(
              initial_membership_event(client_.get_cluster(), members));
        }
    }
}

std::vector<membership_event>
ClientClusterServiceImpl::detect_membership_events(
  std::unordered_map<boost::uuids::uuid,
                     member,
                     boost::hash<boost::uuids::uuid>> previous_members,
  const std::unordered_map<boost::uuids::uuid,
                           member,
                           boost::hash<boost::uuids::uuid>>& current_members)
{
    std::vector<member> new_members;

    for (auto const& e : current_members) {
        if (!previous_members.erase(e.first)) {
            new_members.emplace_back(e.second);
        }
    }

    std::vector<membership_event> events;

    // removal events should be added before added events
    for (auto const& e : previous_members) {
        events.emplace_back(
          client_.get_cluster(),
          e.second,
          membership_event::membership_event_type::MEMBER_LEFT,
          current_members);
        auto connection =
          client_.get_connection_manager().get_connection(e.second.get_uuid());
        if (connection) {
            connection->close(
              "",
              std::make_exception_ptr(exception::target_disconnected(
                "ClientClusterServiceImpl::detect_membership_events",
                (boost::format(
                   "The client has closed the connection to this member, after "
                   "receiving a member left event from the cluster. %1%") %
                 *connection)
                  .str())));
        }
    }
    for (auto const& member : new_members) {
        events.emplace_back(
          client_.get_cluster(),
          member,
          membership_event::membership_event_type::MEMBER_JOINED,
          current_members);
    }

    if (!events.empty()) {
        auto snapshot = member_list_snapshot_.load();
        if (!snapshot->members.empty()) {
            HZ_LOG(client_.get_logger(), info, members_string(*snapshot));
        }
    }
    return events;
}

void
ClientClusterServiceImpl::fire_events(std::vector<membership_event> events)
{
    std::lock_guard<std::mutex> g(listeners_lock_);

    for (auto const& event : events) {
        for (auto& item : listeners_) {
            membership_listener& listener = item.second;
            if (event.get_event_type() ==
                membership_event::membership_event_type::MEMBER_JOINED) {
                listener.joined_(event);
            } else {
                listener.left_(event);
            }
        }
    }
}

void
ClientClusterServiceImpl::wait_initial_member_list_fetched() const
{
    // safe to const cast here since latch operations are already thread safe
    // ops.
    if ((const_cast<boost::latch&>(initial_list_fetched_latch_))
          .wait_for(INITIAL_MEMBERS_TIMEOUT) == boost::cv_status::timeout) {
        BOOST_THROW_EXCEPTION(exception::illegal_state(
          "ClientClusterServiceImpl::wait_initial_member_list_fetched",
          "Could not get initial member list from cluster!"));
    }
}

bool
ClientInvocationServiceImpl::invoke_on_connection(
  const std::shared_ptr<ClientInvocation>& invocation,
  const std::shared_ptr<connection::Connection>& connection)
{
    return send(invocation, connection);
}

bool
ClientInvocationServiceImpl::invoke_on_partition_owner(
  const std::shared_ptr<ClientInvocation>& invocation,
  int partition_id)
{
    auto partition_owner =
      client_.get_partition_service().get_partition_owner(partition_id);
    if (partition_owner.is_nil()) {
        HZ_LOG(logger_,
               finest,
               boost::str(
                 boost::format(
                   "Partition owner is not assigned yet for partition %1%") %
                 partition_id));
        return false;
    }
    return invoke_on_target(invocation, partition_owner);
}

bool
ClientInvocationServiceImpl::invoke_on_target(
  const std::shared_ptr<ClientInvocation>& invocation,
  boost::uuids::uuid uuid)
{
    assert(!uuid.is_nil());
    auto connection = client_.get_connection_manager().get_connection(uuid);
    if (!connection) {
        HZ_LOG(
          logger_,
          finest,
          boost::str(boost::format("Client is not connected to target : %1%") %
                     uuid));
        return false;
    }
    return send(invocation, connection);
}

bool
ClientInvocationServiceImpl::is_smart_routing() const
{
    return smart_routing_;
}

const std::chrono::milliseconds&
ClientInvocationServiceImpl::get_backup_timeout() const
{
    return backup_timeout_;
}

bool
ClientInvocationServiceImpl::fail_on_indeterminate_state() const
{
    return fail_on_indeterminate_operation_state_;
}

ClientExecutionServiceImpl::ClientExecutionServiceImpl(
  const std::string& name,
  const client_properties& properties,
  int32_t user_pool_size,
  spi::lifecycle_service& service)
  : lifecycle_service_(service)
  , client_properties_(properties)
  , user_pool_size_(user_pool_size)
{
    (void)name;
}

ClientExecutionServiceImpl::~ClientExecutionServiceImpl()
{
    // A future may keep it longer than this. Without its threads: one of them
    // could drop the last reference then, and would have to join itself.
    shutdown_thread_pool(user_executor_.get());
}

int32_t
ClientExecutionServiceImpl::find_user_pool_size(int32_t configured,
                                                int core_count)
{
    if (configured > 0) {
        return configured;
    }
    // Two for each core that this process may use, as many as asio takes for
    // the cores of the host. With fewer than four cores that is too few:
    // continuations that wait for each other block all threads the sooner the
    // fewer there are, and a thread that waits costs no processor time.
    constexpr int32_t min_default_user_threads = 8;
    return (std::max)(2 * core_count, min_default_user_threads);
}

void
ClientExecutionServiceImpl::start()
{
    int internalPoolSize = client_properties_.get_integer(
      client_properties_.get_internal_executor_pool_size());
    if (internalPoolSize <= 0) {
        internalPoolSize = util::IOUtil::to_value<int>(
          client_properties::INTERNAL_EXECUTOR_POOL_SIZE_DEFAULT);
    }

    internal_executor_.reset(
      new hazelcast::util::hz_thread_pool(internalPoolSize));

    const auto user_pool_size =
      find_user_pool_size(user_pool_size_, util::get_available_core_count());
    user_executor_.reset(new hazelcast::util::hz_thread_pool(user_pool_size));

    int schemaReplicationPoolSize = client_properties_.get_integer(
      client_properties_.get_schema_replication_pool_size());
    if (schemaReplicationPoolSize <= 0) {
        schemaReplicationPoolSize = util::IOUtil::to_value<int>(
          client_properties::SCHEMA_REPLICATION_POOL_SIZE_DEFAULT);
    }

    schema_replication_executor_.reset(
      new hazelcast::util::hz_thread_pool(schemaReplicationPoolSize));
}

void
ClientExecutionServiceImpl::shutdown()
{
    shutdown_thread_pool(internal_executor_.get());
    shutdown_thread_pool(user_executor_.get());
    shutdown_thread_pool(schema_replication_executor_.get());
}

util::hz_thread_pool&
ClientExecutionServiceImpl::get_user_executor()
{
    return *user_executor_;
}

util::hz_thread_pool&
ClientExecutionServiceImpl::get_schema_replication_executor()
{
    return *schema_replication_executor_;
}

bool
ClientExecutionServiceImpl::running_in_this_thread() const
{
    for (auto* pool : { internal_executor_.get(),
                        user_executor_.get(),
                        schema_replication_executor_.get() }) {
        if (pool && pool->running_in_this_thread()) {
            return true;
        }
    }
    return false;
}

void
ClientExecutionServiceImpl::shutdown_thread_pool(
  hazelcast::util::hz_thread_pool* pool)
{
    if (!pool) {
        return;
    }
    pool->close();
}

namespace {
/// Whether this thread is in the scope of a launch_here
thread_local bool is_launching_here = false;
/// Set when the default_executor is asked whether it is closed
thread_local bool default_executor_was_asked = false;
} // namespace

default_executor::launch_here::launch_here()
{
    is_launching_here = true;
}

default_executor::launch_here::~launch_here()
{
    is_launching_here = false;
}

const boost::shared_ptr<boost::executors::executor>&
default_executor::instance()
{
    // Never freed: a future may be used after the static objects are gone
    static const auto* const pointer =
      new boost::shared_ptr<boost::executors::executor>(
        boost::shared_ptr<void>(), new default_executor());
    return *pointer;
}

bool
default_executor::is_behind(boost::executors::executor& of_continuation)
{
    default_executor_was_asked = false;
    of_continuation.closed();
    return default_executor_was_asked;
}

bool
default_executor::closed()
{
    default_executor_was_asked = true;
    return false;
}

void
default_executor::run(util::hz_thread_pool* pool, work&& closure)
{
    if (!pool || !pool->try_submit_frequent(closure)) {
        boost::thread(std::move(closure)).detach();
    }
}

void
default_executor::submit(work&& closure)
{
    if (is_launching_here) {
        // What the continuation launches is not in the scope
        is_launching_here = false;
        closure();
        return;
    }
    run(nullptr, std::move(closure));
}

#ifdef __linux__
void
sleep_while_equal(std::atomic<std::int32_t>& word, std::int32_t value)
{
    syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, value, nullptr, nullptr, 0);
}

void
wake_sleepers(std::atomic<std::int32_t>& word)
{
    syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}
#endif

namespace {
/// The calls of this thread whose outcome it did not read yet
thread_local int unread_calls = 0;
/// The time of its last call, in ns
thread_local int64_t last_call = 0;

/// After a pause this long the unread calls do not count: the thread may never
/// read them
constexpr int64_t PAUSE_NANOS = 20 * 1000;
} // namespace

bool
call_pattern::is_one_of_many(int64_t now)
{
    if (now - last_call > PAUSE_NANOS) {
        unread_calls = 0;
    }
    last_call = now;
    return unread_calls++ > 0;
}

void
call_pattern::awaited()
{
    if (unread_calls > 0) {
        --unread_calls;
    }
}

constexpr int ClientInvocation::MAX_FAST_INVOCATION_COUNT;
constexpr int ClientInvocation::UNASSIGNED_PARTITION;

namespace {
// Not a connection: marks an invocation that may be notified but is not sent.
const char no_connection_marker = 0;
const auto NO_CONNECTION =
  reinterpret_cast<const connection::Connection*>(&no_connection_marker);
} // namespace

ClientInvocation::ClientInvocation(
  spi::ClientContext& client_context,
  std::shared_ptr<protocol::ClientMessage>&& message,
  const std::string& name,
  int partition,
  const std::shared_ptr<connection::Connection>& conn,
  boost::uuids::uuid uuid)
  : ClientInvocation(shared_part{},
                     client_context,
                     protocol::ClientMessage(),
                     name,
                     partition,
                     conn,
                     uuid)
{
    message->set_partition_id(partition_id_);
    first_message_ = std::move(message);
}

ClientInvocation::ClientInvocation(
  spi::ClientContext& client_context,
  protocol::ClientMessage&& message,
  const std::string& name,
  int partition,
  const std::shared_ptr<connection::Connection>& conn,
  boost::uuids::uuid uuid)
  : ClientInvocation(shared_part{},
                     client_context,
                     std::move(message),
                     name,
                     partition,
                     conn,
                     uuid)
{
    embedded_message_.set_partition_id(partition_id_);
}

ClientInvocation::ClientInvocation(
  shared_part,
  spi::ClientContext& client_context,
  protocol::ClientMessage&& embedded_message,
  const std::string& name,
  int partition,
  const std::shared_ptr<connection::Connection>& conn,
  boost::uuids::uuid uuid)
  : logger_(client_context.get_logger())
  , lifecycle_service_(client_context.get_lifecycle_service())
  , invocation_service_(client_context.get_invocation_service())
  , anchor_(client_context.get_invocation_anchors()->of_this_thread())
  , schema_service_(client_context.get_schema_service())
  , embedded_message_(std::move(embedded_message))
  , uuid_(uuid)
  , partition_id_(partition)
  , start_time_(std::chrono::steady_clock::now())
  , retry_pause_(invocation_service_.get_invocation_retry_pause())
  , object_name_(name)
  // The connection's own reference count: the handle given here may be one
  // of the connection manager's per thread handles, which do not live as
  // long as the connection.
  , connection_(conn ? conn->shared_from_this() : nullptr)
  , bound_to_single_connection_(conn != nullptr)
  , invoke_count_(0)
  , urgent_(false)
  , smart_routing_(invocation_service_.is_smart_routing())
{
    // As set_send_connection(nullptr), without its barriers: no other thread
    // has the invocation yet
    send_connection_.store(NO_CONNECTION, std::memory_order_relaxed);
    invoked_or_exception_set_.store(true, std::memory_order_relaxed);
}

ClientInvocation::~ClientInvocation()
{
    if (!result_delivered_.load(std::memory_order_relaxed)) {
        // Null also if the invocation was never started
        if (auto result = result_.lock()) {
            result->abandon();
        }
    }
}

util::hz_thread_pool&
ClientInvocation::user_executor() const
{
    return anchor_->execution_service->get_user_executor();
}

util::lifetime_guard*
ClientInvocation::client_guard() const
{
    return &anchor_->guard;
}

boost::future<protocol::ClientMessage>
ClientInvocation::invoke()
{
    assert(get_client_message());
    auto result = make_message_result();
    invoke(shared_from_this(), result);
    return future_of(std::move(result));
}

void
ClientInvocation::set_result(const std::shared_ptr<ClientInvocation>& self,
                             const boost::shared_ptr<invocation_result>& result)
{
    self->result_ = result;
    self->is_costly_to_deliver_ = result->is_costly_to_set();
    if (result->is_needed_without_future()) {
        self->kept_result_ = result;
    } else {
        result->set_owner(self);
    }
}

void
ClientInvocation::invoke(std::shared_ptr<ClientInvocation> self,
                         const boost::shared_ptr<invocation_result>& result,
                         bool may_block)
{
    set_result(self, result);

    const auto& schemas = self->current_message().schemas_will_be_replicated();
    if (schemas.empty()) {
        self->start_invocation(self, may_block);
        return;
    }

    self->replicate_schemas(schemas).then(
      boost::launch::sync, [self](boost::future<void> replication) {
          try {
              replication.get();
              self->start_invocation();
          } catch (...) {
              if (auto result = self->result_.lock()) {
                  result->set_exception(boost::current_exception(), true);
              }
          }
      });
}

void
ClientInvocation::start_invocation()
{
    start_invocation(shared_from_this());
}

void
ClientInvocation::start_invocation(
  const std::shared_ptr<ClientInvocation>& self,
  bool may_block)
{
    // Mirrors Java: clientMessage.setCorrelationId(callIdSequence.next())
    auto& call_ids = *anchor_->call_id_sequence;
    auto correlation_id = may_block ? call_ids.next() : call_ids.force_next();
    current_message().set_correlation_id(correlation_id);
    correlation_id_.store(correlation_id);
    invoke_on_selection(self);
}

void
ClientInvocation::hand_over_to(
  const boost::shared_ptr<invocation_result>& result)
{
    if (kept_result_) {
        result->set_owner(shared_from_this());
        kept_result_.reset();
    }
}

template<typename F>
void
ClientInvocation::deliver_to_result(
  const boost::shared_ptr<invocation_result>& result,
  F set)
{
    if (result_delivered_.exchange(true)) {
        BOOST_THROW_EXCEPTION(boost::promise_already_satisfied());
    }
    hand_over_to(result);
    // The slot has to be free before the user can see the outcome and start the
    // next invocation.
    anchor_->call_id_sequence->complete();

    if (set(false)) {
        return;
    }
    // On this thread if the pool is closed, which must not be asked first: it
    // can close in between, and a closed pool drops what is posted to it
    anchor_->execution_service->get_user_executor().submit_frequent(
      [set]() mutable { set(true); });
}

void
ClientInvocation::deliver(
  const std::shared_ptr<protocol::ClientMessage>& response)
{
    // Null if the future is gone: then nobody waits for the outcome
    auto result = result_.lock();
    deliver_to_result(result, [result, response](bool may_block) {
        return !result || result->set_value(response, may_block);
    });
}

void
ClientInvocation::deliver(boost::exception_ptr exception)
{
    auto result = result_.lock();
    deliver_to_result(result, [result, exception](bool may_block) {
        return !result || result->set_exception(exception, may_block);
    });
}

boost::future<protocol::ClientMessage>
ClientInvocation::invoke_urgent()
{
    auto result = make_message_result();
    invoke_urgent(shared_from_this(), result);
    return future_of(std::move(result));
}

void
ClientInvocation::invoke_urgent(
  const std::shared_ptr<ClientInvocation>& invocation,
  const boost::shared_ptr<invocation_result>& result)
{
    assert(invocation->get_client_message());
    set_result(invocation, result);
    invocation->urgent_ = true;

    // Mirrors Java: clientMessage.setCorrelationId(callIdSequence.forceNext())
    auto correlation_id = invocation->anchor_->call_id_sequence->force_next();
    invocation->current_message().set_correlation_id(correlation_id);
    invocation->correlation_id_.store(correlation_id);
    invocation->invoke_on_selection(invocation);
}

boost::future<void>
ClientInvocation::replicate_schemas(
  std::vector<serialization::pimpl::schema> schemas)
{
    std::weak_ptr<ClientInvocation> self = shared_from_this();

    return boost::async(
      anchor_->execution_service->get_schema_replication_executor(),
      [self, schemas]() {
          auto invocation = self.lock();

          if (!invocation)
              return;

          for (const serialization::pimpl::schema& s : schemas) {
              invocation->schema_service_.replicate_schema_in_cluster(s);
          }
      });
}

void
ClientInvocation::invoke_on_selection()
{
    invoke_on_selection(shared_from_this());
}

void
ClientInvocation::invoke_on_selection(
  const std::shared_ptr<ClientInvocation>& self)
{
    try {
        invoke_count_++;
        if (urgent_) {
            invocation_service_.check_urgent_invocation_allowed(*this);
        } else {
            invocation_service_.check_invocation_allowed();
        }

        if (is_bind_to_single_connection()) {
            bool invoked = false;
            auto conn = connection_.lock();
            if (conn) {
                invoked = invocation_service_.invoke_on_connection(self, conn);
            }
            if (!invoked) {
                std::string message;
                if (conn) {
                    message =
                      (boost::format("Could not invoke on connection %1%") %
                       *conn)
                        .str();
                } else {
                    message = "Could not invoke. Bound to a connection that is "
                              "deleted already.";
                }
                notify_exception_with_owned_permission(
                  std::make_exception_ptr(exception::io(
                    "ClientInvocation::invoke_on_selection", message)));
            }
            return;
        }

        bool invoked = false;
        if (smart_routing_) {
            if (partition_id_ != -1) {
                invoked = invocation_service_.invoke_on_partition_owner(
                  self, partition_id_);
            } else if (!uuid_.is_nil()) {
                invoked = invocation_service_.invoke_on_target(self, uuid_);
            } else {
                invoked = invocation_service_.invoke(self);
            }
            if (!invoked) {
                invoked = invocation_service_.invoke(self);
            }
        } else {
            invoked = invocation_service_.invoke(self);
        }
        if (!invoked) {
            notify_exception_with_owned_permission(std::make_exception_ptr(
              exception::io("No connection found to invoke")));
        }
    } catch (exception::iexception&) {
        notify_exception_with_owned_permission(std::current_exception());
    } catch (std::exception&) {
        assert(false);
    }
}

bool
ClientInvocation::is_bind_to_single_connection() const
{
    return bound_to_single_connection_;
}

void
ClientInvocation::run()
{
    retry();
}

void
ClientInvocation::retry()
{
    // retry modifies the client message and should not reuse the client
    // message. It could be the case that it is in write queue of the
    // connection.
    {
        auto copy = copy_message();
        copy->set_correlation_id(correlation_id_.load());
        std::lock_guard<std::mutex> guard(replaced_message_mutex_);
        replaced_message_ = std::move(copy);
        message_replaced_.store(true, std::memory_order_release);
    }

    try {
        invoke_on_selection();
    } catch (exception::iexception& e) {
        set_exception(e, boost::current_exception());
    } catch (std::exception&) {
        assert(false);
    }
}

void
ClientInvocation::set_exception(const std::exception& e,
                                boost::exception_ptr exception_ptr)
{
    invoked_or_exception_set_.store(true);
    try {
        invocation_service_.deregister_invocation(correlation_id_.load());
        deliver(std::move(exception_ptr));
    } catch (boost::promise_already_satisfied& se) {
        if (!event_handler_) {
            HZ_LOG(logger_,
                   finest,
                   boost::str(boost::format(
                                "Failed to set the exception for invocation. "
                                "%1%, %2% Exception to be set: %3%") %
                              se.what() % *this % e.what()));
        }
    } catch (std::exception& ex) {
        HZ_LOG(logger_,
               warning,
               boost::str(
                 boost::format("Failed to set the exception for invocation. "
                               "%1%, %2% Exception to be set: %3%") %
                 ex.what() % *this % e.what()));
    } catch (...) {
        HZ_LOG(
          logger_,
          warning,
          "Unhandled exception. Failed to set the exception for invocation.");
    }
}

void
ClientInvocation::notify_exception(int64_t correlation_id,
                                   std::exception_ptr exception)
{
    if (get_permission_to_notify(correlation_id)) {
        notify_exception_with_owned_permission(std::move(exception));
    }
}

void
ClientInvocation::erase_invocation() const
{
    invocation_service_.deregister_invocation(correlation_id_.load());
}

bool
ClientInvocation::should_retry(exception::iexception& exception)
{
    auto errorCode = exception.get_error_code();
    if (is_bind_to_single_connection() &&
        (errorCode == protocol::IO ||
         errorCode == protocol::TARGET_DISCONNECTED)) {
        return false;
    }

    if (!uuid_.is_nil() && errorCode == protocol::TARGET_NOT_MEMBER) {
        // when invocation send to a specific member
        // if target is no longer a member, we should not retry
        // note that this exception could come from the server
        return false;
    }

    if (errorCode == protocol::IO ||
        errorCode == protocol::HAZELCAST_INSTANCE_NOT_ACTIVE ||
        exception.is_retryable()) {
        return true;
    }
    if (errorCode == protocol::TARGET_DISCONNECTED) {
        return get_client_message()->is_retryable() ||
               invocation_service_.is_redo_operation();
    }
    return false;
}

std::ostream&
operator<<(std::ostream& os, const ClientInvocation& invocation)
{
    std::ostringstream target;
    if (invocation.is_bind_to_single_connection()) {
        auto conn = invocation.connection_.lock();
        if (conn) {
            target << "connection " << *conn;
        }
    } else if (invocation.partition_id_ != -1) {
        target << "partition " << invocation.partition_id_;
    } else if (!invocation.uuid_.is_nil()) {
        target << "uuid " << boost::to_string(invocation.uuid_);
    } else {
        target << "random";
    }
    auto msg_ptr = invocation.get_client_message();
    os << "ClientInvocation{ ";
    os << "requestMessage = ";
    if (msg_ptr) {
        os << *msg_ptr;
    } else {
        os << "null message";
    }
    os << ", objectName = " << invocation.object_name_
       << ", target = " << target.str() << ", sendConnection = ";
    if (invocation.get_send_connection()) {
        os << "Connection{id = " << invocation.send_connection_id_.load()
           << '}';
    } else {
        os << "nullptr";
    }
    os << ", backup_acks_expected_ = "
       << static_cast<int>(invocation.backup_acks_expected_.load())
       << ", backup_acks_received = "
       << invocation.backup_acks_received_.load();

    auto pending_response = invocation.pending_response_.load();
    if (pending_response) {
        os << ", pending_response: " << *pending_response;
    }

    os << '}';

    return os;
}

struct ClientInvocation::make_shared_enabler : ClientInvocation
{
    template<typename... Args>
    explicit make_shared_enabler(Args&&... args)
      : ClientInvocation(std::forward<Args>(args)...)
    {
    }

    /// Every invocation is made here, in a block of the calling thread
    template<typename... Args>
    static std::shared_ptr<ClientInvocation> in_block(Args&&... args)
    {
        return std::allocate_shared<make_shared_enabler>(
          util::thread_block_allocator<make_shared_enabler>(),
          std::forward<Args>(args)...);
    }
};

std::shared_ptr<ClientInvocation>
ClientInvocation::create(
  spi::ClientContext& client_context,
  std::shared_ptr<protocol::ClientMessage>&& client_message,
  const std::string& object_name,
  int partition_id)
{
    return make_shared_enabler::in_block(
      client_context, std::move(client_message), object_name, partition_id);
}

std::shared_ptr<ClientInvocation>
ClientInvocation::create(
  spi::ClientContext& client_context,
  std::shared_ptr<protocol::ClientMessage>&& client_message,
  const std::string& object_name,
  const std::shared_ptr<connection::Connection>& connection)
{
    return make_shared_enabler::in_block(client_context,
                                         std::move(client_message),
                                         object_name,
                                         UNASSIGNED_PARTITION,
                                         connection);
}

std::shared_ptr<ClientInvocation>
ClientInvocation::create(
  spi::ClientContext& client_context,
  std::shared_ptr<protocol::ClientMessage>&& client_message,
  const std::string& object_name,
  boost::uuids::uuid uuid)
{
    return make_shared_enabler::in_block(
      client_context,
      std::move(client_message),
      object_name,
      UNASSIGNED_PARTITION,
      std::shared_ptr<connection::Connection>(),
      uuid);
}

std::shared_ptr<ClientInvocation>
ClientInvocation::create(spi::ClientContext& client_context,
                         protocol::ClientMessage& client_message,
                         const std::string& object_name,
                         int partition_id)
{
    return make_shared_enabler::in_block(
      client_context, std::move(client_message), object_name, partition_id);
}

std::shared_ptr<ClientInvocation>
ClientInvocation::create(
  spi::ClientContext& client_context,
  protocol::ClientMessage& client_message,
  const std::string& object_name,
  const std::shared_ptr<connection::Connection>& connection)
{
    return make_shared_enabler::in_block(client_context,
                                         std::move(client_message),
                                         object_name,
                                         UNASSIGNED_PARTITION,
                                         connection);
}

std::shared_ptr<ClientInvocation>
ClientInvocation::create(spi::ClientContext& client_context,
                         protocol::ClientMessage& client_message,
                         const std::string& object_name,
                         boost::uuids::uuid uuid)
{
    return make_shared_enabler::in_block(
      client_context,
      std::move(client_message),
      object_name,
      UNASSIGNED_PARTITION,
      std::shared_ptr<connection::Connection>(),
      uuid);
}

const connection::Connection*
ClientInvocation::get_send_connection() const
{
    auto connection = send_connection_.load();
    return connection == NO_CONNECTION ? nullptr : connection;
}

void
ClientInvocation::wait_invoked() const
{
    // it could be either invoked or cancelled before invoked
    while (!invoked_or_exception_set_) {
        std::this_thread::sleep_for(retry_pause_);
    }
}

void
ClientInvocation::set_send_connection(
  const std::shared_ptr<connection::Connection>& conn)
{
    send_connection_id_.store(conn ? conn->get_connection_id() : -1,
                              std::memory_order_relaxed);
    // The barrier of this store is what makes the check of the connection,
    // which follows it in send, see a close that missed this invocation
    send_connection_.store(conn ? conn.get() : NO_CONNECTION);
    if (!invoked_or_exception_set_.load(std::memory_order_relaxed)) {
        invoked_or_exception_set_.store(true);
    }
}

void
ClientInvocation::notify(const std::shared_ptr<protocol::ClientMessage>& msg)
{
    if (!msg) {
        BOOST_THROW_EXCEPTION(
          exception::illegal_argument("response can't be null"));
    }

    notify(msg, msg->get_correlation_id(), msg->get_number_of_backups());
}

void
ClientInvocation::notify(const std::shared_ptr<protocol::ClientMessage>& msg,
                         int64_t correlation_id,
                         int8_t number_of_backups)
{
    if (get_permission_to_notify(correlation_id)) {
        notify_response(msg, number_of_backups);
    }
}

void
ClientInvocation::complete(const std::shared_ptr<protocol::ClientMessage>& msg,
                           bool erase)
{
    try {
        deliver(msg);
    } catch (boost::promise_already_satisfied& e) {
        // The promise is already satisfied. This is an expected, benign race
        // between notify_response() (primary response) and notify_backup() (the
        // last backup ack): for a backup-aware operation both paths can reach
        // complete() with the very same pending_response_. The first one wins
        // and the duplicate is harmlessly dropped.
        //
        // This mirrors Java's AbstractInvocationFuture.warnIfSuspiciousDouble-
        // Completion, which only warns when the already-set value differs from
        // the offered one. Here the canonical value is pending_response_, so a
        // completion with the same message is benign (logged at finest) while a
        // genuinely different value remains a warning.
        auto pending = pending_response_.load();
        auto level = (!pending || *pending != msg)
                       ? ::hazelcast::logger::level::warning
                       : ::hazelcast::logger::level::finest;
        if (logger_.enabled(level)) {
            logger_.log(
              level,
              boost::str(
                boost::format("Failed to set the response for invocation. "
                              "Dropping the response. %1%, %2% Response: %3%") %
                e.what() % *this % *msg));
        }
    } catch (std::exception& e) {
        HZ_LOG(logger_,
               warning,
               boost::str(boost::format(
                            "Failed to set the response for invocation. "
                            "Dropping the response. %1%, %2% Response: %3%") %
                          e.what() % *this % *msg));
    }
    if (erase) {
        erase_invocation();
    }
}

std::shared_ptr<protocol::ClientMessage>
ClientInvocation::get_client_message() const
{
    if (!message_replaced_.load(std::memory_order_acquire)) {
        if (first_message_) {
            return first_message_;
        }
        auto self =
          std::const_pointer_cast<ClientInvocation>(shared_from_this());
        return { self, &self->embedded_message_ };
    }
    std::lock_guard<std::mutex> guard(replaced_message_mutex_);
    return replaced_message_;
}

std::shared_ptr<protocol::ClientMessage>
ClientInvocation::client_message_of(
  const std::shared_ptr<ClientInvocation>& invocation)
{
    if (!invocation->message_replaced_.load(std::memory_order_acquire) &&
        !invocation->first_message_) {
        return { invocation, &invocation->embedded_message_ };
    }
    return invocation->get_client_message();
}

protocol::ClientMessage&
ClientInvocation::current_message()
{
    if (!message_replaced_.load(std::memory_order_acquire)) {
        return first_message_ ? *first_message_ : embedded_message_;
    }
    std::lock_guard<std::mutex> guard(replaced_message_mutex_);
    return *replaced_message_;
}

const std::shared_ptr<EventHandler<protocol::ClientMessage>>&
ClientInvocation::get_event_handler() const
{
    return event_handler_;
}

void
ClientInvocation::set_event_handler(
  const std::shared_ptr<EventHandler<protocol::ClientMessage>>& handler)
{
    ClientInvocation::event_handler_ = handler;
}

void
ClientInvocation::execute()
{
    auto this_invocation = shared_from_this();
    auto command = [=]() { this_invocation->run(); };

    // first we force a new invocation slot because we are going to return our
    // old invocation slot immediately after It is important that we first
    // 'force' taking a new slot; otherwise it could be that a sneaky invocation
    // gets through that takes our slot!
    // The request gets the new id in the copy that retry() sends: a writer may
    // still send this one.
    correlation_id_.store(anchor_->call_id_sequence->force_next());

    // we release the old slot
    anchor_->call_id_sequence->complete();

    if (invoke_count_ < MAX_FAST_INVOCATION_COUNT) {
        // fast retry for the first few invocations
        anchor_->execution_service->execute(command);
    } else {
        // progressive retry delay
        int64_t delayMillis = util::min<int64_t>(
          static_cast<int64_t>(1)
            << (invoke_count_ - MAX_FAST_INVOCATION_COUNT),
          std::chrono::duration_cast<std::chrono::milliseconds>(retry_pause_)
            .count());
        anchor_->execution_service->schedule(
          command, std::chrono::milliseconds(delayMillis));
    }
}

const std::string
ClientInvocation::get_name() const
{
    return "ClientInvocation";
}

std::shared_ptr<protocol::ClientMessage>
ClientInvocation::copy_message()
{
    return std::make_shared<protocol::ClientMessage>(*get_client_message());
}

void
ClientInvocation::log_exception(exception::iexception& e)
{
    HZ_LOG(logger_,
           finest,
           boost::str(boost::format(
                        "Invocation got an exception %1%, invoke count : %2%, "
                        "exception : %3%") %
                      *this % invoke_count_.load() % e));
}

void
ClientInvocation::notify_backup()
{
    ++backup_acks_received_;

    if (!pending_response_.load()) {
        // no pendingResponse has been set, so we are done since the invocation
        // on the primary needs to complete first
        return;
    }

    // if a pendingResponse is set, then the backupsAcksExpected has been set
    // (so we can now safely read backupsAcksExpected)
    if (backup_acks_expected_.load() != backup_acks_received_.load()) {
        // we managed to complete a backup, but we were not the one completing
        // the last backup, so we are done
        return;
    }

    // we are the lucky one since we just managed to complete the last backup
    // for this invocation and since the pendingResponse is set, we can set it
    // on the future
    complete_with_pending_response();
}

bool
ClientInvocation::is_backup_timed_out(
  const std::chrono::milliseconds& backup_timeout) const
{
    // if the backups have completed, we are done; this also filters out all non
    // backup-aware operations since the backupsAcksExpected will always be
    // equal to the backupsAcksReceived
    if (backup_acks_expected_.load() == backup_acks_received_.load()) {
        return false;
    }

    // if no response has yet been received, we we are done; we are only going
    // to re-invoke an operation if the response of the primary has been
    // received, but the backups have not replied
    if (!pending_response_.load()) {
        return false;
    }

    // if this has not yet expired (so has not been in the system for a too long
    // period) we ignore it
    auto pending_receive_time = pending_response_received_time_.load();
    return pending_receive_time + backup_timeout <
           std::chrono::steady_clock::now();
}

void
ClientInvocation::detect_and_handle_backup_timeout(
  const std::chrono::milliseconds& backup_timeout)
{
    if (!is_backup_timed_out(backup_timeout)) {
        return;
    }

    if (invocation_service_.fail_on_indeterminate_state()) {
        auto exception = boost::enable_current_exception(
          (exception::exception_builder<
             exception::indeterminate_operation_state>(
             "ClientInvocation::detect_and_handle_backup_timeout")
           << *this << " failed because backup acks missed.")
            .build());
        notify_exception_with_owned_permission(
          std::make_exception_ptr(exception));
        return;
    }

    // the backups have not yet completed, but we are going to release the
    // future anyway if a pendingResponse has been set
    complete_with_pending_response();
}

void
ClientInvocation::complete_with_pending_response()
{
    complete(*pending_response_.load());
}
bool
ClientInvocation::get_permission_to_notify(int64_t response_correlation_id)
{
    auto conn = send_connection_.load();
    if (!conn) {
        // invocation is being handled by a second thread.
        // we don't need to take action
        return false;
    }

    if (response_correlation_id != correlation_id_.load()) {
        // invocation is retried with new correlation id
        // we should not notify
        return false;
    }

    // we have the permission to notify if we can compareAndSet
    // otherwise another thread is handling it, we don't need to notify anymore
    return send_connection_.compare_exchange_strong(conn, nullptr);
}

void
ClientInvocation::notify_response(
  const std::shared_ptr<protocol::ClientMessage>& msg,
  int8_t expected_backups)
{
    // if a regular response comes and there are backups, we need to wait for
    // the backups when the backups complete, the response will be sent by the
    // last backup or backup-timeout-handle mechanism kicks on
    if (expected_backups > backup_acks_received_.load()) {
        // so the invocation has backups and since not all backups have
        // completed, we need to wait (it could be that backups arrive earlier
        // than the response)

        pending_response_received_time_ = std::chrono::steady_clock::now();

        backup_acks_expected_ = expected_backups;

        // it is very important that the response is set after the
        // backupsAcksExpected is set, else the system can assume the invocation
        // is complete because there is a response and no backups need to
        // respond
        pending_response_.store(
          boost::make_shared<std::shared_ptr<protocol::ClientMessage>>(msg));

        // Recheck after storing pending_response_ to close the race window
        // where notify_backup() runs between our initial check and the store
        // above, sees no pending_response_, and returns without completing.
        // Mirrors Java BaseInvocation.notifyResponse double-check pattern.
        if (backup_acks_received_.load() != expected_backups) {
            // we are done since not all backups have completed. Therefore we
            // should not notify the future
            return;
        }
    }

    // we are going to notify the future that a response is available; this can
    // happen when:
    // - we had a regular operation (so no backups to await for) that
    // completed
    // - we had a backup-aware operation that has completed, but also all its
    // backups have completed
    complete(msg);
}

void
ClientInvocation::notify_exception_with_owned_permission(
  std::exception_ptr exception)
{
    erase_invocation();
    try {
        std::rethrow_exception(exception);
    } catch (exception::iexception& iex) {
        log_exception(iex);

        if (!lifecycle_service_.is_running()) {
            try {
                std::throw_with_nested(boost::enable_current_exception(
                  exception::hazelcast_client_not_active(
                    iex.get_source(), "Client is shutting down")));
            } catch (exception::iexception& e) {
                set_exception(e, boost::current_exception());
            }
            return;
        }

        if (!should_retry(iex)) {
            set_exception(iex, boost::current_exception());
            return;
        }

        auto timePassed = std::chrono::steady_clock::now() - start_time_;
        if (timePassed > invocation_service_.get_invocation_timeout()) {
            HZ_LOG(
              logger_,
              finest,
              boost::str(boost::format("Exception will not be retried because "
                                       "invocation timed out. %1%") %
                         iex.what()));

            auto now = std::chrono::steady_clock::now();

            auto timeoutException =
              (exception::exception_builder<exception::operation_timeout>(
                 "ClientInvocation::newoperation_timeout_exception")
               << *this
               << " timed out because exception occurred after client "
                  "invocation timeout "
               << std::chrono::duration_cast<std::chrono::milliseconds>(
                    invocation_service_.get_invocation_timeout())
                    .count()
               << "msecs. Last exception:" << iex << " Current time :"
               << util::StringUtil::time_to_string(now) << ". "
               << "Start time: "
               << util::StringUtil::time_to_string(start_time_)
               << ". Total elapsed time: "
               << std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - start_time_)
                    .count()
               << " ms. ")
                .build();
            try {
                BOOST_THROW_EXCEPTION(timeoutException);
            } catch (...) {
                set_exception(timeoutException, boost::current_exception());
            }

            return;
        }

        try {
            execute();
        } catch (std::exception& e) {
            set_exception(e, boost::current_exception());
        }
    } catch (...) {
        assert(false);
    }
}

ClientContext&
impl::ClientTransactionManagerServiceImpl::get_client() const
{
    return client_;
}

ClientTransactionManagerServiceImpl::ClientTransactionManagerServiceImpl(
  ClientContext& client)
  : client_(client)
{
}

std::shared_ptr<connection::Connection>
ClientTransactionManagerServiceImpl::connect()
{
    auto& invocationService = client_.get_invocation_service();
    auto startTime = std::chrono::steady_clock::now();
    auto invocationTimeout = invocationService.get_invocation_timeout();
    client_config& clientConfig = client_.get_client_config();
    bool smartRouting = clientConfig.get_network_config().is_smart_routing();

    while (client_.get_lifecycle_service().is_running()) {
        try {
            auto connection =
              client_.get_connection_manager().get_random_connection();
            if (!connection) {
                throw_exception(smartRouting);
            }
            return connection;
        } catch (exception::hazelcast_client_offline&) {
            throw;
        } catch (exception::iexception&) {
            if (std::chrono::steady_clock::now() - startTime >
                invocationTimeout) {
                std::rethrow_exception(new_operation_timeout_exception(
                  std::current_exception(), invocationTimeout, startTime));
            }
        }
        std::this_thread::sleep_for(
          invocationService.get_invocation_retry_pause());
    }
    BOOST_THROW_EXCEPTION(exception::hazelcast_client_not_active(
      "ClientTransactionManagerServiceImpl::connect", "Client is shutdown"));
}

std::exception_ptr
ClientTransactionManagerServiceImpl::new_operation_timeout_exception(
  std::exception_ptr cause,
  std::chrono::milliseconds invocation_timeout,
  std::chrono::steady_clock::time_point start_time)
{
    std::ostringstream sb;
    auto now = std::chrono::steady_clock::now();
    sb << "Creating transaction context timed out because exception occurred "
          "after client invocation timeout "
       << std::chrono::duration_cast<std::chrono::milliseconds>(
            invocation_timeout)
            .count()
       << " ms. "
       << "Current time: "
       << util::StringUtil::time_to_string(std::chrono::steady_clock::now())
       << ". "
       << "Start time: " << util::StringUtil::time_to_string(start_time)
       << ". Total elapsed time: "
       << std::chrono::duration_cast<std::chrono::milliseconds>(now -
                                                                start_time)
            .count()
       << " ms. ";
    try {
        std::rethrow_exception(cause);
    } catch (...) {
        try {
            std::throw_with_nested(boost::enable_current_exception(
              exception::operation_timeout("ClientTransactionManagerServiceImpl"
                                           "::newoperation_timeout_exception",
                                           sb.str())));
        } catch (...) {
            return std::current_exception();
        }
    }
    return nullptr;
}

void
ClientTransactionManagerServiceImpl::throw_exception(bool smart_routing)
{
    auto& client_config = client_.get_client_config();
    auto& connection_strategy_Config =
      client_config.get_connection_strategy_config();
    auto reconnect_mode = connection_strategy_Config.get_reconnect_mode();
    if (reconnect_mode ==
        config::client_connection_strategy_config::reconnect_mode::ASYNC) {
        BOOST_THROW_EXCEPTION(exception::hazelcast_client_offline(
          "ClientTransactionManagerServiceImpl::throw_exception", ""));
    }
    if (smart_routing) {
        auto members = client_.get_cluster().get_members();
        std::ostringstream msg;
        if (members.empty()) {
            msg << "No address was return by the LoadBalancer since there are "
                   "no members in the cluster";
        } else {
            msg << "No address was return by the LoadBalancer. "
                   "But the cluster contains the following members:{\n";
            for (auto const& m : members) {
                msg << '\t' << m << '\n';
            }
            msg << "}";
        }
        BOOST_THROW_EXCEPTION(exception::illegal_state(
          "ClientTransactionManagerServiceImpl::throw_exception", msg.str()));
    }
    BOOST_THROW_EXCEPTION(exception::illegal_state(
      "ClientTransactionManagerServiceImpl::throw_exception",
      "No active connection is found"));
}

ClientPartitionServiceImpl::ClientPartitionServiceImpl(ClientContext& client)
  : client_(client)
  , logger_(client.get_logger())
  , partition_count_(0)
  , table_generation_(0)
{
    publish(boost::make_shared<partition_table>(partition_table{ 0, -1 }));
}

namespace {
uint64_t
next_table_generation()
{
    static std::atomic<uint64_t> last{ 0 };
    return ++last;
}
} // namespace

void
ClientPartitionServiceImpl::publish(boost::shared_ptr<partition_table> table)
{
    partition_table_.store(std::move(table));
    table_generation_.store(next_table_generation(), std::memory_order_release);
}

void
ClientPartitionServiceImpl::handle_event(
  int32_t connection_id,
  int32_t version,
  const std::vector<std::pair<boost::uuids::uuid, std::vector<int>>>&
    partitions)
{
    HZ_LOG(logger_,
           finest,
           boost::str(
             boost::format(
               "Handling new partition table with partitionStateVersion: %1%") %
             version));

    while (true) {
        auto current = partition_table_.load();
        if (!should_be_applied(connection_id, version, partitions, *current)) {
            return;
        }
        auto table = boost::make_shared<partition_table>(partition_table{
          connection_id, version, convert_to_map(partitions) });
        if (partition_table_.compare_exchange_strong(current, table)) {
            table_generation_.store(next_table_generation(),
                                    std::memory_order_release);
            HZ_LOG(
              logger_,
              finest,
              boost::str(
                boost::format(
                  "Applied partition table with partitionStateVersion : %1%") %
                version));
            return;
        }
    }
}

boost::uuids::uuid
ClientPartitionServiceImpl::get_partition_owner(int32_t partition_id)
{
    struct cached_table
    {
        uint64_t generation = 0;
        boost::shared_ptr<partition_table> table;
    };
    // Holds one table of a client after the client is gone, until the thread
    // ends or reads another client's table.
    thread_local cached_table cache;
    auto generation = table_generation_.load(std::memory_order_acquire);
    if (cache.generation != generation) {
        cache.table = partition_table_.load();
        cache.generation = generation;
    }
    auto& partitions = cache.table->partitions;
    auto it = partitions.find(partition_id);
    if (it != partitions.end()) {
        return it->second;
    }
    return boost::uuids::nil_uuid();
}

int32_t
ClientPartitionServiceImpl::get_partition_id(
  const serialization::pimpl::data& key)
{
    int32_t pc = get_partition_count();
    if (pc <= 0) {
        return 0;
    }
    int hash = key.get_partition_hash();
    return util::HashUtil::hash_to_index(hash, pc);
}

int32_t
ClientPartitionServiceImpl::get_partition_count()
{
    return partition_count_.load();
}

std::shared_ptr<client::impl::Partition>
ClientPartitionServiceImpl::get_partition(int partition_id)
{
    return std::shared_ptr<client::impl::Partition>(
      new PartitionImpl(partition_id, client_, *this));
}

bool
ClientPartitionServiceImpl::check_and_set_partition_count(
  int32_t new_partition_count)
{
    int32_t expected = 0;
    if (partition_count_.compare_exchange_strong(expected,
                                                 new_partition_count)) {
        return true;
    }
    return partition_count_.load() == new_partition_count;
}

bool
ClientPartitionServiceImpl::should_be_applied(
  int32_t connection_id,
  int32_t version,
  const std::vector<std::pair<boost::uuids::uuid, std::vector<int>>>&
    partitions,
  const partition_table& current)
{
    auto& lg = client_.get_logger();
    if (partitions.empty()) {
        if (logger_.enabled(logger::level::finest)) {
            log_failure(connection_id, version, current, "response is empty");
        }
        return false;
    }
    if (!current.connection_id || connection_id != current.connection_id) {
        HZ_LOG(
          lg, finest, ([&current, connection_id]() {
              auto frmt = boost::format(
                "Event coming from a new connection. Old connection id: %1%, "
                "new connection %2%");

              if (current.connection_id) {
                  frmt = frmt % current.connection_id;
              } else {
                  frmt = frmt % "none";
              }

              return boost::str(frmt % connection_id);
          })());

        return true;
    }
    if (version <= current.version) {
        if (lg.enabled(logger::level::finest)) {
            log_failure(
              connection_id, version, current, "response state version is old");
        }
        return false;
    }
    return true;
}

void
ClientPartitionServiceImpl::log_failure(
  int32_t connection_id,
  int32_t version,
  const ClientPartitionServiceImpl::partition_table& current,
  const std::string& cause)
{
    HZ_LOG(logger_, finest, [&]() {
        auto frmt = boost::format(
          " We will not apply the response, since %1% ."
          " Response is from connection with id %2%. "
          "Current connection id is %3%, response state version:%4%. "
          "Current state version: %5%");
        if (current.connection_id) {
            return boost::str(frmt % cause % connection_id %
                              current.connection_id % version %
                              current.version);
        } else {
            return boost::str(frmt % cause % connection_id % "nullptr" %
                              version % current.version);
        }
    }());
}

void
ClientPartitionServiceImpl::reset()
{
    publish(boost::make_shared<partition_table>(partition_table{ 0, -1 }));
}

std::unordered_map<int32_t, boost::uuids::uuid>
ClientPartitionServiceImpl::convert_to_map(
  const std::vector<std::pair<boost::uuids::uuid, std::vector<int>>>&
    partitions)
{
    std::unordered_map<int32_t, boost::uuids::uuid> new_partitions;
    for (auto const& e : partitions) {
        for (auto pid : e.second) {
            new_partitions.insert({ pid, e.first });
        }
    }
    return new_partitions;
}

int
ClientPartitionServiceImpl::PartitionImpl::get_partition_id() const
{
    return partition_id_;
}

boost::optional<member>
ClientPartitionServiceImpl::PartitionImpl::get_owner() const
{
    auto owner = partition_service_.get_partition_owner(partition_id_);
    if (owner.is_nil()) {
        auto message =
          protocol::codec::client_triggerpartitionassignment_encode();
        auto invocation = ClientInvocation::create(
          client_,
          std::make_shared<protocol::ClientMessage>(std::move(message)),
          "");
        invocation->invoke();

        return boost::none;
    }

    return client_.get_client_cluster_service().get_member(owner);
}

ClientPartitionServiceImpl::PartitionImpl::PartitionImpl(
  int partition_id,
  ClientContext& client,
  ClientPartitionServiceImpl& partition_service)
  : partition_id_(partition_id)
  , client_(client)
  , partition_service_(partition_service)
{
}

namespace sequence {
CallIdSequenceWithoutBackpressure::CallIdSequenceWithoutBackpressure() =
  default;

CallIdSequenceWithoutBackpressure::~CallIdSequenceWithoutBackpressure() =
  default;

int32_t
CallIdSequenceWithoutBackpressure::get_max_concurrent_invocations() const
{
    return INT32_MAX;
}

int64_t
CallIdSequenceWithoutBackpressure::next()
{
    return force_next();
}

int64_t
CallIdSequenceWithoutBackpressure::force_next()
{
    return ++head_.value;
}

void
CallIdSequenceWithoutBackpressure::complete()
{
    // no-op
}

int64_t
CallIdSequenceWithoutBackpressure::get_last_call_id()
{
    return head_.value;
}

// TODO: see if we can utilize std::hardware_destructive_interference_size
AbstractCallIdSequence::AbstractCallIdSequence(
  int32_t max_concurrent_invocations)
{
    std::ostringstream out;
    out << "maxConcurrentInvocations should be a positive number. "
           "maxConcurrentInvocations="
        << max_concurrent_invocations;
    this->max_concurrent_invocations_ = util::Preconditions::check_positive(
      max_concurrent_invocations, out.str());

    for (size_t i = 0; i < longs_.size(); ++i) {
        longs_[i] = 0;
    }
}

AbstractCallIdSequence::~AbstractCallIdSequence() = default;

int32_t
AbstractCallIdSequence::get_max_concurrent_invocations() const
{
    return max_concurrent_invocations_;
}

int64_t
AbstractCallIdSequence::next()
{
    if (!has_space()) {
        // The responses which make room may be the ones of these requests
        if (auto* group = connection::write_group::of_this_thread()) {
            group->write();
        }
        handle_no_space_left();
    }
    return force_next();
}

int64_t
AbstractCallIdSequence::force_next()
{
    return ++longs_[INDEX_HEAD];
}

void
AbstractCallIdSequence::complete()
{
    ++longs_[INDEX_TAIL];
    assert(longs_[INDEX_TAIL] <= longs_[INDEX_HEAD]);
}

int64_t
AbstractCallIdSequence::get_last_call_id()
{
    return longs_[INDEX_HEAD];
}

bool
AbstractCallIdSequence::has_space()
{
    return longs_[INDEX_HEAD] - longs_[INDEX_TAIL] <
           max_concurrent_invocations_;
}

int64_t
AbstractCallIdSequence::get_tail()
{
    return longs_[INDEX_TAIL];
}

const std::unique_ptr<util::concurrent::IdleStrategy>
  CallIdSequenceWithBackpressure::IDLER(
    new util::concurrent::BackoffIdleStrategy(
      0,
      0,
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::microseconds(1000))
        .count(),
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::microseconds(MAX_DELAY_MS * 1000))
        .count()));

CallIdSequenceWithBackpressure::CallIdSequenceWithBackpressure(
  int32_t max_concurrent_invocations,
  int64_t backoff_timeout_ms)
  : AbstractCallIdSequence(max_concurrent_invocations)
{
    std::ostringstream out;
    out << "backoffTimeoutMs should be a positive number. backoffTimeoutMs="
        << backoff_timeout_ms;
    util::Preconditions::check_positive(backoff_timeout_ms, out.str());

    backoff_timeout_nanos_ =
      std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::milliseconds(backoff_timeout_ms))
        .count();
}

void
CallIdSequenceWithBackpressure::handle_no_space_left()
{
    auto start = std::chrono::steady_clock::now();
    for (int64_t idleCount = 0;; idleCount++) {
        int64_t elapsedNanos =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start)
            .count();
        if (elapsedNanos > backoff_timeout_nanos_) {
            throw(exception::exception_builder<exception::hazelcast_overload>(
                    "CallIdSequenceWithBackpressure::handleNoSpaceLeft")
                  << "Timed out trying to acquire another call ID."
                  << " maxConcurrentInvocations = "
                  << get_max_concurrent_invocations() << ", backoffTimeout = "
                  << std::chrono::microseconds(backoff_timeout_nanos_ / 1000)
                       .count()
                  << " msecs, elapsed:"
                  << std::chrono::microseconds(elapsedNanos / 1000).count()
                  << " msecs")
              .build();
        }
        IDLER->idle(idleCount);
        if (has_space()) {
            return;
        }
    }
}

FailFastCallIdSequence::FailFastCallIdSequence(
  int32_t max_concurrent_invocations)
  : AbstractCallIdSequence(max_concurrent_invocations)
{
}

void
FailFastCallIdSequence::handle_no_space_left()
{
    throw(exception::exception_builder<exception::hazelcast_overload>(
            "FailFastCallIdSequence::handleNoSpaceLeft")
          << "Maximum invocation count is reached. maxConcurrentInvocations = "
          << get_max_concurrent_invocations())
      .build();
}

std::unique_ptr<CallIdSequence>
CallIdFactory::new_call_id_sequence(bool is_back_pressure_enabled,
                                    int32_t max_allowed_concurrent_invocations,
                                    int64_t backoff_timeout_ms)
{
    if (!is_back_pressure_enabled) {
        return std::unique_ptr<CallIdSequence>(
          new CallIdSequenceWithoutBackpressure());
    } else if (backoff_timeout_ms <= 0) {
        return std::unique_ptr<CallIdSequence>(
          new FailFastCallIdSequence(max_allowed_concurrent_invocations));
    } else {
        return std::unique_ptr<CallIdSequence>(
          new CallIdSequenceWithBackpressure(max_allowed_concurrent_invocations,
                                             backoff_timeout_ms));
    }
}
} // namespace sequence

namespace listener {
listener_service_impl::listener_service_impl(ClientContext& client_context,
                                             int32_t event_thread_count)
  : client_context_(client_context)
  , serialization_service_(client_context.get_serialization_service())
  , logger_(client_context.get_logger())
  , client_connection_manager_(client_context.get_connection_manager())
  , number_of_event_threads_(event_thread_count)
  , smart_(client_context.get_client_config()
             .get_network_config()
             .is_smart_routing())
{
    auto& invocationService = client_context.get_invocation_service();
    invocation_timeout_ = invocationService.get_invocation_timeout();
    invocation_retry_pause_ = invocationService.get_invocation_retry_pause();
}

bool
listener_service_impl::registers_local_only() const
{
    return smart_;
}

boost::future<boost::uuids::uuid>
listener_service_impl::register_listener(
  std::shared_ptr<ListenerMessageCodec> listener_message_codec,
  std::shared_ptr<client::impl::BaseEventHandler> handler)
{
    auto task = boost::packaged_task<boost::uuids::uuid()>([=]() {
        return register_listener_internal(listener_message_codec, handler);
    });
    auto f = on_user_executor(
      task.get_future(),
      client_context_.get_client_execution_service().share_user_executor());
    registration_executor_->submit(std::move(task));
    return f;
}

boost::future<bool>
listener_service_impl::deregister_listener(boost::uuids::uuid registration_id)
{
    util::Preconditions::check_not_nill(
      registration_id, "Nil userRegistrationId is not allowed!");

    boost::packaged_task<bool()> task(
      [=]() { return deregister_listener_internal(registration_id); });
    auto f = on_user_executor(
      task.get_future(),
      client_context_.get_client_execution_service().share_user_executor());
    registration_executor_->submit(std::move(task));
    return f;
}

void
listener_service_impl::connection_added(
  const std::shared_ptr<connection::Connection> connection)
{
    boost::asio::post(registration_executor_->get_executor(),
                      [=]() { connection_added_internal(connection); });
}

void
listener_service_impl::connection_removed(
  const std::shared_ptr<connection::Connection> connection)
{
    boost::asio::post(registration_executor_->get_executor(),
                      [=]() { connection_removed_internal(connection); });
}

void
listener_service_impl::remove_event_handler(
  int64_t call_id,
  const std::shared_ptr<connection::Connection>& connection)
{
    connection->remove_event_handler(call_id);
}

void
listener_service_impl::handle_events(std::vector<arrived_event>& events)
{
    std::vector<std::vector<arrived_event>> of_strands(event_strands_.size());
    for (auto& event : events) {
        auto partition_id = event.message->get_partition_id();
        std::vector<arrived_event> alone;
        auto& together = partition_id == -1
                           ? alone
                           : of_strands[partition_id % event_strands_.size()];
        together.push_back(std::move(event));
        if (partition_id == -1) {
            // On any thread of the pool
            post_events(event_executor_->get_executor(), std::move(alone));
        }
    }
    events.clear();
    for (std::size_t i = 0; i < of_strands.size(); ++i) {
        if (!of_strands[i].empty()) {
            // The strand is the same for all events of a partition
            post_events(event_strands_[i], std::move(of_strands[i]));
        }
    }
}

template<typename Executor>
void
listener_service_impl::post_events(const Executor& executor,
                                   std::vector<arrived_event>&& events)
{
    try {
        boost::asio::post(executor, [this, events = std::move(events)]() {
            for (const auto& event : events) {
                process_event(event);
            }
        });
    } catch (const std::exception& e) {
        if (client_context_.get_lifecycle_service().is_running()) {
            HZ_LOG(logger_,
                   warning,
                   boost::str(boost::format("Delivery of event messages to the "
                                            "event handlers failed. %1%") %
                              e.what()));
        }
    }
}

bool
listener_service_impl::running_in_this_thread() const
{
    for (auto* pool : { event_executor_.get(), registration_executor_.get() }) {
        if (pool && pool->running_in_this_thread()) {
            return true;
        }
    }
    return false;
}

void
listener_service_impl::shutdown()
{
    ClientExecutionServiceImpl::shutdown_thread_pool(event_executor_.get());
    ClientExecutionServiceImpl::shutdown_thread_pool(
      registration_executor_.get());
}

void
listener_service_impl::start()
{
    event_executor_.reset(
      new hazelcast::util::hz_thread_pool(number_of_event_threads_));
    registration_executor_.reset(new hazelcast::util::hz_thread_pool(1));

    for (int i = 0; i < number_of_event_threads_; ++i) {
        event_strands_.emplace_back(event_executor_->get_executor());
    }

    client_connection_manager_.add_connection_listener(shared_from_this());
}

boost::uuids::uuid
listener_service_impl::register_listener_internal(
  std::shared_ptr<ListenerMessageCodec> listener_message_codec,
  std::shared_ptr<client::impl::BaseEventHandler> handler)
{
    if (!client_context_.get_lifecycle_service().is_running()) {
        BOOST_THROW_EXCEPTION(exception::hazelcast_client_not_active(
          "listener_service_impl::register_listener_internal",
          "Client is not active"));
    }

    auto user_registration_id = client_context_.random_uuid();

    std::shared_ptr<listener_registration> registration(
      new listener_registration{ listener_message_codec, handler });
    registrations_.put(user_registration_id, registration);
    for (auto const& connection :
         client_connection_manager_.get_active_connections()) {
        try {
            invoke(registration, connection);
        } catch (exception::iexception& e) {
            if (connection->is_alive()) {
                deregister_listener_internal(user_registration_id);
                BOOST_THROW_EXCEPTION(
                  (exception::exception_builder<exception::hazelcast_>(
                     "ClientListenerService::RegisterListenerTask::call")
                   << "Listener can not be added " << e)
                    .build());
            }
        }
    }
    return user_registration_id;
}

bool
listener_service_impl::deregister_listener_internal(
  boost::uuids::uuid user_registration_id)
{
    auto listenerRegistration = registrations_.get(user_registration_id);
    if (!listenerRegistration) {
        return false;
    }
    bool successful = true;

    auto listener_registrations =
      listenerRegistration->registrations.entry_set();
    for (auto it = listener_registrations.begin();
         it != listener_registrations.end();) {
        const auto& registration = it->second;
        const auto& subscriber = it->first;
        try {
            const auto& listenerMessageCodec = listenerRegistration->codec;
            auto serverRegistrationId = registration->server_registration_id;
            auto request =
              listenerMessageCodec->encode_remove_request(serverRegistrationId);
            auto invocation = ClientInvocation::create(
              client_context_, request, "", subscriber);
            invocation->invoke_urgent().get();

            remove_event_handler(registration->call_id, subscriber);

            it = listener_registrations.erase(it);
        } catch (exception::iexception& e) {
            ++it;
            if (subscriber->is_alive()) {
                successful = false;
                std::ostringstream endpoint;
                if (subscriber->get_remote_address()) {
                    endpoint << *subscriber->get_remote_address();
                } else {
                    endpoint << "null";
                }
                HZ_LOG(logger_,
                       warning,
                       boost::str(
                         boost::format(
                           "ClientListenerService::deregisterListenerInternal "
                           "Deregistration of listener with ID %1% "
                           "has failed to address %2% %3%") %
                         user_registration_id %
                         subscriber->get_remote_address() % e));
            }
        }
    }
    if (successful) {
        registrations_.remove(user_registration_id);
    }
    return successful;
}

void
listener_service_impl::connection_added_internal(
  const std::shared_ptr<connection::Connection>& connection)
{
    for (const auto& listener_registration : registrations_.values()) {
        invoke_from_internal_thread(listener_registration, connection);
    }
}

void
listener_service_impl::connection_removed_internal(
  const std::shared_ptr<connection::Connection>& connection)
{
    for (auto& registry : registrations_.values()) {
        registry->registrations.remove(connection);
    }
}

void
listener_service_impl::invoke_from_internal_thread(
  const std::shared_ptr<listener_registration>& listener_registration,
  const std::shared_ptr<connection::Connection>& connection)
{
    try {
        invoke(listener_registration, connection);
    } catch (exception::iexception& e) {
        HZ_LOG(logger_,
               warning,
               boost::str(
                 boost::format("Listener with pointer %1% can not be added to "
                               "a new connection: %2%, reason: %3%") %
                 listener_registration.get() % *connection % e));
    }
}

void
listener_service_impl::invoke(
  const std::shared_ptr<listener_registration>& listener_registration,
  const std::shared_ptr<connection::Connection>& connection)
{
    if (listener_registration->registrations.contains_key(connection)) {
        return;
    }

    const auto& codec = listener_registration->codec;
    auto request = codec->encode_add_request(registers_local_only());
    const auto& handler = listener_registration->handler;
    handler->before_listener_register();

    auto invocation = ClientInvocation::create(
      client_context_,
      std::make_shared<protocol::ClientMessage>(std::move(request)),
      "",
      connection);
    invocation->set_event_handler(handler);
    auto clientMessage = invocation->invoke_urgent().get();

    auto serverRegistrationId = codec->decode_add_response(clientMessage);
    handler->on_listener_register();
    int64_t correlationId =
      invocation->get_client_message()->get_correlation_id();

    (*listener_registration)
      .registrations.put(
        connection,
        std::shared_ptr<connection_registration>(
          new connection_registration{ serverRegistrationId, correlationId }));
}

void
listener_service_impl::process_event(const arrived_event& event)
{
    if (!event.handler) {
        if (client_context_.get_lifecycle_service().is_running()) {
            HZ_LOG(logger_,
                   warning,
                   boost::str(
                     boost::format("No event handler for correlation id %1%. "
                                   "Ignoring event message.") %
                     event.message->get_correlation_id()));
        }
        return;
    }

    try {
        event.handler->handle(*event.message);
    } catch (std::exception& e) {
        if (client_context_.get_lifecycle_service().is_running()) {
            HZ_LOG(
              logger_,
              warning,
              boost::str(boost::format("Delivery of event message to event "
                                       "handler failed. %1%, %2%") %
                         e.what() % *event.message));
        }
    }
}

listener_service_impl::~listener_service_impl() = default;

void
cluster_view_listener::start()
{
    client_context_.get_connection_manager().add_connection_listener(
      shared_from_this());
}

void
cluster_view_listener::connection_added(
  const std::shared_ptr<connection::Connection> connection)
{
    try_register(connection);
}

void
cluster_view_listener::connection_removed(
  const std::shared_ptr<connection::Connection> connection)
{
    try_reregister_to_random_connection(connection->get_connection_id());
}

cluster_view_listener::cluster_view_listener(ClientContext& client_context)
  : client_context_(client_context)
{
}

namespace {
/// Calls a function with the outcome where it arrives. The functions must not
/// block. So no thread of the user executor is needed.
class registration_result final : public invocation_result
{
public:
    registration_result(
      std::function<void()> on_success,
      std::function<void(const boost::exception_ptr&)> on_failure)
      : on_success_(std::move(on_success))
      , on_failure_(std::move(on_failure))
    {
    }

    void set_owner(std::shared_ptr<result_owner>) override {}

    bool is_needed_without_future() const override { return true; }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>&,
                   bool) override
    {
        on_success_();
        return true;
    }

    bool set_exception(const boost::exception_ptr& exception, bool) override
    {
        on_failure_(exception);
        return true;
    }

    void abandon() override
    {
        on_failure_(boost::copy_exception(boost::broken_promise()));
    }

private:
    const std::function<void()> on_success_;
    const std::function<void(const boost::exception_ptr&)> on_failure_;
};
} // namespace

void
cluster_view_listener::try_register(
  std::shared_ptr<connection::Connection> connection)
{
    int32_t expected_id = -1;
    if (!listener_added_connection_id_.compare_exchange_strong(
          expected_id, connection->get_connection_id())) {
        // already registering/registered to another connection
        return;
    }

    auto invocation = ClientInvocation::create(
      client_context_,
      std::make_shared<protocol::ClientMessage>(
        protocol::codec::client_addclusterviewlistener_encode()),
      "",
      connection);

    auto handler = std::make_shared<event_handler>(
      connection->get_connection_id(), *this, client_context_.get_logger());
    invocation->set_event_handler(handler);
    handler->before_listener_register();

    std::weak_ptr<cluster_view_listener> weak_self = shared_from_this();
    auto conn_id = connection->get_connection_id();

    ClientInvocation::invoke_urgent(
      invocation,
      boost::make_shared<registration_result>(
        [weak_self, handler]() {
            if (weak_self.lock()) {
                handler->on_listener_register();
            }
        },
        [weak_self, conn_id](const boost::exception_ptr& exception) {
            auto self = weak_self.lock();
            if (!self) {
                return;
            }
            try {
                boost::rethrow_exception(exception);
            } catch (exception::hazelcast_client_not_active&) {
                // If client is shutdown, we should not retry for another
                // connection
                return;
            } catch (...) {
                // completes with exception, listener needs to be reregistered
            }
            // Not on the thread which received the response
            self->client_context_.get_client_execution_service().execute(
              [weak_self, conn_id]() {
                  if (auto listener = weak_self.lock()) {
                      listener->try_reregister_to_random_connection(conn_id);
                  }
              });
        }));
}

void
cluster_view_listener::try_reregister_to_random_connection(
  int32_t old_connection_id)
{
    if (!listener_added_connection_id_.compare_exchange_strong(
          old_connection_id, -1)) {
        // somebody else already trying to reregister
        return;
    }
    auto new_connection =
      client_context_.get_connection_manager().get_random_connection();
    if (new_connection) {
        try_register(new_connection);
    }
}

cluster_view_listener::~cluster_view_listener() = default;

void
cluster_view_listener::event_handler::handle_membersview(
  int32_t version,
  const std::vector<member>& member_infos)
{
    view_listener.client_context_.get_client_cluster_service().handle_event(
      version, member_infos);
}

void
cluster_view_listener::event_handler::handle_partitionsview(
  int32_t version,
  const std::vector<std::pair<boost::uuids::uuid, std::vector<int>>>&
    partitions)
{
    view_listener.client_context_.get_partition_service().handle_event(
      connection_id, version, partitions);
}

void
cluster_view_listener::event_handler::before_listener_register()
{
    view_listener.client_context_.get_client_cluster_service()
      .clear_member_list_version();
    auto& lg = view_listener.client_context_.get_logger();
    HZ_LOG(
      lg,
      finest,
      boost::str(boost::format(
                   "Register attempt of cluster_view_listener::event_handler "
                   "to connection with id %1%") %
                 connection_id));
}

void
cluster_view_listener::event_handler::on_listener_register()
{
    auto& lg = view_listener.client_context_.get_logger();
    HZ_LOG(lg,
           finest,
           boost::str(
             boost::format("Registered cluster_view_listener::event_handler to "
                           "connection with id %1%") %
             connection_id));
}

void
cluster_view_listener::event_handler::handle_membergroupsview(
  int32_t version,
  const std::vector<std::vector<boost::uuids::uuid>>& member_groups)
{
    // TODO: implement member groups handling is implemented
}

void
cluster_view_listener::event_handler::handle_clusterversion(
  const internal::version& version)
{
    // TODO: implement cluster version handling is implemented
}

cluster_view_listener::event_handler::event_handler(
  int connectionId,
  cluster_view_listener& viewListener,
  logger& logger)
  : protocol::codec::client_addclusterviewlistener_handler(logger)
  , connection_id(connectionId)
  , view_listener(viewListener)
{
}
} // namespace listener

protocol::ClientMessage
ClientInvocationServiceImpl::BackupListenerMessageCodec::encode_add_request(
  bool /* local_only */) const
{
    return protocol::codec::client_localbackuplistener_encode();
}

protocol::ClientMessage
ClientInvocationServiceImpl::BackupListenerMessageCodec::encode_remove_request(
  boost::uuids::uuid /* real_registration_id */) const
{
    assert(0);
    return protocol::ClientMessage(0);
}

void
ClientInvocationServiceImpl::noop_backup_event_handler::handle_backup(
  int64_t /* source_invocation_correlation_id */)
{
    assert(0);
}
ClientInvocationServiceImpl::noop_backup_event_handler::
  noop_backup_event_handler(logger& l)
  : client_localbackuplistener_handler(l)
{
}

namespace discovery {
remote_address_provider::remote_address_provider(
  std::function<std::unordered_map<address, address>()> addr_map_method,
  bool use_public)
  : refresh_address_map_(std::move(addr_map_method))
  , use_public_(use_public)
{
}

std::vector<address>
remote_address_provider::load_addresses()
{
    auto address_map = refresh_address_map_();
    std::lock_guard<std::mutex> guard(lock_);
    private_to_public_ = address_map;
    std::vector<address> addresses;
    addresses.reserve(address_map.size());
    for (const auto& addr_pair : address_map) {
        addresses.push_back(addr_pair.first);
    }
    return addresses;
}

boost::optional<address>
remote_address_provider::translate(const address& addr)
{
    // if it is inside cloud, return private address otherwise we need to
    // translate it.
    if (!use_public_) {
        return addr;
    }

    {
        std::lock_guard<std::mutex> guard(lock_);
        auto found = private_to_public_.find(addr);
        if (found != private_to_public_.end()) {
            return found->second;
        }
    }

    auto address_map = refresh_address_map_();

    std::lock_guard<std::mutex> guard(lock_);
    private_to_public_ = address_map;

    auto found = private_to_public_.find(addr);
    if (found != private_to_public_.end()) {
        return found->second;
    }

    return boost::none;
}

#ifdef HZ_BUILD_WITH_SSL
cloud_discovery::cloud_discovery(config::cloud_config& config,
                                 std::string cloud_base_url,
                                 std::chrono::steady_clock::duration timeout)
  : cloud_config_(config)
  , cloud_base_url_(cloud_base_url)
  , timeout_(timeout)
{
}
#else
cloud_discovery::cloud_discovery(
  config::cloud_config& /* config */,
  std::string /* cloud_base_url */,
  std::chrono::steady_clock::duration /* timeout */)
{
}
#endif // HZ_BUILD_WITH_SSL

std::unordered_map<address, address>
cloud_discovery::get_addresses()
{
#ifdef HZ_BUILD_WITH_SSL
    try {
        util::SyncHttpsClient httpsConnection(cloud_base_url_,
                                              std::string(CLOUD_URL_PATH) +
                                                cloud_config_.discovery_token,
                                              timeout_,
                                              cloud_config_.discovery_token);
        auto& conn_stream = httpsConnection.connect_and_get_response();
        return parse_json_response(conn_stream);
    } catch (std::exception& e) {
        std::throw_with_nested(
          boost::enable_current_exception(exception::illegal_state(
            "cloud_discovery::get_addresses", e.what())));
    }
#else
    util::Preconditions::check_ssl("cloud_discovery::get_addresses");
    return std::unordered_map<address, address>();
#endif
}

std::unordered_map<address, address>
cloud_discovery::parse_json_response(std::istream& conn_stream)
{
    namespace pt = boost::property_tree;

    pt::ptree root;
    pt::read_json(conn_stream, root);

    std::unordered_map<address, address> addresses;
    for (const auto& item : root) {
        auto private_address =
          item.second.get<std::string>(PRIVATE_ADDRESS_PROPERTY);
        auto public_address =
          item.second.get<std::string>(PUBLIC_ADDRESS_PROPERTY);

        address public_addr = create_address(public_address, -1);
        // if it is not explicitly given, create the private address with public
        // addresses port
        auto private_addr =
          create_address(private_address, public_addr.get_port());
        addresses.emplace(std::move(private_addr), std::move(public_addr));
    }

    return addresses;
}

address
cloud_discovery::create_address(const std::string& hostname, int default_port)
{
    auto address_holder =
      util::AddressUtil::get_address_holder(hostname, default_port);
    auto scoped_hostname =
      util::AddressHelper::get_scoped_hostname(address_holder);
    return address(std::move(scoped_hostname), address_holder.get_port());
}
} // namespace discovery
} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast

namespace std {
bool
less<hazelcast::client::spi::DefaultObjectNamespace>::operator()(
  const hazelcast::client::spi::DefaultObjectNamespace& lhs,
  const hazelcast::client::spi::DefaultObjectNamespace& rhs) const
{
    int result = lhs.get_service_name().compare(rhs.get_service_name());
    if (result < 0) {
        return true;
    }

    if (result > 0) {
        return false;
    }

    return lhs.get_object_name().compare(rhs.get_object_name()) < 0;
}

std::size_t
hash<hazelcast::client::spi::DefaultObjectNamespace>::operator()(
  const hazelcast::client::spi::DefaultObjectNamespace& k) const noexcept
{
    return std::hash<std::string>()(k.get_service_name() + k.get_object_name());
}
} // namespace std
