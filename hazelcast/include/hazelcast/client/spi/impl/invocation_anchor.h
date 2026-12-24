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

#include <array>
#include <cstddef>
#include <memory>

#include "hazelcast/util/export.h"
#include "hazelcast/util/lifetime_guard.h"

namespace hazelcast {
namespace client {
namespace spi {
namespace impl {
class ClientExecutionServiceImpl;
namespace sequence {
class CallIdSequence;
}

/**
 * What an invocation and its result keep alive of the client. An invocation
 * holds one pointer to an anchor instead of a pointer to each of its parts.
 */
struct invocation_anchor
{
    invocation_anchor(std::shared_ptr<ClientExecutionServiceImpl> e,
                      std::shared_ptr<sequence::CallIdSequence> c)
      : execution_service(std::move(e))
      , call_id_sequence(std::move(c))
    {
    }

    const std::shared_ptr<ClientExecutionServiceImpl> execution_service;
    const std::shared_ptr<sequence::CallIdSequence> call_id_sequence;
    /// A future of the user may decode its value after the client is destroyed
    util::lifetime_guard guard;

private:
    // Keeps the reference counts of two anchors on different cache lines
    char padding_[128];
};

/**
 * The anchors of a client. Every operation counts a reference on an anchor.
 * With a single anchor all the threads of the user would write to the same
 * count, so the threads are spread over several anchors of equal content.
 */
class HAZELCAST_API invocation_anchors
{
public:
    /**
     * More than the threads that a client is likely to be called from: two
     * threads on one anchor pass its counts back and forth with every call.
     */
    static constexpr std::size_t STRIPES = 256;

    invocation_anchors(
      const std::shared_ptr<ClientExecutionServiceImpl>& execution_service,
      const std::shared_ptr<sequence::CallIdSequence>& call_id_sequence);

    /// The same anchor for every call of a thread
    const std::shared_ptr<invocation_anchor>& of_this_thread() const;

    /// Shares the count of the anchor of this thread
    std::shared_ptr<util::lifetime_guard> guard_of_this_thread() const;

    /// Closes the guard of every anchor, @see util::lifetime_guard::close
    void close_guards();

private:
    std::array<std::shared_ptr<invocation_anchor>, STRIPES> stripes_;
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
