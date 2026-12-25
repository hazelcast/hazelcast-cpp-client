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

#include <assert.h>

#include <boost/uuid/uuid_io.hpp>

#include "hazelcast/client/protocol/ClientMessage.h"
#include <hazelcast/client/protocol/ClientProtocolErrorCodes.h>
#include "hazelcast/util/ByteBuffer.h"
#include "hazelcast/util/Util.h"
#include "hazelcast/client/member.h"
#include "hazelcast/client/protocol/ClientExceptionFactory.h"
#include "hazelcast/client/protocol/codec/ErrorCodec.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/protocol/ClientMessageBuilder.h"
#include "hazelcast/client/connection/Connection.h"
#include "hazelcast/client/protocol/UsernamePasswordCredentials.h"
#include "hazelcast/cp/cp.h"
#include "hazelcast/client/protocol/codec/builtin/custom_type_factory.h"
#include "hazelcast/client/protocol/codec/builtin/sql_page_codec.h"

namespace hazelcast {
namespace client {
namespace protocol {
const std::string ClientTypes::CPP = "CPP";

constexpr size_t ClientMessage::EXPECTED_DATA_BLOCK_SIZE;
constexpr size_t ClientMessage::LARGEST_REUSED_LENGTH;
constexpr size_t ClientMessage::INLINE_DATA_SIZE;
constexpr size_t ClientMessage::REQUEST_HEADER_LEN;

const ClientMessage::frame_header_type ClientMessage::NULL_FRAME{
    ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS,
    ClientMessage::IS_NULL_FLAG
};
const ClientMessage::frame_header_type ClientMessage::BEGIN_FRAME{
    ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS,
    ClientMessage::BEGIN_DATA_STRUCTURE_FLAG
};
const ClientMessage::frame_header_type ClientMessage::END_FRAME{
    ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS,
    ClientMessage::END_DATA_STRUCTURE_FLAG
};

ClientMessage::ClientMessage()
  : retryable_(false)
  , contains_serialized_data_in_request_(false)
{
}

ClientMessage::ClientMessage(size_t initial_frame_size, bool is_fingle_frame)
  : retryable_(false)
  , contains_serialized_data_in_request_(false)
{
    // The fields of the header which are set later start as zeros
    auto* header = wr_ptr(REQUEST_HEADER_LEN);
    std::memset(header, 0, REQUEST_HEADER_LEN);
    auto* initial_frame = reinterpret_cast<frame_header_type*>(header);
    initial_frame->frame_len = (int32_t)initial_frame_size;
    initial_frame->flags =
      is_fingle_frame
        ? static_cast<int16_t>(ClientMessage::UNFRAGMENTED_MESSAGE) |
            static_cast<int16_t>(ClientMessage::IS_FINAL_FLAG)
        : ClientMessage::UNFRAGMENTED_MESSAGE;
}

namespace {
// Set when the buffer below is gone. A message can still be freed on a thread
// after that: by the destructor of another object of the thread, or of a
// static object when the process exits.
thread_local bool spare_buffer_destroyed = false;

// The buffer which this thread kept from a message it freed
struct spare_buffer_holder
{
    ClientMessage::frame_buffer buffer;

