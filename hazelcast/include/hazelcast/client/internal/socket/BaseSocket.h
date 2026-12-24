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
#include <future>
#include <memory>
#include <utility>

#include <boost/asio.hpp>
#include <boost/format.hpp>
#ifdef HZ_BUILD_WITH_SSL
// Avoid <boost/asio/ssl.hpp> because in Boost <= 1.83 it transitively
// includes rfc2818_verification, whose .ipp dereferences private
// ASN1_STRING fields that became opaque in OpenSSL 3.x and breaks the
// MSVC build. We use the modern host_name_verification instead, so pull
// in only the specific subheaders we actually need.
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/error.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream.hpp>
#endif

#include "hazelcast/client/socket.h"
#include "hazelcast/client/connection/Connection.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/internal/socket/outbound_entry.h"
#include "hazelcast/client/internal/socket/write_pause.h"
#include "hazelcast/client/internal/socket/write_threads.h"
#include "hazelcast/client/socket_interceptor.h"

namespace hazelcast {
namespace client {
namespace internal {
namespace socket {

template<typename T>
class BaseSocket : public hazelcast::client::socket
{
public:
    template<typename = std::enable_if<
               std::is_same<T, boost::asio::ip::tcp::socket>::value>>
    BaseSocket(boost::asio::ip::tcp::resolver& io_resolver,
               const address& addr,
               client::config::socket_options& socket_options,
               boost::asio::io_context& io,
               write_threads& writers,
               std::chrono::milliseconds& connect_timeout_in_millis)
      : socket_options_(socket_options)
      , remote_endpoint_(addr)
      , io_(io)
      , socket_strand_(io)
      , write_place_(new write_threads::place(writers))
      , write_strand_(write_place_->context())
      , pause_(write_place_->context())
      , connect_timeout_(connect_timeout_in_millis)
      , resolver_(io_resolver)
      , socket_(io)
    {
    }

#ifdef HZ_BUILD_WITH_SSL

    template<typename CONTEXT,
             typename = std::enable_if<std::is_same<
               T,
               boost::asio::ssl::stream<boost::asio::ip::tcp::socket>>::value>>
    BaseSocket(boost::asio::ip::tcp::resolver& io_resolver,
               const address& addr,
               client::config::socket_options& socket_options,
               boost::asio::io_context& io,
               std::chrono::milliseconds& connect_timeout_in_millis,
               CONTEXT& context)
      : socket_options_(socket_options)
      , remote_endpoint_(addr)
      , io_(io)
      , socket_strand_(io)
      , write_strand_(io)
      , pause_(io)
      , connect_timeout_(connect_timeout_in_millis)
      , resolver_(io_resolver)
      , socket_(io, context)
    {
    }
#endif // HZ_BUILD_WITH_SSL

    ~BaseSocket() override
    {
        clear_batch();
        delete_queued_entries();
    }

    /**
     * Blocks the caller until the socket is connected or the attempt failed.
     * Every step runs in the strand of the socket, and so does the handler of
     * the connect timeout: a socket is not safe to use from two threads at
     * once. The timeout starts when the address is resolved. It fails the
     * attempt and closes the socket; the step that is pending then does
     * nothing when it completes.
     */
    void connect(
      const std::shared_ptr<connection::Connection> connection) override
    {
        auto attempt = std::make_shared<connect_attempt>(io_);
        auto outcome = attempt->outcome.get_future();
        boost::asio::post(socket_strand_, [this, connection, attempt]() {
            try {
                start_connect(connection, attempt);
            } catch (...) {
                finish_connect(attempt, std::current_exception());
            }
        });
        // Only the steps hold the attempt from here on, so that its promise
        // breaks and the caller wakes up if the io context drops them.
        attempt.reset();
        outcome.get();
    }

