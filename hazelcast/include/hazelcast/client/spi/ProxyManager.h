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
#include <cstddef>
#include <memory>
#include <string>
#include <future>
#include <typeinfo>
#include <unordered_map>

#include <boost/any.hpp>

#include "hazelcast/util/export.h"
#include "hazelcast/util/sharded_map.h"
#include "hazelcast/client/spi/DefaultObjectNamespace.h"
#include "hazelcast/client/spi/impl/invocation_result.h"

namespace hazelcast {
namespace client {
namespace spi {
class ClientContext;
class ClientProxy;

class HAZELCAST_API ProxyManager
{
public:
    typedef std::unordered_map<
      DefaultObjectNamespace,
      boost::shared_future<std::shared_ptr<ClientProxy>>>
      proxy_map;

    /// The threads which ask for a proxy that exists are spread over this many
    /// futures of it, @see ready_proxy. Two threads on one stripe share its
    /// counts.
    static constexpr std::size_t FUTURE_STRIPES = 64;
    /**
     * A client keeps this many such futures at most. A future takes 464
     * bytes, and a proxy which has one takes 528 bytes for the slots of the
     * stripes: 1 KB for a proxy that one thread asks for, 30 KB for one that
     * 64 threads or more ask for, and 4.1 MB for a client at most (4,096
     * proxies with one future each). Measured with glibc on x86-64.
     */
    static constexpr std::size_t MAX_CACHED_FUTURES = 4096;

    explicit ProxyManager(ClientContext& context);

    /**
     * @tparam T what the caller gets
     * @tparam Created the class of a proxy which is created: T or a subclass
     * of it. All calls for one name have to ask for the same T.
     */
    template<typename T, typename Created = T>
    boost::shared_future<std::shared_ptr<T>> get_or_create_proxy(
      const std::string& service,
      const std::string& id)
    {
        auto ready = ready_proxy_future<T>(service, id);
        if (ready.valid()) {
            return ready;
        }

        DefaultObjectNamespace ns(service, id);

        std::lock_guard<std::recursive_mutex> guard(lock_);
        auto it = proxies_.find(ns);
        if (it != proxies_.end()) {
            auto proxy_future = it->second;
            // Another thread may have put it since this one looked: a second
            // entry would work as well, at the price of its futures
            if (proxy_future.has_value() && !ready_proxies_.contains_key(ns)) {
                ready_proxies_.put(ns,
                                   std::make_shared<ready_proxy>(
                                     proxy_future.get(), cached_futures_));
            }
            return convert_to_concrete_proxy_future<T>(proxy_future);
        }

        auto concrete_proxy =
          std::shared_ptr<Created>(new Created(id, &client_));
        auto client_proxy =
          std::static_pointer_cast<ClientProxy>(concrete_proxy);
        auto proxy_future =
          initialize(client_proxy)
            .then(boost::launch::sync,
                  [=](boost::future<void> f) {
                      try {
                          f.get();
                          return client_proxy;
                      } catch (...) {
                          std::lock_guard<std::recursive_mutex> guard(lock_);
                          proxies_.erase(ns);
                          throw;
                      }
                  })
            .share();

        proxies_.insert({ ns, proxy_future });
        return convert_to_concrete_proxy_future<T>(proxy_future);
    }

    /**
     * For an application which asks for the proxy again for each call it
     * makes: takes no lock, and counts no reference that all threads share.
     *
     * @return the future of the proxy if it was created and asked for again
     * since, not valid() otherwise
     */
    template<typename T>
    boost::shared_future<std::shared_ptr<T>> ready_proxy_future(
      const std::string& service,
      const std::string& id) const
    {
        proxy_key key{ service, id };
        util::read_section section;
        auto* found = ready_proxies_.find(key, proxy_key_hash()(key));
        if (!found) {
            return {};
        }
        auto of_thread = (*found)->template future_of_this_thread<T>(*this);
        if (of_thread.valid()) {
            return of_thread;
        }
        return spi::impl::ready_future(
                 std::static_pointer_cast<T>((*found)->proxy()),
                 user_executor())
          .share();
    }

    /**
     * Destroys the given proxy in a cluster-wide way.
     * <p>
     * Upon successful completion the proxy is unregistered in this proxy
     * manager, all local resources associated with the proxy are released and
     * a distributed object destruction operation is issued to the cluster.
     * <p>
     * If the given proxy instance is not registered in this proxy manager, the
     * proxy instance is considered stale. In this case, this stale instance is
     * a subject to a local-only destruction and its registered counterpart, if
     * there is any, is a subject to a cluster-wide destruction.
     *
     * @param proxy the proxy to destroy.
     */
    boost::future<void> destroy_proxy(ClientProxy& proxy);

    void init();

    /**
     * Shuts the proxies down. It does not wait for the ones that are being
     * created: a member that does not answer could keep it waiting for ever.
     */
    void destroy();

    /**
     * Waits for the proxies that are being created. The connections have to be
     * closed, which makes the calls of the creations end, and the user executor
     * has to run. The proxies stay alive until release_proxies: the calls in
     * flight fail later in the shutdown of the client, and what runs then may
     * use the proxy of the call, which the application need not have kept.
     */
    void clear();

    /// Called when no thread is left that could run what follows a call
    void release_proxies();

    /// @return the number of futures which the client keeps for the threads
    /// that ask for a proxy again, @see MAX_CACHED_FUTURES
    std::size_t cached_future_count() const
    {
        return cached_futures_->load(std::memory_order_relaxed);
    }

private:
    boost::future<void> initialize(
      const std::shared_ptr<ClientProxy>& client_proxy);

