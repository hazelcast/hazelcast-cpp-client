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

#include <functional>

#include "hazelcast/util/export.h"
#include "hazelcast/util/noop.h"
#include "hazelcast/util/type_traits.h"

namespace hazelcast {
namespace client {
class lifecycle_event;
namespace spi {
class lifecycle_service;
}

/**
 * Listener object for listening lifecycle events of hazelcast instance
 *
 * The client calls the listeners on a thread that it keeps for them, one
 * event after the other in the order in which they happened. A listener may
 * call the client. A call in a listener of SHUTTING_DOWN or SHUTDOWN can fail
 * because the client is shutting down.
 *
 * \warning
 * While a listener runs, the other listeners and the events that follow wait
 * for it, and so does the shutdown of the client. hazelcast::new_client()
 * returns when the listeners of the events of the start have returned.
 *
 * \warning
 * No listener is called once the client is destroyed. So if a listener
 * destroys the last copy of the client, the events that follow may not be
 * delivered, SHUTTING_DOWN and SHUTDOWN included.
 *
 * \see LifecycleEvent
 * \see hazelcast_client::addlifecycle_listener
 */
class HAZELCAST_API lifecycle_listener final
{
public:
    /**
     * Set an handler function to be invoked when the client is starting
     * \param h a `void` function object that is callable without any
     * parameters. \return `*this`
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener& on_starting(Handler&& h) &
    {
        starting_ = std::forward<Handler>(h);
        return *this;
    }

    /**
     * \copydoc lifecycle_listener::on_starting
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener&& on_starting(Handler&& h) &&
    {
        on_starting(std::forward<Handler>(h));
        return std::move(*this);
    }

    /**
     * Set an handler function to be invoked when the client has started
     * \param h a `void` function object that is callable without any
     * parameters. \return `*this`
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener& on_started(Handler&& h) &
    {
        started_ = std::forward<Handler>(h);
        return *this;
    }

    /**
     * \copydoc lifecycle_listener::on_started
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener&& on_started(Handler&& h) &&
    {
        on_started(std::forward<Handler>(h));
        return std::move(*this);
    }

    /**
     * Set an handler function to be invoked when the client is shutting down
     * \param h a `void` function object that is callable without any
     * parameters. \return `*this`
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener& on_shutting_down(Handler&& h) &
    {
        shutting_down_ = std::forward<Handler>(h);
        return *this;
    }

    /**
     * \copydoc lifecycle_listener::on_shutting_down
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener&& on_shutting_down(Handler&& h) &&
    {
        on_shutting_down(std::forward<Handler>(h));
        return std::move(*this);
    }

    /**
     * Set an handler function to be invoked when the client's shutdown has
     * completed \param h a `void` function object that is callable without any
     * parameters. \return `*this`
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener& on_shutdown(Handler&& h) &
    {
        shutdown_ = std::forward<Handler>(h);
        return *this;
    }

    /**
     * \copydoc lifecycle_listener::on_shutdown
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener&& on_shutdown(Handler&& h) &&
    {
        on_shutdown(std::forward<Handler>(h));
        return std::move(*this);
    }

    /**
     * Set an handler function to be invoked when the client is connected to the
     * cluster \param h a `void` function object that is callable without any
     * parameters. \return `*this`
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener& on_connected(Handler&& h) &
    {
        connected_ = std::forward<Handler>(h);
        return *this;
    }

    /**
     * \copydoc lifecycle_listener::on_connected
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener&& on_connected(Handler&& h) &&
    {
        on_connected(std::forward<Handler>(h));
        return std::move(*this);
    }

    /**
     * Set an handler function to be invoked when client is disconnected from
     * the cluster. \param h a `void` function object that is callable without
     * any parameters. \return `*this`
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener& on_disconnected(Handler&& h) &
    {
        disconnected_ = std::forward<Handler>(h);
        return *this;
    }

    /**
     * \copydoc lifecycle_listener::on_disconnected
     */
    template<typename Handler,
             typename = util::enable_if_rvalue_ref_trait<Handler&&>>
    lifecycle_listener&& on_disconnected(Handler&& h) &&
    {
        on_disconnected(std::forward<Handler>(h));
        return std::move(*this);
    }

private:
    using HandlerType = std::function<void()>;
    HandlerType starting_{ util::noop<> }, started_{ util::noop<> },
      shutting_down_{ util::noop<> }, shutdown_{ util::noop<> },
      connected_{ util::noop<> }, disconnected_{ util::noop<> };

    friend class spi::lifecycle_service;
};
} // namespace client
} // namespace hazelcast
