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

#include <boost/asio.hpp>

#include "hazelcast/client/config/socket_options.h"
#include "hazelcast/client/address.h"

namespace hazelcast {
namespace client {
namespace connection {
class Connection;
}

namespace internal {
namespace socket {
struct OutboundEntry;
}
} // namespace internal

class HAZELCAST_API socket
{
public:
    virtual ~socket() = default;

    virtual void connect(
      const std::shared_ptr<connection::Connection> connection) = 0;

    /**
     * @param newest the last one of the requests to write, linked through next
     * up to the oldest one
     * @param write_through write on this thread if no other thread writes
     * @return true if another thread was writing to this socket
     */
    virtual bool enqueue_write(
      const std::shared_ptr<connection::Connection>& connection,
      internal::socket::OutboundEntry* newest,
      internal::socket::OutboundEntry* oldest,
      bool write_through) = 0;

    virtual void close() = 0;

    virtual address get_address() const = 0;

    /**
     *
     * This function is used to obtain the locally bound endpoint of the socket.
     *
     * @returns An address that represents the local endpoint of the socket.
     */
    virtual boost::optional<address> local_socket_address() const = 0;

    virtual const address& get_remote_endpoint() const = 0;

    virtual boost::asio::io_context::strand& get_executor() noexcept = 0;
};
} // namespace client
} // namespace hazelcast
