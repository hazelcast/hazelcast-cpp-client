/*
 * Copyright (c) 2008-2021, Hazelcast, Inc. All Rights Reserved.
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

#include <cstring>
#include <type_traits>

#include "hazelcast/client/connection/ClientConnectionManagerImpl.h"
#include "hazelcast/client/protocol/codec/codecs.h"
#include "hazelcast/client/protocol/codec/builtin/sql_page_codec.h"
#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/client/spi/impl/ClientInvocation.h"
#include "hazelcast/client/sql/impl/query_id.h"
#include "hazelcast/client/sql/sql_column_metadata.h"
#include "hazelcast/client/sql/sql_column_type.h"
#include "hazelcast/client/sql/sql_result.h"
#include "hazelcast/client/sql/sql_statement.h"
#include "hazelcast/client/sql/hazelcast_sql_exception.h"
#include "hazelcast/client/sql/sql_service.h"
#include "hazelcast/client/hazelcast_client.h"
#include "hazelcast/client/sql/impl/query_utils.h"
#include "hazelcast/client/sql/impl/sql_error_code.h"
#include "hazelcast/client/sql/sql_row_metadata.h"
#include "hazelcast/client/sql/sql_page.h"
#include "hazelcast/util/finally.h"

namespace hazelcast {
namespace client {
namespace sql {

sql_service::sql_service(client::spi::ClientContext& context)
  : client_context_(context)
{
    is_smart_routing_ = client_context_.get_client_config()
                          .get_network_config()
                          .is_smart_routing();

    const auto& client_properties = client_context_.get_client_properties();
    const int32_t partition_arg_cache_size = client_properties.get_integer(
      client_properties.partition_arg_cache_size());
    const int32_t partition_arg_cache_threshold =
      partition_arg_cache_size + std::min(partition_arg_cache_size / 10, 50);
    partition_argument_index_cache_ =
      std::make_shared<impl::read_optimized_lru_cache<std::string, int32_t>>(
        partition_arg_cache_size, partition_arg_cache_threshold);
}

/**
 * For what the application can keep longer than the client: the connection and,
 * destroyed after it, the owner of the io_context that the connection uses.
 */
struct sql_service::held_connection
{
    std::shared_ptr<connection::ClientConnectionManagerImpl> connection_manager;
    std::shared_ptr<connection::Connection> connection;
};

sql_service::held_connection
sql_service::hold(std::shared_ptr<connection::Connection> connection)
{
    return { client_context_.get_connection_manager().shared_from_this(),
             std::move(connection) };
}

struct sql_service::execute_decoder
{
    using observes_arrival = void;

    void arrived(protocol::ClientMessage& message);
    boost::exception_ptr failed(const boost::exception_ptr& exception);
    void unread(protocol::ClientMessage& message);
    std::shared_ptr<sql_result> operator()(protocol::ClientMessage& message);

    /// For make_shared: the constructor of sql_result is private
    struct result final : sql_result
    {
        template<typename... Args>
        explicit result(Args&&... args)
          : sql_result(std::forward<Args>(args)...)
        {
        }
    };

    sql_service* service;
    held_connection held;
    impl::query_id id;
    int32_t cursor_buffer_size;
    std::string query;
    /// The index with which the request was routed
    int32_t argument_index;
    std::weak_ptr<std::atomic<int32_t>> statement_argument_index;
};

struct sql_service::page_decoder
{
    using observes_arrival = void;

    void arrived(protocol::ClientMessage& message);
    boost::exception_ptr failed(const boost::exception_ptr& exception);
    void unread(protocol::ClientMessage&) {}
    std::shared_ptr<sql_page> operator()(protocol::ClientMessage& message);

    std::shared_ptr<sql_result> result;
    std::shared_ptr<sql_row_metadata> row_metadata;
    serialization::pimpl::SerializationService* serialization_service;
    /// Of the page iterator, which may be gone
    std::weak_ptr<sql_result::page_iterator::fetch_state> state;
};

sql::impl::query_id
sql_service::create_query_id(
  const std::shared_ptr<connection::Connection>& query_conn)
{
    auto local_id = impl::query_utils::next_local_id(
      client_id(), [this]() { return client_context_.random_uuid(); });
    auto member_id = query_conn->get_remote_uuid();

    return { member_id, local_id };
}

boost::future<std::shared_ptr<sql_result>>
sql_service::execute(const sql_statement& statement)
{
    return execute(statement, statement.sql());
}

boost::future<std::shared_ptr<sql_result>>
sql_service::execute(const sql_statement& statement, std::string query)
{
    // The query and its result refer to the service of the client, since they
    // may live longer than a copy such as `auto sql = client.get_sql()`
    auto& original =
      client_context_.get_hazelcast_client_implementation()->get_sql();
    if (&original != this) {
        return original.execute(statement, std::move(query));
    }

    using protocol::ClientMessage;

    auto statement_par_arg_index_ptr = statement.partition_argument_index();
    int32_t statement_par_arg_index = statement_par_arg_index_ptr != nullptr
                                        ? statement_par_arg_index_ptr->load()
                                        : -1;

    auto arg_index =
      statement_par_arg_index != -1
        ? statement_par_arg_index
        : (partition_argument_index_cache_->get_or_default(query, -1));

    auto partition_id = extract_partition_id(statement, arg_index);
    std::shared_ptr<connection::Connection> query_conn =
      partition_id ? query_connection(partition_id.value())
                   : query_connection();

    sql::impl::query_id qid = create_query_id(query_conn);

    auto request = protocol::codec::sql_execute_encode(
      query,
      statement.serialized_parameters_,
      static_cast<int64_t>(statement.timeout().count()),
      static_cast<int32_t>(statement.cursor_buffer_size()),
      statement.schema() ? &statement.schema().value() : nullptr,
      static_cast<byte>(statement.expected_result_type()),
      qid,
      false);

    auto invocation = spi::impl::ClientInvocation::create(
      client_context_, request, "", query_conn);
    // The pointers to the connection and to its manager are handed on to the
    // result and not copied: all threads count on the same few of these
    auto result = spi::impl::make_decoded_result<std::shared_ptr<sql_result>>(
      execute_decoder{ this,
                       hold(std::move(query_conn)),
                       qid,
                       statement.cursor_buffer_size(),
                       std::move(query),
                       arg_index,
                       statement_par_arg_index_ptr },
      client_context_.get_lifetime_guard());
    spi::impl::ClientInvocation::invoke(std::move(invocation), result);
    return spi::impl::future_of(std::move(result));
}

