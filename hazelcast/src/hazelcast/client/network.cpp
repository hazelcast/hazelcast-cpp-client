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

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <unordered_set>

#include "hazelcast/client/execution_callback.h"
#include "hazelcast/client/lifecycle_event.h"
#include "hazelcast/client/connection/AddressProvider.h"
#include "hazelcast/client/spi/impl/invocation_result.h"
#include "hazelcast/client/spi/impl/ClientInvocation.h"
#include "hazelcast/client/spi/impl/ClientResponseHandler.h"
#include "hazelcast/client/internal/socket/BaseSocket.h"
#include "hazelcast/util/Util.h"
#include "hazelcast/client/protocol/AuthenticationStatus.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/connection/ClientConnectionManagerImpl.h"
#include "hazelcast/client/connection/ConnectionListener.h"
#include "hazelcast/client/connection/Connection.h"
#include "hazelcast/client/connection/write_group.h"
#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/client/spi/impl/ClientExecutionServiceImpl.h"
#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/client/protocol/UsernamePasswordCredentials.h"
#include "hazelcast/client/protocol/codec/codecs.h"
#include "hazelcast/client/client_config.h"
#include "hazelcast/client/socket_interceptor.h"
#include "hazelcast/client/config/client_network_config.h"
#include "hazelcast/client/client_properties.h"
#include "hazelcast/client/connection/HeartbeatManager.h"
#include "hazelcast/client/impl/hazelcast_client_instance_impl.h"
#include "hazelcast/client/spi/impl/listener/listener_service_impl.h"
#include "hazelcast/client/spi/impl/ClientPartitionServiceImpl.h"
#include "hazelcast/client/spi/impl/ClientInvocationServiceImpl.h"
#include "hazelcast/client/internal/socket/TcpSocket.h"
#include "hazelcast/client/internal/socket/SSLSocket.h"
#include "hazelcast/client/config/ssl_config.h"
#include "hazelcast/util/IOUtil.h"
#include "hazelcast/client/internal/socket/SocketFactory.h"
#include "hazelcast/client/connection/wait_strategy.h"