    template<typename T>
    boost::shared_future<std::shared_ptr<T>> convert_to_concrete_proxy_future(
      boost::shared_future<std::shared_ptr<ClientProxy>> proxy_future)
    {
        return spi::impl::on_user_executor(
                 proxy_future.then(
                   boost::launch::sync,
                   [](boost::shared_future<std::shared_ptr<ClientProxy>> f) {
                       return std::static_pointer_cast<T>(f.get());
                   }),
                 user_executor())
          .share();
    }

    std::shared_ptr<util::hz_thread_pool> user_executor() const;

    /// What a lookup in ready_proxies_ is for
    struct proxy_key
    {
        const std::string& service;
        const std::string& name;
    };

    struct HAZELCAST_API proxy_key_hash
    {
        size_t operator()(const proxy_key& key) const;
        size_t operator()(const DefaultObjectNamespace& key) const;
    };

    class stored_proxy_key : public util::plain_key<DefaultObjectNamespace>
    {
    public:
        using plain_key::equals;
        using plain_key::plain_key;

        bool equals(const proxy_key& key) const
        {
            return get().get_object_name() == key.name &&
                   get().get_service_name() == key.service;
        }
    };

    /**
     * A proxy of ready_proxies_ with the futures of it that are given out
     * again and again. With one future for all, or with a new one for each
     * call, every thread which asks for the proxy would count its references
     * on the same two counts, the one of the future or the one of the proxy,
     * and the cores would pass that cache line around. So the threads are
     * spread over stripes, and a stripe gets a future of its own when it asks
     * first. The value of that future counts its references on a holder of
     * the proxy which belongs to the stripe, not on the proxy.
     *
     * A client keeps MAX_CACHED_FUTURES of them at most; the calls beyond that
     * get a new future each. The futures are freed with the entry of the
     * proxy: when the proxy is destroyed, unless a thread reads at that
     * moment (then with the next proxy that is destroyed), and when the client
     * shuts down.
     */
    class HAZELCAST_API ready_proxy
    {
    public:
        /// @param cached_futures the number of them which the client keeps
        ready_proxy(std::shared_ptr<ClientProxy> proxy,
                    std::shared_ptr<std::atomic<std::size_t>> cached_futures);
        ~ready_proxy();

        ready_proxy(const ready_proxy&) = delete;
        ready_proxy& operator=(const ready_proxy&) = delete;

        const std::shared_ptr<ClientProxy>& proxy() const { return proxy_; }

        /**
         * @return the future of the stripe of this thread. It is not valid()
         * if the stripe has none and gets none, or if its future is one for
         * another type than T.
         */
        template<typename T>
        boost::shared_future<std::shared_ptr<T>> future_of_this_thread(
          const ProxyManager& manager)
        {
            auto* slot = slot_of_this_thread();
            auto* cached =
              slot ? slot->load(std::memory_order_acquire) : nullptr;
            if (!cached) {
                cached = add_future<T>(manager);
            }
            if (!cached || cached->type != typeid(T)) {
                return {};
            }
            return static_cast<const typed_future<T>*>(cached)->future;
        }

    private:
        struct cached_future
        {
            explicit cached_future(const std::type_info& t)
              : type(t)
            {
            }

            virtual ~cached_future() = default;

            /// The T of the typed_future that this is
            const std::type_info& type;
        };

        template<typename T>
        struct typed_future final : cached_future
        {
            explicit typed_future(boost::shared_future<std::shared_ptr<T>> f)
              : cached_future(typeid(T))
              , future(std::move(f))
            {
            }

            const boost::shared_future<std::shared_ptr<T>> future;
        };

        using slot_type = std::atomic<cached_future*>;

        /// @return null if there are no slots yet
        slot_type* slot_of_this_thread() const;

        /// @return the future which is in the slot of this thread now, null
        /// if the client keeps enough of them already
        cached_future* put(std::unique_ptr<cached_future> added);

        /// Reads the number only: when the client keeps enough of them, a
        /// call writes to nothing which all threads share
        bool has_room() const;

        /// @return false if the client keeps enough of them already
        bool reserve_future();

        template<typename T>
        cached_future* add_future(const ProxyManager& manager)
        {
            if (!has_room()) {
                return nullptr;
            }
            auto holder =
              std::make_shared<std::shared_ptr<ClientProxy>>(proxy_);
            std::shared_ptr<T> of_stripe(holder, static_cast<T*>(proxy_.get()));
            return put(std::unique_ptr<cached_future>(new typed_future<T>(
              spi::impl::ready_future(std::move(of_stripe),
                                      manager.user_executor())
                .share())));
        }

        const std::shared_ptr<ClientProxy> proxy_;
        /// The slots of the stripes, allocated with the first future
        std::atomic<slot_type*> slots_{ nullptr };
        const std::shared_ptr<std::atomic<std::size_t>> cached_futures_;
    };

    /// The proxies of proxies_ which were asked for again after they were
    /// created, to be found without a lock. Changed only with lock_ held.
    util::sharded_map<DefaultObjectNamespace,
                      ready_proxy,
                      proxy_key_hash,
                      stored_proxy_key,
                      0>
      ready_proxies_;
    proxy_map proxies_;
    std::recursive_mutex lock_;
    ClientContext& client_;
    /// Shut down, but not released yet
    proxy_map shut_down_proxies_;
    /// @see ready_proxy
    const std::shared_ptr<std::atomic<std::size_t>> cached_futures_;
};
} // namespace spi
} // namespace client
} // namespace hazelcast
