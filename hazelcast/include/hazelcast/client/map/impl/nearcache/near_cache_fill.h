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

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <boost/core/span.hpp>
#include <boost/exception_ptr.hpp>
#include <boost/optional.hpp>
#include <boost/smart_ptr/shared_ptr.hpp>

#include "hazelcast/client/internal/nearcache/NearCache.h"
#include "hazelcast/client/map/impl/nearcache/InvalidationAwareWrapper.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/serialization/serialization.h"
#include "hazelcast/client/spi/impl/invocation_result.h"

namespace hazelcast {
namespace client {
namespace map {
namespace impl {
namespace nearcache {
/**
 * A read of a key which the near cache does not have: puts the value into the
 * near cache when it arrives, unless the key was invalidated in the meantime.
 *
 * An invalidation is noticed by the mark of the key, which one read at a time
 * can have; a few keys can share one, see KeyStateMarker. A read without the
 * mark does not put anything. The mark is freed when the value arrived or the
 * read failed, at the latest when this object is destroyed.
 *
 * Owns the near cache and the mark, so it does not need the proxy, which may be
 * gone when the read completes.
 */
class near_cache_fill
{
public:
    using near_cache_type =
      InvalidationAwareWrapper<serialization::pimpl::data,
                               serialization::pimpl::data>;

    /// Fills nothing
    near_cache_fill() = default;

    /// To be created before the request is sent
    /// @param keep_null whether the near cache keeps that a key has no value
    near_cache_fill(std::shared_ptr<near_cache_type> near_cache,
                    const serialization::pimpl::data& key,
                    bool keep_null)
      : near_cache_(std::move(near_cache))
      , keep_null_(keep_null)
    {
        if (near_cache_->get_key_state_marker()->try_mark(key)) {
            key_ = std::make_shared<serialization::pimpl::data>(key);
        }
    }

    near_cache_fill(near_cache_fill&&) = default;
    near_cache_fill& operator=(near_cache_fill&&) = delete;

    ~near_cache_fill()
    {
        try {
            failed();
        } catch (...) {
            // Nobody is left to tell
        }
    }

    /// Does not block, and runs no code of the user
    /// @param value none if the map has no entry for the key
    void arrived(boost::optional<boost::span<const byte>> value)
    {
        if (!key_) {
            return;
        }
        // From here to the end of unmark an invalidation may miss the value.
        // The near cache does not return it then, see KeyStateMarker.
        if (!near_cache_->get_key_state_marker()->try_fill(*key_)) {
            unmark(false);
            return;
        }
        try {
            if (value) {
                near_cache_->put(
                  key_,
                  std::make_shared<serialization::pimpl::data>(
                    std::vector<byte>(value->begin(), value->end())));
            } else if (keep_null_) {
                near_cache_->put(key_, near_cache_type::NULL_OBJECT);
            }
        } catch (...) {
            unmark(true);
            throw;
        }
        unmark(true);
    }

    /// Called if no value arrives
    void failed()
    {
        if (key_) {
            unmark(false);
        }
    }

private:
    void unmark(bool is_put)
    {
        auto* marker = near_cache_->get_key_state_marker();
        if (!marker->try_unmark(*key_)) {
            // Invalidated since the request was sent: the value may be old
            if (is_put) {
                near_cache_->invalidate(key_);
            }
            marker->force_unmark(*key_);
        }
        key_.reset();
    }

    std::shared_ptr<near_cache_type> near_cache_;
    /// Null without the mark
    std::shared_ptr<serialization::pimpl::data> key_;
    bool keep_null_{ false };
};

/**
 * The same for a read of many keys. It has a mark for each of them, except for
 * those that another read has.
 */
class near_cache_fill_entries
{
public:
    using near_cache_type = near_cache_fill::near_cache_type;

    /// To be created before the request is sent
    near_cache_fill_entries(std::shared_ptr<near_cache_type> near_cache,
                            const std::vector<serialization::pimpl::data>& keys)
      : near_cache_(std::move(near_cache))
    {
        auto* marker = near_cache_->get_key_state_marker();
        std::vector<std::pair<int, const serialization::pimpl::data*>> slots;
        slots.reserve(keys.size());
        for (const auto& key : keys) {
            slots.emplace_back(marker->slot_of(key), &key);
        }
        std::sort(slots.begin(), slots.end());
        marks_.reserve(slots.size());
        for (const auto& slot : slots) {
            // Keys of this read which share a mark can all be put
            if ((marks_.empty() || marks_.back().slot != slot.first) &&
                marker->try_mark(*slot.second)) {
                marks_.push_back(
                  mark{ slot.first, *slot.second, false, false });
            }
        }
    }

    near_cache_fill_entries(near_cache_fill_entries&&) = default;
    near_cache_fill_entries& operator=(near_cache_fill_entries&&) = delete;

    ~near_cache_fill_entries()
    {
        try {
            unmark();
        } catch (...) {
            // Nobody is left to tell
        }
    }