    ~spare_buffer_holder() { spare_buffer_destroyed = true; }
};
thread_local spare_buffer_holder spare;

// A buffer longer than this is not kept
constexpr size_t LARGEST_SPARE_BUFFER = 16 * 1024;
} // namespace

void
ClientMessage::leave_last_buffer_to_thread()
{
    if (spare_buffer_destroyed) {
        return;
    }
    auto& last = data_buffer_.back();
    if (last.capacity() > spare.buffer.capacity() &&
        last.capacity() <= LARGEST_SPARE_BUFFER) {
        last.clear();
        spare.buffer = std::move(last);
    }
}

void
ClientMessage::add_buffer(size_t bytes_to_reserve)
{
    if (data_buffer_.size() == 1 &&
        data_buffer_[0].capacity() <= INLINE_DATA_SIZE &&
        data_buffer_[0].size() + bytes_to_reserve <= EXPECTED_DATA_BLOCK_SIZE) {
        data_buffer_[0].reserve(EXPECTED_DATA_BLOCK_SIZE);
        return;
    }
    data_buffer_.emplace_back();
    // Only the first bytes of a message stay inside it. A later buffer with
    // room for 128 bytes would make a buffer of each short piece of a long
    // request.
    if (data_buffer_.size() == 1 && bytes_to_reserve <= INLINE_DATA_SIZE) {
        return;
    }
    if (bytes_to_reserve > EXPECTED_DATA_BLOCK_SIZE &&
        !spare_buffer_destroyed &&
        spare.buffer.capacity() >= bytes_to_reserve) {
        // Not swap(): with Boost 1.83, swap() called on an empty buffer that
        // has its bytes inside leaves the block of the other one where it is
        data_buffer_.back() = std::move(spare.buffer);
    } else {
        data_buffer_.back().reserve(
          (std::max)(EXPECTED_DATA_BLOCK_SIZE, bytes_to_reserve));
    }
}

void
ClientMessage::wrap_for_read()
{
    buffer_index_ = 0;
    offset_ = 0;
}

void
ClientMessage::clear()
{
    // A buffer longer than this is not kept for the next message
    const size_t largest_kept = LARGEST_REUSED_LENGTH;

    if (!data_buffer_.empty() && data_buffer_[0].capacity() <= largest_kept) {
        const auto length = size();
        data_buffer_.erase(data_buffer_.begin() + 1, data_buffer_.end());
        data_buffer_[0].clear();
        if (length <= largest_kept) {
            // The next message read into this one is likely to be as long.
            // With room for all of it in the buffer that is kept, a message
            // which does not fit the first buffer does not take another
            // buffer and free it again each time.
            data_buffer_[0].reserve(length);
        }
    } else {
        data_buffer_.clear();
    }
    buffer_index_ = 0;
    offset_ = 0;
    retryable_ = false;
    contains_serialized_data_in_request_ = false;
    operation_name_ = "";
    schemas_will_be_replicated_.clear();
}

//----- Setter methods begin --------------------------------------
void
ClientMessage::set_message_type(int32_t type)
{
    boost::endian::
      endian_store<boost::int64_t, 8, boost::endian::order::little>(
        &data_buffer_[0][TYPE_FIELD_OFFSET], type);
}

void
ClientMessage::set_correlation_id(int64_t id)
{
    boost::endian::
      endian_store<boost::int64_t, 8, boost::endian::order::little>(
        &data_buffer_[0][CORRELATION_ID_FIELD_OFFSET], id);
}

void
ClientMessage::set_partition_id(int32_t partition_id)
{
    boost::endian::
      endian_store<boost::int32_t, 4, boost::endian::order::little>(
        &data_buffer_[0][PARTITION_ID_FIELD_OFFSET], partition_id);
}

template<>
void
ClientMessage::set(
  const std::vector<std::pair<boost::uuids::uuid, int64_t>>& values,
  bool is_final)
{
    auto* f = reinterpret_cast<frame_header_type*>(
      wr_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS));
    f->frame_len = (int32_t)(values.size() * (UUID_SIZE + INT64_SIZE) +
                             SIZE_OF_FRAME_LENGTH_AND_FLAGS);
    f->flags = is_final ? IS_FINAL_FLAG : DEFAULT_FLAGS;
    for (auto& p : values) {
        set(p.first);
        set(p.second);
    }
}

template<>
void
ClientMessage::set(const std::vector<boost::uuids::uuid>& values, bool is_final)
{
    auto* h = reinterpret_cast<frame_header_type*>(
      wr_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS));
    h->frame_len =
      (int32_t)(SIZE_OF_FRAME_LENGTH_AND_FLAGS + values.size() * UUID_SIZE);
    h->flags = is_final ? IS_FINAL_FLAG : DEFAULT_FLAGS;
    for (auto& v : values) {
        set(v);
    }
}

template<>
void
ClientMessage::set(const std::vector<byte>& values, bool is_final)
{
    set_primitive_vector(values, is_final);
}

template<>
void
ClientMessage::set(const std::vector<int32_t>& values, bool is_final)
{
    set_primitive_vector(values, is_final);
}

template<>
void
ClientMessage::set(const std::vector<int64_t>& values, bool is_final)
{
    set_primitive_vector(values, is_final);
}

void
ClientMessage::set(const query::anchor_data_list& list, bool is_final)
{
    add_begin_frame();
    set(list.page_list);
    set(list.data_list);
    add_end_frame(is_final);
}

void
ClientMessage::set(const std::vector<serialization::pimpl::data>& values,
                   bool is_final)
{
    // An empty value is a frame without bytes
    auto frame_length = [](const serialization::pimpl::data& value) {
        return SIZE_OF_FRAME_LENGTH_AND_FLAGS + value.to_byte_array().size();
    };
    // With the frame at the end
    size_t remaining = SIZE_OF_FRAME_LENGTH_AND_FLAGS;
    for (const auto& value : values) {
        remaining += frame_length(value);
    }

    add_begin_frame();
    for (const auto& value : values) {
        auto length = frame_length(value);
        auto& last = data_buffer_.back();
        if (last.capacity() - last.size() < length) {
            add_buffer(
              (std::max)(length, (std::min)(remaining, LARGEST_SPARE_BUFFER)));
        }
        set(value);
        remaining -= length;
    }
    add_end_frame(is_final);
}

void
ClientMessage::set(const codec::holder::paging_predicate_holder& p,
                   bool is_final)
{
    add_begin_frame();

    auto f = reinterpret_cast<frame_header_type*>(
      wr_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS));
    f->frame_len = SIZE_OF_FRAME_LENGTH_AND_FLAGS + 2 * INT32_SIZE + INT8_SIZE;
    f->flags = DEFAULT_FLAGS;
    set(p.page_size);
    set(p.page);
    set(p.iteration_type);

    set(p.anchor_list);

    set(p.predicate_data);
    set(p.comparator_data);
    set(static_cast<serialization::pimpl::data*>(nullptr));

    add_end_frame(is_final);
}

