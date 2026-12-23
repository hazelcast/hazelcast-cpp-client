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

#include "hazelcast/client/txn/TransactionProxy.h"
#include "hazelcast/client/proxy/SerializingProxy.h"

namespace hazelcast {
namespace client {
namespace connection {
class Connection;
}

namespace proxy {
class HAZELCAST_API TransactionalObject : public proxy::SerializingProxy
{
public:
    TransactionalObject(const std::string& service_name,
                        const std::string& object_name,
                        txn::TransactionProxy& context);

    virtual ~TransactionalObject();

    const std::string& get_service_name();

    const std::string& get_name();

    boost::future<void> destroy();

protected:
    virtual void on_destroy();

    boost::uuids::uuid get_transaction_id() const;

    std::chrono::milliseconds get_timeout() const;

    /**
     * Sends the request to the member on which the transaction was started.
     * The other members do not know the transaction. Hides the function of the
     * base class, which lets the load balancer choose the member.
     */
    boost::future<protocol::ClientMessage> invoke(
      protocol::ClientMessage& request);

    /// Like invoke, and decodes the response
    template<typename T>
    boost::future<T> invoke_and_get_future(protocol::ClientMessage& request)
    {
        return decode_response(invoke(request), static_cast<T*>(nullptr));
    }

    const std::string service_name_;
    const std::string name_;
    txn::TransactionProxy& context_;

private:
    template<typename T>
    static boost::future<T> decode_response(
      boost::future<protocol::ClientMessage> response,
      T*)
    {
        return decode<T>(std::move(response));
    }

    template<typename T>
    static boost::future<boost::optional<T>> decode_response(
      boost::future<protocol::ClientMessage> response,
      boost::optional<T>*)
    {
        return decode_optional_var_sized<T>(std::move(response));
    }
};
} // namespace proxy
} // namespace client
} // namespace hazelcast
