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
#include <chrono>
#include <memory>

#include "hazelcast/client/spi/impl/invocation_registry.h"

#include "hazelcast/util/concurrency_detection.h"
#include "hazelcast/util/export.h"

namespace hazelcast {
class logger;

namespace client {
namespace spi {
class ClientContext;
namespace impl {
class ClientResponseHandler;
class HAZELCAST_API ClientInvocationServiceImpl
{
public:
    explicit ClientInvocationServiceImpl(ClientContext& client);

    void start();

    void start_response_handler();

    void shutdown();

    bool invoke_on_partition_owner(
      const std::shared_ptr<ClientInvocation>& invocation,
      int partition_id);

    bool invoke(std::shared_ptr<ClientInvocation> invocation);

    bool invoke_on_target(const std::shared_ptr<ClientInvocation>& invocation,
                          boost::uuids::uuid uuid);

    bool invoke_on_connection(
      const std::shared_ptr<ClientInvocation>& invocation,
      const std::shared_ptr<connection::Connection>& connection);

    void check_invocation_allowed();

    void check_urgent_invocation_allowed(const ClientInvocation&);

    bool is_smart_routing() const;

    std::chrono::milliseconds get_invocation_timeout() const;

    std::chrono::milliseconds get_invocation_retry_pause() const;

    bool is_redo_operation();

    const std::chrono::milliseconds& get_backup_timeout() const;

    bool fail_on_indeterminate_state() const;

    void add_backup_listener();

    void register_invocation(
      int64_t correlation_id,
      const std::shared_ptr<ClientInvocation>& invocation);

    bool deregister_invocation(int64_t correlation_id);

    std::shared_ptr<ClientInvocation> get_invocation(int64_t correlation_id);

    spi::ClientContext& get_client_context();

    ClientResponseHandler& get_response_handler();

    util::concurrency_detection& get_concurrency_detection();

    /// @return whether a thread that is alone may write its request itself
    bool is_write_through() const { return write_through_; }

    void notify_connection_closed(
      const std::shared_ptr<connection::Connection>& connection,
      const std::string& reason);

    void check_backup_timeouts(std::chrono::milliseconds backup_timeout);

    bool running_in_this_thread() const;

private:
    static constexpr const char* CLEAN_RESOURCES_MILLIS =
      "hazelcast.client.internal.clean.resources.millis";
    static constexpr const char* CLEAN_RESOURCES_MILLIS_DEFAULT = "100";
    static const client_property clean_resources_millis_property_;

    class BackupListenerMessageCodec : public ListenerMessageCodec
    {
    public:
        protocol::ClientMessage encode_add_request(
          bool local_only) const override;

        protocol::ClientMessage encode_remove_request(
          boost::uuids::uuid real_registration_id) const override;
    };

    class noop_backup_event_handler
      : public protocol::codec::client_localbackuplistener_handler
    {
    public:
        explicit noop_backup_event_handler(logger& l);
        void handle_backup(int64_t source_invocation_correlation_id) override;
    };

    ClientContext& client_;
    logger& logger_;
    std::atomic<bool> is_shutdown_{ false };
    /// Of the check for a user executor whose threads are all busy
    std::shared_ptr<boost::asio::steady_timer> busy_check_timer_;
    std::chrono::milliseconds invocation_timeout_;
    std::chrono::milliseconds invocation_retry_pause_;
    bool smart_routing_;
    bool backup_acks_enabled_;
    bool fail_on_indeterminate_operation_state_;
    std::chrono::milliseconds backup_timeout_;
    invocation_registry<ClientInvocation> invocations_;
    const bool write_through_;
    util::concurrency_detection concurrency_detection_;
    std::unique_ptr<ClientResponseHandler> response_handler_;

    static void write_to_connection(
      const std::shared_ptr<connection::Connection>& connection,
      const std::shared_ptr<ClientInvocation>& client_invocation,
      std::shared_ptr<protocol::ClientMessage> message);

    bool send(const std::shared_ptr<impl::ClientInvocation>& invocation,
              const std::shared_ptr<connection::Connection>& connection);
};
} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