//----- Setter methods end ---------------------

void
ClientMessage::fill_message_from(util::ByteBuffer& byte_buff,
                                 bool& is_final,
                                 size_t& remaining_bytes_in_frame)
{
    // Calculate the number of messages to read from the buffer first and then
    // do read_bytes we add the frame sizes including the final frame to find
    // the total. If there were bytes of a frame (remaining_bytes_in_frame) to
    // read from the previous call, it is read.
    auto remaining = byte_buff.remaining();
    if (remaining_bytes_in_frame) {
        size_t bytes_to_read = (std::min)(remaining_bytes_in_frame, remaining);
        append(static_cast<byte*>(byte_buff.ix()), bytes_to_read);
        byte_buff.safe_increment_position(bytes_to_read);
        remaining_bytes_in_frame -= bytes_to_read;
        if (remaining_bytes_in_frame > 0 || is_final) {
            return;
        }
    }

    remaining_bytes_in_frame = 0;
    // more bytes to read
    while (remaining_bytes_in_frame == 0 && !is_final &&
           (remaining = byte_buff.remaining()) >=
             ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS) {
        // start of the frame here
        auto read_ptr = static_cast<byte*>(byte_buff.ix());
        auto* f = reinterpret_cast<frame_header_type*>(read_ptr);
        auto frame_len =
          static_cast<size_t>(static_cast<int32_t>(f->frame_len));
        is_final =
          ClientMessage::is_flag_set(f->flags, ClientMessage::IS_FINAL_FLAG);
        if (data_buffer_.size() > 2 &&
            data_buffer_.back().capacity() - data_buffer_.back().size() <
              frame_len) {
            // A response with many values, each in a frame: with buffers that
            // double it takes a few of them, not one per value or two. The
            // second one may have the size of a single large value.
            add_buffer((std::max)(frame_len,
                                  (std::min)(2 * data_buffer_.back().capacity(),
                                             LARGEST_SPARE_BUFFER)));
        }
        auto actual_bytes_to_read = (std::min)(frame_len, remaining);
        append(read_ptr, actual_bytes_to_read, frame_len);
        byte_buff.safe_increment_position(actual_bytes_to_read);
        remaining_bytes_in_frame = frame_len - actual_bytes_to_read;
    }
}

size_t
ClientMessage::size() const
{
    size_t len = 0;
    for (auto& v : data_buffer_) {
        len += v.size();
    }
    return len;
}

int32_t
ClientMessage::get_message_type() const
{
    return boost::endian::
      endian_load<boost::int32_t, 4, boost::endian::order::little>(
        &data_buffer_[0][TYPE_FIELD_OFFSET]);
}

uint16_t
ClientMessage::get_header_flags() const
{
    return boost::endian::
      endian_load<boost::uint16_t, 2, boost::endian::order::little>(
        &data_buffer_[0][FLAGS_FIELD_OFFSET]);
}

void
ClientMessage::set_header_flags(uint16_t new_flags)
{
    return boost::endian::
      endian_store<boost::uint16_t, 2, boost::endian::order::little>(
        &data_buffer_[0][FLAGS_FIELD_OFFSET], new_flags);
}

int64_t
ClientMessage::get_correlation_id() const
{
    return boost::endian::
      endian_load<boost::int64_t, 8, boost::endian::order::little>(
        &data_buffer_[0][CORRELATION_ID_FIELD_OFFSET]);
}

int8_t
ClientMessage::get_number_of_backups() const
{
    return data_buffer_[0][RESPONSE_BACKUP_ACKS_FIELD_OFFSET];
}

int32_t
ClientMessage::get_partition_id() const
{
    return boost::endian::
      endian_load<boost::int32_t, 4, boost::endian::order::little>(
        &data_buffer_[0][PARTITION_ID_FIELD_OFFSET]);
}

void
ClientMessage::append(std::shared_ptr<ClientMessage> msg)
{
    // no need to double check if correlation ids match here,
    // since we make sure that this is guaranteed at the caller that they are
    // matching !
    data_buffer_.insert(
      data_buffer_.end(), msg->data_buffer_.begin(), msg->data_buffer_.end());
}

bool
ClientMessage::is_retryable() const
{
    return retryable_;
}

void
ClientMessage::set_retryable(bool should_retry)
{
    retryable_ = should_retry;
}

void
ClientMessage::throw_no_bytes_left(size_t requested_bytes) const
{
    BOOST_THROW_EXCEPTION(client::exception::hazelcast_serialization(
      "peek",
      (boost::format("Not enough bytes in client message to "
                     "read. Requested %1% bytes but "
                     "there is no more bytes left to read. %2%") %
       requested_bytes % *this)
        .str()));
}

void
ClientMessage::throw_not_enough_bytes_left(size_t requested_bytes) const
{
    BOOST_THROW_EXCEPTION(client::exception::hazelcast_serialization(
      "peek",
      (boost::format("Not enough bytes in client message to read. "
                     "Requested %1% bytes but there "
                     "is not enough bytes left to read. %2%") %
       requested_bytes % *this)
        .str()));
}

