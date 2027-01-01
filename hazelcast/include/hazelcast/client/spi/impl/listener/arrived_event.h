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

#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/spi/EventHandler.h"

namespace hazelcast {
namespace client {
namespace spi {
namespace impl {
namespace listener {
/// An event which a connection received, and who handles it
struct arrived_event
{
    /// Null if there is none for the correlation id of the message
    std::shared_ptr<EventHandler<protocol::ClientMessage>> handler;
    std::shared_ptr<protocol::ClientMessage> message;
};
} // namespace listener
} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
