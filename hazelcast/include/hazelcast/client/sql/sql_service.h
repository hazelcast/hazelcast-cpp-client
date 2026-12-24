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

#include "hazelcast/util/export.h"
#include "hazelcast/client/sql/sql_result.h"
#include "hazelcast/client/sql/sql_statement.h"
#include "hazelcast/client/sql/hazelcast_sql_exception.h"
#include "hazelcast/client/sql/impl/read_optimized_lru_cache.h"

namespace hazelcast {
namespace client {
namespace impl {
class hazelcast_client_instance_impl;
}
class hazelcast_client;
namespace sql {

/**
 * A service to execute SQL statements.
 * <p>
 * In order to use the service, Jet engine must be enabled on the server side -
 * SQL statements are executed as Jet jobs. On members, the {@code
 * hazelcast-sql.jar} must be on the classpath, otherwise an exception will be
 * thrown; on client, it is not necessary.
 *
 * <p>
 * <h1>Overview</h1>
 * Hazelcast is currently able to execute distributed SQL queries using the
 * following connectors:
 * <ul>
 *  <li>IMap
 *  <li>Kafka
 *  <li>Files
 * </ul>
 *
 * When an SQL statement is submitted to a member, it is parsed and optimized
 * hazelcast-sql module, that is based on <a
 * href="https://calcite.apache.org">Apache Calcite</a>. During optimization a
 * statement is converted into a directed acyclic graph (DAG) that is sent to
 * cluster members for execution. Results are sent back to the originating
 * member asynchronously and returned to the user via {@link sql_result}. <p>
 * SQL statements are not atomic. <em>INSERT</em>/<em>SINK</em> can fail and
 * commit part of the data. <p> <h1>Usage</h1> Before you can access any object
 * using SQL, a <em>mapping</em> has to be created. See the reference manual for
 * the <em>CREATE MAPPING</em> command. <p> When a query is executed, an
 * sql_result is returned. You may get row iterator from the result. The result
 * must be closed at the end. The code snippet below demonstrates a typical
 * usage pattern: <pre>
 *     auto hz = hazelcast::new_client().get();
 *
 *     try {
 *         // Get the SQL service from the client and execute a query
 *         auto result = hz.get_sql().execute("SELECT * FROM person").get();
 *         for (auto it = result.page_iterator(); it; (++it).get()) {
 *              // iterate over the rows in the page
 *              for (auto const &row : (*it).rows()) {
 *                  auto person_id = row.get<int64_t>("personId");
 *                  auto name = row.get<std::string>("name");
 *                  ...
 *              }
 *         }
 *
 *         // Close the result when done.
 *         result.close().get();
 *     } catch (hazelcast::client::exception &e) {
 *          std::cerr << "Query failed: " << e.what() << std::endl;
 *     }
 * </pre>
 */
class HAZELCAST_API sql_service
{
public:
    /**
     * Convenient method to execute a distributed query with the given
     * parameter values.
     * <p>
     * Converts passed SQL string and parameter values into an sql_statement
     * object and invokes execute(const sql_statement& statement).
     *
     * @param sql       SQL string
     * @param arguments query parameter values that will be passed to
     * sql_statement::add_parameter(const Param& param)
     * @return result of the execution
     *
     * @throws illegal_argument if the SQL string is empty
     * @throws hazelcast_sql_exception in case of execution error
     * @see sql_service
     * @see sql_statement
     * @see execute(const sql_statement& statement)
     */
    template<typename... Params>
    boost::future<std::shared_ptr<sql_result>> execute(const std::string& query,
                                                       const Params&... params)
    {
        sql_statement s{ client_context_, query };
        int _[] = { 0, (s.add_parameter(params), 0)... };
        (void)_;
        return execute(s, std::move(s.sql_));
    }

    /**
     * Executes an SQL statement.
     *
     * @param statement statement to be executed
     * @return result of the execution
     * @throws hazelcast_sql_exception in case of execution error
     * @see sql_service
     */
    boost::future<std::shared_ptr<sql_result>> execute(
      const sql_statement& statement);

    std::shared_ptr<impl::read_optimized_lru_cache<std::string, int32_t>>
      partition_argument_index_cache_;

private:
    friend client::impl::hazelcast_client_instance_impl;
    friend sql_result;

    client::spi::ClientContext& client_context_;

    /**
     * The service of the client, also in a copy of it such as the one of
     * `auto sql = client.get_sql()`. The queries and their results refer to
     * this one, since they may live longer than the copy.
     */
    sql_service* original_;

    bool is_smart_routing_;

    struct sql_execute_response_parameters
    {
        int64_t update_count;
        std::shared_ptr<sql_row_metadata> row_metadata;
        std::shared_ptr<sql_page> first_page;
        boost::optional<impl::sql_error> error;
        bool is_infinite_rows = false;
        bool is_infinite_rows_exist = false;
        int32_t partition_argument_index = -1;
        bool is_partition_argument_index_exists = false;
    };

    struct held_connection;
    held_connection hold(std::shared_ptr<connection::Connection> connection);

    /// Make the result and the pages from the responses
    struct execute_decoder;
    struct page_decoder;

    explicit sql_service(client::spi::ClientContext& context);

    /// @param query the text of the statement, which is not read from it
    boost::future<std::shared_ptr<sql_result>> execute(
      const sql_statement& statement,
      std::string query);

    std::shared_ptr<connection::Connection> query_connection();
    std::shared_ptr<connection::Connection> query_connection(
      int32_t partition_id);

    boost::optional<int32_t> extract_partition_id(
      const sql_statement& statement,
      const int32_t arg_index) const;

    void rethrow(const std::exception& exc_ptr);
    void rethrow(const std::exception& cause_ptr,
                 const std::shared_ptr<connection::Connection>& connection);

    boost::uuids::uuid client_id();

    /// Reads the first frame of the response
    static sql_execute_response_parameters decode_execute_header(
      protocol::ClientMessage& msg);

    /// Reads what follows the first frame
    static void decode_execute_body(protocol::ClientMessage& msg,
                                    sql_execute_response_parameters& response);

    /// Keeps the index that the member returned, if it is not the one with
    /// which the request was routed
    void update_partition_argument_index(
      const std::string& sql_query,
      int32_t original_index,
      int32_t index,
      const std::weak_ptr<std::atomic<int32_t>>& statement_index);

    impl::query_id create_query_id(
      const std::shared_ptr<connection::Connection>& query_conn);

    boost::future<std::shared_ptr<sql_page>> fetch_page(
      const impl::query_id& q_id,
      int32_t cursor_buffer_size,
      const std::shared_ptr<connection::Connection>& connection,
      page_decoder decoder);

    /**
     * Close remote query cursor.
     *
     * @param connection Connection.
     * @param id    Query ID.
     */
    boost::future<void> close(
      const std::shared_ptr<connection::Connection>& connection,
      impl::query_id id);

    /// Closes the cursor of a result that nobody has any more: a failure is
    /// logged
    void close_quietly(
      const std::shared_ptr<connection::Connection>& connection,
      impl::query_id id);
};
} // namespace sql
} // namespace client
} // namespace hazelcast