std::string
ClientMessage::get_operation_name() const
{
    return operation_name_;
}

void
ClientMessage::set_operation_name(const char* name)
{
    operation_name_ = name;
}

std::ostream&
operator<<(std::ostream& os, const ClientMessage& msg)
{
    os << "ClientMessage{length=" << msg.size()
       << ", operation=" << msg.get_operation_name()
       << ", isRetryable=" << msg.is_retryable();

    auto begin_fragment = msg.is_flag_set(ClientMessage::BEGIN_FRAGMENT_FLAG);
    auto unfragmented = msg.is_flag_set(ClientMessage::UNFRAGMENTED_MESSAGE);

    // print correlation id, and message type only if it is unfragmented message
    // or the first message of a fragmented message
    if (unfragmented) {
        os << ", correlationId = " << msg.get_correlation_id()
           << ", messageType = 0x" << std::hex << msg.get_message_type()
           << std::dec << ", flags = 0x" << std::hex << msg.get_header_flags()
           << std::dec << ", is backup aware = "
           << ClientMessage::is_flag_set(msg.get_header_flags(),
                                         ClientMessage::BACKUP_AWARE_FLAG)
           << ", is backup event = "
           << ClientMessage::is_flag_set(msg.get_header_flags(),
                                         ClientMessage::BACKUP_EVENT_FLAG)
           << ", isEvent = "
           << ClientMessage::is_flag_set(msg.get_header_flags(),
                                         ClientMessage::IS_EVENT_FLAG)
           << "}";
    } else if (begin_fragment) {
        os << ", fragmentationId = "
           << boost::endian::
                endian_load<boost::int64_t, 8, boost::endian::order::little>(
                  &msg.data_buffer_[0][ClientMessage::FRAGMENTATION_ID_OFFSET])
           << ", correlationId = " << msg.get_correlation_id()
           << ", messageType = 0x" << std::hex << msg.get_message_type()
           << std::dec << ", flags = 0x" << std::hex << msg.get_header_flags()
           << std::dec << ", is backup aware = "
           << ClientMessage::is_flag_set(msg.get_header_flags(),
                                         ClientMessage::BACKUP_AWARE_FLAG)
           << ", is backup event = "
           << ClientMessage::is_flag_set(msg.get_header_flags(),
                                         ClientMessage::BACKUP_EVENT_FLAG)
           << ", isEvent = "
           << ClientMessage::is_flag_set(msg.get_header_flags(),
                                         ClientMessage::IS_EVENT_FLAG)
           << "}";
    } else {
        os << ", fragmentationId = "
           << boost::endian::
                endian_load<boost::int64_t, 8, boost::endian::order::little>(
                  &msg.data_buffer_[0][ClientMessage::FRAGMENTATION_ID_OFFSET]);
    }
    os << ", is_fragmented = " << (unfragmented ? "no" : "yes");

    return os;
}

void
ClientMessage::set(unsigned char* /* memory */, boost::uuids::uuid uuid)
{
    static_assert(uuid.size() == util::Bits::UUID_SIZE_IN_BYTES,
                  "uuid size must be 16");
    std::memcpy(wr_ptr(uuid.size()), &uuid.data[0], uuid.size());
}

void
ClientMessage::fast_forward_to_end_frame()
{
    // We are starting from 1 because of the BEGIN_FRAME we read
    // in the beginning of the decode method
    int number_expected_frames = 1;
    while (number_expected_frames) {
        auto* f = reinterpret_cast<frame_header_type*>(
          rd_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS));

        int16_t flags = f->flags;
        if (is_flag_set(flags, END_DATA_STRUCTURE_FLAG)) {
            number_expected_frames--;
        } else if (is_flag_set(flags, BEGIN_DATA_STRUCTURE_FLAG)) {
            number_expected_frames++;
        }

        // skip current frame
        rd_ptr(static_cast<int32_t>(f->frame_len) -
               SIZE_OF_FRAME_LENGTH_AND_FLAGS);
    }
}

const std::vector<serialization::pimpl::schema>&
ClientMessage::schemas_will_be_replicated() const
{
    return schemas_will_be_replicated_;
}

const ClientMessage::frame_header_type&
ClientMessage::null_frame()
{
    return NULL_FRAME;
}

const ClientMessage::frame_header_type&
ClientMessage::begin_frame()
{
    return BEGIN_FRAME;
}

const ClientMessage::frame_header_type&
ClientMessage::end_frame()
{
    return END_FRAME;
}

void
ClientMessage::drop_fragmentation_frame()
{
    data_buffer_[0].erase(data_buffer_[0].begin(),
                          data_buffer_[0].begin() + FRAGMENTATION_ID_OFFSET +
                            INT64_SIZE);
}

bool
ClientMessage::contains_serialized_data_in_request() const
{
    return contains_serialized_data_in_request_;
}

void
ClientMessage::set(const cp::raft_group_id& o, bool is_final)
{
    add_begin_frame();

    auto f = reinterpret_cast<frame_header_type*>(
      wr_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS));
    f->frame_len = SIZE_OF_FRAME_LENGTH_AND_FLAGS + 2 * INT64_SIZE;
    f->flags = DEFAULT_FLAGS;
    set(o.seed);
    set(o.group_id);

    set(o.name);

    add_end_frame(is_final);
}

