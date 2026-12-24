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

#include <atomic>
#include <vector>
#include <memory>
#include <functional>
#include <stdint.h>

#include "hazelcast/util/byte.h"
#include "hazelcast/util/export.h"
#include "hazelcast/client/serialization/pimpl/compact/schema.h"

namespace hazelcast {
namespace client {
namespace serialization {
namespace pimpl {
class HAZELCAST_API data
{
public:
    using schemas_t = std::vector<serialization::pimpl::schema>;

    // type and partition_hash are always written with BIG_ENDIAN byte-order
    static unsigned int PARTITION_HASH_OFFSET;

    static unsigned int TYPE_OFFSET;

    static unsigned int DATA_OFFSET;

    static unsigned int DATA_OVERHEAD;

    data();

    data(std::vector<byte> buffer,
         schemas_t will_be_replicated_schemas = schemas_t{});

    ~data()
    {
        if (data_.capacity() > LARGEST_BLOCK_FREED_AS_IS) {
            leave_bytes_to_thread();
        }
    }

    data(const data&) = default;
    data(data&&) = default;
    data& operator=(const data&) = default;
    data& operator=(data&&) = default;

    size_t data_size() const;

    size_t total_size() const;

    int get_partition_hash() const;

    /**
     * Returns the calculated hash of the data bytes.
     * Caches the calculated value.
     */
    int hash() const;

    bool has_partition_hash() const;

    const std::vector<byte>& to_byte_array() const;

    int32_t get_type() const;

    const schemas_t& schemas_will_be_replicated() const;

    bool operator<(const data& rhs) const;

    friend bool HAZELCAST_API operator==(const data& lhs, const data& rhs);

private:
    /**
     * Calculated when it is first needed, since it is never needed for most of
     * the values. Threads which calculate it at the same time store the same
     * hash.
     */
    class lazy_hash
    {
    public:
        lazy_hash() = default;

        lazy_hash(const lazy_hash& rhs)
          : value_(rhs.value_.load(std::memory_order_relaxed))
        {
        }

        lazy_hash& operator=(const lazy_hash& rhs)
        {
            value_.store(rhs.value_.load(std::memory_order_relaxed),
                         std::memory_order_relaxed);
            return *this;
        }

        static constexpr int64_t NOT_CALCULATED = INT64_MIN;

        std::atomic<int64_t> value_{ NOT_CALCULATED };
    };

    // Bytes up to this number are freed as they are. The allocator keeps a
    // block of that size for the thread that frees it.
    static constexpr size_t LARGEST_BLOCK_FREED_AS_IS = 1024;

    /**
     * Longer bytes are left to the thread that frees them, for the next
     * object of that length which the thread serializes: the allocator
     * would take and free such a block through its slow path on every call.
     */
    void leave_bytes_to_thread();

    std::vector<byte> data_;
    mutable lazy_hash hash_;
    schemas_t schemas_will_be_replicated_;

    inline int calculate_hash() const;
};

} // namespace pimpl
} // namespace serialization
} // namespace client
} // namespace hazelcast

namespace std {
template<>
class HAZELCAST_API hash<hazelcast::client::serialization::pimpl::data>
{
public:
    std::size_t operator()(
      const hazelcast::client::serialization::pimpl::data& val) const noexcept;
};

template<>
class HAZELCAST_API
  hash<std::shared_ptr<hazelcast::client::serialization::pimpl::data>>
{
public:
    std::size_t operator()(
      const std::shared_ptr<hazelcast::client::serialization::pimpl::data>& val)
      const noexcept;
};

template<>
struct HAZELCAST_API
  equal_to<std::shared_ptr<hazelcast::client::serialization::pimpl::data>>
{
    bool operator()(
      const std::shared_ptr<hazelcast::client::serialization::pimpl::data>& lhs,
      const std::shared_ptr<hazelcast::client::serialization::pimpl::data>& rhs)
      const noexcept;
};

template<>
class HAZELCAST_API
  less<std::shared_ptr<hazelcast::client::serialization::pimpl::data>>
{
public:
    bool operator()(
      const std::shared_ptr<hazelcast::client::serialization::pimpl::data>& lhs,
      const std::shared_ptr<hazelcast::client::serialization::pimpl::data>& rhs)
      const noexcept;
};
} // namespace std
