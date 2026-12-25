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
#include <future>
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

    explicit ProxyManager(ClientContext& context);

    template<typename T>
    boost::shared_future<std::shared_ptr<T>> get_or_create_proxy(
      const std::string& service,
      const std::string& id)
    {
        // Applications ask for the proxy again for each call they make
        if (auto existing = find_ready<T>(service, id)) {
            return spi::impl::ready_future(std::move(existing), user_executor())
              .share();
        }

        DefaultObjectNamespace ns(service, id);

        std::lock_guard<std::recursive_mutex> guard(lock_);
        auto it = proxies_.find(ns);
        if (it != proxies_.end()) {
            auto proxy_future = it->second;
            if (proxy_future.has_value()) {
                ready_proxies_.put(ns, proxy_future.get());
            }
            return convert_to_concrete_proxy_future<T>(proxy_future);
        }

        auto concrete_proxy = std::shared_ptr<T>(new T(id, &client_));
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

    struct proxy_key_hash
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

    template<typename T>
    std::shared_ptr<T> find_ready(const std::string& service,
                                  const std::string& id) const
    {
        proxy_key key{ service, id };
        util::read_section section;
        auto* found = ready_proxies_.find(key, proxy_key_hash()(key));
        return found ? std::static_pointer_cast<T>(*found) : nullptr;
    }

    /// The proxies of proxies_ which were asked for again after they were
    /// created, to be found without a lock. Changed only with lock_ held.
    util::sharded_map<DefaultObjectNamespace,
                      ClientProxy,
                      proxy_key_hash,
                      stored_proxy_key,
                      0>
      ready_proxies_;
    proxy_map proxies_;
    std::recursive_mutex lock_;
    ClientContext& client_;
    /// Shut down, but not released yet
    proxy_map shut_down_proxies_;
};
} // namespace spi
} // namespace client
} // namespace hazelcast
