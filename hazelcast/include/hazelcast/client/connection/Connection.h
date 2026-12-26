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
#include <iosfwd>
#include <stdint.h>
#include <atomic>
#include <boost/asio.hpp>
#include <boost/unordered/concurrent_flat_map.hpp>

#include "hazelcast/client/spi/impl/response_delivery.h"
#include "hazelcast/client/internal/socket/write_threads.h"
#include "hazelcast/client/socket.h"
#include "hazelcast/client/connection/ReadHandler.h"
#include "hazelcast/util/SynchronizedMap.h"
#include "hazelcast/util/Closeable.h"
#include "hazelcast/client/protocol/ClientMessageBuilder.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/spi/impl/ClientInvocation.h"
#include "hazelcast/client/spi/impl/ClientResponseHandler.h"
#include "hazelcast/client/spi/impl/listener/arrived_event.h"
#include "hazelcast/logger.h"

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(push)
#pragma warning(disable : 4003) // for  not enough actual parameters for macro
                                // 'min' in asio wait_traits
#endif

namespace hazelcast {
namespace client {
namespace exception {
class iexception;
}
namespace spi {
class ClientContext;
}

namespace test {
class map_response_processing_test;
}
namespace internal {
namespace socket {
class SocketFactory;
}
} // namespace internal

class address;

class socket_interceptor;

namespace connection {
class ClientConnectionManagerImpl;

class HAZELCAST_API Connection
  : public util::Closeable
  , public std::enable_shared_from_this<Connection>
{
public:
    Connection(const address& address,
               spi::ClientContext& client_context,
               int32_t connection_id,
               internal::socket::SocketFactory& socket_factory,
               ClientConnectionManagerImpl& client_connection_manager,
               spi::impl::ClientResponseHandler& response_handler,
               std::chrono::milliseconds& connect_timeout_in_millis,
               boost::asio::io_context& io,
               internal::socket::write_threads& writers,
               boost::asio::ip::tcp::resolver& resolver);

    ~Connection() override;

    void connect();

    void close();

    void close(const std::string& reason) override;

    void close(const std::string& reason, std::exception_ptr cause);

    /**
     * Queues the request of the invocation for writing. Takes the pointers
     * which the caller already holds, so that a call does not count a
     * reference on the connection, which every calling thread shares.
     */
    static void write(
      const std::shared_ptr<Connection>& connection,
      const std::shared_ptr<spi::impl::ClientInvocation>& client_invocation,
      std::shared_ptr<protocol::ClientMessage> message);

    /**
     * Hands requests to the socket.
     * @param newest linked through next up to the oldest one
     * @param now when they are written, for the concurrency_detection
     */
    static void write(const std::shared_ptr<Connection>& connection,
                      internal::socket::OutboundEntry* newest,
                      internal::socket::OutboundEntry* oldest,
                      int64_t now,
                      bool one_of_many);

    const boost::optional<address>& get_remote_address() const;

    void set_remote_address(boost::optional<address> endpoint);

    boost::uuids::uuid get_remote_uuid() const;

    void set_remote_uuid(boost::uuids::uuid remote_uuid);

    void handle_client_message(
      const std::shared_ptr<protocol::ClientMessage>& message);

    /// Called by the IO thread before it handles the messages of one read
    void start_read();

    /// Called by the IO thread after it handled the messages of one read
    void end_read(std::chrono::steady_clock::time_point now);

    int get_connection_id() const;

    bool is_alive() const;

    std::chrono::steady_clock::time_point last_read_time() const;

    const std::string& get_close_reason() const;

    bool operator==(const Connection& rhs) const;

    bool operator!=(const Connection& rhs) const;

    bool operator<(const Connection& rhs) const;

    const std::string& get_connected_server_version_string() const;

    void set_connected_server_version(const std::string& connected_server);

    boost::optional<address> get_local_socket_address() const;

    std::chrono::system_clock::time_point get_start_time() const;

    socket& get_socket();

    void last_write_time(std::chrono::steady_clock::time_point tp);

    std::chrono::steady_clock::time_point last_write_time() const;

    spi::impl::ClientResponseHandler& get_response_handler() const;

    void add_event_handler(
      int64_t correlation_id,
      std::shared_ptr<spi::EventHandler<protocol::ClientMessage>> handler);

    std::shared_ptr<spi::EventHandler<protocol::ClientMessage>>
    get_event_handler(int64_t correlation_id) const;

    void remove_event_handler(int64_t correlation_id);

    friend std::ostream HAZELCAST_API& operator<<(std::ostream& os,
                                                  const Connection& connection);

    ReadHandler read_handler;

private:
    friend class ::hazelcast::client::test::map_response_processing_test;

    void log_close();

    void inner_close();

    std::chrono::system_clock::time_point start_time_;
    std::atomic<std::chrono::milliseconds> closed_time_duration_;
    spi::ClientContext& client_context_;
    std::unique_ptr<socket> socket_;
    int32_t connection_id_;
    std::string close_reason_;
    std::exception_ptr close_cause_;
    std::string connected_server_version_string_;
    // TODO: check if they need to be atomic
    boost::optional<address> remote_address_;
    boost::uuids::uuid remote_uuid_;
    logger& logger_;
    std::atomic_bool alive_;
    std::atomic<std::chrono::steady_clock::duration> last_write_time_;
    spi::impl::ClientResponseHandler& response_handler_;
    // Only the IO thread of the connection uses these: the responses of
    // one read go to the response threads together, and the events to the event
    // threads.
    bool offload_responses_ = false;
    spi::impl::response_delivery response_delivery_;
    std::size_t responses_of_read_ = 0;
    // Whether the response threads may get responses now
    bool may_offload_responses_ = false;
    std::vector<std::shared_ptr<protocol::ClientMessage>> offloaded_responses_;
    std::vector<spi::impl::listener::arrived_event> events_;
    boost::concurrent_flat_map<
      int64_t,
      std::shared_ptr<spi::EventHandler<protocol::ClientMessage>>>
      event_handler_map_;
};
} // namespace connection
} // namespace client
} // namespace hazelcast

namespace std {
template<>
struct hash<std::shared_ptr<hazelcast::client::connection::Connection>>
{
    std::size_t operator()(
      const std::shared_ptr<hazelcast::client::connection::Connection>& conn)
      const noexcept;
};
} // namespace std

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(pop)
#endif
