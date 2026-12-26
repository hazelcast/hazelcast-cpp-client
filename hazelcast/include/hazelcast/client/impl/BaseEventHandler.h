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

#include <string>
#include <memory>

#include "hazelcast/util/export.h"
#include "hazelcast/client/serialization/pimpl/data.h"
#include "hazelcast/client/spi/EventHandler.h"
#include "hazelcast/logger.h"

namespace hazelcast {
namespace client {
namespace protocol {
class ClientMessage;
}
namespace impl {
class HAZELCAST_API BaseEventHandler
  : public spi::EventHandler<protocol::ClientMessage>
{
public:
    BaseEventHandler(logger& logger);

    ~BaseEventHandler() override;

    std::string registration_id;

    /**
     *  This method is called before registration request is sent to node.
     *
     *  Note that this method will also be called while first registered node is
     * dead and re-registering to a second node.
     */
    void before_listener_register() override {}

    /**
     *  This method is called when registration request response is successfully
     * returned from node.
     *
     *  Note that this method will also be called while first registered node is
     * dead and re-registering to a second node.
     */
    void on_listener_register() override {}

    logger& get_logger() const;

protected:
    /**
     * Takes the data that a codec made of an event. It is made for the call of
     * the handler alone, so it is moved although the handler gets it as const.
     */
    static serialization::pimpl::data take(
      const serialization::pimpl::data& of_event)
    {
        return std::move(const_cast<serialization::pimpl::data&>(of_event));
    }

    logger& logger_;
};
} // namespace impl
} // namespace client
} // namespace hazelcast