    bool enqueue_write(
      const std::shared_ptr<connection::Connection>& connection,
      OutboundEntry* newest,
      OutboundEntry* oldest,
      bool write_through) override
    {
        if (!write_queue_.push(newest, oldest)) {
            // The current writer takes the entry before it stops.
            return true;
        }
        if (write_through && write_on_this_thread(connection)) {
            return false;
        }
        boost::asio::post(write_strand(), [this, connection]() {
            flush_write_queue(connection);
        });
        return false;
    }

    // always called from within the socket_strand_
    void close() override
    {
        boost::system::error_code ignored;
        {
            std::lock_guard<std::mutex> guard(close_mutex_);
            socket_.lowest_layer().close(ignored);
        }
        if (write_place_) {
            write_place_->give_back();
        }

        // Drain write queue to prevent memory leaks
        delete_queued_entries();
    }

    address get_address() const override
    {
        return address(
          socket_.lowest_layer().remote_endpoint().address().to_string(),
          remote_endpoint_.get_port());
    }

    /**
     *
     * This function is used to obtain the locally bound endpoint of the socket.
     *
     * @returns An address that represents the local endpoint of the socket.
     */
    boost::optional<address> local_socket_address() const override
    {
        boost::system::error_code ec;
        boost::asio::ip::basic_endpoint<boost::asio::ip::tcp> localEndpoint =
          socket_.lowest_layer().local_endpoint(ec);
        if (ec) {
            return boost::none;
        }
        return boost::optional<address>(
          address(localEndpoint.address().to_string(), localEndpoint.port()));
    }

    const address& get_remote_endpoint() const override
    {
        return remote_endpoint_;
    }

    boost::asio::io_context::strand& get_executor() noexcept override
    {
        return socket_strand_;
    }

protected:
    void set_socket_options(const client::config::socket_options& options)
    {
        auto& lowestLayer = socket_.lowest_layer();

        lowestLayer.set_option(
          boost::asio::ip::tcp::no_delay(options.is_tcp_no_delay()));

        lowestLayer.set_option(
          boost::asio::socket_base::keep_alive(options.is_keep_alive()));

        lowestLayer.set_option(
          boost::asio::socket_base::reuse_address(options.is_reuse_address()));

        int lingerSeconds = options.get_linger_seconds();
        if (lingerSeconds > 0) {
            lowestLayer.set_option(
              boost::asio::socket_base::linger(true, lingerSeconds));
        }

        int bufferSize = options.get_buffer_size_in_bytes();
        if (bufferSize > 0) {
            lowestLayer.set_option(
              boost::asio::socket_base::receive_buffer_size(bufferSize));
            lowestLayer.set_option(
              boost::asio::socket_base::send_buffer_size(bufferSize));
        }

        // SO_NOSIGPIPE seems to be internally handled by asio on connect and
        // accept. no such option is defined at the api, hence not setting this
        // option
    }

    void do_read(const std::shared_ptr<connection::Connection> connection)
    {
        socket_.async_read_some(
          boost::asio::buffer(connection->read_handler.byte_buffer.ix(),
                              connection->read_handler.byte_buffer.remaining()),
          boost::asio::bind_executor(
            socket_strand_,
            [=](const boost::system::error_code& ec, std::size_t bytes_read) {
                if (ec) {
                    // prevent any exceptions
                    util::IOUtil::close_resource(
                      connection.get(),
                      (boost::format("Socket read error. %1% for %2%") % ec %
                       (*connection))
                        .str()
                        .c_str());
                    return;
                }

                connection->read_handler.byte_buffer.safe_increment_position(
                  bytes_read);

                connection->read_handler.handle();

                do_read(std::move(connection));
            }));
    }

    // @return true if there is nothing left to do for the writer
    bool stop_writing() { return write_queue_.stop_writer(); }

    // Called by the writer on the thread of the caller. Writes as much as the
    // socket accepts. @return false if the strand has to continue the write.
    bool write_on_this_thread(
      const std::shared_ptr<connection::Connection>& connection)
    {
        fill_batch();
        boost::system::error_code ec;
        std::size_t written = 0;
        {
            std::lock_guard<std::mutex> guard(close_mutex_);
            written = send_now(socket_, batch_buffers_, ec);
        }
        if (!consume(written)) {
            return false;
        }
        clear_batch();
        connection->last_write_time(std::chrono::steady_clock::now());
        return stop_writing();
    }