template<typename T>
typename std::enable_if<std::is_same<T, cp::raft_group_id>::value, T>::type
ClientMessage::get()
{
    // skip begin frame
    rd_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS);

    // skip header of the frame
    auto f = reinterpret_cast<frame_header_type*>(
      rd_ptr(SIZE_OF_FRAME_LENGTH_AND_FLAGS));
    auto seed = get<int64_t>();
    auto id = get<int64_t>();
    rd_ptr(static_cast<int32_t>(f->frame_len) - SIZE_OF_FRAME_LENGTH_AND_FLAGS -
           2 * INT64_SIZE);

    auto name = get<std::string>();

    fast_forward_to_end_frame();

    return { std::move(name), seed, id };
}
template cp::raft_group_id
ClientMessage::get<cp::raft_group_id>();

ExceptionFactory::~ExceptionFactory() = default;

ClientExceptionFactory::ClientExceptionFactory()
{
    register_exception(
      UNDEFINED, new ExceptionFactoryImpl<exception::undefined_error_code>());
    register_exception(
      ARRAY_INDEX_OUT_OF_BOUNDS,
      new ExceptionFactoryImpl<exception::array_index_out_of_bounds>());
    register_exception(ARRAY_STORE,
                       new ExceptionFactoryImpl<exception::array_store>());
    register_exception(AUTHENTICATION,
                       new ExceptionFactoryImpl<exception::authentication>());
    register_exception(CACHE_NOT_EXISTS,
                       new ExceptionFactoryImpl<exception::cache_not_exists>());
    register_exception(
      CALLER_NOT_MEMBER,
      new ExceptionFactoryImpl<exception::caller_not_member>());
    register_exception(CANCELLATION,
                       new ExceptionFactoryImpl<exception::cancellation>());
    register_exception(CLASS_CAST,
                       new ExceptionFactoryImpl<exception::class_cast>());
    register_exception(CLASS_NOT_FOUND,
                       new ExceptionFactoryImpl<exception::class_not_found>());
    register_exception(
      CONCURRENT_MODIFICATION,
      new ExceptionFactoryImpl<exception::concurrent_modification>());
    register_exception(CONFIG_MISMATCH,
                       new ExceptionFactoryImpl<exception::config_mismatch>());
    register_exception(
      DISTRIBUTED_OBJECT_DESTROYED,
      new ExceptionFactoryImpl<exception::distributed_object_destroyed>());
    register_exception(ENDOFFILE, new ExceptionFactoryImpl<exception::eof>());
    register_exception(EXECUTION,
                       new ExceptionFactoryImpl<exception::execution>());
    register_exception(HAZELCAST,
                       new ExceptionFactoryImpl<exception::hazelcast_>());
    register_exception(
      HAZELCAST_INSTANCE_NOT_ACTIVE,
      new ExceptionFactoryImpl<exception::hazelcast_instance_not_active>());
    register_exception(
      HAZELCAST_OVERLOAD,
      new ExceptionFactoryImpl<exception::hazelcast_overload>());
    register_exception(
      HAZELCAST_SERIALIZATION,
      new ExceptionFactoryImpl<exception::hazelcast_serialization>());
    register_exception(IO, new ExceptionFactoryImpl<exception::io>());
    register_exception(ILLEGAL_ARGUMENT,
                       new ExceptionFactoryImpl<exception::illegal_argument>());
    register_exception(ILLEGAL_ACCESS_EXCEPTION,
                       new ExceptionFactoryImpl<exception::illegal_access>());
    register_exception(
      ILLEGAL_ACCESS_ERROR,
      new ExceptionFactoryImpl<exception::illegal_access_error>());
    register_exception(
      ILLEGAL_MONITOR_STATE,
      new ExceptionFactoryImpl<exception::illegal_monitor_state>());
    register_exception(ILLEGAL_STATE,
                       new ExceptionFactoryImpl<exception::illegal_state>());
    register_exception(
      ILLEGAL_THREAD_STATE,
      new ExceptionFactoryImpl<exception::illegal_thread_state>());
    register_exception(
      INDEX_OUT_OF_BOUNDS,
      new ExceptionFactoryImpl<exception::index_out_of_bounds>());
    register_exception(INTERRUPTED,
                       new ExceptionFactoryImpl<exception::interrupted>());
    register_exception(INVALID_ADDRESS,
                       new ExceptionFactoryImpl<exception::invalid_address>());
    register_exception(
      INVALID_CONFIGURATION,
      new ExceptionFactoryImpl<exception::invalid_configuration>());
    register_exception(MEMBER_LEFT,
                       new ExceptionFactoryImpl<exception::member_left>());
    register_exception(
      NEGATIVE_ARRAY_SIZE,
      new ExceptionFactoryImpl<exception::negative_array_size>());
    register_exception(NO_SUCH_ELEMENT,
                       new ExceptionFactoryImpl<exception::no_such_element>());
    register_exception(NOT_SERIALIZABLE,
                       new ExceptionFactoryImpl<exception::not_serializable>());
    register_exception(NULL_POINTER,
                       new ExceptionFactoryImpl<exception::null_pointer>());
    register_exception(
      OPERATION_TIMEOUT,
      new ExceptionFactoryImpl<exception::operation_timeout>());
    register_exception(
      PARTITION_MIGRATING,
      new ExceptionFactoryImpl<exception::partition_migrating>());
    register_exception(QUERY, new ExceptionFactoryImpl<exception::query>());
    register_exception(
      QUERY_RESULT_SIZE_EXCEEDED,
      new ExceptionFactoryImpl<exception::query_result_size_exceeded>());
    register_exception(REACHED_MAX_SIZE,
                       new ExceptionFactoryImpl<exception::reached_max_size>());
    register_exception(
      REJECTED_EXECUTION,
      new ExceptionFactoryImpl<exception::rejected_execution>());
    register_exception(
      RESPONSE_ALREADY_SENT,
      new ExceptionFactoryImpl<exception::response_already_sent>());
    register_exception(
      RETRYABLE_HAZELCAST,
      new ExceptionFactoryImpl<exception::retryable_hazelcast>());
    register_exception(RETRYABLE_IO,
                       new ExceptionFactoryImpl<exception::retryable_io>());
    register_exception(RUNTIME, new ExceptionFactoryImpl<exception::runtime>());
    register_exception(
      SECURITY, new ExceptionFactoryImpl<exception::SecurityException>());
    register_exception(SOCK_ERROR,
                       new ExceptionFactoryImpl<exception::socket>());
    register_exception(STALE_SEQUENCE,
                       new ExceptionFactoryImpl<exception::stale_sequence>());
    register_exception(
      TARGET_DISCONNECTED,
      new ExceptionFactoryImpl<exception::target_disconnected>());
    register_exception(
      TARGET_NOT_MEMBER,
      new ExceptionFactoryImpl<exception::target_not_member>());
    register_exception(TIMEOUT, new ExceptionFactoryImpl<exception::timeout>());
    register_exception(TOPIC_OVERLOAD,
                       new ExceptionFactoryImpl<exception::topic_overload>());
    register_exception(TRANSACTION,
                       new ExceptionFactoryImpl<exception::transaction>());
    register_exception(
      TRANSACTION_NOT_ACTIVE,
      new ExceptionFactoryImpl<exception::transaction_not_active>());
    register_exception(
      TRANSACTION_TIMED_OUT,
      new ExceptionFactoryImpl<exception::transaction_timed_out>());
    register_exception(URI_SYNTAX,
                       new ExceptionFactoryImpl<exception::uri_syntax>());
    register_exception(UTF_DATA_FORMAT,
                       new ExceptionFactoryImpl<exception::utf_data_format>());
    register_exception(
      UNSUPPORTED_OPERATION,
      new ExceptionFactoryImpl<exception::unsupported_operation>());
    register_exception(WRONG_TARGET,
                       new ExceptionFactoryImpl<exception::wrong_target>());
    register_exception(XA, new ExceptionFactoryImpl<exception::xa>());
    register_exception(ACCESS_CONTROL,
                       new ExceptionFactoryImpl<exception::access_control>());
    register_exception(LOGIN, new ExceptionFactoryImpl<exception::login>());
    register_exception(
      UNSUPPORTED_CALLBACK,
      new ExceptionFactoryImpl<exception::unsupported_callback>());
    register_exception(
      NO_DATA_MEMBER,
      new ExceptionFactoryImpl<exception::no_data_member_in_cluster>());
    register_exception(
      REPLICATED_MAP_CANT_BE_CREATED,
      new ExceptionFactoryImpl<
        exception::replicated_map_cant_be_created_on_lite_member>());
    register_exception(
      MAX_MESSAGE_SIZE_EXCEEDED,
      new ExceptionFactoryImpl<exception::max_message_size_exceeded>());
    register_exception(
      WAN_REPLICATION_QUEUE_FULL,
      new ExceptionFactoryImpl<exception::wan_replication_queue_full>());
    register_exception(ASSERTION_ERROR,
                       new ExceptionFactoryImpl<exception::assertion_error>());
    register_exception(
      OUT_OF_MEMORY_ERROR,
      new ExceptionFactoryImpl<exception::out_of_memory_error>());
    register_exception(
      STACK_OVERFLOW_ERROR,
      new ExceptionFactoryImpl<exception::stack_overflow_error>());
    register_exception(
      NATIVE_OUT_OF_MEMORY_ERROR,
      new ExceptionFactoryImpl<exception::native_out_of_memory_error>());
    register_exception(
      SERVICE_NOT_FOUND,
      new ExceptionFactoryImpl<exception::service_not_found>());
    register_exception(STALE_TASK_ID,
                       new ExceptionFactoryImpl<exception::stale_task_id>());
    register_exception(DUPLICATE_TASK,
                       new ExceptionFactoryImpl<exception::duplicate_task>());
    register_exception(STALE_TASK,
                       new ExceptionFactoryImpl<exception::stale_task>());
    register_exception(
      LOCAL_MEMBER_RESET,
      new ExceptionFactoryImpl<exception::local_member_reset>());
    register_exception(
      INDETERMINATE_OPERATION_STATE,
      new ExceptionFactoryImpl<exception::indeterminate_operation_state>());
    register_exception(
      FLAKE_ID_NODE_ID_OUT_OF_RANGE_EXCEPTION,
      new ExceptionFactoryImpl<exception::node_id_out_of_range>());
    register_exception(
      TARGET_NOT_REPLICA_EXCEPTION,
      new ExceptionFactoryImpl<exception::target_not_replica>());
    register_exception(
      MUTATION_DISALLOWED_EXCEPTION,
      new ExceptionFactoryImpl<exception::mutation_disallowed>());
    register_exception(CONSISTENCY_LOST_EXCEPTION,
                       new ExceptionFactoryImpl<exception::consistency_lost>());
    register_exception(SESSION_EXPIRED_EXCEPTION,
                       new ExceptionFactoryImpl<exception::session_expired>());
    register_exception(
      WAIT_KEY_CANCELLED_EXCEPTION,
      new ExceptionFactoryImpl<exception::wait_key_cancelled>());
    register_exception(
      LOCK_ACQUIRE_LIMIT_REACHED_EXCEPTION,
      new ExceptionFactoryImpl<exception::lock_acquire_limit_reached>());
    register_exception(
      LOCK_OWNERSHIP_LOST_EXCEPTION,
      new ExceptionFactoryImpl<exception::lock_ownership_lost>());
    register_exception(
      CP_GROUP_DESTROYED_EXCEPTION,
      new ExceptionFactoryImpl<exception::cp_group_destroyed>());
    register_exception(CANNOT_REPLICATE_EXCEPTION,
                       new ExceptionFactoryImpl<exception::cannot_replicate>());
    register_exception(LEADER_DEMOTED_EXCEPTION,
                       new ExceptionFactoryImpl<exception::leader_demoted>());
    register_exception(
      STALE_APPEND_REQUEST_EXCEPTION,
      new ExceptionFactoryImpl<exception::stale_append_request>());
    register_exception(NOT_LEADER_EXCEPTION,
                       new ExceptionFactoryImpl<exception::not_leader>());
    register_exception(VERSION_MISMATCH_EXCEPTION,
                       new ExceptionFactoryImpl<exception::version_mismatch>());
}