namespace hazelcast {
namespace client {
namespace connection {
constexpr size_t ClientConnectionManagerImpl::EXECUTOR_CORE_POOL_SIZE;
const endpoint_qualifier ClientConnectionManagerImpl::PUBLIC_ENDPOINT_QUALIFIER{
    CLIENT,
    "public"
};

constexpr int ClientConnectionManagerImpl::SQL_CONNECTION_RANDOM_ATTEMPTS;

ClientConnectionManagerImpl::ClientConnectionManagerImpl(
  spi::ClientContext& client,
  std::unique_ptr<AddressProvider> address_provider)
  : alive_(false)
  , logger_(client.get_logger())
  , connection_timeout_millis_((std::chrono::milliseconds::max)())
  , client_(client)
  , socket_interceptor_(client.get_client_config().get_socket_interceptor())
  , address_provider_(std::move(address_provider))
  , connection_id_gen_(0)
  , heartbeat_(client, *this)
  , async_start_(client.get_client_config()
                   .get_connection_strategy_config()
                   .is_async_start())
  , reconnect_mode_(client.get_client_config()
                      .get_connection_strategy_config()
                      .get_reconnect_mode())
  , smart_routing_enabled_(
      client.get_client_config().get_network_config().is_smart_routing())
  , client_uuid_(client.random_uuid())
  , authentication_timeout_(
      boost::chrono::milliseconds(heartbeat_.get_heartbeat_timeout().count()))
  , load_balancer_(client.get_client_config().get_load_balancer())
  , wait_strategy_(client.get_client_config()
                     .get_connection_strategy_config()
                     .get_retry_config(),
                   logger_)
  , cluster_id_(boost::uuids::nil_uuid())
  , client_state_(client_state::INITIAL)
  , connect_to_cluster_task_submitted_(false)
  , established_initial_cluster_connection(false)
  , use_public_address_(
      address_provider_->is_default_provider() &&
      client.get_client_config().get_network_config().use_public_address())
{
    config::client_network_config& networkConfig =
      client.get_client_config().get_network_config();
    auto connTimeout = networkConfig.get_connection_timeout();
    if (connTimeout.count() > 0) {
        connection_timeout_millis_ = std::chrono::milliseconds(connTimeout);
    }

    client_properties& clientProperties = client.get_client_properties();
    shuffle_member_list_ =
      clientProperties.get_boolean(clientProperties.get_shuffle_member_list());
}

bool
ClientConnectionManagerImpl::start()
{
    bool expected = false;
    if (!alive_.compare_exchange_strong(expected, true)) {
        return false;
    }

    auto& props = client_.get_client_properties();
    int configured_io_thread_count =
      props.get_integer(props.get_io_thread_count());
    int core_count = util::get_available_core_count();
    int io_thread_count = find_thread_count(
      configured_io_thread_count, smart_routing_enabled_, core_count);
    HZ_LOG(logger_,
           info,
           (boost::format("%1% IO thread(s) to read, and up to as many to "
                          "write. %2% is %3%, the client may use %4% CPU "
                          "core(s), smart routing is %5%.") %
            io_thread_count % props.get_io_thread_count().get_name() %
            configured_io_thread_count % core_count %
            (smart_routing_enabled_ ? "on" : "off"))
             .str());

    socket_factory_.reset(new internal::socket::SocketFactory(client_));

    if (!socket_factory_->start()) {
        return false;
    }

    socket_interceptor_ = client_.get_client_config().get_socket_interceptor();

    // The second half of the contexts runs the writes, as the output threads of
    // the Java client do: a busy connection reads on one thread and writes on
    // another.
    for (int i = 0; i < 2 * io_thread_count; ++i) {
        auto ctx =
          std::unique_ptr<boost::asio::io_context>(new boost::asio::io_context);
        io_guards_.push_back(std::unique_ptr<boost::asio::executor_work_guard<
                               boost::asio::io_context::executor_type>>(
          new boost::asio::executor_work_guard<
            boost::asio::io_context::executor_type>(
            boost::asio::make_work_guard(*ctx))));
        if (i < io_thread_count) {
            io_resolvers_.push_back(
              std::unique_ptr<boost::asio::ip::tcp::resolver>(
                new boost::asio::ip::tcp::resolver(ctx->get_executor())));
        }
        auto raw_ctx = ctx.get();
        io_contexts_.push_back(std::move(ctx));
        io_threads_.emplace_back([raw_ctx, this]() {
            try {
                raw_ctx->run();
            } catch (const std::exception& e) {
                HZ_LOG(
                  logger_,
                  severe,
                  boost::str(
                    boost::format("IO thread terminated with exception: %1%") %
                    e.what()));
            } catch (...) {
                HZ_LOG(logger_,
                       severe,
                       "IO thread terminated with unknown exception");
            }
        });
    }

    std::vector<boost::asio::io_context*> write_contexts;
    for (int i = io_thread_count; i < 2 * io_thread_count; ++i) {
        write_contexts.push_back(io_contexts_[i].get());
    }
    using internal::socket::write_threads;
    std::size_t connections_per_thread = write_threads::CONNECTIONS_PER_THREAD;
#ifdef HZ_BUILD_WITH_SSL
    if (client_.get_client_config()
          .get_network_config()
          .get_ssl_config()
          .is_enabled()) {
        connections_per_thread = write_threads::CONNECTIONS_PER_THREAD_WITH_TLS;
    }
#endif // HZ_BUILD_WITH_SSL
    write_threads_.reset(
      new write_threads(std::move(write_contexts), connections_per_thread));

    executor_.reset(
      new hazelcast::util::hz_thread_pool(EXECUTOR_CORE_POOL_SIZE));
    connect_to_members_timer_ =
      boost::asio::steady_timer(executor_->get_executor());

    heartbeat_.start();

    connect_to_cluster();
    if (smart_routing_enabled_) {
        schedule_connect_to_all_members();
    }

    load_balancer_.init_(client_.get_cluster());

    return true;
}

void
ClientConnectionManagerImpl::schedule_connect_to_all_members()
{
    std::lock_guard<std::mutex> guard(connect_to_members_timer_mutex_);
    if (!client_.get_lifecycle_service().is_running()) {
        return;
    }

    connect_to_members_timer_->expires_after(boost::asio::chrono::seconds(1));
    connect_to_members_timer_->async_wait([=](boost::system::error_code ec) {
        if (ec == boost::asio::error::operation_aborted) {
            return;
        }
        connect_to_all_members();

        schedule_connect_to_all_members();
    });
}

void
ClientConnectionManagerImpl::shutdown()
{
    bool expected = true;
    if (!alive_.compare_exchange_strong(expected, false)) {
        return;
    }

    if (connect_to_members_timer_) {
        std::lock_guard<std::mutex> guard(connect_to_members_timer_mutex_);
        connect_to_members_timer_->cancel();
    }

    heartbeat_.shutdown();

    // close connections
    for (auto& connection : active_connections_.values()) {
        // prevent any exceptions
        util::IOUtil::close_resource(connection.get(),
                                     "Hazelcast client is shutting down");
    }

    spi::impl::ClientExecutionServiceImpl::shutdown_thread_pool(
      executor_.get());

    // release the guards so that the io threads can stop gracefully
    for (auto& guard : io_guards_) {
        guard.reset();
    }
    for (auto& thread : io_threads_) {
        if (thread.joinable()) {
            thread.join();
        }
    }

    // Release internal bookkeeping references to connections and listeners.
    // io_resolvers_ and io_contexts_ are intentionally NOT cleared here:
    // user code (e.g. transaction_context) may still hold
    // shared_ptr<Connection> objects whose socket/backup_timer destructors
    // reference these io_contexts. Leaving the io_contexts alive until
    // ~ClientConnectionManagerImpl() ensures they outlive any such lingering
    // Connection references.
    connection_listeners_.clear();
    active_connections_.clear();
    active_connection_ids_.clear();
    io_guards_.clear();
}

std::shared_ptr<Connection>
ClientConnectionManagerImpl::get_or_connect(const member& m)
{
    const auto& uuid = m.get_uuid();
    auto connection = active_connections_.get(uuid);
    if (connection) {
        return connection;
    }

    address addr = translate(m);
    return connect(addr);
}

std::vector<std::shared_ptr<Connection>>
ClientConnectionManagerImpl::get_active_connections()
{
    return active_connections_.values();
}

std::shared_ptr<Connection>
ClientConnectionManagerImpl::get_connection(boost::uuids::uuid uuid)
{
    return active_connections_.get(uuid);
}

ClientConnectionManagerImpl::auth_response
ClientConnectionManagerImpl::authenticate_on_cluster(
  std::shared_ptr<Connection>& connection)
{
    auto request =
      encode_authentication_request(client_.get_serialization_service());
    auto clientInvocation =
      spi::impl::ClientInvocation::create(client_, request, "", connection);
    auto f = clientInvocation->invoke_urgent();

    struct auth_response result;
    try {
        if (f.wait_for(authentication_timeout_) !=
            boost::future_status::ready) {
            BOOST_THROW_EXCEPTION(exception::timeout(
              "ClientConnectionManagerImpl::authenticate",
              (boost::format("Authentication response is "
                             "not received for %1% msecs for %2%") %
               authentication_timeout_.count() % *clientInvocation)
                .str()));
        }
        auto response = f.get();
        auto* initial_frame =
          reinterpret_cast<protocol::ClientMessage::frame_header_type*>(
            response.rd_ptr(protocol::ClientMessage::RESPONSE_HEADER_LEN));
        result = { response.get<byte>(),
                   response.get<boost::uuids::uuid>(),
                   response.get<byte>(),
                   response.get<int32_t>(),
                   response.get<boost::uuids::uuid>() };
        // skip first frame
        response.rd_ptr(static_cast<int32_t>(initial_frame->frame_len) -
                        protocol::ClientMessage::RESPONSE_HEADER_LEN -
                        2 * protocol::ClientMessage::UINT8_SIZE -
                        2 * (util::Bits::UUID_SIZE_IN_BYTES +
                             protocol::ClientMessage::UINT8_SIZE) -
                        protocol::ClientMessage::INT32_SIZE);

        result.server_address = response.get_nullable<address>();
        result.server_version = response.get<std::string>();
    } catch (exception::iexception&) {
        connection->close("Failed to authenticate connection",
                          std::current_exception());
        throw;
    }

    auto authentication_status = (protocol::authentication_status)result.status;
    switch (authentication_status) {
        case protocol::AUTHENTICATED: {
            return result;
        }
        case protocol::CREDENTIALS_FAILED: {
            auto e = std::make_exception_ptr(exception::authentication(
              "ClientConnectionManagerImpl::authenticate_on_cluster",
              "Authentication failed. The configured cluster name on the "
              "client (see client_config::set_cluster_name()) does not match "
              "the one configured in the cluster or the credentials set in the "
              "Client security config could not be authenticated"));
            connection->close("Failed to authenticate connection", e);
            std::rethrow_exception(e);
        }
        case protocol::NOT_ALLOWED_IN_CLUSTER: {
            auto e = std::make_exception_ptr(exception::authentication(
              "ClientConnectionManagerImpl::authenticate_on_cluster",
              "Client is not allowed in the cluster"));
            connection->close("Failed to authenticate connection", e);
            std::rethrow_exception(e);
        }
        default: {
            auto e = std::make_exception_ptr(exception::authentication(
              "ClientConnectionManagerImpl::authenticate_on_cluster",
              (boost::format(
                 "Authentication status code not supported. status: %1%") %
               authentication_status)
                .str()));
            connection->close("Failed to authenticate connection", e);
            std::rethrow_exception(e);
        }
    }
}

std::ostream&
operator<<(std::ostream& os, ClientConnectionManagerImpl::client_state state)
{
    using client_state = ClientConnectionManagerImpl::client_state;

    switch (state) {
        case client_state::INITIAL:
            return os << "INITIAL";
        case client_state::CONNECTED_TO_CLUSTER:
            return os << "CONNECTED_TO_CLUSTER";
        case client_state::INITIALIZED_ON_CLUSTER:
            return os << "INITIALIZED_ON_CLUSTER";
        case client_state::DISCONNECTED_FROM_CLUSTER:
            return os << "DISCONNECTED_FROM_CLUSTER";
    }

    return os;
}

protocol::ClientMessage
ClientConnectionManagerImpl::encode_authentication_request(
  serialization::pimpl::SerializationService& ss)
{
    byte serializationVersion = ss.get_version();
    client_config& clientConfig = client_.get_client_config();
    auto cluster_name = clientConfig.get_cluster_name();

    auto credential = clientConfig.get_credentials();
    if (!credential) {
        return protocol::codec::client_authentication_encode(
          cluster_name,
          nullptr,
          nullptr,
          client_uuid_,
          protocol::ClientTypes::CPP,
          serializationVersion,
          HAZELCAST_VERSION,
          client_.get_name(),
          labels_,
          ALL_MEMBERS_ROUTING, // default routing to ALL_MEMBERS
          false);
    }

    switch (credential->type()) {
        case security::credentials::credential_type::username_password: {
            auto cr =
              std::static_pointer_cast<security::username_password_credentials>(
                credential);
            return protocol::codec::client_authentication_encode(
              cluster_name,
              &cr->name(),
              &cr->password(),
              client_uuid_,
              protocol::ClientTypes::CPP,
              serializationVersion,
              HAZELCAST_VERSION,
              client_.get_name(),
              labels_,
              ALL_MEMBERS_ROUTING, // default routing to ALL_MEMBERS,
              false);
        }
        case security::credentials::credential_type::token: {
            auto cr =
              std::static_pointer_cast<security::token_credentials>(credential);
            return protocol::codec::client_authenticationcustom_encode(
              cluster_name,
              cr->token(),
              client_uuid_,
              protocol::ClientTypes::CPP,
              serializationVersion,
              HAZELCAST_VERSION,
              client_.get_name(),
              labels_,
              ALL_MEMBERS_ROUTING, // default routing to ALL_MEMBERS
              false);
        }
    }
    assert(0);
    return protocol::ClientMessage();
}

void
ClientConnectionManagerImpl::fire_connection_added_event(
  const std::shared_ptr<Connection>& connection)
{
    for (const std::shared_ptr<ConnectionListener>& connectionListener :
         connection_listeners_.to_array()) {
        connectionListener->connection_added(connection);
    }
}

void
ClientConnectionManagerImpl::fire_connection_removed_event(
  const std::shared_ptr<Connection>& connection)
{
    for (const auto& listener : connection_listeners_.to_array()) {
        listener->connection_removed(connection);
    }
}

void
ClientConnectionManagerImpl::shutdown_with_external_thread(
  logger::level level,
  const std::string& reason)
{
    if (!client_.get_lifecycle_service().is_running()) {
        // The application shuts the client down
        return;
    }

    if (logger_.enabled(level)) {
        logger_.log(level, reason);
    }

    std::weak_ptr<client::impl::hazelcast_client_instance_impl> client_impl =
      client_.get_hazelcast_client_implementation();
    std::thread([=] {
        std::shared_ptr<client::impl::hazelcast_client_instance_impl>
          clientInstance = client_impl.lock();
        if (!clientInstance ||
            !clientInstance->get_lifecycle_service().is_running()) {
            return;
        }

        try {
            clientInstance->get_lifecycle_service().shutdown();
        } catch (exception::iexception& e) {
            HZ_LOG(*clientInstance->get_logger(),
                   severe,
                   boost::str(boost::format("Exception during client shutdown "
                                            "%1%.clientShutdown-:%2%") %
                              clientInstance->get_name() % e));
        }
    }).detach();
}

void
ClientConnectionManagerImpl::submit_connect_to_cluster_task()
{
    bool expected = false;
    if (!connect_to_cluster_task_submitted_.compare_exchange_strong(expected,
                                                                    true)) {
        return;
    }

    boost::asio::post(executor_->get_executor(), [=]() {
        try {
            do_connect_to_cluster();

            std::lock_guard<std::recursive_mutex> guard(client_state_mutex_);
            connect_to_cluster_task_submitted_ = false;
            if (active_connections_.empty()) {
                HZ_LOG(
                  logger_,
                  finest,
                  boost::str(boost::format("No connection to cluster: %1%") %
                             cluster_id_));

                submit_connect_to_cluster_task();
            }

        } catch (std::exception& e) {
            shutdown_with_external_thread(
              logger::level::warning,
              boost::str(boost::format("Could not connect to any cluster, "
                                       "shutting down the client: %1%") %
                         e.what()));
        }
    });
}

void
ClientConnectionManagerImpl::connect_to_all_members()
{
    if (!client_.get_lifecycle_service().is_running() ||
        active_connections_.empty()) {
        return;
    }

    for (const auto& m :
         client_.get_client_cluster_service().get_member_list()) {

        {
            std::lock_guard<std::recursive_mutex> guard{ client_state_mutex_ };

            if (client_state_ == client_state::DISCONNECTED_FROM_CLUSTER) {
                // Best effort check to prevent this task from attempting to
                // open a new connection when the client is either switching
                // clusters or is not connected to any of the cluster members.
                // In such occasions, only `do_connect_to_cluster`
                // method should open new connections.
                return;
            }
        }

        if (client_.get_lifecycle_service().is_running() &&
            !get_connection(m.get_uuid()) &&
            connecting_members_.get_or_put_if_absent(m, nullptr).second) {
            // submit a task for this address only if there is no other pending
            // connection attempt for it
            member member_to_connect = m;
            boost::asio::post(
              executor_->get_executor(), [member_to_connect, this]() {
                  try {
                      if (!client_.get_lifecycle_service().is_running()) {
                          return;
                      }
                      if (!get_connection(member_to_connect.get_uuid())) {
                          get_or_connect(member_to_connect);
                      }
                      connecting_members_.remove(member_to_connect);
                  } catch (std::exception& e) {
                      connecting_members_.remove(member_to_connect);
                      HZ_LOG(logger_,
                             warning,
                             (boost::format("Could not connect to member %1%: "
                                            "%2%") %
                              member_to_connect % e.what())
                               .str());
                  }
              });
        }
    }
}

void
ClientConnectionManagerImpl::do_connect_to_cluster()
{
    std::unordered_set<address> tried_addresses;
    wait_strategy_.reset();

    do {
        std::unordered_set<address> tried_addresses_per_attempt;
        auto member_list =
          client_.get_client_cluster_service().get_member_list();
        if (shuffle_member_list_) {
            shuffle(member_list);
        }

        // try to connect to a member in the member list first
        for (const auto& m : member_list) {
            check_client_active();
            tried_addresses_per_attempt.insert(m.get_address());
            auto connection = try_connect(m);
            if (connection) {
                return;
            }
        }
        // try to connect to a member given via config(explicit config/discovery
        // mechanisms)
        for (const address& server_address : get_possible_member_addresses()) {
            check_client_active();
            if (!tried_addresses_per_attempt.insert(server_address).second) {
                // if we can not add it means that it is already tried to be
                // connected with the member list
                continue;
            }
            auto connection = try_connect<address>(server_address);
            if (connection) {
                return;
            }
        }
        tried_addresses.insert(tried_addresses_per_attempt.begin(),
                               tried_addresses_per_attempt.end());
        // If the address provider loads no addresses, then the above loop is
        // not entered and the lifecycle check is missing, hence we need to
        // repeat the same check at this point.
        check_client_active();
    } while (wait_strategy_.sleep());

    std::ostringstream out;
    out << "Unable to connect to any address! The following addresses were "
           "tried: { ";
    for (const auto& address : tried_addresses) {
        out << address << " , ";
    }
    out << "}";
    BOOST_THROW_EXCEPTION(exception::illegal_state(
      "ConnectionManager::do_connect_to_cluster", out.str()));
}

std::vector<address>
ClientConnectionManagerImpl::get_possible_member_addresses()
{
    std::vector<address> addresses;
    for (auto&& member :
         client_.get_client_cluster_service().get_member_list()) {
        addresses.emplace_back(std::move(member.get_address()));
    }

    if (shuffle_member_list_) {
        shuffle(addresses);
    }

    std::vector<address> provided_addresses =
      address_provider_->load_addresses();

    if (shuffle_member_list_) {
        shuffle(provided_addresses);
    }

    addresses.insert(
      addresses.end(), provided_addresses.begin(), provided_addresses.end());

    return addresses;
}

void
ClientConnectionManagerImpl::connect_to_cluster()
{
    if (async_start_) {
        submit_connect_to_cluster_task();
    } else {
        do_connect_to_cluster();
    }
}

bool
ClientConnectionManagerImpl::is_alive()
{
    return alive_;
}

void
ClientConnectionManagerImpl::on_connection_close(
  const std::shared_ptr<Connection>& connection)
{
    auto endpoint = connection->get_remote_address();
    auto member_uuid = connection->get_remote_uuid();

    auto socket_remote_address = connection->get_socket().get_remote_endpoint();

    if (!endpoint) {
        HZ_LOG(logger_,
               finest,
               boost::str(boost::format(
                            "Destroying %1% , but it has end-point set to null "
                            "-> not removing it from a connection map") %
                          *connection));
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> guard(client_state_mutex_);

        if (active_connections_.remove(member_uuid, connection)) {
            active_connection_ids_.remove(connection->get_connection_id());

            HZ_LOG(logger_,
                   info,
                   boost::str(
                     boost::format(
                       "Removed connection to endpoint: %1%, connection: %2%") %
                     *endpoint % *connection));

            if (active_connections_.empty()) {
                if (client_state_ == client_state::INITIALIZED_ON_CLUSTER) {
                    fire_life_cycle_event(
                      lifecycle_event::lifecycle_state::CLIENT_DISCONNECTED);
                }

                client_state_ = client_state::DISCONNECTED_FROM_CLUSTER;
                trigger_cluster_reconnection();
            }

            fire_connection_removed_event(connection);
        } else {
            HZ_LOG(
              logger_,
              finest,
              boost::str(boost::format(
                           "Destroying a connection, but there is no mapping "
                           "%1% -> %2% in the connection map.") %
                         endpoint % *connection));
        }
    }
}

void
ClientConnectionManagerImpl::add_connection_listener(
  const std::shared_ptr<ConnectionListener>& connection_listener)
{
    connection_listeners_.add(connection_listener);
}

ClientConnectionManagerImpl::~ClientConnectionManagerImpl()
{
    shutdown();
}

void
ClientConnectionManagerImpl::check_client_active()
{
    if (!client_.get_lifecycle_service().is_running()) {
        BOOST_THROW_EXCEPTION(exception::hazelcast_client_not_active(
          "ClientConnectionManagerImpl::check_client_active",
          "Client is shutdown"));
    }
}

void
ClientConnectionManagerImpl::initialize_client_on_cluster(
  boost::uuids::uuid target_cluster_id)
{
    if (!client_.get_lifecycle_service().is_running()) {
        return;
    }

    try {
        {
            std::lock_guard<std::recursive_mutex> guard(client_state_mutex_);

            if (target_cluster_id != cluster_id_) {
                logger_.log(
                  hazelcast::logger::level::warning,
                  (boost::format("Won't send client state to cluster: %1%"
                                 " Because switched to a new cluster: %2%") %
                   target_cluster_id % cluster_id_)
                    .str());

                return;
            }
        }

        client_.get_hazelcast_client_implementation()->send_state_to_cluster();

        {
            std::lock_guard<std::recursive_mutex> guard(client_state_mutex_);

            if (target_cluster_id == cluster_id_) {
                HZ_LOG(logger_,
                       fine,
                       (boost::format("Client state is sent to cluster: %1%") %
                        target_cluster_id)
                         .str());

                client_state_ = client_state::INITIALIZED_ON_CLUSTER;
                fire_life_cycle_event(lifecycle_event::CLIENT_CONNECTED);
            } else if (logger_.enabled(hazelcast::logger::level::fine)) {
                logger_.log(hazelcast::logger::level::warning,
                            (boost::format("Cannot set client state to %1%"
                                           " because current cluster id: %2%"
                                           " is different than expected cluster"
                                           " id: %3%") %
                             client_state::INITIALIZED_ON_CLUSTER %
                             cluster_id_ % target_cluster_id)
                              .str());
            }
        }
    } catch (const std::exception& e) {
        auto cluster_name = client_.get_client_config().get_cluster_name();

        logger_.log(
          hazelcast::logger::level::warning,
          (boost::format("Failure during sending state to the cluster. %1%") %
           e.what())
            .str());

        {
            std::lock_guard<std::recursive_mutex> guard(client_state_mutex_);

            if (cluster_id_ == target_cluster_id) {
                if (logger_.enabled(hazelcast::logger::level::fine)) {
                    logger_.log(
                      hazelcast::logger::level::warning,
                      (boost::format(
                         "Retrying sending to the cluster: %1%, name: %2%") %
                       target_cluster_id % cluster_name)
                        .str());
                }

                auto self = shared_from_this();

                boost::asio::post(
                  executor_->get_executor(), [self, target_cluster_id]() {
                      self->initialize_client_on_cluster(target_cluster_id);
                  });
            }
        }
    }
}

std::shared_ptr<Connection>
ClientConnectionManagerImpl::on_authenticated(
  const std::shared_ptr<Connection>& connection,
  auth_response& response)
{
    {
        std::lock_guard<std::recursive_mutex> guard(client_state_mutex_);
        check_partition_count(response.partition_count);
        connection->set_connected_server_version(response.server_version);
        connection->set_remote_address(response.server_address);
        connection->set_remote_uuid(response.member_uuid);

        auto existing_connection =
          active_connections_.get(response.member_uuid);
        if (existing_connection) {
            connection->close(
              (boost::format(
                 "Duplicate connection to same member with uuid : %1%") %
               boost::uuids::to_string(response.member_uuid))
                .str());
            return existing_connection;
        }

        auto new_cluster_id = response.cluster_id;
        boost::uuids::uuid current_cluster_id = cluster_id_;

        HZ_LOG(logger_,
               finest,
               boost::str(boost::format(
                            "Checking the cluster: %1%, current cluster: %2%") %
                          new_cluster_id % current_cluster_id));

        auto cluster_id_changed = !current_cluster_id.is_nil() &&
                                  !(new_cluster_id == current_cluster_id);
        if (cluster_id_changed) {
            HZ_LOG(
              logger_,
              warning,
              boost::str(
                boost::format(
                  "Switching from current cluster: %1%  to new cluster: %2%") %
                current_cluster_id % new_cluster_id));
            client_.get_hazelcast_client_implementation()->on_cluster_restart();
        }

        auto connections_empty = active_connections_.empty();
        active_connection_ids_.put(connection->get_connection_id(), connection);
        active_connections_.put(response.member_uuid, connection);
        if (connections_empty) {
            // The first connection that opens a connection to the new cluster
            // should set `clusterId`. This one will initiate
            // `initializeClientOnCluster` if necessary.
            cluster_id_ = new_cluster_id;

            if (established_initial_cluster_connection) {
                // In split brain, the client might connect to the one half
                // of the cluster, and then later might reconnect to the
                // other half, after the half it was connected to is
                // completely dead. Since the cluster id is preserved in
                // split brain scenarios, it is impossible to distinguish
                // reconnection to the same cluster vs reconnection to the
                // other half of the split brain. However, in the latter,
                // we might need to send some state to the other half of
                // the split brain (like Compact schemas or user code
                // deployment classes). That forces us to send the client
                // state to the cluster after the first cluster connection,
                // regardless the cluster id is changed or not.
                client_state_ = client_state::CONNECTED_TO_CLUSTER;
                auto self = shared_from_this();
                boost::asio::post(
                  executor_->get_executor(), [self, new_cluster_id]() {
                      self->initialize_client_on_cluster(new_cluster_id);
                  });
            } else {
                established_initial_cluster_connection = true;
                client_state_ = client_state::INITIALIZED_ON_CLUSTER;

                fire_life_cycle_event(
                  lifecycle_event::lifecycle_state::CLIENT_CONNECTED);
            }
        }

        auto local_address = connection->get_local_socket_address();
        if (local_address) {
            HZ_LOG(
              logger_,
              info,
              boost::str(
                boost::format(
                  "Authenticated with server %1%:%2%, server version: %3%, "
                  "local address: %4%. %5%") %
                response.server_address % response.member_uuid %
                response.server_version % *local_address % *connection));
        } else {
            HZ_LOG(
              logger_,
              info,
              boost::str(
                boost::format(
                  "Authenticated with server %1%:%2%, server version: %3%, "
                  "no local address: (connection disconnected ?). %4%") %
                response.server_address % response.member_uuid %
                response.server_version % *connection));
        }

        fire_connection_added_event(connection);
    }

    // It could happen that this connection is already closed and
    // on_connection_close() is called even before the synchronized block
    // above is executed. In this case, now we have a closed but registered
    // connection. We do a final check here to remove this connection
    // if needed.
    if (!connection->is_alive()) {
        on_connection_close(connection);
        return nullptr;
    }

    // If the client is shutdown in parallel, we need to close this new
    // connection.
    if (!client_.get_lifecycle_service().is_running()) {
        connection->close("Client is shutdown");
    }

    return connection;
}

int
ClientConnectionManagerImpl::find_thread_count(int configured_count,
                                               bool smart_routing,
                                               int core_count)
{
    if (configured_count > 0) {
        return configured_count;
    }

    // uni-socket client
    if (!smart_routing) {
        return 1;
    }

    return core_count > 0 && core_count <= SMALL_MACHINE_PROCESSOR_COUNT
             ? 1
             : DEFAULT_IO_THREAD_COUNT;
}

void
ClientConnectionManagerImpl::fire_life_cycle_event(
  lifecycle_event::lifecycle_state state)
{
    client_.get_lifecycle_service().fire_lifecycle_event(state);
}

void
ClientConnectionManagerImpl::check_partition_count(int32_t new_partition_count)
{
    auto& partition_service =
      static_cast<spi::impl::ClientPartitionServiceImpl&>(
        client_.get_partition_service());
    if (!partition_service.check_and_set_partition_count(new_partition_count)) {
        BOOST_THROW_EXCEPTION(exception::client_not_allowed_in_cluster(
          "ClientConnectionManagerImpl::check_partition_count",
          (boost::format(
             "Client can not work with this cluster because it has a different "
             "partition count. "
             "Expected partition count: %1%, Member partition count: %2%") %
           partition_service.get_partition_count() % new_partition_count)
            .str()));
    }
}

void
ClientConnectionManagerImpl::trigger_cluster_reconnection()
{
    if (reconnect_mode_ ==
        config::client_connection_strategy_config::reconnect_mode::OFF) {
        shutdown_with_external_thread(
          logger::level::info,
          "RECONNECT MODE is off. Shutting down the client.");
        return;
    }

    if (client_.get_lifecycle_service().is_running()) {
        submit_connect_to_cluster_task();
    }
}

boost::optional<boost::uuids::uuid>
ClientConnectionManagerImpl::next_member()
{
    if (!load_balancer_.round_robin_) {
        auto member = load_balancer_.next_(client_.get_cluster());
        return member ? boost::make_optional(member->get_uuid()) : boost::none;
    }
    using members = std::vector<const member*>;
    return client_.get_client_cluster_service().visit_members(
      [this](const members& all) -> boost::optional<boost::uuids::uuid> {
          if (all.empty()) {
              return boost::none;
          }
          auto turn = next_member_.fetch_add(1, std::memory_order_relaxed);
          return all[turn % all.size()]->get_uuid();
      });
}

std::shared_ptr<Connection>
ClientConnectionManagerImpl::get_random_connection()
{
    if (smart_routing_enabled_) {
        auto member = next_member();
        if (!member) {
            return nullptr;
        }
        auto connection = get_connection(*member);
        if (connection) {
            return connection;
        }
    }

    auto connections = active_connections_.values();
    if (connections.empty()) {
        return nullptr;
    }

    return connections[0];
}

boost::uuids::uuid
ClientConnectionManagerImpl::get_client_uuid() const
{
    return client_uuid_;
}

void
ClientConnectionManagerImpl::check_invocation_allowed()
{
    client_state state = client_state_;
    if (state == client_state::INITIALIZED_ON_CLUSTER &&
        !active_connections_.empty()) {
        return;
    }

    if (state == client_state::INITIAL) {
        if (async_start_) {
            BOOST_THROW_EXCEPTION(exception::hazelcast_client_offline(
              "ClientConnectionManagerImpl::check_invocation_allowed",
              "No connection found to cluster and async start is configured."));
        } else {
            BOOST_THROW_EXCEPTION(exception::io(
              "No connection found to cluster since the client is starting."));
        }
    } else if (reconnect_mode_ == config::client_connection_strategy_config::
                                    reconnect_mode::ASYNC) {
        BOOST_THROW_EXCEPTION(exception::hazelcast_client_offline(
          "ClientConnectionManagerImpl::check_invocation_allowed",
          "No connection found to cluster and reconnect mode is async."));
    } else {
        BOOST_THROW_EXCEPTION(
          exception::io("ClientConnectionManagerImpl::check_invocation_allowed",
                        "No connection found to cluster."));
    }
}

bool
ClientConnectionManagerImpl::client_initialized_on_cluster() const
{
    std::lock_guard<std::recursive_mutex> guard{ client_state_mutex_ };

    return client_state_ == client_state::INITIALIZED_ON_CLUSTER;
}

bool
ClientConnectionManagerImpl::running_in_this_thread() const
{
    return (executor_ && executor_->running_in_this_thread()) ||
           std::any_of(io_contexts_.begin(),
                       io_contexts_.end(),
                       [](const std::unique_ptr<boost::asio::io_context>& io) {
                           return io->get_executor().running_in_this_thread();
                       });
}

void
ClientConnectionManagerImpl::connect_to_all_cluster_members()
{
    if (!smart_routing_enabled_) {
        return;
    }

    for (const auto& member :
         client_.get_client_cluster_service().get_member_list()) {

        try {
            get_or_connect(member);
        } catch (std::exception&) {
            // ignore
        }
    }
}

std::shared_ptr<Connection>
ClientConnectionManagerImpl::connect(const address& addr)
{
    HZ_LOG(logger_,
           info,
           boost::str(boost::format("Trying to connect to %1%.") % addr));

    auto io_count = io_contexts_.size() / 2;
    auto idx = next_io_index_.fetch_add(1) % io_count;
    auto connection = std::make_shared<Connection>(
      addr,
      client_,
      ++connection_id_gen_,
      *socket_factory_,
      *this,
      client_.get_invocation_service().get_response_handler(),
      connection_timeout_millis_,
      *io_contexts_[idx],
      *write_threads_,
      *io_resolvers_[idx]);
    connection->connect();

    try {
        // call the interceptor from user thread
        socket_interceptor_.connect_(connection->get_socket());

        auto result = authenticate_on_cluster(connection);

        return on_authenticated(connection, result);
    } catch (...) {
        // The pending read keeps the connection open, and the shutdown closes
        // only the connections that are registered
        connection->close("The connection attempt failed");
        throw;
    }
}

address
ClientConnectionManagerImpl::translate(const member& m)
{
    if (use_public_address_) {
        auto public_addr_it = m.address_map().find(PUBLIC_ENDPOINT_QUALIFIER);
        if (public_addr_it != m.address_map().end()) {
            return public_addr_it->second;
        }
        return m.get_address();
    }

    try {
        boost::optional<address> addr =
          address_provider_->translate(m.get_address());

        if (!addr) {
            throw exception::hazelcast_(boost::str(
              boost::format("Address Provider could not translate %1%") % m));
        }

        return *addr;
    } catch (const exception::hazelcast_&) {
        logger_.log(
          logger::level::warning,
          boost::str(boost::format("Address Provider could not translate %1%") %
                     m));

        throw;
    }
}

std::shared_ptr<connection::Connection>
ClientConnectionManagerImpl::connection_for_sql(
  std::function<boost::optional<boost::uuids::uuid>()>
    member_of_large_same_version_group,
  std::function<boost::optional<member>(boost::uuids::uuid)> get_cluster_member)
{
    if (smart_routing_enabled_) {
        // There might be a race - the chosen member might be just connected or
        // disconnected - try a couple of times, the
        // memberOfLargerSameVersionGroup returns a random connection, we might
        // be lucky...
        for (int i = 0; i < SQL_CONNECTION_RANDOM_ATTEMPTS; i++) {
            auto member = member_of_large_same_version_group();
            if (!member) {
                break;
            }
            auto connection = active_connections_.get(*member);
            if (connection) {
                return connection;
            }
        }
    }

    // Otherwise iterate over connections and return the first one that's not to
    // a lite member
    std::shared_ptr<connection::Connection> first_connection;
    for (const auto& connection_entry : active_connections_.entry_set()) {
        if (!first_connection) {
            first_connection = connection_entry.second;
        }
        const auto& member_id = connection_entry.first;
        auto member = get_cluster_member(member_id);
        if (!member || member->is_lite_member()) {
            continue;
        }
        return connection_entry.second;
    }

    // Failed to get a connection to a data member
    return first_connection;
}

ReadHandler::ReadHandler(Connection& connection, size_t buffer_size)
  : buffer(new char[buffer_size])
  , byte_buffer(buffer, buffer_size)
  , connection_(connection)
  , builder_(connection)
  , last_read_time_(std::chrono::steady_clock::now().time_since_epoch())
{
}

ReadHandler::~ReadHandler()
{
    delete[] buffer;
}

void
ReadHandler::handle()
{
    auto now = std::chrono::steady_clock::now();
    last_read_time_ = now.time_since_epoch();

    if (byte_buffer.position() == 0)
        return;

    byte_buffer.flip();

    // it is important to check the on_data return value since there may be left
    // data less than a message header size, and this may cause an infinite
    // loop.
    connection_.start_read();
    while (byte_buffer.has_remaining() && builder_.on_data(byte_buffer)) {
    }
    connection_.end_read(now);

    if (byte_buffer.has_remaining()) {
        byte_buffer.compact();
    } else {
        byte_buffer.clear();
    }
}

std::chrono::steady_clock::time_point
ReadHandler::get_last_read_time() const
{
    return std::chrono::steady_clock::time_point{ last_read_time_ };
}

bool
AddressProvider::is_default_provider()
{
    return false;
}

namespace {
size_t
read_buffer_size(const config::socket_options& options)
{
    auto size = options.get_buffer_size_in_bytes();
    if (size <= 0) {
        // Leaves the buffers of the socket alone, but the client needs a buffer
        // to read into
        return config::socket_options::DEFAULT_BUFFER_SIZE_BYTE;
    }
    // A buffer that cannot hold the header of a frame would never be read
    constexpr int MIN_READ_BUFFER_SIZE = 16 * 1024;
    return size < MIN_READ_BUFFER_SIZE ? MIN_READ_BUFFER_SIZE : size;
}
} // namespace

Connection::Connection(
  const address& address,
  spi::ClientContext& client_context,
  int connection_id, // NOLINT(cppcoreguidelines-pro-type-member-init)
  internal::socket::SocketFactory& socket_factory,
  ClientConnectionManagerImpl& client_connection_manager,
  spi::impl::ClientResponseHandler& response_handler,
  std::chrono::milliseconds& connect_timeout_in_millis,
  boost::asio::io_context& io,
  internal::socket::write_threads& writers,
  boost::asio::ip::tcp::resolver& resolver)
  : read_handler(*this,
                 read_buffer_size(client_context.get_client_config()
                                    .get_network_config()
                                    .get_socket_options()))
  , start_time_(std::chrono::system_clock::now())
  , closed_time_duration_()
  , client_context_(client_context)
  , connection_id_(connection_id)
  , remote_uuid_(boost::uuids::nil_uuid())
  , logger_(client_context.get_logger())
  , alive_(true)
  , last_write_time_(std::chrono::steady_clock::now().time_since_epoch())
  , response_handler_(response_handler)
{
    (void)client_connection_manager;
    socket_ = socket_factory.create(
      address, connect_timeout_in_millis, io, writers, resolver);
}

Connection::~Connection() = default;

void
Connection::connect()
{
    socket_->connect(shared_from_this());
}

void
Connection::close()
{
    close("");
}

void
Connection::close(const std::string& reason)
{
    close(reason, nullptr);
}

void
Connection::close(const std::string& reason, std::exception_ptr cause)
{
    bool expected = true;
    if (!alive_.compare_exchange_strong(expected, false)) {
        return;
    }

    closed_time_duration_.store(
      std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()));