void
sql_service::execute_decoder::arrived(protocol::ClientMessage& message)
{
    try {
        auto response = decode_execute_header(message);
        if (message.next_frame_is_null_frame()) {
            // An update count or an error: short, and the error has to be the
            // exception of the future once that is ready
            decode_execute_body(message, response);
            if (response.error) {
                BOOST_THROW_EXCEPTION(sql::hazelcast_sql_exception(
                  "sql_service::handle_execute_response",
                  std::move(response.error->originating_member_id),
                  response.error->code,
                  std::move(response.error->message),
                  std::move(response.error->suggestion)));
            }
        }
        service->update_partition_argument_index(
          query,
          argument_index,
          response.partition_argument_index,
          statement_argument_index);
    } catch (const std::exception& e) {
        service->rethrow(e, held.connection);
    }
}

boost::exception_ptr
sql_service::execute_decoder::failed(const boost::exception_ptr& exception)
{
    try {
        try {
            boost::rethrow_exception(exception);
        } catch (const std::exception& e) {
            service->rethrow(e, held.connection);
        }
    } catch (...) {
        return boost::current_exception();
    }
    return exception;
}

void
sql_service::execute_decoder::unread(protocol::ClientMessage& message)
{
    // The destructor of the result closes the cursor
    (*this)(message);
}

std::shared_ptr<sql_result>
sql_service::execute_decoder::operator()(protocol::ClientMessage& message)
{
    try {
        auto response = decode_execute_header(message);
        decode_execute_body(message, response);
        if (response.first_page) {
            response.first_page->keep_message(message);
        }
        // Nothing throws once the constructor has the connection, so the
        // handler below still finds it
        return std::make_shared<result>(&service->client_context_,
                                        service,
                                        std::move(held.connection_manager),
                                        std::move(held.connection),
                                        id,
                                        response.update_count,
                                        std::move(response.row_metadata),
                                        std::move(response.first_page),
                                        cursor_buffer_size);
    } catch (const std::exception& e) {
        service->rethrow(e, held.connection);
        throw;
    }
}

boost::future<void>
sql_service::close(const std::shared_ptr<connection::Connection>& connection,
                   impl::query_id id)
{
    auto close_message = protocol::codec::sql_close_encode(id);

    // The application can keep the future longer than the client
    auto held = hold(connection);
    auto result = spi::impl::make_handled_result<void>(
      [](protocol::ClientMessage&) {},
      [this, held](const boost::exception_ptr& exception) {
          try {
              boost::rethrow_exception(exception);
          } catch (const exception::iexception& e) {
              rethrow(e, held.connection);
          }
      });
    auto future = spi::impl::future_of(result);
    spi::impl::ClientInvocation::invoke(
      spi::impl::ClientInvocation::create(
        client_context_, close_message, "", connection),
      result);
    return future;
}

void
sql_service::close_quietly(
  const std::shared_ptr<connection::Connection>& connection,
  impl::query_id id)
{
    auto log = [this, id]() {
        HZ_LOG(client_context_.get_logger(),
               info,
               (boost::format("Exception while closing the query result. Query "
                              "id: %1%") %
                id)
                 .str());
    };
    try {
        close(connection, id)
          .then(boost::launch::sync, [log](boost::future<void> f) {
              if (f.has_exception()) {
                  log();
              }
          });
    } catch (...) {
        log();
    }
}

sql_service::sql_execute_response_parameters
sql_service::decode_execute_header(protocol::ClientMessage& msg)
{
    static constexpr size_t RESPONSE_UPDATE_COUNT_FIELD_OFFSET =
      protocol::ClientMessage::RESPONSE_HEADER_LEN;
    static constexpr size_t RESPONSE_IS_INFINITE_ROWS_FIELD_OFFSET =
      RESPONSE_UPDATE_COUNT_FIELD_OFFSET + protocol::ClientMessage::INT64_SIZE;

    static constexpr size_t RESPONSE_PARTITION_ARGUMENT_INDEX_FIELD_OFFSET =
      RESPONSE_IS_INFINITE_ROWS_FIELD_OFFSET +
      protocol::ClientMessage::BOOL_SIZE;

    sql_execute_response_parameters response;

    auto initial_frame_header = msg.read_frame_header();
    msg.rd_ptr(protocol::ClientMessage::RESPONSE_HEADER_LEN -
               protocol::ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS);

    response.update_count = msg.get<int64_t>();

    auto frame_len = static_cast<int32_t>(initial_frame_header.frame_len);
    if (frame_len >=
        static_cast<int32_t>(RESPONSE_IS_INFINITE_ROWS_FIELD_OFFSET +
                             protocol::ClientMessage::BOOL_SIZE)) {
        response.is_infinite_rows = msg.get<bool>();
        response.is_infinite_rows_exist = true;

        uint32_t skip_frame_len =
          static_cast<int32_t>(RESPONSE_IS_INFINITE_ROWS_FIELD_OFFSET +
                               protocol::ClientMessage::BOOL_SIZE);
        if (frame_len >= static_cast<int32_t>(
                           RESPONSE_PARTITION_ARGUMENT_INDEX_FIELD_OFFSET +
                           protocol::ClientMessage::INT32_SIZE)) {
            response.partition_argument_index = msg.get<int32_t>();
            response.is_partition_argument_index_exists = true;
            skip_frame_len += protocol::ClientMessage::INT32_SIZE;
        } else {
            response.is_partition_argument_index_exists = false;
        }

        // skip initial_frame
        msg.rd_ptr(frame_len - skip_frame_len);
    } else {
        response.is_infinite_rows_exist = false;
        // skip initial_frame
        msg.rd_ptr(static_cast<std::size_t>(frame_len) -
                   RESPONSE_IS_INFINITE_ROWS_FIELD_OFFSET);
    }

    return response;
}