ClientExceptionFactory::~ClientExceptionFactory()
{
    // release memory for the factories
    for (std::unordered_map<
           int,
           hazelcast::client::protocol::ExceptionFactory*>::const_iterator it =
           error_code_to_factory_.begin();
         error_code_to_factory_.end() != it;
         ++it) {
        delete (it->second);
    }
}

void
ClientExceptionFactory::register_exception(int32_t error_code,
                                           ExceptionFactory* factory)
{
    auto it = error_code_to_factory_.find(error_code);
    if (error_code_to_factory_.end() != it) {
        char msg[100];
        util::hz_snprintf(
          msg, 100, "Error code %d was already registered!!!", error_code);
        BOOST_THROW_EXCEPTION(exception::illegal_state(
          "ClientExceptionFactory::registerException", msg));
    }

    error_code_to_factory_[error_code] = factory;
}

std::exception_ptr
ClientExceptionFactory::create_exception(
  std::vector<codec::ErrorHolder>::const_iterator begin,
  std::vector<codec::ErrorHolder>::const_iterator end) const
{
    if (begin == end) {
        return nullptr;
    }
    auto factory = error_code_to_factory_.find(begin->error_code);
    if (error_code_to_factory_.end() == factory) {
        factory = error_code_to_factory_.find(
          protocol::client_protocol_error_codes::UNDEFINED);
    }
    return factory->second->create_exception(*this,
                                             begin->class_name,
                                             begin->message.value_or("nullptr"),
                                             begin->to_string(),
                                             create_exception(begin + 1, end));
}

