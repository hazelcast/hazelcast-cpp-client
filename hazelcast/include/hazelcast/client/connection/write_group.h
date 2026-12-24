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

#include "hazelcast/util/export.h"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251) // for dll export
#endif

namespace hazelcast {
namespace client {
namespace internal {
namespace socket {
struct OutboundEntry;
}
} // namespace internal
namespace connection {
class Connection;

/**
 * For a call which the client splits into many requests: as long as it exists,
 * the requests which this thread writes are kept, and then each connection gets
 * all of its own at once. So they cost one wake-up of a writer and one system
 * call for each member, not up to one for each request.
 *
 * The thread must not wait for a response in between. If it has to wait for the
 * responses of others, since there are too many requests, the ones kept so far
 * are written first. If the client is configured to fail in that case, not to
 * wait, a call with more requests than may be under way always fails, since no
 * response can arrive before the last request is there.
 */
class HAZELCAST_API write_group
{
public:
    write_group();
    ~write_group();

    write_group(const write_group&) = delete;
    write_group& operator=(const write_group&) = delete;

    /// @return the group of this thread, null if there is none
    static write_group* of_this_thread();

    void add(const std::shared_ptr<Connection>& connection,
             internal::socket::OutboundEntry* entry);

    /// Writes what is kept
    void write();

private:
    struct part
    {
        std::shared_ptr<Connection> connection;
        /// Linked from the newest to the oldest
        internal::socket::OutboundEntry* newest;
        internal::socket::OutboundEntry* oldest;
    };

    /// One for each member; there are few
    std::vector<part> parts_;
    /// Of a call which contains this one
    write_group* outer_;
};
} // namespace connection
} // namespace client
} // namespace hazelcast

#if defined(_MSC_VER)
#pragma warning(pop)
#endif