    close_cause_ = cause;
    close_reason_ = reason;

    log_close();

    event_handler_map_.clear();
    try {
        inner_close();
    } catch (exception::iexception& e) {
        HZ_LOG(
          client_context_.get_logger(),
          warning,
          boost::str(boost::format("Exception while closing connection %1%") %
                     e.get_message()));
    }

    auto thisConnection = shared_from_this();
    client_context_.get_connection_manager().on_connection_close(
      thisConnection);

    client_context_.get_invocation_service().notify_connection_closed(
      thisConnection, close_reason_);
}

void
Connection::write(
  const std::shared_ptr<Connection>& connection,
  const std::shared_ptr<spi::impl::ClientInvocation>& client_invocation,
  std::shared_ptr<protocol::ClientMessage> message)
{
    auto* entry = client_invocation->acquire_write_entry();
    if (entry) {
        entry->embedded = true;
    } else {
        entry = new internal::socket::OutboundEntry;
    }
    entry->message = std::move(message);
    entry->invocation = client_invocation;
    if (auto* group = write_group::of_this_thread()) {
        group->add(connection, entry);
        return;
    }
    // The clock is read once for each attempt, when the invocation is created
    auto now =
      util::concurrency_detection::to_nanos(client_invocation->recent_time());
    write(connection,
          entry,
          entry,
          now,
          spi::impl::call_pattern::is_one_of_many(now));
}

void
Connection::write(const std::shared_ptr<Connection>& connection,
                  internal::socket::OutboundEntry* newest,
                  internal::socket::OutboundEntry* oldest,
                  int64_t now,
                  bool one_of_many)
{
    // Mirrors the Java client: a thread writes only while the client is not
    // used concurrently, so that busy threads do not wait for each other.
    auto& service = connection->client_context_.get_invocation_service();
    auto& detection = service.get_concurrency_detection();
    if (connection->socket_->enqueue_write(connection,
                                           newest,
                                           oldest,
                                           !one_of_many &&
                                             service.is_write_through() &&
                                             !detection.is_detected(now))) {
        // Also without write through: the response threads may help then
        detection.on_detected(now);
    }
}

namespace {
thread_local write_group* group_of_this_thread = nullptr;
} // namespace

write_group::write_group()
{
    group_of_this_thread = this;
}

write_group::~write_group()
{
    group_of_this_thread = nullptr;
    try {
        write();
    } catch (...) {
        // Without memory only: the requests that are not written stay under way
        // until their connections close or the client shuts down
    }
}

write_group*
write_group::of_this_thread()
{
    return group_of_this_thread;
}

void
write_group::add(const std::shared_ptr<Connection>& connection,
                 internal::socket::OutboundEntry* entry)
{
    for (auto& each : parts_) {
        if (each.connection == connection) {
            entry->next = each.newest;
            each.newest = entry;
            return;
        }
    }
    parts_.push_back(part{ connection, entry, entry });
}

void
write_group::write()
{
    if (parts_.empty()) {
        return;
    }
    auto now = util::concurrency_detection::now();
    bool one_of_many = spi::impl::call_pattern::is_one_of_many(now);
    while (!parts_.empty()) {
        auto each = std::move(parts_.back());
        parts_.pop_back();
        Connection::write(
          each.connection, each.newest, each.oldest, now, one_of_many);
    }
}

const boost::optional<address>&
Connection::get_remote_address() const
{
    return remote_address_;
}

void
Connection::set_remote_address(boost::optional<address> endpoint)
{
    this->remote_address_ = std::move(endpoint);
}

void
Connection::handle_client_message(
  const std::shared_ptr<protocol::ClientMessage>& message)
{
    auto flags = message->get_header_flags();
    // A backup event acknowledges a backup of an invocation, so it goes where
    // the responses go.
    if (message->is_flag_set(flags, protocol::ClientMessage::IS_EVENT_FLAG) &&
        !message->is_flag_set(flags,
                              protocol::ClientMessage::BACKUP_EVENT_FLAG)) {
        events_.push_back(
          { get_event_handler(message->get_correlation_id()), message });
        return;
    }
    ++responses_of_read_;
    bool is_one_too_many =
      may_offload_responses_ &&
      responses_of_read_ > spi::impl::response_delivery::MOST_OF_ONE_READ;
    if (offload_responses_ || is_one_too_many ||
        !response_handler_.process(message, may_offload_responses_)) {
        offloaded_responses_.push_back(message);
    }
}

void
Connection::start_read()
{
    responses_of_read_ = 0;
    may_offload_responses_ = response_handler_.offloads(true);
    offload_responses_ =
      may_offload_responses_ && (response_delivery_.by_response_threads() ||
                                 response_handler_.offloads(false));
}

void
Connection::end_read(std::chrono::steady_clock::time_point now)
{
    response_delivery_.on_read(now, responses_of_read_);
    if (!offloaded_responses_.empty()) {
        response_handler_.enqueue(offloaded_responses_);
    }
    if (!events_.empty()) {
        client_context_.get_client_listener_service().handle_events(events_);
    }
}

int32_t
Connection::get_connection_id() const
{
    return connection_id_;
}

bool
Connection::is_alive() const
{
    return alive_;
}

const std::string&
Connection::get_close_reason() const
{
    return close_reason_;
}

void
Connection::log_close()
{
    std::ostringstream message;
    message << *this << " closed. Reason: ";
    if (!close_reason_.empty()) {
        message << close_reason_;
    } else if (close_cause_) {
        try {
            std::rethrow_exception(close_cause_);
        } catch (exception::iexception& ie) {
            message << ie.get_source() << "[" + ie.get_message() << "]";
        }
    } else {
        message << "Socket explicitly closed";
    }

    if (client_context_.get_lifecycle_service().is_running()) {
        if (!close_cause_) {
            HZ_LOG(logger_, info, message.str());
        } else {
            try {
                std::rethrow_exception(close_cause_);
            } catch (exception::iexception& ie) {
                HZ_LOG(
                  logger_,
                  warning,
                  boost::str(boost::format("%1% %2%") % message.str() % ie));
            }
        }
    } else {
        HZ_LOG(
          logger_, finest, message.str() + [this]() -> std::string {
              if (close_cause_) {
                  try {
                      std::rethrow_exception(close_cause_);
                  } catch (exception::iexception& ie) {
                      return ie.what();
                  }
              }
              return "";
          }());
    }
}

bool
Connection::operator==(const Connection& rhs) const
{
    return connection_id_ == rhs.connection_id_;
}

bool
Connection::operator!=(const Connection& rhs) const
{
    return !(rhs == *this);
}

const std::string&
Connection::get_connected_server_version_string() const
{
    return connected_server_version_string_;
}

void
Connection::set_connected_server_version(const std::string& connected_server)
{
    Connection::connected_server_version_string_ = connected_server;
}

boost::optional<address>
Connection::get_local_socket_address() const
{
    return socket_->local_socket_address();
}

std::chrono::steady_clock::time_point
Connection::last_read_time() const
{
    return read_handler.get_last_read_time();
}

void
Connection::inner_close()
{
    if (!socket_) {
        return;
    }

    auto thisConnection = shared_from_this();
    boost::asio::post(socket_->get_executor(),
                      [=]() { thisConnection->socket_->close(); });
}

std::ostream&
operator<<(std::ostream& os, const Connection& connection)
{
    os << "Connection{"
       << "alive=" << connection.is_alive()
       << ", connection id=" << connection.get_connection_id()
       << ", remote endpoint=";
    if (connection.get_remote_address()) {
        os << *connection.get_remote_address();
    } else {
        os << "null";
    }
    os << ", last_read_time="
       << util::StringUtil::time_to_string(connection.last_read_time())
       << ", last_write_time="
       << util::StringUtil::time_to_string(connection.last_write_time())
       << ", closedTime="
       << util::StringUtil::time_to_string(
            std::chrono::steady_clock::time_point(
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                connection.closed_time_duration_.load())))
       << ", connected server version="
       << connection.connected_server_version_string_ << '}';

