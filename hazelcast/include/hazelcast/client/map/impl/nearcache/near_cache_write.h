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

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <boost/exception_ptr.hpp>
#include <boost/smart_ptr/make_shared.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#include "hazelcast/client/map/impl/nearcache/near_cache_fill.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/client/spi/impl/invocation_result.h"

namespace hazelcast {
namespace client {
namespace map {
namespace impl {
namespace nearcache {
/**
 * The keys whose values a write makes old. They leave the near cache twice:
 * - when the request is on its way: a read that the caller sends without
 *   waiting for the write has to go to the member too,
 * - when the write has completed or failed, before its future is ready: a read
 *   in between can have cached the old value.
 *
 * Owns the near cache, so it does not need the proxy, which may be gone when
 * the write completes.
 */
class near_cache_write
{
public:
    using near_cache_type = near_cache_fill::near_cache_type;

    /// @param near_cache null if the map has none; then nothing is done
    explicit near_cache_write(std::shared_ptr<near_cache_type> near_cache)
      : near_cache_(std::move(near_cache))
    {
    }

    near_cache_write(std::shared_ptr<near_cache_type> near_cache,
                     const serialization::pimpl::data& key)
      : near_cache_write(std::move(near_cache))
    {
        add(key);
    }

    void add(const serialization::pimpl::data& key)
    {
        if (near_cache_) {
            keys_.push_back(std::make_shared<serialization::pimpl::data>(key));
        }
    }

    /// The keys of another write to the same near cache, which are not copied
    void add(const near_cache_write& other)
    {
        keys_.insert(keys_.end(), other.keys_.begin(), other.keys_.end());
    }

    std::size_t size() const { return keys_.size(); }

    /// Does not block, and runs no code of the user
    void invalidate() const
    {
        for (const auto& key : keys_) {
            near_cache_->invalidate(key);
        }
    }

    /// @return a result which invalidates when the outcome arrives and passes
    /// it on to the given one
    boost::shared_ptr<spi::impl::invocation_result> before(
      const boost::shared_ptr<spi::impl::invocation_result>& result) const;

    /**
     * @param send sends the request
     */
    template<typename Send>
    void invalidate_after(Send send) const
    {
        try {
            send();
        } catch (...) {
            invalidate();
            throw;
        }
        invalidate();
    }

private:
    std::shared_ptr<near_cache_type> near_cache_;
    std::vector<std::shared_ptr<serialization::pimpl::data>> keys_;
};

/// @see near_cache_write::before
class near_cache_write_result final : public spi::impl::invocation_result
{
public:
    near_cache_write_result(
      near_cache_write write,
      boost::shared_ptr<spi::impl::invocation_result> next)
      : write_(std::move(write))
      , next_(std::move(next))
    {
    }

    void set_owner(std::shared_ptr<spi::impl::result_owner> owner) override
    {
        next_->set_owner(std::move(owner));
    }

    bool is_needed_without_future() const override { return true; }

    /// The other responses would wait until all keys are removed
    bool is_costly_to_set() const override { return write_.size() > FEW_KEYS; }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        try {
            invalidate_once();
        } catch (...) {
            exception_ = boost::current_exception();
        }
        return exception_ ? next_->set_exception(exception_, may_block)
                          : next_->set_value(response, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        // The member may have executed the write all the same
        try {
            invalidate_once();
        } catch (...) {
            exception_ = boost::current_exception();
        }
        return next_->set_exception(exception_ ? exception_ : exception,
                                    may_block);
    }

    void abandon() override
    {
        try {
            invalidate_once();
        } catch (...) {
            // The promise is broken anyway
        }
        next_->abandon();
    }

private:
    /// The call which delivers the outcome may be repeated
    void invalidate_once()
    {
        if (!invalidated_) {
            invalidated_ = true;
            write_.invalidate();
        }
    }

    static constexpr std::size_t FEW_KEYS = 16;

    const near_cache_write write_;
    const boost::shared_ptr<spi::impl::invocation_result> next_;
    bool invalidated_{ false };
    /// If the near cache could not be invalidated
    boost::exception_ptr exception_;
};

/**
 * For a call which may change any entry: clears the near cache when the
 * response is there, before the future gets ready, and then decodes. The
 * thread which receives the response does not do it, since a clear frees all
 * entries. @see spi::impl::is_caller_changer
 */
template<typename Decoder>
struct near_cache_clearing_decoder
{
    using changes_caller = void;

    auto operator()(protocol::ClientMessage& response)
      -> decltype(std::declval<Decoder&>()(response))
    {
        near_cache->clear();
        return decoder(response);
    }

    std::shared_ptr<near_cache_write::near_cache_type> near_cache;
    Decoder decoder;
};

/**
 * Clears the near cache if the call fails, since the member may have executed
 * it all the same, and passes the outcome on. This happens on the thread which
 * receives the exception, so that a thread which waits for the call needs no
 * other one.
 */
class near_cache_clear_result final : public spi::impl::invocation_result
{
public:
    near_cache_clear_result(
      std::shared_ptr<near_cache_write::near_cache_type> near_cache,
      boost::shared_ptr<spi::impl::invocation_result> next)
      : near_cache_(std::move(near_cache))
      , next_(std::move(next))
    {
    }

    void set_owner(std::shared_ptr<spi::impl::result_owner> owner) override
    {
        next_->set_owner(std::move(owner));
    }

    bool is_needed_without_future() const override { return true; }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        return next_->set_value(response, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        clear_once();
        return next_->set_exception(exception, may_block);
    }

    void abandon() override
    {
        clear_once();
        next_->abandon();
    }

private:
    /// The call which delivers the outcome may be repeated
    void clear_once()
    {
        if (!cleared_) {
            cleared_ = true;
            near_cache_->clear();
        }
    }

    const std::shared_ptr<near_cache_write::near_cache_type> near_cache_;
    const boost::shared_ptr<spi::impl::invocation_result> next_;
    bool cleared_{ false };
};

inline boost::shared_ptr<spi::impl::invocation_result>
near_cache_write::before(
  const boost::shared_ptr<spi::impl::invocation_result>& result) const
{
    return near_cache_
             ? boost::make_shared<near_cache_write_result>(*this, result)
             : result;
}
} // namespace nearcache
} // namespace impl
} // namespace map
} // namespace client
} // namespace hazelcast