void
sql_service::decode_execute_body(protocol::ClientMessage& msg,
                                 sql_execute_response_parameters& response)
{
    auto column_metadata = msg.get_nullable<std::vector<sql_column_metadata>>();
    if (column_metadata) {
        response.row_metadata = std::make_shared<sql_row_metadata>(
          std::move(column_metadata.value()));
    }
    if (msg.next_frame_is_null_frame()) {
        msg.skip_frame();
    } else {
        response.first_page = protocol::codec::builtin::sql_page_codec::decode(
          msg, response.row_metadata);
    }

    response.error = msg.get_nullable<impl::sql_error>();
}

void
sql_service::update_partition_argument_index(
  const std::string& sql_query,
  int32_t original_index,
  int32_t index,
  const std::weak_ptr<std::atomic<int32_t>>& statement_index)
{
    if (!is_smart_routing_ || index == original_index) {
        return;
    }
    if (index == -1) {
        partition_argument_index_cache_->remove(sql_query);
        return;
    }
    partition_argument_index_cache_->put(sql_query, index);
    if (auto argument_index = statement_index.lock()) {
        argument_index->store(index);
    }
}

std::shared_ptr<connection::Connection>
sql_service::query_connection()
{
    std::shared_ptr<connection::Connection> connection;
    try {
        auto& cs = client_context_.get_client_cluster_service();
        connection =
          client_context_.get_connection_manager().connection_for_sql(
            [&]() {
                return cs.visit_members(
                  impl::query_utils::member_of_same_larger_version_group);
            },
            [&](boost::uuids::uuid id) { return cs.get_member(id); });

        if (!connection) {
            try {
                throw exception::query(
                  static_cast<int32_t>(
                    impl::sql_error_code::CONNECTION_PROBLEM),
                  "Client is not connected");
            } catch (const exception::query& e) {
                rethrow(e);
            }
        }

    } catch (const std::exception& e) {
        rethrow(e);
    }

    return connection;
}

std::shared_ptr<connection::Connection>
sql_service::query_connection(int32_t partition_id)
{
    std::shared_ptr<connection::Connection> connection;
    try {
        const auto node_id =
          client_context_.get_partition_service().get_partition_owner(
            partition_id);

        if (node_id.is_nil()) {
            return query_connection();
        }

        connection =
          client_context_.get_connection_manager().get_connection(node_id);

        if (connection == nullptr) {
            return query_connection();
        }
    } catch (const std::exception& e) {
        rethrow(e);
    }

    return connection;
}

boost::optional<int32_t>
sql_service::extract_partition_id(const sql_statement& statement,
                                  int32_t arg_index) const
{
    if (!is_smart_routing_) {
        return boost::none;
    }

    if (statement.serialized_parameters_.size() == 0) {
        return boost::none;
    }

    if (arg_index >=
          static_cast<int32_t>(statement.serialized_parameters_.size()) ||
        arg_index < 0) {
        return boost::none;
    }

    const auto& key = statement.serialized_parameters_[arg_index];

    return client_context_.get_partition_service().get_partition_id(key);
}

void
sql_service::rethrow(const std::exception& e)
{
    // Make sure that access_control is thrown as a top-level exception
    try {
        std::rethrow_if_nested(e);
    } catch (exception::access_control&) {
        throw;
    } catch (...) {
        impl::query_utils::throw_public_exception(std::current_exception(),
                                                  client_id());
    }

    impl::query_utils::throw_public_exception(std::current_exception(),
                                              client_id());
}

void
sql_service::rethrow(const std::exception& cause,
                     const std::shared_ptr<connection::Connection>& connection)
{
    if (!connection->is_alive()) {
        auto msg = (boost::format("Cluster topology changed while a query was "
                                  "executed: Member cannot be reached: %1%") %
                    connection->get_remote_address())
                     .str();
        return impl::query_utils::throw_public_exception(
          std::make_exception_ptr(exception::query(
            static_cast<int32_t>(impl::sql_error_code::CONNECTION_PROBLEM),
            msg,
            std::make_exception_ptr(cause))),
          client_id());
    }

    return rethrow(cause);
}

boost::uuids::uuid
sql_service::client_id()
{
    return client_context_.get_connection_manager().get_client_uuid();
}

