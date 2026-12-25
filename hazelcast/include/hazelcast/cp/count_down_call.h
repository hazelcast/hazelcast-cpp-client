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

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <boost/smart_ptr/enable_shared_from_this.hpp>
#include <boost/uuid/uuid.hpp>

#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/spi/impl/invocation_result.h"
#include "hazelcast/cp/cp.h"
#include "hazelcast/util/export.h"

namespace hazelcast {
namespace cp {
/**
 * Counts a latch down with two requests: one for the round of the latch, and
 * one with that round. The second one is sent where the response of the first
 * one arrives, and sent again where an operation_timeout arrives: the member
 * knows it by its id, so it counts once. No thread waits in between, and no
 * thread of an executor is needed, also if the call fails: the caller may be
 * on the only one.
 *
 * It is the result of its own invocations, which own it.
 */
class HAZELCAST_API count_down_call final
  : public client::spi::impl::invocation_result
  , public boost::enable_shared_from_this<count_down_call>
{
public:
    /**
     * Starts an invocation of the request. The last argument tells whether it
     * may wait if too many invocations are in flight.
     */
    using sender = std::function<void(
      client::protocol::ClientMessage&,
      const boost::shared_ptr<client::spi::impl::invocation_result>&,
      bool)>;

    static boost::future<void> start(sender send,
                                     raft_group_id group_id,
                                     std::string object_name,
                                     boost::uuids::uuid invocation_uid);

    /// Only for start
    count_down_call(sender send,
                    raft_group_id group_id,
                    std::string object_name,
                    boost::uuids::uuid invocation_uid,
                    boost::shared_ptr<client::spi::impl::invocation_result> to);

    void set_owner(
      std::shared_ptr<client::spi::impl::result_owner> owner) override
    {
        to_->set_owner(std::move(owner));
    }

    bool is_needed_without_future() const override { return true; }

    bool set_value(
      const std::shared_ptr<client::protocol::ClientMessage>& response,
      bool may_block) override;

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override;

    void abandon() override;

private:
    /// Another thread may use this object as soon as the request is sent
    void send_count_down();

    const sender send_;
    const raft_group_id group_id_;
    const std::string object_name_;
    const boost::uuids::uuid invocation_uid_;
    /// The result of the caller
    const boost::shared_ptr<client::spi::impl::invocation_result> to_;
    int32_t round_{ 0 };
    bool has_round_{ false };
    /// The outcome, if the call failed. The delivery of it may be repeated.
    boost::exception_ptr failure_;
};
} // namespace cp
} // namespace hazelcast
