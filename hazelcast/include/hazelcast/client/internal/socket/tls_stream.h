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

#ifdef HZ_BUILD_WITH_SSL

#include <chrono>
#include <cstddef>
#include <mutex>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
// Avoid <boost/asio/ssl.hpp> because in Boost <= 1.83 it transitively
// includes rfc2818_verification, whose .ipp dereferences private
// ASN1_STRING fields that became opaque in OpenSSL 3.x and breaks the
// MSVC build. Only the specific subheaders we actually need.
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/error.hpp>

#include "hazelcast/util/export.h"

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4251) // for dll export
#endif

namespace hazelcast {
namespace client {
namespace internal {
namespace socket {
/**
 * The client side of a TLS connection over a socket of asio.
 *
 * A boost::asio::ssl::stream needs all its operations on one strand, so one
 * thread does the work of both directions, and each TLS record is at least one
 * operation of the io context. Here one thread can read while another one
 * writes, and both handle all records at hand in one go. Only the work on a
 * single record excludes the other direction, since OpenSSL keeps one state for
 * both. The certificates are checked as the context says.
 */
class HAZELCAST_API tls_stream
{
public:
    tls_stream(boost::asio::io_context& io, boost::asio::ssl::context& context);
    ~tls_stream();

    tls_stream(const tls_stream&) = delete;
    tls_stream& operator=(const tls_stream&) = delete;

    boost::asio::ip::tcp::socket& lowest_layer() { return socket_; }
    const boost::asio::ip::tcp::socket& lowest_layer() const { return socket_; }

    SSL* native_handle() { return ssl_; }

    /**
     * To be called on the strand, before anything is read or written.
     * @param done called on the strand with the error, if any
     */
    template<typename F>
    void async_handshake(boost::asio::io_context::strand& strand, F done)
    {
        boost::system::error_code ec;
        const bool finished = handshake_step(ec);
        if (output_.empty()) {
            if (finished || ec) {
                done(ec);
                return;
            }
            read_for_handshake(strand, std::move(done));
            return;
        }
        // Also after an error: the peer gets the alert that tells the reason
        boost::asio::async_write(
          socket_,
          boost::asio::buffer(output_),
          boost::asio::bind_executor(
            strand,
            [this, &strand, done, finished, ec](
              const boost::system::error_code& failure, std::size_t) mutable {
                output_.clear();
                if (finished || ec || failure) {
                    done(ec ? ec : failure);
                    return;
                }
                read_for_handshake(strand, std::move(done));
            }));
    }

    /// Where the reader puts the bytes it gets from the socket
    boost::asio::mutable_buffer input_space();

    /// Called by the reader with the number of bytes it put there.
    void put_input(std::size_t size);

    /**
     * Called by the reader: decrypts what fits.
     * @param ec would_block if more input is needed
     */
    std::size_t decrypt(void* to,
                        std::size_t size,
                        boost::system::error_code& ec);

    /// Whether OpenSSL has something to send which the reader caused
    bool has_output();

    /**
     * Called by the writer. Encrypts from the buffers and sends as much as the
     * socket accepts. The buffers may be empty.
     * @return how many bytes are encrypted. They are sent when all_sent().
     */
    std::size_t write_some(const boost::asio::const_buffer* first,
                           const boost::asio::const_buffer* last,
                           boost::system::error_code& ec);

    /// Called by the writer.
    bool all_sent() const { return sent_ == output_.size(); }

    /**
     * Called by the writer when write_some would block although all is sent.
     * Then OpenSSL has to read before it writes more: the peer started a new
     * handshake (TLS 1.2). The socket takes bytes meanwhile, so waiting for it
     * would not wait at all. The reader feeds OpenSSL and has no word for the
     * writer, which therefore tries again after a short time.
     * @param try_again called when that time is over
     */
    template<typename F>
    void async_wait_for_reader(F try_again)
    {
        reader_wait_.expires_after(std::chrono::milliseconds(1));
        reader_wait_.async_wait(std::move(try_again));
    }

private:
    template<typename F>
    void read_for_handshake(boost::asio::io_context::strand& strand, F done)
    {
        socket_.async_read_some(
          input_space(),
          boost::asio::bind_executor(
            strand,
            [this, &strand, done](const boost::system::error_code& ec,
                                  std::size_t size) mutable {
                if (ec) {
                    done(ec == boost::asio::error::eof
                           ? make_error_code(
                               boost::asio::ssl::error::stream_truncated)
                           : ec);
                    return;
                }
                put_input(size);
                async_handshake(strand, std::move(done));
            }));
    }

    bool handshake_step(boost::system::error_code& ec);
    std::size_t encrypt(const boost::asio::const_buffer* first,
                        const boost::asio::const_buffer* last,
                        boost::system::error_code& ec);
    boost::system::error_code error_of(int result) const;

    /// What OpenSSL reads from and writes to instead of a socket
    struct transport;

    /// The most that goes into one record
    static constexpr std::size_t RECORD_SIZE = 16 * 1024;
    static constexpr std::size_t INPUT_SIZE = 4 * RECORD_SIZE;
    /// How much is encrypted before it is sent
    static constexpr std::size_t OUTPUT_SIZE = 4 * RECORD_SIZE;

    boost::asio::ip::tcp::socket socket_;

    /// For the state of OpenSSL and what its transport uses
    std::mutex mutex_;
    SSL* ssl_;
    /// Encrypted by either side, and not yet in output_
    std::vector<unsigned char> pending_output_;
    /// Counts the calls of the transport in a build with a thread sanitizer
    std::size_t transport_calls_{ 0 };

    // What is between begin and end is not decrypted yet. The reader fills the
    // rest without the mutex.
    std::vector<unsigned char> input_;
    std::size_t input_begin_{ 0 };
    std::size_t input_end_{ 0 };

    // Of the writer
    std::vector<unsigned char> record_;
    std::vector<unsigned char> output_;
    std::size_t sent_{ 0 };
    boost::asio::steady_timer reader_wait_;
};
} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#endif // HZ_BUILD_WITH_SSL
