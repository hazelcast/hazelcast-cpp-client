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
#include <vector>
#include <string>
#include <stdint.h>
#include <boost/endian/conversion.hpp>
#include <boost/uuid/uuid.hpp>

#include "hazelcast/util/export.h"
#include "hazelcast/util/ByteBuffer.h"
#include "hazelcast/util/Bits.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/hazelcast_json_value.h"

namespace hazelcast {
namespace client {
namespace serialization {
namespace pimpl {
class HAZELCAST_API data_output
{
public:
    static constexpr const size_t DEFAULT_SIZE = 256;

    /**
     * @param initial_capacity the bytes to reserve; more are taken as needed
     * @param room_ahead whether room is made for more than the write that
     * needs it. Only for an output which nobody reads before it is complete:
     * any other one has the written bytes and no others in its buffer after
     * every write.
     */
    data_output(boost::endian::order byte_order,
                bool dont_write = false,
                size_t initial_capacity = DEFAULT_SIZE,
                bool room_ahead = false);

    /**
     *
     * @return reference to the internal byte buffer.
     */
    inline const std::vector<byte>& to_byte_array() const&;

    /**
     * Moves the internal byte buffer out.
     */
    inline std::vector<byte> to_byte_array() &&;

    /**
     *
     * @param bytes The bytes to be appended to the current buffer
     */
    inline void append_bytes(const std::vector<byte>& bytes);

    /**
     *
     * @param number_of_bytes The zeros to be appended to the current buffer
     */
    inline void write_zero_bytes(size_t number_of_bytes);

    /**
     *
     * @return Returns the current position
     */
    inline size_t position() const;

    /**
     *
     * @param new_pos Sets the new position as specified
     */
    inline void position(size_t new_pos);

    /**
     * @param value to be written
     */
    template<typename T>
    typename std::enable_if<
      std::is_same<byte, typename std::remove_cv<T>::type>::value ||
        std::is_same<char, typename std::remove_cv<T>::type>::value ||
        std::is_same<char16_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<bool, typename std::remove_cv<T>::type>::value ||
        std::is_same<int8_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<int16_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<int32_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<int64_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<float, typename std::remove_cv<T>::type>::value ||
        std::is_same<double, typename std::remove_cv<T>::type>::value ||
        std::is_same<boost::uuids::uuid,
                     typename std::remove_cv<T>::type>::value,
      void>::type inline write(T)
    {
        if (is_no_write_) {
            return;
        }
    }

    template<typename T>
    typename std::enable_if<std::is_same<std::string, T>::value,
                            void>::type inline write(const T* value);

    template<typename T>
    typename std::enable_if<std::is_same<char, T>::value,
                            void>::type inline write(const T* value);

    template<typename T>
    typename std::enable_if<
      std::is_same<std::string, T>::value ||
      std::is_same<hazelcast_json_value, T>::value>::type inline write(const T&)
    {
        if (is_no_write_) {
            return;
        }
    }

    /**
     * @param value to vector of values to be written. Only supported built-in
     * values can be written.
     */
    template<typename T>
    typename std::enable_if<std::is_same<std::vector<byte>, T>::value ||
                              std::is_same<std::vector<char>, T>::value ||
                              std::is_same<std::vector<bool>, T>::value ||
                              std::is_same<std::vector<int8_t>, T>::value ||
                              std::is_same<std::vector<int16_t>, T>::value ||
                              std::is_same<std::vector<int32_t>, T>::value ||
                              std::is_same<std::vector<int64_t>, T>::value ||
                              std::is_same<std::vector<float>, T>::value ||
                              std::is_same<std::vector<double>, T>::value ||
                              std::is_same<std::vector<std::string>, T>::value,
                            void>::type inline write(const T& value);

    template<typename T>
    typename std::enable_if<std::is_same<std::vector<byte>, T>::value ||
                              std::is_same<std::vector<char>, T>::value ||
                              std::is_same<std::vector<bool>, T>::value ||
                              std::is_same<std::vector<int8_t>, T>::value ||
                              std::is_same<std::vector<int16_t>, T>::value ||
                              std::is_same<std::vector<int32_t>, T>::value ||
                              std::is_same<std::vector<int64_t>, T>::value ||
                              std::is_same<std::vector<float>, T>::value ||
                              std::is_same<std::vector<double>, T>::value ||
                              std::is_same<std::vector<std::string>, T>::value,
                            void>::type inline write(const T* value);

    void write(int32_t value, boost::endian::order byte_order);

protected:
    template<typename T>
    void write_elements(const std::vector<T>& values)
    {
        for (typename std::vector<T>::const_reference item : values) {
            write<T>(item);
        }
    }

    void write_elements(const std::vector<int16_t>& values)
    {
        write_numbers(values);
    }

    void write_elements(const std::vector<int32_t>& values)
    {
        write_numbers(values);
    }

    void write_elements(const std::vector<int64_t>& values)
    {
        write_numbers(values);
    }