boost::future<std::shared_ptr<sql_page>>
sql_service::fetch_page(
  const impl::query_id& q_id,
  int32_t cursor_buffer_size,
  const std::shared_ptr<connection::Connection>& connection,
  page_decoder decoder)
{
    auto request_message =
      protocol::codec::sql_fetch_encode(q_id, cursor_buffer_size);

    auto result = spi::impl::make_decoded_result<std::shared_ptr<sql_page>>(
      std::move(decoder), client_context_.get_lifetime_guard());
    spi::impl::ClientInvocation::invoke(
      spi::impl::ClientInvocation::create(
        client_context_, request_message, "", connection),
      result);
    return spi::impl::future_of(std::move(result));
}

void
sql_service::page_decoder::arrived(protocol::ClientMessage& message)
{
    util::finally fetched([this]() {
        if (auto s = state.lock()) {
            s->in_progress = false;
        }
    });

    // empty initial frame
    message.skip_frame();

    if (message.next_frame_is_null_frame()) {
        message.skip_frame();
        auto error = message.get_nullable<impl::sql_error>();
        if (error) {
            throw hazelcast_sql_exception(
              "sql_service::handle_fetch_response_error",
              error->originating_member_id,
              error->code,
              error->message,
              error->suggestion);
        }
    }

    result->check_closed();

    bool is_last =
      protocol::codec::builtin::sql_page_codec::decode_is_last(message);
    if (is_last) {
        result->last_page_received_ = true;
    }
    if (auto s = state.lock()) {
        s->last = is_last;
    }
}

boost::exception_ptr
sql_service::page_decoder::failed(const boost::exception_ptr& exception)
{
    if (auto s = state.lock()) {
        s->in_progress = false;
    }
    try {
        try {
            boost::rethrow_exception(exception);
        } catch (exception::iexception&) {
            impl::query_utils::throw_public_exception(
              std::current_exception(), result->service_->client_id());
        }
    } catch (...) {
        return boost::current_exception();
    }
    return exception;
}

std::shared_ptr<sql_page>
sql_service::page_decoder::operator()(protocol::ClientMessage& message)
{
    try {
        // empty initial frame
        message.skip_frame();
        auto page = protocol::codec::builtin::sql_page_codec::decode(
          message, row_metadata);
        page->keep_message(message);
        page->serialization_service(serialization_service,
                                    result->client_guard_);
        return page;
    } catch (exception::iexception&) {
        impl::query_utils::throw_public_exception(
          std::current_exception(), result->service_->client_id());
        throw;
    }
}

constexpr std::chrono::milliseconds sql_statement::TIMEOUT_NOT_SET;
constexpr std::chrono::milliseconds sql_statement::TIMEOUT_DISABLED;
constexpr std::chrono::milliseconds sql_statement::DEFAULT_TIMEOUT;
constexpr int32_t sql_statement::DEFAULT_CURSOR_BUFFER_SIZE;

sql_statement::sql_statement(hazelcast_client& client, std::string query)
  : serialized_parameters_{}
  , cursor_buffer_size_{ DEFAULT_CURSOR_BUFFER_SIZE }
  , timeout_{ TIMEOUT_NOT_SET }
  , expected_result_type_{ sql_expected_result_type::any }
  , schema_{}
  , partition_argument_index_{ std::make_shared<std::atomic<int32_t>>(-1) }
  , serialization_service_(
      spi::ClientContext(client).get_serialization_service())
{
    sql(std::move(query));
}

sql_statement::sql_statement(spi::ClientContext& client_context,
                             std::string query)
  : serialized_parameters_{}
  , cursor_buffer_size_{ DEFAULT_CURSOR_BUFFER_SIZE }
  , timeout_{ TIMEOUT_NOT_SET }
  , expected_result_type_{ sql_expected_result_type::any }
  , schema_{}
  , partition_argument_index_{ nullptr }
  , serialization_service_(client_context.get_serialization_service())
{
    sql(std::move(query));
}

const std::string&
sql_statement::sql() const
{
    return sql_;
}

sql_statement&
sql_statement::sql(std::string sql_string)
{
    util::Preconditions::check_not_empty(sql_string, "SQL cannot be empty");

    sql_ = std::move(sql_string);

    return *this;
}

sql_statement&
sql_statement::clear_parameters()
{
    serialized_parameters_.clear();

    return *this;
}

int32_t
sql_statement::cursor_buffer_size() const
{
    return cursor_buffer_size_;
}

sql_statement&
sql_statement::cursor_buffer_size(int32_t size)
{
    util::Preconditions::check_positive(
      size,
      (boost::format("Cursor buffer size must be positive: %s") % size).str());
    cursor_buffer_size_ = size;

    return *this;
}

std::chrono::milliseconds
sql_statement::timeout() const
{
    return timeout_;
}

sql_statement&
sql_statement::timeout(std::chrono::milliseconds timeout)
{
    auto timeout_msecs = timeout.count();
    if (timeout_msecs < 0 && timeout != TIMEOUT_NOT_SET) {
        throw exception::illegal_argument(
          "sql_statement::timeout(std::chrono::milliseconds timeout)",
          (boost::format("Timeout must be non-negative or -1: %1% msecs") %
           timeout_msecs)
            .str());
    }

    timeout_ = timeout;

    return *this;
}

const boost::optional<std::string>&
sql_statement::schema() const
{
    return schema_;
}

sql_statement&
sql_statement::schema(boost::optional<std::string> schema)
{
    schema_ = std::move(schema);
    return *this;
}

sql::sql_expected_result_type
sql_statement::expected_result_type() const
{
    return expected_result_type_;
}

