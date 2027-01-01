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
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <vector>

#include <boost/endian/conversion.hpp>

#include "hazelcast/client/serialization/pimpl/data.h"
#include "hazelcast/util/MurmurHash3.h"

namespace hazelcast {
namespace client {
namespace serialization {
namespace pimpl {

/**
 * Refers to the bytes of a key and has a copy of the first ones: two short keys
 * are compared without following a pointer.
 */
class key_bytes
{
public:
    key_bytes(const byte* bytes, std::size_t size)
      : size_(size)
      , bytes_(bytes)
    {
        std::memcpy(first_, bytes, (std::min)(size, sizeof(first_)));
    }

    /// The key is a number: the bytes which data has for it
    template<typename T>
    key_bytes(T number, std::int32_t type_id, boost::endian::order order)
      : size_(8 + sizeof(T))
      , bytes_(nullptr)
    {
        // The hash of the partition is zero, as it is for every key which
        // does not choose its partition
        auto* bytes = reinterpret_cast<byte*>(first_);
        type_id = boost::endian::native_to_big(type_id);
        std::memcpy(bytes + 4, &type_id, sizeof(type_id));
        if (order != boost::endian::order::native) {
            boost::endian::endian_reverse_inplace(number);
        }
        std::memcpy(bytes + 8, &number, sizeof(number));
    }

    std::size_t size() const { return size_; }

    /// Whether this object has all bytes of the key itself
    bool is_short() const { return size_ <= sizeof(first_); }

    const byte* begin() const
    {
        return is_short() ? reinterpret_cast<const byte*>(first_) : bytes_;
    }

    /// The same bytes somewhere else. A short key refers to nothing.
    void refer_to(const byte* bytes) { bytes_ = bytes; }

    std::shared_ptr<data> to_data() const
    {
        return std::make_shared<data>(
          std::vector<byte>(begin(), begin() + size_));
    }

    bool operator==(const key_bytes& rhs) const
    {
        return size_ == rhs.size_ &&
               ((first_[0] ^ rhs.first_[0]) | (first_[1] ^ rhs.first_[1]) |
                (first_[2] ^ rhs.first_[2])) == 0 &&
               (size_ <= sizeof(first_) ||
                std::memcmp(bytes_ + sizeof(first_),
                            rhs.bytes_ + sizeof(first_),
                            size_ - sizeof(first_)) == 0);
    }

private:
    std::size_t size_;
    /// Zeros after a shorter key
    std::uint64_t first_[3] = { 0, 0, 0 };
    const byte* bytes_;
};

/// What the near cache is asked for
class lookup_key
{
public:
    /// @param key must outlive this object
    explicit lookup_key(const data& key)
      : bytes_(key.to_byte_array().data(), key.total_size())
      , hash_(key.hash())
    {
    }

    /// Of a number, without a data for it
    template<typename T>
    lookup_key(T number, std::int32_t type_id, boost::endian::order order)
      : bytes_(number, type_id, order)
      , hash_(util::murmur_hash3_x86_32(bytes_.begin() + 8, sizeof(T)))
    {
    }

    const key_bytes& bytes() const { return bytes_; }

    /// @return what std::hash returns for the data
    std::size_t hash() const { return std::hash<int>{}(hash_); }

    /// @return what the data has as the hash of its partition
    int partition_hash() const { return hash_; }

    std::shared_ptr<data> to_data() const { return bytes_.to_data(); }

private:
    key_bytes bytes_;
    int hash_;
};

/**
 * How a sharded_map keeps a serialized key: its bytes, and those of a short key
 * in the entry itself. A data would be a block for the data and one for its
 * bytes with each entry, and hardly anything asks an entry for its key.
 */
class stored_key
{
public:
    explicit stored_key(const std::shared_ptr<data>& key)
      : stored_key(key_bytes(key->to_byte_array().data(), key->total_size()))
    {
    }

    stored_key(const stored_key& rhs)
      : stored_key(rhs.bytes_)
    {
    }

    stored_key& operator=(const stored_key&) = delete;

    ~stored_key()
    {
        if (!bytes_.is_short()) {
            delete[] bytes_.begin();
        }
    }

    /// @return a new data each time
    std::shared_ptr<data> get() const { return bytes_.to_data(); }

    bool equals(const std::shared_ptr<data>& key) const
    {
        return equals(
          key_bytes(key->to_byte_array().data(), key->total_size()));
    }

    bool equals(const key_bytes& key) const { return bytes_ == key; }

private:
    explicit stored_key(const key_bytes& bytes)
      : bytes_(bytes)
    {
        byte* own = nullptr;
        if (!bytes_.is_short()) {
            own = new byte[bytes_.size()];
            std::memcpy(own, bytes.begin(), bytes_.size());
        }
        bytes_.refer_to(own);
    }

    /// Refers to bytes which this object owns
    key_bytes bytes_;
};

} // namespace pimpl
} // namespace serialization
} // namespace client
} // namespace hazelcast
