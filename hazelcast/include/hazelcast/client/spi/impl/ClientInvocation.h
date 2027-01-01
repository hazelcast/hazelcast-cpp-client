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

#include <iosfwd>
#include <memory>
#include <atomic>

#include <boost/thread/future.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/uuid/uuid.hpp>
#include <mutex>

#include <boost/smart_ptr/atomic_shared_ptr.hpp>

#include "hazelcast/util/Sync.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/internal/socket/outbound_entry.h"

#include "hazelcast/client/spi/EventHandler.h"
#include "hazelcast/client/spi/impl/invocation_anchor.h"
#include "hazelcast/client/protocol/ClientMessage.h"

#include "hazelcast/client/serialization/pimpl/compact/default_schema_service.h"
#include "hazelcast/client/spi/impl/invocation_result.h"

namespace hazelcast {
class logger;

namespace client {
class address;

namespace test {
// Exposed for testing only; granted access to private completion internals to
// deterministically reproduce the response/backup-ack completion race.
class client_invocation_test;
} // namespace test

namespace connection {
class Connection;
}

namespace spi {
class lifecycle_service;

class ClientContext;

namespace impl {
class ClientClusterServiceImpl;
class ClientInvocationServiceImpl;
class ClientExecutionServiceImpl;

namespace sequence {
class CallIdSequence;
}

/**
 * Handles the routing of a request from a Hazelcast client.
 * <p>
 * 1) Where should request be sent?<br>
 * 2) Should it be retried?<br>
 * 3) How many times is it retried?
 */
class HAZELCAST_API ClientInvocation
  : public std::enable_shared_from_this<ClientInvocation>
  , public result_owner
{
public:
    ~ClientInvocation() override;

    util::hz_thread_pool& user_executor() const override;

    util::lifetime_guard* client_guard() const override;

    static std::shared_ptr<ClientInvocation> create(
      spi::ClientContext& client_context,
      std::shared_ptr<protocol::ClientMessage>&& client_message,
      const std::string& object_name,
      int partition_id);

    static std::shared_ptr<ClientInvocation> create(
      spi::ClientContext& client_context,
      std::shared_ptr<protocol::ClientMessage>&& client_message,
      const std::string& object_name,
      const std::shared_ptr<connection::Connection>& connection = nullptr);

    static std::shared_ptr<ClientInvocation> create(
      spi::ClientContext& client_context,
      std::shared_ptr<protocol::ClientMessage>&& client_message,
      const std::string& object_name,
      boost::uuids::uuid uuid);

    /**
     * The three which take the message by reference move it into the
     * invocation, so that the request needs no allocation of its own.
     */
    static std::shared_ptr<ClientInvocation> create(
      spi::ClientContext& client_context,
      protocol::ClientMessage& client_message,
      const std::string& object_name,
      int partition_id);

    static std::shared_ptr<ClientInvocation> create(
      spi::ClientContext& client_context,
      protocol::ClientMessage& client_message,
      const std::string& object_name,
      const std::shared_ptr<connection::Connection>& connection = nullptr);

    static std::shared_ptr<ClientInvocation> create(
      spi::ClientContext& client_context,
      protocol::ClientMessage& client_message,
      const std::string& object_name,
      boost::uuids::uuid uuid);

    /**
     * A thread that waits in the get of the future needs no thread of the user
     * executor: all of them can be waiting themselves.
     */
    boost::future<protocol::ClientMessage> invoke();

    /**
     * Delivers the outcome to the given result instead of a future. Takes the
     * caller's pointer to the invocation, so that the call takes no further
     * one from the invocation itself.
     *
     * @param may_block false on a thread which receives responses: the
     * invocation then does not wait if too many are in flight, as a retry
     */
    static void invoke(std::shared_ptr<ClientInvocation> invocation,
                       const boost::shared_ptr<invocation_result>& result,
                       bool may_block = true);

    /**
     * For a call of the client itself: it does not wait or fail if too many
     * invocations are in flight.
     */
    boost::future<protocol::ClientMessage> invoke_urgent();

    static void invoke_urgent(
      const std::shared_ptr<ClientInvocation>& invocation,
      const boost::shared_ptr<invocation_result>& result);

    void run();

    virtual const std::string get_name() const;

    void notify(const std::shared_ptr<protocol::ClientMessage>& client_message);

    /**
     * As notify(client_message), for a caller that has already read the
     * correlation id and the number of backups of the response.
     */
    void notify(const std::shared_ptr<protocol::ClientMessage>& client_message,
                int64_t correlation_id,
                int8_t number_of_backups);

    void notify_exception(int64_t correlation_id, std::exception_ptr exception);

    void notify_backup();

    /**
     * The connection the request was last sent on, to compare with: it may be
     * closed and must not be used.
     */
    const connection::Connection* get_send_connection() const;

    /**
     * @return the entry of this invocation for a write queue, or null if it
     * is still in a queue from an earlier attempt
     */
    internal::socket::OutboundEntry* acquire_write_entry()
    {
        if (write_entry_.in_use.exchange(true, std::memory_order_acquire)) {
            return nullptr;
        }
        return &write_entry_;
    }

    /**
     * @return the time this invocation was created if this is its first
     * attempt, which is a moment ago, and the current time otherwise
     */
    std::chrono::steady_clock::time_point recent_time() const
    {
        return invoke_count_.load(std::memory_order_relaxed) <= 1
                 ? start_time_
                 : std::chrono::steady_clock::now();
    }

    void wait_invoked() const;

    /// @see invocation_result::is_costly_to_set
    bool is_costly_to_deliver() const { return is_costly_to_deliver_; }

    void set_send_connection(
      const std::shared_ptr<connection::Connection>& send_connection);

    std::shared_ptr<protocol::ClientMessage> get_client_message() const;

    /**
     * As get_client_message, for a caller which holds a pointer to the
     * invocation: no weak pointer has to be locked.
     */
    static std::shared_ptr<protocol::ClientMessage> client_message_of(
      const std::shared_ptr<ClientInvocation>& invocation);

    const std::shared_ptr<EventHandler<protocol::ClientMessage>>&
    get_event_handler() const;

    void set_event_handler(
      const std::shared_ptr<EventHandler<protocol::ClientMessage>>&
        event_handler);

    friend std::ostream& operator<<(std::ostream& os,
                                    const ClientInvocation& invocation);

    friend class ClientInvocationServiceImpl;

    friend class ::hazelcast::client::test::client_invocation_test;

    /** If the response is there, but not every backup ack came in time. */
    bool is_backup_timed_out(
      const std::chrono::milliseconds& backup_timeout) const;

    void detect_and_handle_backup_timeout(
      const std::chrono::milliseconds& backup_timeout);

private:
    static constexpr int MAX_FAST_INVOCATION_COUNT = 5;
    static constexpr int UNASSIGNED_PARTITION = -1;

    boost::future<void> replicate_schemas(
      std::vector<serialization::pimpl::schema> schemas);

    logger& logger_;
    lifecycle_service& lifecycle_service_;
    ClientInvocationServiceImpl& invocation_service_;
    // Keeps the execution service and the call id sequence alive
    std::shared_ptr<invocation_anchor> anchor_;
    serialization::pimpl::default_schema_service& schema_service_;
    /**
     * The request, if it was given as a shared pointer; embedded_message_ is
     * the request otherwise. A retry sends a copy of the request, because the
     * connection may still be writing it, and the copy goes to
     * replaced_message_. So the first message does not change once it was
     * sent, and it is read without a lock until a retry has happened.
     */
    std::shared_ptr<protocol::ClientMessage> first_message_;
    protocol::ClientMessage embedded_message_;
    std::atomic<bool> message_replaced_{ false };
    mutable std::mutex replaced_message_mutex_;
    std::shared_ptr<protocol::ClientMessage> replaced_message_;
    internal::socket::OutboundEntry write_entry_;
    boost::uuids::uuid uuid_;
    int partition_id_;
    std::chrono::steady_clock::time_point start_time_;
    std::chrono::milliseconds retry_pause_;
    std::string object_name_;
    std::weak_ptr<connection::Connection> connection_;
    bool bound_to_single_connection_{ false };
    std::atomic_bool invoked_or_exception_set_{ false };
    /**
     * The connection the request was last sent on. A thread may notify the
     * invocation only if it clears this field, so that only one thread does.
     * NO_CONNECTION lets a thread notify an invocation not sent yet.
     */
    std::atomic<const connection::Connection*> send_connection_{ nullptr };
    std::atomic<int32_t> send_connection_id_{ -1 };
    /**
     * The correlation id of the current request, read without the message,
     * which a retry replaces.
     */
    std::atomic<int64_t> correlation_id_{ 0 };
    std::shared_ptr<EventHandler<protocol::ClientMessage>> event_handler_;
    std::atomic<int64_t> invoke_count_;
    /**
     * Receives the outcome. The future of the caller owns the result, and the
     * result keeps this invocation alive; when the future is gone nobody waits
     * for the outcome.
     */
    boost::weak_ptr<invocation_result> result_;
    /**
     * The same result if it is needed without its future. Then it does not
     * keep this invocation alive until the outcome is there.
     */
    boost::shared_ptr<invocation_result> kept_result_;
    bool is_costly_to_deliver_{ false };
    std::atomic_bool result_delivered_{ false };
    bool urgent_;
    bool smart_routing_;

    std::atomic<int32_t> backup_acks_received_{ 0 };

    /**
     * Number of expected backups. It is set correctly as soon as the pending
     * response is set.
     */
    std::atomic<int8_t> backup_acks_expected_{ -1 };

    /**
     * Contains the pending response from the primary. It is pending because it
     * could be that backups need to complete. Note that we do not need thread
     * safety since these are only read/write from the same io thread for the
     * connection.
     */
    boost::atomic_shared_ptr<std::shared_ptr<protocol::ClientMessage>>
      pending_response_;

    /**
     * The time when the response of the primary has been received.
     */
    std::atomic<std::chrono::steady_clock::time_point>
      pending_response_received_time_;

    // Lets std::make_shared reach the private constructor, so that the
    // invocation and its reference count take one allocation.
    struct make_shared_enabler;

    ClientInvocation(
      spi::ClientContext& client_context,
      std::shared_ptr<protocol::ClientMessage>&& message,
      const std::string& name,
      int partition = UNASSIGNED_PARTITION,
      const std::shared_ptr<connection::Connection>& conn = nullptr,
      boost::uuids::uuid uuid = boost::uuids::nil_uuid());

    /// Keeps the message inside the invocation
    ClientInvocation(
      spi::ClientContext& client_context,
      protocol::ClientMessage&& message,
      const std::string& name,
      int partition = UNASSIGNED_PARTITION,
      const std::shared_ptr<connection::Connection>& conn = nullptr,
      boost::uuids::uuid uuid = boost::uuids::nil_uuid());

    struct shared_part
    {};

    /// What the two above share
    ClientInvocation(shared_part,
                     spi::ClientContext& client_context,
                     protocol::ClientMessage&& embedded_message,
                     const std::string& name,
                     int partition,
                     const std::shared_ptr<connection::Connection>& conn,
                     boost::uuids::uuid uuid);

    /**
     * The message of the current attempt, without a count on it. For the
     * thread which invokes or retries, since only a retry replaces the
     * message.
     */
    protocol::ClientMessage& current_message();

    void invoke_on_selection();

    /// @param self the pointer which the caller holds to this invocation
    void invoke_on_selection(const std::shared_ptr<ClientInvocation>& self);

    void start_invocation();

    /// @param self the pointer which the caller holds to this invocation
    void start_invocation(const std::shared_ptr<ClientInvocation>& self,
                          bool may_block = true);

    /**
     * Deliver the outcome to result_.
     * @throws boost::promise_already_satisfied if it is already delivered
     */
    void deliver(const std::shared_ptr<protocol::ClientMessage>& response);

    void deliver(boost::exception_ptr exception);

    /**
     * @param set called with may_block, returns false if it has to be
     * repeated on the user executor with may_block set
     */
    template<typename F>
    void deliver_to_result(const boost::shared_ptr<invocation_result>& result,
                           F set);

    /**
     * To be called with the outcome, before the caller sees it. From then on a
     * result which was needed without its future is like any other: the thread
     * that drops the future frees both, which is the one that allocated them.
     */
    void hand_over_to(const boost::shared_ptr<invocation_result>& result);

    bool is_bind_to_single_connection() const;

    void retry();

    bool should_retry(exception::iexception& exception);

    void execute();

    ClientInvocation(const ClientInvocation& rhs) = delete;

    void operator=(const ClientInvocation& rhs) = delete;

    std::shared_ptr<protocol::ClientMessage> copy_message();

    void set_exception(const std::exception& e,
                       boost::exception_ptr exception_ptr);

    void log_exception(exception::iexception& e);

    void erase_invocation() const;

    void complete(const std::shared_ptr<protocol::ClientMessage>& msg,
                  bool erase = true);

    void complete_with_pending_response();

    bool get_permission_to_notify(int64_t response_correlation_id);

    void notify_response(const std::shared_ptr<protocol::ClientMessage>& msg,
                         int8_t expected_backups);

    /**
     * We make sure that this method can not be called from multiple threads
     * per invocation at the same time.
     * Only ones that can set a null on `send_connection` can notify the
     * invocation.
     */
    void notify_exception_with_owned_permission(std::exception_ptr exception);

    /// Before the invocation is started
    static void set_result(const std::shared_ptr<ClientInvocation>& self,
                           const boost::shared_ptr<invocation_result>& result);
};
} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