std::exception_ptr
ClientExceptionFactory::create_exception(
  const std::vector<codec::ErrorHolder>& errors) const
{
    return create_exception(errors.begin(), errors.end());
}

UsernamePasswordCredentials::UsernamePasswordCredentials(
  const std::string& principal,
  const std::string& password)
  : name_(principal)
  , password_(password)
{
}

const std::string&
UsernamePasswordCredentials::get_name() const
{
    return name_;
}

const std::string&
UsernamePasswordCredentials::get_password() const
{
    return password_;
}

namespace codec {
std::ostream&
operator<<(std::ostream& out, const StackTraceElement& trace)
{
    return out << trace.file_name << " line " << trace.line_number << " :"
               << trace.declaring_class << "." << trace.method_name;
}

std::vector<ErrorHolder>
ErrorCodec::decode(ClientMessage& msg)
{
    // skip initial message frame
    msg.skip_frame();

    return msg.get<std::vector<ErrorHolder>>();
}

std::string
ErrorHolder::to_string() const
{
    std::ostringstream out;
    out << "Error code:" << error_code
        << ", Class name that generated the error:" << class_name << ", ";
    if (message) {
        out << *message;
    }
    out << std::endl;
    for (auto s : stack_trace) {
        out << "\t" << s << std::endl;
    }

    return out.str();
}

namespace builtin {
sql::sql_column_metadata
custom_type_factory::create_sql_column_metadata(std::string name,
                                                int32_t type,
                                                bool is_nullable_exists,
                                                bool nullability)
{
    using namespace hazelcast::client::sql;
    if (type < static_cast<int32_t>(sql_column_type::varchar) ||
        type > static_cast<int32_t>(sql_column_type::json)) {
        throw hazelcast::client::exception::hazelcast_(
          "custom_type_factory::create_sql_column_metadata",
          (boost::format("Unexpected SQL column type = [%1%]") % type).str());
    }

    if (is_nullable_exists) {
        return sql_column_metadata{ std::move(name),
                                    static_cast<sql_column_type>(type),
                                    nullability };
    }

    return sql_column_metadata{ std::move(name),
                                static_cast<sql_column_type>(type),
                                true };
}

bool
sql_page_codec::decode_is_last(ClientMessage& msg)
{
    // begin frame
    msg.skip_frame();

    bool last = msg.peek(ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS +
                         1)[ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS] == 1;

    msg.skip_frame();
    return last;
}

std::shared_ptr<sql::sql_page>
sql_page_codec::decode(ClientMessage& msg,
                       std::shared_ptr<sql::sql_row_metadata> row_metadata)
{
    bool last = decode_is_last(msg);

    auto column_type_ids = msg.get<std::vector<int32_t>>();

    using column = std::vector<boost::any>;

    using namespace sql;

    auto number_of_columns = column_type_ids.size();
    std::vector<column> columns;
    std::vector<sql_column_type> column_types(number_of_columns);
    std::vector<std::vector<boost::optional<boost::span<const byte>>>>
      raw_columns;

    for (std::size_t i = 0; i < number_of_columns; ++i) {
        auto column_type = static_cast<sql_column_type>(column_type_ids[i]);
        column_types[i] = column_type;
        if (column_type == sql_column_type::varchar ||
            column_type == sql_column_type::object) {
            raw_columns.resize(number_of_columns);
            raw_columns[i] = decode_raw_values(msg);
        } else {
            columns.resize(number_of_columns);
            columns[i] = decode_column_values(msg, column_type);
        }
    }

    msg.fast_forward_to_end_frame();

    auto page = std::make_shared<sql::sql_page>(
      std::move(column_types), std::move(columns), last, row_metadata);
    page->page_data_->raw_columns_ = std::move(raw_columns);
    // se have to construct the rows properly
    page->construct_rows();
    return page;
}

std::vector<boost::optional<boost::span<const byte>>>
sql_page_codec::decode_raw_values(ClientMessage& msg)
{
    std::vector<boost::optional<boost::span<const byte>>> values;
    // begin frame
    msg.skip_frame();
    while (!msg.next_frame_is_data_structure_end_frame()) {
        if (msg.next_frame_is_null_frame()) {
            msg.skip_frame();
            values.emplace_back();
        } else {
            values.emplace_back(msg.get_frame_bytes());
        }
    }
    // end frame
    msg.skip_frame();
    return values;
}

std::vector<boost::any>
sql_page_codec::decode_column_values(ClientMessage& msg,
                                     sql::sql_column_type column_type)
{
    switch (column_type) {
        case sql::sql_column_type::boolean:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<bool>(msg));
        case sql::sql_column_type::tinyint:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<byte>(msg));
        case sql::sql_column_type::smallint:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<int16_t>(msg));
        case sql::sql_column_type::integer:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<int32_t>(msg));
        case sql::sql_column_type::bigint:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<int64_t>(msg));
        case sql::sql_column_type::real:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<float>(msg));
        case sql::sql_column_type::double_:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<double>(msg));
        case sql::sql_column_type::date:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<local_date>(msg));
        case sql::sql_column_type::time:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<local_time>(msg));
        case sql::sql_column_type::timestamp:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<local_date_time>(msg));
        case sql::sql_column_type::timestamp_with_timezone:
            return to_vector_of_any(
              builtin::list_cn_fixed_size_codec::decode<offset_date_time>(msg));
        case sql::sql_column_type::decimal:
            return to_vector_of_any(
              msg.get<std::vector<boost::optional<big_decimal>>>());
        case sql::sql_column_type::null: {
            msg.skip_frame_header_bytes();

            auto size = msg.get<int32_t>();
            return std::vector<boost::any>(static_cast<size_t>(size));
        }
        case sql::sql_column_type::json:
            return to_vector_of_any(
              msg.get<std::vector<boost::optional<hazelcast_json_value>>>());
        default:
            throw exception::illegal_state("ClientMessage::get<sql::sql_page>",
                                           (boost::format("Unknown type %1%") %
                                            static_cast<int32_t>(column_type))
                                             .str());
    }
}

} // namespace builtin
} // namespace codec
} // namespace protocol
} // namespace client
} // namespace hazelcast
