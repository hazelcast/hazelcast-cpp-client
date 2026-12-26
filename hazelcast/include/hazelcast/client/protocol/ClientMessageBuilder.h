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
#include <deque>
#include <unordered_map>

#include "hazelcast/client/protocol/ClientMessage.h"

// GCC defines __SANITIZE_THREAD__ under -fsanitize=thread, Clang reports the
// feature instead
#if defined(__SANITIZE_THREAD__)
#define HZ_THREAD_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define HZ_THREAD_SANITIZER 1
#endif
#endif
#ifndef HZ_THREAD_SANITIZER
#define HZ_THREAD_SANITIZER 0
#endif

namespace hazelcast {
namespace util {
class ByteBuffer;
}
namespace client {
namespace protocol {
template<typename MessageHandler>
class ClientMessageBuilder
{
public:
    ClientMessageBuilder(MessageHandler& handler)
      : message_handler_(handler)
    {
    }

    virtual ~ClientMessageBuilder() = default;

    /**
     * @returns true if message is completed, false otherwise
     */
    bool on_data(util::ByteBuffer& buffer)
    {
        bool isCompleted = false;

        if (!message_) {
            message_ = next_message();
            is_final_frame_ = false;
            remaining_frame_bytes_ = 0;
        }

        if (message_) {
            message_->fill_message_from(
              buffer, is_final_frame_, remaining_frame_bytes_);
            isCompleted = is_final_frame_ && remaining_frame_bytes_ == 0;
            if (isCompleted) {
                // MESSAGE IS COMPLETE HERE
                message_->wrap_for_read();
                isCompleted = true;

                if (message_->is_flag_set(
                      ClientMessage::UNFRAGMENTED_MESSAGE)) {
                    // MESSAGE IS COMPLETE HERE
                    std::shared_ptr<ClientMessage> message;
                    message.swap(message_);
                    auto& kept =
                      message->size() > ClientMessage::LARGEST_REUSED_LENGTH
                        ? long_handed_out_
                        : handed_out_;
                    kept.push_back(message);
                    if (kept.size() > MAX_HANDED_OUT) {
                        kept.pop_front();
                    }
                    message_handler_.handle_client_message(message);
                } else {
                    message_->rd_ptr(ClientMessage::FRAGMENTATION_ID_OFFSET);
                    auto fragmentation_id = message_->get<int64_t>();
                    auto flags = message_->get_header_flags();
                    message_->drop_fragmentation_frame();
                    if (ClientMessage::is_flag_set(
                          flags, ClientMessage::BEGIN_FRAGMENT_FLAG)) {
                        // put the message into the partial messages list
                        add_to_partial_messages(fragmentation_id, message_);
                    } else {
                        // This is the intermediate frame. Append at the
                        // previous message buffer
                        append_existing_partial_message(
                          fragmentation_id,
                          message_,
                          ClientMessage::is_flag_set(
                            flags, ClientMessage::END_FRAGMENT_FLAG));
                    }
                }
            }
        }

        return isCompleted;
    }

private:
    // The messages handed to the handler are kept, and read into again once
    // nobody else holds them: the threads that process a message then free
    // nothing, and reading one allocates nothing. A response stays held as
    // long as its future, so the list keeps more messages than a connection
    // usually has in flight. A message past the bound is freed as usual.
    static constexpr size_t MAX_HANDED_OUT = 1024;

    // A long message is not read into again, and a message keeps its bytes
    // until then: a list of long ones would hold all of them long after
    // their futures are gone. They are freed here instead, by the thread
    // that allocated them, when it reads the next message. A message that is
    // still held is looked at again after the others, and a few of those end
    // the search, so that many held ones cost each read little.
    static constexpr size_t MAX_HELD_LONG_CHECKED = 4;

    void free_long_messages()
    {
        size_t held = 0;
        while (held < MAX_HELD_LONG_CHECKED && held < long_handed_out_.size()) {
            auto oldest = std::move(long_handed_out_.front());
            long_handed_out_.pop_front();
            if (oldest.use_count() != 1) {
                long_handed_out_.push_back(std::move(oldest));
                ++held;
            }
            // Dropping the last reference synchronizes with the holder that
            // dropped its own before
        }
    }

    std::shared_ptr<ClientMessage> next_message()
    {
        free_long_messages();
        if (!handed_out_.empty()) {
            auto oldest = std::move(handed_out_.front());
            handed_out_.pop_front();
            if (oldest.use_count() == 1) {
                // The last other holder released it, maybe on another thread:
                // its use of the message happens before this reuse.
#if HZ_THREAD_SANITIZER
                // The sanitizer does not see fences. Taking and dropping a
                // reference reads the released count with an acquire, which
                // it does see; it costs two atomic operations per response.
                std::shared_ptr<ClientMessage>(oldest).reset();
#else
                std::atomic_thread_fence(std::memory_order_acquire);
#endif
                oldest->clear();
                return oldest;
            }
            // Still held: look at it again after the others
            handed_out_.push_back(std::move(oldest));
        }
        return std::make_shared<ClientMessage>();
    }

    void add_to_partial_messages(int64_t fragmentation_id,
                                 std::shared_ptr<ClientMessage>& message)
    {
        partial_messages_[fragmentation_id] = std::move(message);
    }

    /**
     * @returns true if message is completed, false otherwise
     */
    bool append_existing_partial_message(int64_t fragmentation_id,
                                         std::shared_ptr<ClientMessage>& msg,
                                         bool is_end_fragment)
    {
        bool result = false;

        auto found = partial_messages_.find(fragmentation_id);
        if (partial_messages_.end() != found) {
            found->second->append(std::move(msg));
            if (is_end_fragment) {
                // remove from message from map
                std::shared_ptr<ClientMessage> foundMessage(found->second);

                partial_messages_.erase(found);

                foundMessage->wrap_for_read();
                message_handler_.handle_client_message(foundMessage);

                result = true;
            }
        } else {
            // Should never be here
            assert(0);
        }

        return result;
    }

    typedef std::unordered_map<int64_t, std::shared_ptr<ClientMessage>>
      MessageMap;

    MessageMap partial_messages_;

    std::shared_ptr<ClientMessage> message_;
    std::deque<std::shared_ptr<ClientMessage>> handed_out_;
    std::deque<std::shared_ptr<ClientMessage>> long_handed_out_;
    MessageHandler& message_handler_;

    bool is_final_frame_;
    size_t remaining_frame_bytes_;
};
} // namespace protocol
} // namespace client
} // namespace hazelcast