sql_statement&
sql_statement::expected_result_type(sql::sql_expected_result_type type)
{
    expected_result_type_ = type;
    return *this;
}

std::shared_ptr<std::atomic<int32_t>>
sql_statement::partition_argument_index() const
{
    return partition_argument_index_;
}

sql_statement&
sql_statement::partition_argument_index(int32_t partition_argument_index)
{
    if (partition_argument_index < -1) {
        BOOST_THROW_EXCEPTION(client::exception::illegal_argument(
          "The argument index must be >=0, or -1"));
    }
    *partition_argument_index_ = partition_argument_index;
    return *this;
}

hazelcast_sql_exception::hazelcast_sql_exception(
  std::string source,
  boost::uuids::uuid originating_member_id,
  int32_t code,
  boost::optional<std::string> message,
  boost::optional<std::string> suggestion,
  std::exception_ptr cause)
  : hazelcast_(std::move(source),
               message ? std::move(message).value() : "",
               "",
               std::move(cause))
  , originating_member_id_(std::move(originating_member_id))
  , code_(code)
  , suggestion_(std::move(suggestion))
{
}

const boost::uuids::uuid&
hazelcast_sql_exception::originating_member_id() const
{
    return originating_member_id_;
}

int32_t
hazelcast_sql_exception::code() const
{
    return code_;
}

const boost::optional<std::string>&
hazelcast_sql_exception::suggestion() const
{
    return suggestion_;
}

namespace impl {

std::ostream&
operator<<(std::ostream& os, const query_id& id)
{
    os << "query_id{member_id: " << boost::uuids::to_string(id.member_id)
       << " local_id: " << boost::uuids::to_string(id.local_id) << "}";
    return os;
}

void
query_utils::throw_public_exception(std::exception_ptr exc,
                                    boost::uuids::uuid id)
{
    try {
        std::rethrow_exception(exc);
    } catch (hazelcast_sql_exception&) {
        throw;
    } catch (exception::query& e) {
        auto originating_member_id = e.originating_member_uuid();
        if (originating_member_id.is_nil()) {
            originating_member_id = id;
        }

        throw hazelcast_sql_exception("query_utils::throw_public_exception",
                                      originating_member_id,
                                      e.code(),
                                      e.get_message(),
                                      e.suggestion(),
                                      exc);
    } catch (exception::iexception& ie) {
        throw hazelcast_sql_exception(
          "query_utils::throw_public_exception",
          id,
          static_cast<int32_t>(sql_error_code::GENERIC),
          ie.get_message(),
          boost::none,
          exc);
    }
}

boost::optional<boost::uuids::uuid>
query_utils::member_of_same_larger_version_group(
  const std::vector<const member*>& members)
{
    // The members should have at most 2 different version (ignoring the patch
    // version). Find a random member from the larger same-version group.

    const auto same_group = [](const member::version& a,
                               const member::version& b) {
        return a.major == b.major && a.minor == b.minor;
    };

    // we don't use 2-element array to save on litter
    boost::optional<member::version> version0;
    boost::optional<member::version> version1;
    size_t count0 = 0;
    size_t count1 = 0;

    for (const auto* m : members) {
        if (m->is_lite_member()) {
            continue;
        }
        auto v = m->get_version();
        if (!version0 || same_group(*version0, v)) {
            version0 = v;
            ++count0;
        } else if (!version1 || same_group(*version1, v)) {
            version1 = v;
            ++count1;
        } else {
            throw exception::runtime(
              "query_utils::member_of_same_larger_version_group",
              (boost::format(
                 "More than 2 distinct member versions found: %1%, %2%, %3%") %
               *version0 % *version1 % v)
                .str());
        }
    }

    assert(count1 == 0 || count0 > 0);

    // no data members
    if (count0 == 0) {
        return boost::none;
    }

    size_t count;
    member::version version;
    if (count0 > count1 || (count0 == count1 && *version0 > *version1)) {
        count = count0;
        version = *version0;
    } else {
        count = count1;
        version = *version1;
    }

    // otherwise return a random member from the larger group
    // Seeded, for otherwise the first query of every thread would go to the
    // same member
    static thread_local std::mt19937 generator{ std::random_device{}() };
    std::uniform_int_distribution<int> distribution(0, (int)(count - 1));
    auto random_member_index = distribution(generator);
    for (const auto* m : members) {
        if (!m->is_lite_member() && same_group(m->get_version(), version)) {
            random_member_index--;
            if (random_member_index < 0) {
                return m->get_uuid();
            }
        }
    }

    throw exception::runtime("query_utils::member_of_same_larger_version_group",
                             "should never get here");
}

boost::uuids::uuid
query_utils::next_local_id(
  const boost::uuids::uuid& client_id,
  const std::function<boost::uuids::uuid()>& random_uuid)
{
    struct thread_ids
    {
        boost::uuids::uuid client;
        boost::uuids::uuid first;
        uint32_t count;
    };
    // The destructor of a static object may query when the thread_local objects
    // are destroyed already
    static_assert(std::is_trivially_destructible<thread_ids>::value,
                  "it can be used until the process ends");
    static thread_local thread_ids ids{};

    // A process that was forked has the ids of the thread that forked it, but
    // its clients are others
    if (ids.count == 0 || ids.client != client_id) {
        ids.first = random_uuid();
        ids.client = client_id;
        ids.count = 0;
    }

    // The other 12 bytes are the ones of this thread and client alone
    auto id = ids.first;
    std::memcpy(id.begin() + 12, &ids.count, sizeof(ids.count));
    ++ids.count;
    return id;
}

} // namespace impl