    /// Does not block, and runs no code of the user. Does nothing when it is
    /// repeated.
    void arrived(protocol::ClientMessage& response)
    {
        if (marks_.empty()) {
            return;
        }
        // As in near_cache_fill
        auto* marker = near_cache_->get_key_state_marker();
        for (auto& each : marks_) {
            each.is_filling = marker->try_fill(each.key);
        }
        try {
            response.wrap_for_read();
            response.for_each_entry(
              [&](boost::span<const byte> key, boost::span<const byte> value) {
                  put(key, value);
              });
        } catch (...) {
            unmark();
            throw;
        }
        unmark();
    }

    /// Called if no entries arrive
    void failed() { unmark(); }

private:
    struct mark
    {
        int slot;
        /// One of those with this mark
        serialization::pimpl::data key;
        bool is_filling;
        bool is_overtaken;
    };

    void put(boost::span<const byte> key, boost::span<const byte> value)
    {
        auto key_data = std::make_shared<serialization::pimpl::data>(
          std::vector<byte>(key.begin(), key.end()));
        auto slot = near_cache_->get_key_state_marker()->slot_of(*key_data);
        auto found = std::lower_bound(
          marks_.begin(), marks_.end(), slot, [](const mark& m, int s) {
              return m.slot < s;
          });
        if (found == marks_.end() || found->slot != slot ||
            !found->is_filling) {
            return;
        }
        // Before the put, which can fail
        put_.emplace_back(found - marks_.begin(), key_data);
        near_cache_->put(key_data,
                         std::make_shared<serialization::pimpl::data>(
                           std::vector<byte>(value.begin(), value.end())));
    }

    void unmark()
    {
        if (marks_.empty()) {
            return;
        }
        auto marks = std::move(marks_);
        marks_.clear();
        auto* marker = near_cache_->get_key_state_marker();
        for (auto& each : marks) {
            each.is_overtaken = !marker->try_unmark(each.key);
        }
        // Invalidated since the request was sent: the values may be old
        for (const auto& each : put_) {
            if (marks[each.first].is_overtaken) {
                near_cache_->invalidate(each.second);
            }
        }
        for (const auto& each : marks) {
            if (each.is_overtaken) {
                marker->force_unmark(each.key);
            }
        }
        put_.clear();
    }

    std::shared_ptr<near_cache_type> near_cache_;
    /// By their slots. Empty when the read has ended.
    std::vector<mark> marks_;
    /// The keys that were put, each with the index of its mark
    std::vector<
      std::pair<std::size_t, std::shared_ptr<serialization::pimpl::data>>>
      put_;
};

/**
 * Decodes the response to a read of a key which the near cache does not have.
 * The value goes into the near cache on arrival, even if nobody reads the
 * future.
 */
template<typename T>
class near_cache_fill_decoder
{
public:
    using observes_arrival = void;

    near_cache_fill_decoder(
      near_cache_fill fill,
      serialization::pimpl::SerializationService& serialization_service)
      : fill_(std::move(fill))
      , serialization_service_(serialization_service)
    {
    }

    void arrived(protocol::ClientMessage& response)
    {
        fill_.arrived(response.get_first_optional_var_sized_bytes());
    }

    boost::exception_ptr failed(const boost::exception_ptr& exception)
    {
        fill_.failed();
        return exception;
    }

    void unread(protocol::ClientMessage&) {}

    boost::optional<T> operator()(protocol::ClientMessage& response)
    {
        auto value = response.get_first_optional_var_sized_bytes();
        return value ? serialization_service_.template to_object<T>(*value)
                     : boost::none;
    }

private:
    near_cache_fill fill_;
    serialization::pimpl::SerializationService& serialization_service_;
};

/**
 * Passes the outcome of an invocation on. The entries of the response go into
 * the near cache first, on the thread which delivers it.
 */
class near_cache_fill_result final : public spi::impl::invocation_result
{
public:
    near_cache_fill_result(near_cache_fill_entries fill,
                           boost::shared_ptr<spi::impl::invocation_result> to)
      : fill_(std::move(fill))
      , to_(std::move(to))
    {
    }

    void set_owner(std::shared_ptr<spi::impl::result_owner> owner) override
    {
        to_->set_owner(std::move(owner));
    }

    bool is_needed_without_future() const override { return true; }

    /// Copies each entry into the near cache
    bool is_costly_to_set() const override { return true; }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        try {
            fill_.arrived(*response);
        } catch (...) {
            exception_ = boost::current_exception();
        }
        return exception_ ? to_->set_exception(exception_, may_block)
                          : to_->set_value(response, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        fill_.failed();
        return to_->set_exception(exception, may_block);
    }

    void abandon() override
    {
        fill_.failed();
        to_->abandon();
    }

private:
    near_cache_fill_entries fill_;
    boost::shared_ptr<spi::impl::invocation_result> to_;
    /// If the response could not be read
    boost::exception_ptr exception_;
};
} // namespace nearcache
} // namespace impl
} // namespace map
} // namespace client
} // namespace hazelcast
