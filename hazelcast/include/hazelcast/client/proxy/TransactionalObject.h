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
     * The functions below send the request to the member on which the
     * transaction was started. The other members do not know the transaction.
     */
    template<typename T>
    boost::future<T> invoke_and_get_future(protocol::ClientMessage& request)
    {
        return invoke_and_decode<T>(
          response_decoder<T>(), request, context_.get_connection());
    }

    template<typename T>
    boost::future<boost::optional<T>> invoke_and_get_object(
      protocol::ClientMessage request)
    {
        return SerializingProxy::invoke_and_get_object<T>(
          std::move(request), context_.get_connection());
    }

    template<typename T>
    boost::future<std::vector<T>> invoke_and_get_object_vector(
      protocol::ClientMessage request)
    {
        return SerializingProxy::invoke_and_get_object_vector<T>(
          std::move(request), context_.get_connection());
    }

    /// Hides the functions of the base class, which let the load balancer
    /// choose the member
    template<typename... Args>
    void invoke(Args&&...) = delete;

    const std::string service_name_;
    const std::string name_;
    txn::TransactionProxy& context_;
};
} // namespace proxy
} // namespace client
} // namespace hazelcast