    // Drops the written bytes from the batch. @return true if all are written
    bool consume(std::size_t written)
    {
        std::size_t done = 0;
        while (done < batch_buffers_.size() &&
               written >= batch_buffers_[done].size()) {
            written -= batch_buffers_[done++].size();
        }
        batch_buffers_.erase(batch_buffers_.begin(),
                             batch_buffers_.begin() + done);
        if (!batch_buffers_.empty()) {
            batch_buffers_.front() += written;
            return false;
        }
        return true;
    }

    // A plain socket is written on a strand of its own, on another thread than
    // the one that reads it. A TLS stream needs all its operations on one
    // strand.
    boost::asio::io_context::strand& write_strand()
    {
        return std::is_same<T, boost::asio::ip::tcp::socket>::value
                 ? write_strand_
                 : socket_strand_;
    }

    static std::size_t send_now(
      boost::asio::ip::tcp::socket& s,
      const std::vector<boost::asio::const_buffer>& buffers,
      boost::system::error_code& ec)
    {
        return s.write_some(buffers, ec);
    }

    template<typename S>
    static std::size_t send_now(S&,
                                const std::vector<boost::asio::const_buffer>&,
                                boost::system::error_code&)
    {
        return 0;
    }

    void clear_batch()
    {
        for (auto* entry : drain_batch_) {
            OutboundEntry::release(entry);
        }
        drain_batch_.clear();
        batch_buffers_.clear();
    }

    // Called by the writer: drain lock-free queue, batch into scatter-gather
    // buffers
    void fill_batch()
    {
        for (auto* e = write_queue_.take_all(); e; e = e->next) {
            drain_batch_.push_back(e);
        }

        // Correlation IDs already set and registered in global map by
        // caller thread (in invoke() + send()), matching Java client pattern.
        // Build scatter-gather buffers for batch write.
        batch_buffers_.clear();
        for (auto* entry : drain_batch_) {
            auto& datas = entry->message->get_buffer();
            for (const auto& data : datas) {
                batch_buffers_.emplace_back(data.data(), data.size());
            }
        }
    }

    // Called by the writer on the strand
    void flush_write_queue(
      const std::shared_ptr<connection::Connection>& connection)
    {
        while (batch_buffers_.empty()) {
            fill_batch();
            if (batch_buffers_.empty() && stop_writing()) {
                return;
            }
        }

        write_batch(connection);
    }

    // Called by the writer on the write strand
    void write_batch(const std::shared_ptr<connection::Connection>& connection)
    {
        if (std::is_same<T, boost::asio::ip::tcp::socket>::value) {
            write_now(connection);
            return;
        }
        socket_.async_write_some(
          batch_buffers_,
          boost::asio::bind_executor(
            write_strand(),
            [this, connection](const boost::system::error_code& ec,
                               std::size_t bytes_written) {
                if (ec) {
                    fail_write(connection, ec);
                    return;
                }

                if (!consume(bytes_written)) {
                    write_batch(connection);
                    return;
                }
                clear_batch();
                connection->last_write_time(std::chrono::steady_clock::now());

                if (!stop_writing()) {
                    flush_write_queue(connection);
                }
            }));
    }

    struct connect_attempt
    {
        explicit connect_attempt(boost::asio::io_context& io)
          : timer(io)
        {
        }

        boost::asio::steady_timer timer;
        std::promise<void> outcome;
        bool finished{ false };
    };

    /**
     * The handler of a step of the attempt or of its timer. It does nothing
     * once the attempt finished: the timeout ends an attempt while a step is
     * pending, and a step ends one whose timer has just expired.
     */
    template<typename Handler>
    struct unless_finished_handler
    {
        std::shared_ptr<connect_attempt> attempt;
        Handler handler;