    void write_elements(const std::vector<float>& values)
    {
        write_numbers(values);
    }

    void write_elements(const std::vector<double>& values)
    {
        write_numbers(values);
    }

    template<typename T>
    void write_numbers(const std::vector<T>& values)
    {
        const size_t number_of_bytes = values.size() * sizeof(T);
        if (number_of_bytes > room_) {
            make_room(number_of_bytes);
        }
        byte* to = output_stream_.data() + position();
        // Read once: as far as the compiler knows, the bytes written below
        // could be those of byte_order_
        const bool reverse = byte_order_ != boost::endian::order::native;
        for (T value : values) {
            if (reverse) {
                boost::endian::endian_reverse_inplace(value);
            }
            std::memcpy(to, &value, sizeof(T));
            to += sizeof(T);
        }
        room_ -= number_of_bytes;
    }

    void write_elements(const std::vector<byte>& values)
    {
        append_bytes(values);
    }

    void write_elements(const std::vector<int8_t>& values)
    {
        append(reinterpret_cast<const byte*>(values.data()), values.size());
    }

    /**
     * For a number, which is in the byte order of the output already: one
     * comparison and one store. The vector cannot do that: it takes a byte
     * with a comparison and a store, and a range through a call that costs
     * more than the few bytes of a number do.
     */
    template<typename T>
    void append_few(T value)
    {
        if (sizeof(T) > room_) {
            append_few_past_room(reinterpret_cast<const byte*>(&value),
                                 sizeof(T));
            return;
        }
        std::memcpy(output_stream_.data() + position(), &value, sizeof(T));
        room_ -= sizeof(T);
    }

    void append_few_past_room(const byte* bytes, size_t number_of_bytes);

    void append(const byte* bytes, size_t number_of_bytes)
    {
        if (number_of_bytes > room_) {
            // Not through the room: it would be filled with zeros first
            drop_room();
            output_stream_.insert(
              output_stream_.end(), bytes, bytes + number_of_bytes);
        } else if (number_of_bytes) {
            std::memcpy(
              output_stream_.data() + position(), bytes, number_of_bytes);
            room_ -= number_of_bytes;
        }
    }

    /**
     * Makes room_ at least the given number of bytes.
     */
    void make_room(size_t number_of_bytes);

    void drop_room()
    {
        if (room_) {
            output_stream_.erase(output_stream_.end() - room_,
                                 output_stream_.end());
            room_ = 0;
        }
    }

    boost::endian::order byte_order_;
    bool is_no_write_;
    bool room_ahead_;
    std::vector<byte> output_stream_;
    /**
     * The bytes at the end of output_stream_ which are not written yet. They
     * are zero, and the position is before them.
     */
    size_t room_{ 0 };

    void check_available(size_t index, int requested_length);
    void write_boolean_bit_at(size_t index, size_t offset_in_bits, bool value);

    template<typename T>
    typename std::enable_if<
      std::is_same<float, typename std::remove_cv<T>::type>::value,
      void>::type
    write_at(size_t index, T value)
    {
        union
        {
            float f;
            int32_t i;
        } u;
        u.f = value;
        write_at<int32_t>(index, u.i);
    }

    template<typename T>
    typename std::enable_if<
      std::is_same<double, typename std::remove_cv<T>::type>::value,
      void>::type
    write_at(size_t index, T value)
    {
        union
        {
            double d;
            int64_t l;
        } u;
        u.d = value;
        write_at<int64_t>(index, u.l);
    }

