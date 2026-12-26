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
#include <vector>
#include <atomic>
#include <boost/uuid/uuid.hpp>

#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/client/transaction_options.h"

namespace hazelcast {
namespace client {
namespace connection {
class Connection;
}
namespace spi {
class ClientContext;
}

namespace serialization {
namespace pimpl {
class SerializationService;
}
} // namespace serialization

namespace protocol {
class ClientMessage;
}

namespace txn {
class HAZELCAST_API TxnState
{
public:
    enum state
    {
        NO_TXN,
        ACTIVE,
        PREPARING,
        PREPARED,
        COMMITTING,
        COMMITTED,
        COMMIT_FAILED,
        ROLLING_BACK,
        ROLLED_BACK
    } value;

    TxnState(state value);

    operator int() const;

    void operator=(int i);

    std::vector<state> values;
};

class HAZELCAST_API TransactionProxy
{
public:
    TransactionProxy(transaction_options&,
                     spi::ClientContext& client_context,
                     std::shared_ptr<connection::Connection> connection);

    TransactionProxy(const TransactionProxy& rhs);

    boost::uuids::uuid get_txn_id() const;

    TxnState get_state() const;

    std::chrono::milliseconds get_timeout() const;

    boost::future<void> begin();

    boost::future<void> commit();

    boost::future<void> rollback();

    serialization::pimpl::SerializationService& get_serialization_service();

    std::shared_ptr<connection::Connection> get_connection();

    spi::ClientContext& get_client_context() const;

private:
    /// What the outcome of a call changes. The handlers share it, since the
    /// application can drop the transaction while a call is in flight.
    struct progress
    {
        std::atomic<bool> transaction_exists{ false };
        boost::uuids::uuid txn_id{};
        TxnState state{ TxnState::NO_TXN };
    };

    transaction_options options_;
    spi::ClientContext& client_context_;
    std::shared_ptr<connection::Connection> connection_;

    std::shared_ptr<progress> progress_;

    int64_t thread_id_;
    std::chrono::steady_clock::time_point start_time_;

    void check_thread();

    void check_timeout();

    /**
     * Sends the request over the connection of the transaction. The handlers
     * run whether or not the caller reads the future.
     * @see spi::impl::handled_invocation_result
     */
    template<typename OnResponse, typename OnException>
    boost::future<void> invoke(protocol::ClientMessage& request,
                               OnResponse on_response,
                               OnException on_exception);
};
} // namespace txn
} // namespace client
} // namespace hazelcast