sql_result::sql_result(
  spi::ClientContext* client_context,
  sql_service* service,
  std::shared_ptr<connection::ClientConnectionManagerImpl> connection_manager,
  std::shared_ptr<connection::Connection> connection,
  impl::query_id id,
  int64_t update_count,
  std::shared_ptr<sql_row_metadata> row_metadata,
  std::shared_ptr<sql_page> first_page,
  int32_t cursor_buffer_size)
  : client_guard_(client_context->get_lifetime_guard())
  , user_executor_(
      client_context->get_client_execution_service().share_user_executor())
  , client_context_(client_context)
  , service_(service)
  , serialization_service_(&client_context->get_serialization_service())
  , connection_manager_(std::move(connection_manager))
  , connection_(std::move(connection))
  , query_id_(id)
  , update_count_(update_count)
  , row_metadata_(std::move(row_metadata))
  , first_page_(std::move(first_page))
  , iterator_requested_(false)
  , closed_(false)
  , last_page_received_(false)
  , cursor_buffer_size_(cursor_buffer_size)
{
    if (row_metadata_) {
        assert(first_page_);
        first_page_->row_metadata(row_metadata_);
        first_page_->serialization_service(serialization_service_,
                                           client_guard_);
        update_count_ = -1;
        last_page_received_ = first_page_->last();
    } else {
        closed_ = true;
    }
}

int64_t
sql_result::update_count() const
{
    return update_count_;
}

bool
sql_result::row_set() const
{
    return update_count() == -1;
}

sql_result::page_iterator
sql_result::iterator()
{
    check_closed();

    if (!first_page_) {
        BOOST_THROW_EXCEPTION(exception::illegal_state(
          "sql_result::iterator", "This result contains only update count"));
    }

    if (iterator_requested_) {
        BOOST_THROW_EXCEPTION(exception::illegal_state(
          "sql_result::page_iterator", "Iterator can be requested only once"));
    }

    iterator_requested_ = true;

    return { shared_from_this(), first_page_ };
}

sql_result::page_iterator_sync
sql_result::pbegin(std::chrono::milliseconds timeout)
{
    return page_iterator_sync{ iterator(), timeout };
}

sql_result::page_iterator_sync
sql_result::pend()
{
    return page_iterator_sync{};
}

sql_result::row_iterator_sync
sql_result::begin(std::chrono::milliseconds timeout)
{
    return row_iterator_sync{ pbegin(timeout) };
}

sql_result::row_iterator_sync
sql_result::end()
{
    return row_iterator_sync{};
}

void
sql_result::check_closed() const
{
    if (closed_) {
        impl::query_utils::throw_public_exception(
          std::make_exception_ptr(exception::query(
            static_cast<int32_t>(impl::sql_error_code::CANCELLED_BY_USER),
            "Query was cancelled by the user")),
          connection_manager_->get_client_uuid());
    }
}

sql_result::row_iterator_sync::row_iterator_sync(page_iterator_sync&& iterator)
  : iterator_{ std::move(iterator) }
  , row_idx_{}
{
}

void
sql_result::row_iterator_sync::set_timeout(std::chrono::milliseconds timeout)
{
    iterator_.set_timeout(timeout);
}

std::chrono::milliseconds
sql_result::row_iterator_sync::timeout() const
{
    return iterator_.timeout();
}

void
sql_result::row_iterator_sync::skip_empty_pages() const
{
    // only the first row of a page can be missing
    while (row_idx_ == 0 && iterator_ != page_iterator_sync{} &&
           iterator_.page()->rows().empty()) {
        ++iterator_;
    }
}

const sql_page::sql_row&
sql_result::row_iterator_sync::operator*() const
{
    skip_empty_pages();

    return iterator_.page()->rows().at(row_idx_);
}

const sql_page::sql_row*
sql_result::row_iterator_sync::operator->() const
{
    return &(operator*());
}

sql_result::row_iterator_sync&
sql_result::row_iterator_sync::operator++()
{
    // An empty page has no row to leave. If the next page does not arrive in
    // time, the iterator stays as it was.
    if (iterator_ != page_iterator_sync{} &&
        !iterator_.page()->rows().empty()) {
        ++row_idx_;
    }

    while (iterator_ != page_iterator_sync{} &&
           row_idx_ >= iterator_.page()->rows().size()) {
        ++iterator_;
        row_idx_ = 0;
    }

    return *this;
}

bool
operator==(const sql_result::row_iterator_sync& x,
           const sql_result::row_iterator_sync& y)
{
    // an empty first page does not tell if there is a row
    x.skip_empty_pages();
    y.skip_empty_pages();

    return x.iterator_ == y.iterator_;
}

bool
operator!=(const sql_result::row_iterator_sync& x,
           const sql_result::row_iterator_sync& y)
{
    return !(x == y);
}

boost::future<void>
sql_result::close()
{
    if (closed_) {
        return spi::impl::ready_void_future(user_executor_);
    }

    auto release_resources = [this]() {
        {
            std::lock_guard<std::mutex> guard{ mtx_ };
            closed_ = true;

            connection_.reset();
        }

        row_metadata_.reset();
        first_page_.reset();
    };

    if (last_page_received_ || client_guard_->is_closed()) {
        // The member closed the cursor when it sent the last page, or when the
        // client disconnected
        release_resources();
        return spi::impl::ready_void_future(user_executor_);
    }

    try {
        auto f = service_->close(connection_, query_id_);

        release_resources();

        return f;
    } catch (const std::exception& e) {
        release_resources();

        service_->rethrow(e);
    }

    // This should not be reached.
    return spi::impl::ready_void_future(user_executor_);
}