    return os;
}

bool
Connection::operator<(const Connection& rhs) const
{
    return connection_id_ < rhs.connection_id_;
}

std::chrono::system_clock::time_point
Connection::get_start_time() const
{
    return start_time_;
}

socket&
Connection::get_socket()
{
    return *socket_;
}

boost::uuids::uuid
Connection::get_remote_uuid() const
{
    return remote_uuid_;
}

void
Connection::set_remote_uuid(boost::uuids::uuid remote_uuid)
{
    remote_uuid_ = remote_uuid;
}

void
Connection::last_write_time(std::chrono::steady_clock::time_point tp)
{
    last_write_time_ = tp.time_since_epoch();
}

std::chrono::steady_clock::time_point
Connection::last_write_time() const
{
    return std::chrono::steady_clock::time_point{ last_write_time_ };
}
spi::impl::ClientResponseHandler&
Connection::get_response_handler() const
{
    return response_handler_;
}

void
Connection::add_event_handler(
  int64_t correlation_id,
  std::shared_ptr<spi::EventHandler<protocol::ClientMessage>> handler)
{
    event_handler_map_.insert_or_assign(correlation_id, std::move(handler));
}

std::shared_ptr<spi::EventHandler<protocol::ClientMessage>>
Connection::get_event_handler(int64_t correlation_id) const
{
    std::shared_ptr<spi::EventHandler<protocol::ClientMessage>> result;
    event_handler_map_.cvisit(
      correlation_id, [&](const auto& entry) { result = entry.second; });
    return result;
}

void
Connection::remove_event_handler(int64_t correlation_id)
{
    event_handler_map_.erase(correlation_id);
}

HeartbeatManager::HeartbeatManager(
  spi::ClientContext& client,
  ClientConnectionManagerImpl& connection_manager)
  : client_(client)
  , client_connection_manager_(connection_manager)
  , logger_(client.get_logger())
{
    client_properties& clientProperties = client.get_client_properties();
    auto timeout_millis =
      clientProperties.get_long(clientProperties.get_heartbeat_timeout());
    heartbeat_timeout_ = std::chrono::milliseconds(
      timeout_millis > 0
        ? timeout_millis
        : util::IOUtil::to_value<int64_t>(
            client_properties::PROP_HEARTBEAT_TIMEOUT_DEFAULT));

    auto interval_millis =
      clientProperties.get_long(clientProperties.get_heartbeat_interval());
    heartbeat_interval_ = std::chrono::milliseconds(
      interval_millis > 0
        ? interval_millis
        : util::IOUtil::to_value<int64_t>(
            client_properties::PROP_HEARTBEAT_INTERVAL_DEFAULT));
}

void
HeartbeatManager::start()
{
    spi::impl::ClientExecutionServiceImpl& clientExecutionService =
      client_.get_client_execution_service();

    timer_ = clientExecutionService.schedule_with_repetition(
      [=]() {
          if (!client_connection_manager_.is_alive()) {
              return;
          }

          for (auto& connection :
               client_connection_manager_.get_active_connections()) {
              check_connection(connection);
          }
      },
      heartbeat_interval_,
      heartbeat_interval_);
}

void
HeartbeatManager::check_connection(
  const std::shared_ptr<Connection>& connection)
{
    if (!connection->is_alive()) {
        return;
    }

    auto now = std::chrono::steady_clock::now();
    if (now - connection->last_read_time() > heartbeat_timeout_) {
        HZ_LOG(logger_,
               warning,
               boost::str(
                 boost::format("Heartbeat failed over the connection: %1%") %
                 *connection));
        on_heartbeat_stopped(connection, "Heartbeat timed out");
        return;
    }

    if (now - connection->last_write_time() > heartbeat_interval_) {
        auto request = protocol::codec::client_ping_encode();
        std::shared_ptr<spi::impl::ClientInvocation> clientInvocation =
          spi::impl::ClientInvocation::create(client_, request, "", connection);
        clientInvocation->invoke_urgent();
    }
}

void
HeartbeatManager::on_heartbeat_stopped(
  const std::shared_ptr<Connection>& connection,
  const std::string& reason)
{
    connection->close(
      reason,
      std::make_exception_ptr(
        (exception::exception_builder<exception::target_disconnected>(
           "HeartbeatManager::onHeartbeatStopped")
         << "Heartbeat timed out to connection " << *connection)
          .build()));
}

void
HeartbeatManager::shutdown()
{
    if (timer_) {
        client_.get_client_execution_service().cancel(timer_);
        // Release the timer while the execution service's thread pool is still
        // alive. The timer holds an executor reference into that pool; if we
        // defer releasing it to the HeartbeatManager destructor the pool will
        // already have been destroyed (execution_service_ is a member of
        // hazelcast_client_instance_impl declared before connection_manager_,
        // so it is destroyed first), causing a use-after-free in the timer
        // destructor.
        timer_.reset();
    }
}

std::chrono::milliseconds
HeartbeatManager::get_heartbeat_timeout() const
{
    return heartbeat_timeout_;
}

void
wait_strategy::reset()
{
    attempt_ = 0;
    cluster_connect_attempt_begin_ = std::chrono::steady_clock::now();
    current_backoff_millis_ =
      (std::min)(max_backoff_millis_, initial_backoff_millis_);
}

wait_strategy::wait_strategy(
  const config::connection_retry_config& retry_config,
  logger& log)
  : initial_backoff_millis_(retry_config.get_initial_backoff_duration())
  , max_backoff_millis_(retry_config.get_max_backoff_duration())
  , multiplier_(retry_config.get_multiplier())
  , jitter_(retry_config.get_jitter())
  , logger_(log)
  , cluster_connect_timeout_millis_(retry_config.get_cluster_connect_timeout())
{
    if (cluster_connect_timeout_millis_ == std::chrono::milliseconds::max()) {
        cluster_connect_timeout_text_ = "INFINITE";
    } else {
        cluster_connect_timeout_text_ =
          (boost::format("%1% msecs") % cluster_connect_timeout_millis_.count())
            .str();
    }
}

bool
wait_strategy::sleep()
{
    attempt_++;
    using namespace std::chrono;
    auto current_time = steady_clock::now();
    auto time_passed = duration_cast<milliseconds>(
      current_time - cluster_connect_attempt_begin_);
    if (time_passed > cluster_connect_timeout_millis_) {
        HZ_LOG(
          logger_,
          warning,
          (boost::format("Unable to get live cluster connection, cluster "
                         "connect timeout (%1%) is reached. Attempt %2%.") %
           cluster_connect_timeout_text_ % attempt_)
            .str());
        return false;
    }

    // sleep time: current_backoff_millis_(1 +- (jitter * [0, 1]))
    auto actual_sleep_time =
      current_backoff_millis_ + milliseconds(static_cast<milliseconds::rep>(
                                  current_backoff_millis_.count() * jitter_ *
                                  (2.0 * random_(random_generator_) - 1.0)));

    actual_sleep_time =
      (std::min)(actual_sleep_time,
                 cluster_connect_timeout_millis_ - time_passed);

    HZ_LOG(
      logger_,
      warning,
      (boost::format(
         "Unable to get live cluster connection, retry in %1% ms, attempt: %2% "
         ", cluster connect timeout: %3% , max backoff millis: %4%") %
       actual_sleep_time.count() % attempt_ % cluster_connect_timeout_text_ %
       max_backoff_millis_.count())
        .str());

    std::this_thread::sleep_for(actual_sleep_time);

    current_backoff_millis_ =
      (std::min)(milliseconds(static_cast<milliseconds::rep>(
                   current_backoff_millis_.count() * multiplier_)),
                 max_backoff_millis_);
    return true;
}
} // namespace connection