        // Callable only with what the handler takes: boost::asio::async_connect
        // tests whether its last argument can be called as a connect condition.
        template<typename... Args>
        auto operator()(Args&&... args)
          -> decltype(handler(std::forward<Args>(args)...))
        {
            if (attempt->finished) {
                return;
            }
            handler(std::forward<Args>(args)...);
        }
    };

    template<typename Handler>
    static unless_finished_handler<Handler> unless_finished(
      const std::shared_ptr<connect_attempt>& attempt,
      Handler handler)
    {
        return { attempt, std::move(handler) };
    }

    // Always called from within the socket_strand_
    void start_connect(
      const std::shared_ptr<connection::Connection>& connection,
      const std::shared_ptr<connect_attempt>& attempt)
    {
        resolver_.async_resolve(
          remote_endpoint_.get_host(),
          std::to_string(remote_endpoint_.get_port()),
          boost::asio::bind_executor(
            socket_strand_,
            [=](const boost::system::error_code& ec,
                boost::asio::ip::tcp::resolver::results_type addresses) {
                if (ec) {
                    fail_connect(attempt, ec, "resolve");
                    return;
                }
                try {
                    start_connect_timer(connection, attempt);
                    connect_to(addresses, connection, attempt);
                } catch (...) {
                    finish_connect(attempt, std::current_exception());
                }
            }));
    }

    // Always called from within the socket_strand_
    void start_connect_timer(
      const std::shared_ptr<connection::Connection>& connection,
      const std::shared_ptr<connect_attempt>& attempt)
    {
        // A timeout that the timer cannot represent is no timeout: this is
        // what the client passes when the connection timeout is 0.
        if (connect_timeout_ >
            std::chrono::duration_cast<std::chrono::milliseconds>(
              (boost::asio::steady_timer::duration::max)())) {
            return;
        }
        attempt->timer.expires_after(connect_timeout_);
        // The handler holds the connection, which owns this socket. A timer
        // is cancelled only when its attempt finished.
        attempt->timer.async_wait(boost::asio::bind_executor(
          socket_strand_,
          unless_finished(
            attempt,
            [this, connection, attempt](const boost::system::error_code&) {
                fail_connect(attempt, boost::asio::error::timed_out, "connect");
            })));
    }

    // Always called from within the socket_strand_
    void connect_to(
      const boost::asio::ip::tcp::resolver::results_type& addresses,
      const std::shared_ptr<connection::Connection>& connection,
      const std::shared_ptr<connect_attempt>& attempt)
    {
        boost::asio::async_connect(
          socket_.lowest_layer(),
          addresses,
          boost::asio::bind_executor(
            socket_strand_,
            unless_finished(
              attempt,
              [=](const boost::system::error_code& ec,
                  const boost::asio::ip::tcp::endpoint&) {
                  if (ec) {
                      fail_connect(attempt, ec, "connect");
                      return;
                  }
                  post_connect(unless_finished(
                    attempt, [=](const boost::system::error_code& failure) {
                        if (failure) {
                            fail_connect(attempt, failure, "handshake");
                            return;
                        }
                        send_protocol_type(connection, attempt);
                    }));
              })));
    }

    // Always called from within the socket_strand_
    void send_protocol_type(
      const std::shared_ptr<connection::Connection>& connection,
      const std::shared_ptr<connect_attempt>& attempt)
    {
        static constexpr const char* PROTOCOL_TYPE_BYTES = "CP2";
        try {
            set_socket_options(socket_options_);
        } catch (...) {
            finish_connect(attempt, std::current_exception());
            return;
        }
        boost::asio::async_write(
          socket_,
          boost::asio::buffer(PROTOCOL_TYPE_BYTES, 3),
          boost::asio::bind_executor(
            socket_strand_,
            unless_finished(
              attempt, [=](const boost::system::error_code& ec, std::size_t) {
                  if (ec) {
                      fail_connect(attempt, ec, "write");
                      return;
                  }
                  try {
                      // The writer of a plain socket must never wait in a write
                      socket_.lowest_layer().non_blocking(true);
                  } catch (...) {
                      finish_connect(attempt, std::current_exception());
                      return;
                  }
                  do_read(connection);
                  finish_connect(attempt);
              })));
    }