boost::future<std::shared_ptr<sql_page>>
sql_result::fetch_page(const page_iterator& iterator)
{
    std::lock_guard<std::mutex> guard{ mtx_ };

    check_closed();

    if (client_guard_->is_closed()) {
        iterator.state_->in_progress = false;
        return spi::impl::on_user_executor(
          boost::make_exceptional_future<std::shared_ptr<sql_page>>(
            hazelcast_sql_exception(
              "sql_result::fetch_page",
              connection_manager_->get_client_uuid(),
              static_cast<int32_t>(impl::sql_error_code::GENERIC),
              std::string("The client is destroyed"),
              boost::none,
              std::make_exception_ptr(exception::hazelcast_client_not_active(
                "sql_result::fetch_page", "The client is destroyed")))),
          user_executor_);
    }

    return service_->fetch_page(query_id_,
                                cursor_buffer_size_,
                                connection_,
                                { shared_from_this(),
                                  iterator.row_metadata_,
                                  iterator.serialization_,
                                  iterator.state_ });
}

const sql_row_metadata&
sql_result::row_metadata() const
{
    if (!row_metadata_) {
        throw exception::illegal_state(
          "sql_result::row_metadata", "This result contains only update count");
    }

    return *row_metadata_;
}

sql_result::~sql_result()
{
    if (closed_ || last_page_received_ || client_guard_->is_closed()) {
        return;
    }

    // The last owner may be the thread which received a response, for a future
    // that was dropped. That thread must not make a call, since a call may wait
    // for others to complete.
    try {
        auto& executor =
          client_context_->get_client_execution_service().get_user_executor();
        if (executor.closed()) {
            return;
        }
        auto* service = service_;
        auto connection = connection_;
        auto id = query_id_;
        // If the pool closes just now, this thread makes the call, which fails
        // at once then
        executor.submit([service, connection, id]() {
            service->close_quietly(connection, id);
        });
    } catch (...) {
        // no memory for the task: the member closes the cursor when the client
        // disconnects
    }
}

sql_result::page_iterator::page_iterator(std::shared_ptr<sql_result> result,
                                         std::shared_ptr<sql_page> first_page)
  : state_{ std::make_shared<fetch_state>() }
  , row_metadata_{ result->row_metadata_ }
  , serialization_(result->serialization_service_)
  , result_{ std::move(result) }
  , first_page_(std::move(first_page))
{
}

std::shared_ptr<sql_page>
sql_result::page_iterator::take_first_page()
{
    result_->check_closed();

    // The result has given it all that it needs
    auto page = std::move(first_page_);
    if (page) {
        state_->last = page->last();
    }
    return page;
}

boost::future<std::shared_ptr<sql_page>>
sql_result::page_iterator::next()
{
    if (auto page = take_first_page()) {
        return spi::impl::ready_future(std::move(page),
                                       result_->user_executor_);
    }

    if (state_->in_progress) {
        BOOST_THROW_EXCEPTION(
          exception::illegal_access("sql_result::page_iterator::next",
                                    "Fetch page operation is already in "
                                    "progress so next must not be called."));
    }

    if (state_->last) {
        BOOST_THROW_EXCEPTION(exception::no_such_element(
          "sql_result::page_iterator::next",
          "Last page is already retrieved so there are no more pages."));
    }

    state_->in_progress = true;

    return result_->fetch_page(*this);
}

bool
sql_result::page_iterator::has_next() const
{
    result_->check_closed();
    return !state_->last;
}

sql_result::page_iterator_sync::non_copyables::non_copyables(
  page_iterator&& iter)
  : preloaded_page_{}
  , iter_{ std::move(iter) }
{
}

sql_result::page_iterator_sync::page_iterator_sync(
  page_iterator&& iter,
  std::chrono::milliseconds timeout)
  : block_(std::make_shared<non_copyables>(std::move(iter)))
  , current_{ block_->iter_.take_first_page() }
  , timeout_{ timeout }
{
    if (block_->iter_.has_next()) {
        block_->preloaded_page_ = block_->iter_.next();
    }
}

void
sql_result::page_iterator_sync::set_timeout(std::chrono::milliseconds t)
{
    timeout_ = t;
}

std::chrono::milliseconds
sql_result::page_iterator_sync::timeout() const
{
    return timeout_;
}

bool
operator==(const sql_result::page_iterator_sync& x,
           const sql_result::page_iterator_sync& y)
{
    return !x.block_ && !y.block_;
}

bool
operator!=(const sql_result::page_iterator_sync& x,
           const sql_result::page_iterator_sync& y)
{
    return !(x == y);
}

sql_result::page_iterator_sync&
sql_result::page_iterator_sync::operator++()
{
    if (!current_) {
        BOOST_THROW_EXCEPTION(exception::no_such_element(
          "sql_result::page_iterator_sync::operator++()",
          "Iterator already points to past-end element."));
    } else if (current_->last()) {
        block_.reset();
        current_.reset();
    } else {
        if (!block_->preloaded_page_.is_ready() && timeout_.count() > 0) {
            (void)block_->preloaded_page_.wait_for(
              boost::chrono::milliseconds{ timeout_.count() });

            if (block_->preloaded_page_.is_ready()) {
                current_ = block_->preloaded_page_.get();
            } else {
                BOOST_THROW_EXCEPTION(exception::no_such_element());
            }
        } else {
            current_ = block_->preloaded_page_.get();
        }

        if (block_->iter_.has_next()) {
            block_->preloaded_page_ = block_->iter_.next();
        }
    }

    return *this;
}

