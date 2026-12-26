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
#pragma once

#include <functional>

#include <boost/uuid/uuid.hpp>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace client {
namespace sql {
namespace impl {
class HAZELCAST_API query_utils
{
public:
    static void throw_public_exception(std::exception_ptr e,
                                       boost::uuids::uuid id);

    /**
     * Finds the larger same-version group of data members from a collection of
     * members and returns a random member from it. The patch version is
     * ignored. If the groups have the same size, returns a member from the
     * newer one. <p> Used for SqlExecute messages.
     *
     * @param members list of all members
     * @return the uuid of the chosen member or none, if no data member is found
     */
    static boost::optional<boost::uuids::uuid>
    member_of_same_larger_version_group(
      const std::vector<const member*>& members);

    /**
     * Each thread counts from an id of its own, so that the threads do not wait
     * for each other. It takes a new one for another client and after 2^32
     * queries.
     *
     * @param client_id the uuid of the client that queries
     * @param random_uuid makes an id that nobody else has
     * @return the id of a query, unique for all threads and clients
     */
    static boost::uuids::uuid next_local_id(
      const boost::uuids::uuid& client_id,
      const std::function<boost::uuids::uuid()>& random_uuid);
};
} // namespace impl
} // namespace sql
} // namespace client
} // namespace hazelcast
