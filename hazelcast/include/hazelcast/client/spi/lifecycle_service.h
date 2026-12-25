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
#include <random>
#include <unordered_map>
#include <mutex>
#include <unordered_set>
#include <atomic>
#include <boost/thread/latch.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/random_generator.hpp>
#include <boost/container_hash/hash.hpp>

#include "hazelcast/util/export.h"
#include "hazelcast/client/lifecycle_listener.h"

namespace hazelcast {
namespace client {
class lifecycle_event;

class client_config;

class hazelcast_client;

class cluster;

namespace spi {

class ClientContext;

class HAZELCAST_API lifecycle_service
{
public:
    lifecycle_service(
      ClientContext& client_context,
      const std::vector<lifecycle_listener>& lifecycle_listeners);

    virtual ~lifecycle_service();

    bool start();

    void fire_lifecycle_event(const lifecycle_event& lifecycle_event);

    void shutdown();

    boost::uuids::uuid add_listener(lifecycle_listener&& lifecycle_listener);

    bool remove_listener(const boost::uuids::uuid& registration_id);

    bool is_running();

private:
    ClientContext& client_context_;
    class listener_thread;
    std::unique_ptr<listener_thread> listener_thread_;
    std::mutex uuid_generator_lock_;
    std::atomic<bool> active_{ false };
    boost::latch shutdown_completed_latch_;
    std::mt19937 random_generator_{ std::random_device{}() };
    boost::uuids::basic_random_generator<std::mt19937> uuid_generator_{
        random_generator_
    };

    void wait_for_initial_membership_event() const;

    /**
     * If the calling thread is the one that calls the lifecycle listeners.
     */
    bool calls_listeners_in_this_thread() const;

    friend class client::hazelcast_client;
};
} // namespace spi
} // namespace client
} // namespace hazelcast