namespace internal {
namespace socket {
constexpr std::size_t write_threads::CONNECTIONS_PER_THREAD;
constexpr std::size_t write_threads::CONNECTIONS_PER_THREAD_WITH_TLS;

write_threads::write_threads(std::vector<boost::asio::io_context*> contexts,
                             std::size_t connections_per_thread)
  : contexts_(std::move(contexts))
  , connections_per_thread_(connections_per_thread)
  , connections_(contexts_.size(), 0)
{
}

std::size_t
write_threads::take()
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto chosen = std::find_if(
      connections_.begin(), connections_.end(), [this](std::size_t n) {
          return n < connections_per_thread_;
      });
    if (chosen == connections_.end()) {
        chosen = std::min_element(connections_.begin(), connections_.end());
    }
    ++*chosen;
    return static_cast<std::size_t>(chosen - connections_.begin());
}

void
write_threads::give_back(std::size_t index)
{
    std::lock_guard<std::mutex> lock(mutex_);
    --connections_[index];
}

write_threads::place::place(write_threads& threads)
  : threads_(threads)
  , index_(threads.take())
{
}

write_threads::place::~place()
{
    give_back();
}

boost::asio::io_context&
write_threads::place::context() const
{
    return *threads_.contexts_[index_];
}

void
write_threads::place::give_back()
{
    if (is_taken_.exchange(false)) {
        threads_.give_back(index_);
    }
}

constexpr std::chrono::microseconds pause_meter::PAUSE;
constexpr std::chrono::microseconds pause_meter::LONGEST_AVERAGE;
constexpr int pause_meter::WEIGHT;

void
pause_meter::paused(clock::time_point start, clock::time_point end)
{
    // One pause during which the thread lost its processor says little
    auto took = (std::min)(end - start, clock::duration(4 * LONGEST_AVERAGE));
    average_ += (took - average_) / WEIGHT;
    if (average_ > LONGEST_AVERAGE) {
        // Tries again now and then: the machine may only have been busy
        if (end - resume_at_ > std::chrono::minutes(1)) {
            next_stop_ = std::chrono::seconds(1);
        }
        resume_at_ = end + next_stop_;
        next_stop_ =
          (std::min)(2 * next_stop_, clock::duration(std::chrono::minutes(1)));
        average_ = PAUSE;
    }
}

SocketFactory::SocketFactory(spi::ClientContext& client_context)
  : client_context_(client_context)
{
}

bool
SocketFactory::start()
{
#ifdef HZ_BUILD_WITH_SSL
    auto& sslConfig =
      client_context_.get_client_config().get_network_config().get_ssl_config();
    if (sslConfig.is_enabled()) {
        if (sslConfig.ssl_context_) {
            ssl_context_ = sslConfig.ssl_context_;
        } else {
            ssl_context_ = std::make_shared<boost::asio::ssl::context>(
              (boost::asio::ssl::context_base::method)sslConfig.get_protocol());

            ssl_context_->set_verify_mode(boost::asio::ssl::verify_peer);
            ssl_context_->set_default_verify_paths();

            const std::vector<std::string>& verifyFiles =
              sslConfig.get_verify_files();
            bool success = true;
            logger& lg = client_context_.get_logger();
            for (const auto& f : verifyFiles) {
                boost::system::error_code ec;
                ssl_context_->load_verify_file(f, ec);
                if (ec) {
                    HZ_LOG(
                      lg,
                      warning,
                      boost::str(
                        boost::format("SocketFactory::start: Failed to load CA "
                                      "verify file at %1% %2%") %
                        f % ec.message()));
                    success = false;
                }
            }

            if (!success) {
                ssl_context_.reset();
                HZ_LOG(lg,
                       warning,
                       "SocketFactory::start: Failed to load one or more "
                       "configured CA verify files (PEM files). Please "
                       "correct the files and retry.");
                return false;
            }
        }

        // set cipher list if the list is set
        const std::string& cipherList = sslConfig.get_cipher_list();
        if (!cipherList.empty()) {
            if (!SSL_CTX_set_cipher_list(ssl_context_->native_handle(),
                                         cipherList.c_str())) {
                logger& lg = client_context_.get_logger();
                HZ_LOG(lg,
                       warning,
                       std::string("SocketFactory::start: Could not load any "
                                   "of the ciphers in the config provided "
                                   "ciphers:") +
                         cipherList);
                return false;
            }
        }
    }
#else
    (void)client_context_;
#endif
    return true;
}

std::unique_ptr<hazelcast::client::socket>
SocketFactory::create(const address& address,
                      std::chrono::milliseconds& connect_timeout_in_millis,
                      boost::asio::io_context& io,
                      write_threads& writers,
                      boost::asio::ip::tcp::resolver& resolver)
{
#ifdef HZ_BUILD_WITH_SSL
    if (ssl_context_.get()) {
        return std::unique_ptr<hazelcast::client::socket>(
          new internal::socket::SSLSocket(io,
                                          writers,
                                          *ssl_context_,
                                          address,
                                          client_context_.get_client_config()
                                            .get_network_config()
                                            .get_socket_options(),
                                          connect_timeout_in_millis,
                                          resolver));
    }
#endif

    return std::unique_ptr<hazelcast::client::socket>(
      new internal::socket::TcpSocket(io,
                                      writers,
                                      address,
                                      client_context_.get_client_config()
                                        .get_network_config()
                                        .get_socket_options(),
                                      connect_timeout_in_millis,
                                      resolver));
}

#ifdef HZ_BUILD_WITH_SSL

#if defined(__SANITIZE_THREAD__)
#define HZ_THREAD_SANITIZER
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define HZ_THREAD_SANITIZER
#endif
#endif

constexpr std::size_t tls_stream::RECORD_SIZE;
constexpr std::size_t tls_stream::INPUT_SIZE;
constexpr std::size_t tls_stream::OUTPUT_SIZE;

/**
 * A BIO of OpenSSL over the buffers of a stream. The ones that come with
 * OpenSSL copy each record once more in each direction.
 */
struct tls_stream::transport
{
    static BIO* create(tls_stream& stream)
    {
        static BIO_METHOD* const method = create_method();
        BIO* bio = method ? BIO_new(method) : nullptr;
        if (bio) {
            BIO_set_data(bio, &stream);
            BIO_set_init(bio, 1);
        }
        return bio;
    }

private:
    // A thread sanitizer does not see into OpenSSL, so a call of it without
    // the mutex of the stream would pass. In a build with one, every call of
    // the transport counts in the stream, and so the sanitizer sees such a
    // call from either direction.
    static void show_to_thread_sanitizer(tls_stream& stream)
    {
#ifdef HZ_THREAD_SANITIZER
        ++stream.transport_calls_;
#else
        (void)stream.transport_calls_;
#endif
    }