std::shared_ptr<sql_page>
sql_result::page_iterator_sync::operator*() const
{
    return page();
}

const std::shared_ptr<sql_page>&
sql_result::page_iterator_sync::page() const
{
    if (!current_) {
        BOOST_THROW_EXCEPTION(exception::no_such_element(
          "sql_result::page_iterator_sync::operator++()",
          "Iterator points to past-end element."));
    }
    return current_;
}

std::shared_ptr<sql_page>
sql_result::page_iterator_sync::operator->() const
{
    return operator*();
}

std::size_t
sql_page::page_data::column_count() const
{
    return column_types_.size();
}

std::size_t
sql_page::page_data::row_count() const
{
    return is_raw(0) ? raw_columns_[0].size() : columns_[0].size();
}

sql_page::sql_row::sql_row(size_t row_index, std::shared_ptr<page_data> shared)
  : row_index_(row_index)
  , page_data_(std::move(shared))
{
}

std::size_t
sql_page::sql_row::resolve_index(const std::string& column_name) const
{
    auto it = page_data_->row_metadata_->find_column(column_name);
    if (it == page_data_->row_metadata_->end()) {
        throw exception::illegal_argument(
          "sql_page::get_object(const std::string &)",
          (boost::format("Column %1% doesn't exist") % column_name).str());
    }
    auto column_index = it->second;
    return column_index;
}

const sql_row_metadata&
sql_page::sql_row::row_metadata() const
{
    return *page_data_->row_metadata_;
}

void
sql_page::sql_row::check_index(size_t index) const
{
    if (index >= row_metadata().column_count()) {
        throw exception::index_out_of_bounds(
          "sql_page::sql_row::check_index",
          (boost::format("Column index is out of range: %1%") % index).str());
    }
}

sql_page::sql_page(std::vector<sql_column_type> column_types,
                   std::vector<column> columns,
                   bool last,
                   std::shared_ptr<sql_row_metadata> row_metadata)
  : page_data_{ std::make_shared<page_data>() }
  , last_(last)
{
    page_data_->column_types_ = std::move(column_types);
    page_data_->columns_ = std::move(columns);
    page_data_->row_metadata_ = std::move(row_metadata);
}

void
sql_page::construct_rows()
{
    auto count = row_count();
    rows_.clear();
    rows_.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        rows_.emplace_back(i, page_data_);
    }
}

void
sql_page::keep_message(protocol::ClientMessage& message)
{
    if (page_data_->raw_columns_.empty()) {
        return;
    }
    // The bytes stay where they are when the message is moved
    page_data_->message_ = std::move(message);
}

const std::vector<sql_column_type>&
sql_page::column_types() const
{
    return page_data_->column_types_;
}

bool
sql_page::last() const
{
    return last_;
}

std::size_t
sql_page::column_count() const
{
    return page_data_->column_count();
}

std::size_t
sql_page::row_count() const
{
    return page_data_->row_count();
}

const std::vector<sql_page::sql_row>&
sql_page::rows() const
{
    return rows_;
}

void
sql_page::row_metadata(std::shared_ptr<sql_row_metadata> row_meta)
{
    page_data_->row_metadata_ = std::move(row_meta);
}

void
sql_page::serialization_service(
  serialization::pimpl::SerializationService* ss,
  std::shared_ptr<util::lifetime_guard> client_guard)
{
    page_data_->serialization_service_ = ss;
    page_data_->client_guard_ = std::move(client_guard);
}

sql_row_metadata::sql_row_metadata(std::vector<sql_column_metadata> columns)
  : columns_(std::move(columns))
{
    assert(!columns_.empty());
}

sql_row_metadata::name_index&
sql_row_metadata::name_index::operator=(const name_index&)
{
    is_ready_ = false;
    map_.clear();
    return *this;
}

const sql_row_metadata::index_map&
sql_row_metadata::name_index::get(
  const std::vector<sql_column_metadata>& columns) const
{
    if (!is_ready_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!is_ready_.load(std::memory_order_relaxed)) {
            // Also if an attempt before this one ran out of memory
            map_.clear();
            map_.reserve(columns.size());
            for (std::size_t i = 0; i < columns.size(); ++i) {
                map_.emplace(columns[i].name, i);
            }
            is_ready_.store(true, std::memory_order_release);
        }
    }
    return map_;
}

std::size_t
sql_row_metadata::column_count() const
{
    return columns_.size();
}

const sql_column_metadata&
sql_row_metadata::column(std::size_t index) const
{
    if (index >= columns_.size()) {
        throw exception::index_out_of_bounds(
          "sql_row_metadata::column(std::size_t index)",
          (boost::format("Column index is out of bounds: %1%") % index).str());
    }

    return columns_[index];
}

const std::vector<sql_column_metadata>&
sql_row_metadata::columns() const
{
    return columns_;
}

sql_row_metadata::const_iterator
sql_row_metadata::find_column(const std::string& column_name) const
{
    return name_to_index_.get(columns_).find(column_name);
}

sql_row_metadata::const_iterator
sql_row_metadata::end() const
{
    return name_to_index_.get(columns_).end();
}
bool
operator==(const sql_row_metadata& lhs, const sql_row_metadata& rhs)
{
    return lhs.columns_ == rhs.columns_;
}

bool
operator==(const sql_column_metadata& lhs, const sql_column_metadata& rhs)
{
    return lhs.name == rhs.name && lhs.type == rhs.type &&
           lhs.nullable == rhs.nullable;
}

} // namespace sql
} // namespace client
} // namespace hazelcast
