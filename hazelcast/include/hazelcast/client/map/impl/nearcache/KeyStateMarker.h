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

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace client {
namespace serialization {
namespace pimpl {
class data;
}
} // namespace serialization

namespace map {
namespace impl {
namespace nearcache {
/**
 * Used to assign a {@link STATE} to a key.
 *
 * That {@link STATE} is used when deciding whether or not a key can be puttable
 * to a Near Cache. Because there is a possibility that an invalidation for a
 * key can be received before putting that key into Near Cache, in that case,
 * key should not be put into Near Cache.
 */
class HAZELCAST_API KeyStateMarker
{
public:
    virtual ~KeyStateMarker() = default;

    virtual bool try_mark(const serialization::pimpl::data& key) = 0;

    virtual bool try_unmark(const serialization::pimpl::data& key) = 0;

    virtual bool try_remove(const serialization::pimpl::data& key) = 0;

    virtual void force_unmark(const serialization::pimpl::data& key) = 0;

    virtual void init() = 0;

    /**
     * To be called when the value of the read which has the mark arrived.
     * @return false if it was invalidated: then it must not be put
     */
    virtual bool try_fill(const serialization::pimpl::data& key) = 0;

    /**
     * @param hash of a key
     * @return true while the near cache may have an old value for a key with
     * this mark: an invalidation has overtaken a value that is being put
     */
    virtual bool is_removed(int hash) const = 0;

    /// @return the number of the mark, which a few keys can share
    virtual int slot_of(const serialization::pimpl::data& key) const = 0;

    enum state
    {
        UNMARKED,
        MARKED,
        REMOVED,
        /// The value of the read is being put into the near cache
        FILLING,
        /// Invalidated while FILLING: an old value may be in the near cache
        REMOVED_WHILE_FILLING
    };

    static const std::unique_ptr<KeyStateMarker> TRUE_MARKER;
};

class HAZELCAST_API TrueMarkerImpl : public KeyStateMarker
{
public:
    bool try_mark(const serialization::pimpl::data& key) override;

    bool try_unmark(const serialization::pimpl::data& key) override;

    bool try_remove(const serialization::pimpl::data& key) override;

    void force_unmark(const serialization::pimpl::data& key) override;

    void init() override;

    bool try_fill(const serialization::pimpl::data& key) override;

    bool is_removed(int hash) const override;

    int slot_of(const serialization::pimpl::data& key) const override;
};
} // namespace nearcache
} // namespace impl
} // namespace map
} // namespace client
} // namespace hazelcast