    static BIO_METHOD* create_method()
    {
        auto* method = BIO_meth_new(BIO_TYPE_SOURCE_SINK | BIO_get_new_index(),
                                    "hazelcast stream");
        if (method) {
            BIO_meth_set_read(method, read);
            BIO_meth_set_write(method, write);
            BIO_meth_set_ctrl(method, control);
        }
        return method;
    }

    static int read(BIO* bio, char* to, int size)
    {
        auto& stream = *static_cast<tls_stream*>(BIO_get_data(bio));
        show_to_thread_sanitizer(stream);
        BIO_clear_retry_flags(bio);
        const auto left = stream.input_end_ - stream.input_begin_;
        if (left == 0) {
            BIO_set_retry_read(bio);
            return -1;
        }
        const auto taken = (std::min)(left, static_cast<std::size_t>(size));
        std::memcpy(to, stream.input_.data() + stream.input_begin_, taken);
        stream.input_begin_ += taken;
        return static_cast<int>(taken);
    }

    static int write(BIO* bio, const char* from, int size)
    {
        auto& stream = *static_cast<tls_stream*>(BIO_get_data(bio));
        show_to_thread_sanitizer(stream);
        auto& output = stream.pending_output_;
        BIO_clear_retry_flags(bio);
        try {
            output.insert(output.end(), from, from + size);
        } catch (...) {
            // No exception may pass through OpenSSL
            return -1;
        }
        return size;
    }