    // Always called from within the socket_strand_
    void fail_connect(const std::shared_ptr<connect_attempt>& attempt,
                      const boost::system::error_code& ec,
                      const char* step)
    {
        finish_connect(
          attempt,
          std::make_exception_ptr(boost::system::system_error(ec, step)));
    }

    // Always called from within the socket_strand_
    void finish_connect(const std::shared_ptr<connect_attempt>& attempt,
                        std::exception_ptr failure = nullptr)
    {
        attempt->finished = true;
        attempt->timer.cancel();
        if (failure) {
            close();
            attempt->outcome.set_exception(failure);
            return;
        }
        attempt->outcome.set_value();
    }

    // Writes a plain socket on the write strand without waiting: the socket is
    // non-blocking, and the strand waits for it only when it is full.
    void write_now(const std::shared_ptr<connection::Connection>& connection)
    {
        boost::system::error_code ec;
        std::size_t written = 0;
        bool done = false;
        {
            std::lock_guard<std::mutex> guard(close_mutex_);
            // One call sends 64 buffers at most, so go on until the socket is
            // full: waiting for it needs a turn of the thread that reads
            do {
                written = send_now(socket_, batch_buffers_, ec);
                done = consume(written);
            } while (!done && !ec);
            if (done || ec == boost::asio::error::would_block) {
                if (!done) {
                    // Under the lock, so that a close does not run meanwhile
                    socket_.lowest_layer().async_wait(
                      boost::asio::socket_base::wait_write,
                      boost::asio::bind_executor(
                        write_strand(),
                        [this, connection](const boost::system::error_code& e) {
                            if (e) {
                                fail_write(connection, e);
                                return;
                            }
                            write_now(connection);
                        }));
                    return;
                }
            }
        }
        if (!done) {
            fail_write(connection, ec);
            return;
        }
        clear_batch();
        connection->last_write_time(std::chrono::steady_clock::now());
        if (!stop_writing()) {
            // Posted, so that other sockets of the thread get their turn
            auto go_on = [this, connection]() {
                flush_write_queue(connection);
            };
            if (!pause_.start(write_strand(), go_on)) {
                boost::asio::post(write_strand(), go_on);
            }
        }
    }

    void fail_write(const std::shared_ptr<connection::Connection>& connection,
                    const boost::system::error_code& ec)
    {
        clear_batch();
        connection->close(
          (boost::format("Error %1% during batch write on connection %2%") %
           ec % *connection)
            .str());
        do {
            delete_queued_entries();
        } while (!stop_writing());
    }

    // The invocations of the entries are notified by the connection
    void delete_queued_entries()
    {
        for (auto* e = write_queue_.take_all(); e;) {
            auto* next = e->next;
            OutboundEntry::release(e);
            e = next;
        }
    }

    /**
     * What a kind of socket does once it is connected and before the client
     * sends anything. Called from within the socket_strand_; calls done in it
     * too.
     */
    virtual void post_connect(
      std::function<void(const boost::system::error_code&)> done)
    {
        done(boost::system::error_code());
    }

    client::config::socket_options& socket_options_;
    address remote_endpoint_;
    boost::asio::io_context& io_;
    boost::asio::io_context::strand socket_strand_;
    // Null for a TLS stream
    std::unique_ptr<write_threads::place> write_place_;
    boost::asio::io_context::strand write_strand_;
    write_pause pause_;
    std::chrono::milliseconds connect_timeout_;
    boost::asio::ip::tcp::resolver& resolver_;
    T socket_;

    // User threads push, the writer drains
    outbound_queue write_queue_;

    // State of the writer for batch writing
    std::mutex close_mutex_;
    std::vector<OutboundEntry*> drain_batch_;
    std::vector<boost::asio::const_buffer> batch_buffers_;
};
} // namespace socket
} // namespace internal
} // namespace client
} // namespace hazelcast