    template<typename T>
    typename std::enable_if<
      std::is_same<int8_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<int16_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<int32_t, typename std::remove_cv<T>::type>::value ||
        std::is_same<int64_t, typename std::remove_cv<T>::type>::value,
      void>::type
    write_at(size_t index, T value)
    {
        if (is_no_write_) {
            return;
        }
        check_available(index, sizeof(T));
        if (byte_order_ == boost::endian::order::big) {
            boost::endian::native_to_big_inplace(value);
        } else {
            boost::endian::native_to_little_inplace(value);
        }
        std::memcpy(&output_stream_[index], &value, sizeof(T));
    }
};

const std::vector<byte>&
data_output::to_byte_array() const&
{
    // Changes an output with room ahead only, which is not a shared one
    const_cast<data_output*>(this)->drop_room();
    return output_stream_;
}

std::vector<byte>
data_output::to_byte_array() &&
{
    drop_room();
    return std::move(output_stream_);
}

void
data_output::append_bytes(const std::vector<byte>& bytes)
{
    append(bytes.data(), bytes.size());
}

void
data_output::write_zero_bytes(size_t number_of_bytes)
{
    if (number_of_bytes > room_) {
        make_room(number_of_bytes);
    }
    room_ -= number_of_bytes;
}

size_t
data_output::position() const
{
    return output_stream_.size() - room_;
}

void
data_output::position(size_t new_pos)
{
    if (is_no_write_) {
        return;
    }
    if (position() < new_pos) {
        write_zero_bytes(new_pos - position());
    }
}

template<>
inline void
data_output::write(byte i)
{
    if (is_no_write_) {
        return;
    }
    append_few(i);
}

template<>
inline void
data_output::write(int16_t value)
{
    if (is_no_write_) {
        return;
    }
    if (byte_order_ == boost::endian::order::big) {
        boost::endian::native_to_big_inplace(value);
    } else {
        boost::endian::native_to_little_inplace(value);
    }
    append_few(value);
}

template<>
inline void
data_output::write(char i)
{
    // C++ `char` is one byte only, `char16_t` is two bytes
    write<int16_t>(i);
}

template<>
inline void
data_output::write(char16_t i)
{
    write<int16_t>(i);
}

inline void
data_output::write(int32_t value, boost::endian::order byte_order)
{
    if (is_no_write_) {
        return;
    }
    if (byte_order == boost::endian::order::big) {
        boost::endian::native_to_big_inplace(value);
    } else {
        boost::endian::native_to_little_inplace(value);
    }
    append_few(value);
}

template<>
inline void
data_output::write(int32_t value)
{
    write(value, byte_order_);
}

template<>
inline void
data_output::write(int64_t value)
{
    if (is_no_write_) {
        return;
    }
    if (byte_order_ == boost::endian::order::big) {
        boost::endian::native_to_big_inplace(value);
    } else {
        boost::endian::native_to_little_inplace(value);
    }
    append_few(value);
}

template<>
inline void
data_output::write(float x)
{
    if (is_no_write_) {
        return;
    }
    union
    {
        float f;
        int32_t i;
    } u;
    u.f = x;
    write<int32_t>(u.i);
}

template<>
inline void
data_output::write(double v)
{
    if (is_no_write_) {
        return;
    }
    union
    {
        double d;
        int64_t l;
    } u;
    u.d = v;
    write<int64_t>(u.l);
}

template<>
inline void
data_output::write(bool value)
{
    if (is_no_write_) {
        return;
    }
    write<byte>(value);
}

template<>
inline void
data_output::write(int8_t value)
{
    if (is_no_write_) {
        return;
    }
    write<byte>(value);
}

template<>
HAZELCAST_API void
data_output::write(boost::uuids::uuid value);

template<>
HAZELCAST_API void
data_output::write(const std::string& value);

template<>
HAZELCAST_API void
data_output::write(const hazelcast_json_value& value);

template<typename T>
typename std::enable_if<std::is_same<std::string, T>::value, void>::type
data_output::write(const T* value)
{
    if (is_no_write_) {
        return;
    }
    if (!value) {
        write<int32_t>(util::Bits::NULL_ARRAY);
        return;
    }

    write(*value);
}

template<typename T>
typename std::enable_if<std::is_same<char, T>::value, void>::type
data_output::write(const T* value)
{
    if (is_no_write_) {
        return;
    }
    if (!value) {
        write<int32_t>(util::Bits::NULL_ARRAY);
        return;
    }
    write(std::string(value));
}

template<typename T>
typename std::enable_if<std::is_same<std::vector<byte>, T>::value ||
                          std::is_same<std::vector<char>, T>::value ||
                          std::is_same<std::vector<bool>, T>::value ||
                          std::is_same<std::vector<int8_t>, T>::value ||
                          std::is_same<std::vector<int16_t>, T>::value ||
                          std::is_same<std::vector<int32_t>, T>::value ||
                          std::is_same<std::vector<int64_t>, T>::value ||
                          std::is_same<std::vector<float>, T>::value ||
                          std::is_same<std::vector<double>, T>::value ||
                          std::is_same<std::vector<std::string>, T>::value,
                        void>::type
data_output::write(const T& value)
{
    if (is_no_write_) {
        return;
    }
    int32_t len = (int32_t)value.size();
    write<int32_t>(len);
    write_elements(value);
}

template<typename T>
typename std::enable_if<std::is_same<std::vector<byte>, T>::value ||
                          std::is_same<std::vector<char>, T>::value ||
                          std::is_same<std::vector<bool>, T>::value ||
                          std::is_same<std::vector<int8_t>, T>::value ||
                          std::is_same<std::vector<int16_t>, T>::value ||
                          std::is_same<std::vector<int32_t>, T>::value ||
                          std::is_same<std::vector<int64_t>, T>::value ||
                          std::is_same<std::vector<float>, T>::value ||
                          std::is_same<std::vector<double>, T>::value ||
                          std::is_same<std::vector<std::string>, T>::value,
                        void>::type
data_output::write(const T* value)
{
    if (is_no_write_) {
        return;
    }
    if (!value) {
        write<int32_t>(util::Bits::NULL_ARRAY);
        return;
    }

    write(*value);
}
} // namespace pimpl
} // namespace serialization
} // namespace client
} // namespace hazelcast