    static long control(BIO*, int command, long, void*)
    {
        return command == BIO_CTRL_FLUSH ? 1 : 0;
    }
};

tls_stream::tls_stream(boost::asio::io_context& io,
                       boost::asio::ssl::context& context)
  : socket_(io)
  , ssl_(SSL_new(context.native_handle()))
  , input_(INPUT_SIZE)
  , record_(RECORD_SIZE)
  , reader_wait_(io)
{
    BIO* bio = ssl_ ? transport::create(*this) : nullptr;
    if (!bio) {
        const auto error = static_cast<int>(ERR_get_error());
        SSL_free(ssl_);
        boost::throw_exception(boost::system::system_error(
          error, boost::asio::error::get_ssl_category(), "TLS stream"));
    }
    SSL_set_bio(ssl_, bio, bio);
    // A write which has to be repeated may do so from another buffer, and a
    // read goes on after a record without data for the client
    SSL_set_mode(ssl_,
                 SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_AUTO_RETRY);
    // What is not decrypted yet stays in input_, where decrypt looks for it
    SSL_set_read_ahead(ssl_, 0);
}

tls_stream::~tls_stream()
{
    SSL_free(ssl_);
}

boost::system::error_code
tls_stream::error_of(int result) const
{
    switch (SSL_get_error(ssl_, result)) {
        case SSL_ERROR_WANT_READ:
        case SSL_ERROR_WANT_WRITE:
            return boost::asio::error::would_block;
        case SSL_ERROR_ZERO_RETURN:
            return boost::asio::error::eof;
        default:
            break;
    }
    if (const auto error = ERR_get_error()) {
        return { static_cast<int>(error),
                 boost::asio::error::get_ssl_category() };
    }
    return boost::asio::ssl::error::unexpected_result;
}

bool
tls_stream::handshake_step(boost::system::error_code& ec)
{
    std::lock_guard<std::mutex> guard(mutex_);
    ERR_clear_error();
    const int result = SSL_connect(ssl_);
    if (result != 1) {
        ec = error_of(result);
        if (ec == boost::asio::error::would_block) {
            ec.clear();
        }
    }
    output_.swap(pending_output_);
    return result == 1;
}

void
tls_stream::put_input(std::size_t size)
{
    std::lock_guard<std::mutex> guard(mutex_);
    input_end_ += size;
}

boost::asio::mutable_buffer
tls_stream::input_space()
{
    std::lock_guard<std::mutex> guard(mutex_);
    // Only a handshake leaves something: the reader decrypts all it gets
    std::copy(input_.begin() + input_begin_,
              input_.begin() + input_end_,
              input_.begin());
    input_end_ -= input_begin_;
    input_begin_ = 0;
    return boost::asio::buffer(input_) + input_end_;
}

std::size_t
tls_stream::decrypt(void* to, std::size_t size, boost::system::error_code& ec)
{
    std::size_t done = 0;
    while (done < size) {
        const auto most = (std::min)(size - done, RECORD_SIZE + 0);
        std::lock_guard<std::mutex> guard(mutex_);
        if (input_begin_ == input_end_ && SSL_pending(ssl_) == 0) {
            ec = boost::asio::error::would_block;
            break;
        }
        ERR_clear_error();
        const int result =
          SSL_read(ssl_, static_cast<char*>(to) + done, static_cast<int>(most));
        if (result <= 0) {
            ec = error_of(result);
            break;
        }
        done += static_cast<std::size_t>(result);
    }
    return done;
}

bool
tls_stream::has_output()
{
    std::lock_guard<std::mutex> guard(mutex_);
    return !pending_output_.empty();
}

std::size_t
tls_stream::encrypt(const boost::asio::const_buffer* first,
                    const boost::asio::const_buffer* last,
                    boost::system::error_code& ec)
{
    std::size_t encrypted = 0;
    // Of the first buffer
    std::size_t offset = 0;
    while (first != last && encrypted < OUTPUT_SIZE) {
        // Small buffers go into one record together. A large one is not worth
        // the copy.
        const char* data = static_cast<const char*>(first->data()) + offset;
        auto size = (std::min)(first->size() - offset, RECORD_SIZE + 0);
        if (size < RECORD_SIZE / 2 && first + 1 != last) {
            size = 0;
            auto from = offset;
            for (const auto* b = first; b != last && size < RECORD_SIZE; ++b) {
                size += boost::asio::buffer_copy(
                  boost::asio::buffer(record_) + size, *b + from);
                from = 0;
            }
            data = reinterpret_cast<const char*>(record_.data());
        }
        if (size > 0) {
            std::lock_guard<std::mutex> guard(mutex_);
            ERR_clear_error();
            const int result = SSL_write(ssl_, data, static_cast<int>(size));
            if (result <= 0) {
                ec = error_of(result);
                break;
            }
            // A part only, if the context allows partial writes
            size = static_cast<std::size_t>(result);
        }
        encrypted += size;
        offset += size;
        while (first != last && offset >= first->size()) {
            offset -= first->size();
            ++first;
        }
    }
    return encrypted;
}

std::size_t
tls_stream::write_some(const boost::asio::const_buffer* first,
                       const boost::asio::const_buffer* last,
                       boost::system::error_code& ec)
{
    std::size_t encrypted = 0;
    if (all_sent()) {
        output_.clear();
        sent_ = 0;
        encrypted = encrypt(first, last, ec);
        std::lock_guard<std::mutex> guard(mutex_);
        output_.swap(pending_output_);
    }
    if (!all_sent()) {
        boost::system::error_code failure;
        sent_ +=
          socket_.write_some(boost::asio::buffer(output_) + sent_, failure);
        if (!ec) {
            ec = failure;
        }
    }
    return encrypted;
}

SSLSocket::SSLSocket(boost::asio::io_context& io_service,
                     write_threads& writers,
                     boost::asio::ssl::context& ssl_context,
                     const client::address& address,
                     client::config::socket_options& socket_options,
                     std::chrono::milliseconds& connect_timeout_in_millis,
                     boost::asio::ip::tcp::resolver& resolver)
  : BaseSocket<tls_stream>(resolver,
                           address,
                           socket_options,
                           io_service,
                           writers,
                           connect_timeout_in_millis,
                           ssl_context)
{
}

std::vector<SSLSocket::CipherInfo>
SSLSocket::get_ciphers()
{
    STACK_OF(SSL_CIPHER)* ciphers = SSL_get_ciphers(socket_.native_handle());
    std::vector<CipherInfo> supportedCiphers;
    for (int i = 0; i < sk_SSL_CIPHER_num(ciphers); ++i) {
        struct SSLSocket::CipherInfo info;
        const SSL_CIPHER* cipher = sk_SSL_CIPHER_value(ciphers, i);
        info.name = SSL_CIPHER_get_name(cipher);
        info.number_of_bits = SSL_CIPHER_get_bits(cipher, 0);
        info.version = SSL_CIPHER_get_version(cipher);
        char descBuf[256];
        info.description = SSL_CIPHER_description(cipher, descBuf, 256);
        supportedCiphers.push_back(info);
    }
    return supportedCiphers;
}

void
SSLSocket::post_connect(
  std::function<void(const boost::system::error_code&)> done)
{
    socket_.async_handshake(socket_strand_, std::move(done));
}

std::ostream&
operator<<(std::ostream& out, const SSLSocket::CipherInfo& info)
{
    out << "Cipher{"
           "Name: "
        << info.name << ", Bits:" << info.number_of_bits
        << ", Version:" << info.version << ", Description:" << info.description
        << "}";

    return out;
}

#endif // HZ_BUILD_WITH_SSL

TcpSocket::TcpSocket(boost::asio::io_context& io,
                     write_threads& writers,
                     const address& address,
                     client::config::socket_options& socket_options,
                     std::chrono::milliseconds& connect_timeout_in_millis,
                     boost::asio::ip::tcp::resolver& resolver)
  : BaseSocket<boost::asio::ip::tcp::socket>(resolver,
                                             address,
                                             socket_options,
                                             io,
                                             writers,
                                             connect_timeout_in_millis)
{
}

} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast

namespace std {
std::size_t
hash<std::shared_ptr<hazelcast::client::connection::Connection>>::operator()(
  const std::shared_ptr<hazelcast::client::connection::Connection>& conn)
  const noexcept
{
    if (!conn) {
        return 0;
    }
    return std::abs(conn->get_connection_id());
}
} // namespace std
