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

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <new>
#include <random>
#include <shared_mutex>
#include <sstream>
#include <thread>
#ifdef __linux__
#include <sched.h>
#include <sys/resource.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define HZ_BLOCKS_WITH_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define HZ_BLOCKS_WITH_ASAN 1
#endif
#endif
#ifdef HZ_BLOCKS_WITH_ASAN
#include <sanitizer/asan_interface.h>
#endif

#include <boost/concept_check.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/classification.hpp>

#include <boost/asio/steady_timer.hpp>
#ifdef HZ_BUILD_WITH_SSL
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/basic_resolver.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/system/system_error.hpp>
#endif // HZ_BUILD_WITH_SSL

#include "hazelcast/util/read_section.h"
#include "hazelcast/util/thread_blocks.h"
#include "hazelcast/util/striped_counter.h"
#include "hazelcast/util/IOUtil.h"
#include "hazelcast/util/AddressUtil.h"
#include "hazelcast/util/HashUtil.h"
#include "hazelcast/util/Util.h"
#include "hazelcast/util/Preconditions.h"
#include "hazelcast/util/Clearable.h"
#include "hazelcast/util/hz_thread_pool.h"
#include "hazelcast/util/Destroyable.h"
#include "hazelcast/util/Closeable.h"
#include "hazelcast/util/SyncHttpClient.h"
#include "hazelcast/util/concurrent/locks/LockSupport.h"
#include "hazelcast/util/concurrent/BackoffIdleStrategy.h"
#include "hazelcast/util/AddressHelper.h"
#include "hazelcast/util/MurmurHash3.h"
#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/util/ByteBuffer.h"
#include "hazelcast/util/exception_util.h"
#include "hazelcast/logger.h"

#ifdef HZ_BUILD_WITH_SSL
#include <hazelcast/util/SyncHttpsClient.h>
#endif // HZ_BUILD_WITH_SSL

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(push)
#pragma warning(disable : 4996) // for strerror
#endif

namespace hazelcast {
namespace util {

AddressHolder
AddressUtil::get_address_holder(const std::string& address, int default_port)
{
    int indexBracketStart = static_cast<int>(address.find('['));
    int indexBracketEnd =
      static_cast<int>(address.find(']', indexBracketStart));
    int indexColon = static_cast<int>(address.find(':'));
    int lastIndexColon = static_cast<int>(address.rfind(':'));
    std::string host;
    int port = default_port;
    std::string scopeId;
    if (indexColon > -1 && lastIndexColon > indexColon) {
        // IPv6
        if (indexBracketStart == 0 && indexBracketEnd > indexBracketStart) {
            host = address.substr(indexBracketStart + 1,
                                  indexBracketEnd - (indexBracketStart + 1));
            if (lastIndexColon == indexBracketEnd + 1) {
                port = atoi(address.substr(lastIndexColon + 1).c_str());
            }
        } else {
            host = address;
        }
        int indexPercent = static_cast<int>(host.find('%'));
        if (indexPercent != -1) {
            scopeId = host.substr(indexPercent + 1);
            host = host.substr(0, indexPercent);
        }
    } else if (indexColon > 0 && indexColon == lastIndexColon) {
        host = address.substr(0, indexColon);
        port = atoi(address.substr(indexColon + 1).c_str());
    } else {
        host = address;
    }
    return AddressHolder(host, scopeId, port);
}

AddressHolder
AddressUtil::get_address_holder(const std::string& address)
{
    return get_address_holder(address, -1);
}

boost::asio::ip::address
AddressUtil::get_by_name(const std::string& host)
{
    return get_by_name(host, "");
}

boost::asio::ip::address
AddressUtil::get_by_name(const std::string& host, const std::string& service)
{
    try {
        boost::asio::io_context ioService;
        boost::asio::ip::tcp::resolver res(ioService);

        auto endpoints = res.resolve(host, service);

        // Get the first endpoint's address
        auto endpoint = endpoints.begin();
        if (endpoint == endpoints.end()) {
            throw client::exception::unknown_host("AddressUtil::getByName",
                                                  "No endpoints found");
        }

        return endpoint->endpoint().address();
    } catch (boost::system::system_error& e) {
        std::ostringstream out;
        out << "Address " << host << " ip number is not available. "
            << e.what();
        throw client::exception::unknown_host("AddressUtil::getByName",
                                              out.str());
    }
}

} // namespace util
} // namespace hazelcast

#ifdef HZ_BUILD_WITH_SSL
namespace hazelcast {
namespace util {
SyncHttpsClient::SyncHttpsClient(const std::string& server_ip,
                                 const std::string& uri_path,
                                 std::chrono::steady_clock::duration timeout,
                                 const std::string& secret_removal)
  : server_(server_ip)
  , uri_path_(uri_path)
  , timeout_(timeout)
  , secret_removal_(secret_removal)
  , resolver_(io_service_)
  , ssl_context_(boost::asio::ssl::context::tlsv12)
  , response_stream_(&response_)
{
    util::Preconditions::check_ssl("SyncHttpsClient::SyncHttpsClient");

    ssl_context_.set_default_verify_paths();
    ssl_context_.set_options(boost::asio::ssl::context::default_workarounds |
                             boost::asio::ssl::context::no_sslv2 |
                             boost::asio::ssl::context::single_dh_use);

    ssl_context_.set_verify_mode(boost::asio::ssl::verify_peer);
    ssl_context_.set_verify_callback(
      boost::asio::ssl::host_name_verification(server_));
    socket_ =
      std::unique_ptr<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>>(
        new boost::asio::ssl::stream<boost::asio::ip::tcp::socket>(
          io_service_, ssl_context_));
}

std::istream&
SyncHttpsClient::connect_and_get_response()
{
    util::Preconditions::check_ssl("SyncHttpsClient::openConnection");

    std::chrono::steady_clock::time_point end_time =
      std::chrono::steady_clock::now() + timeout_;
    try {
        boost::system::error_code error;
        boost::asio::ip::tcp::resolver::results_type addresses;
        resolver_.async_resolve(
          server_,
          "https",
          [&](const boost::system::error_code& ec,
              boost::asio::ip::tcp::resolver::results_type results) {
              error = ec;
              addresses = results;
          });

        run(error, end_time - std::chrono::steady_clock::now());

        boost::asio::async_connect(
          socket_->lowest_layer(),
          addresses,
          [&](const boost::system::error_code& ec,
              const boost::asio::ip::tcp::endpoint& endpoint) { error = ec; });

        run(error, end_time - std::chrono::steady_clock::now());

        socket_->lowest_layer().set_option(
          boost::asio::ip::tcp::no_delay(true));

        // Set SNI Hostname (many hosts need this to handshake successfully)
        if (!SSL_set_tlsext_host_name(socket_->native_handle(),
                                      server_.c_str())) {
            boost::system::error_code ec{
                static_cast<int>(::ERR_get_error()),
                boost::asio::error::get_ssl_category()
            };
            throw std::system_error{ ec };
        }

        socket_->async_handshake(
          boost::asio::ssl::stream_base::client,
          [&](const boost::system::error_code& ec) { error = ec; });
        run(error, end_time - std::chrono::steady_clock::now());

        socket_->lowest_layer().set_option(
          boost::asio::ip::tcp::no_delay(true));

        // Form the request. We specify the "Connection: close" header so that
        // the server will close the socket after transmitting the response.
        // This will allow us to treat all data up until the EOF as the content.
        boost::asio::streambuf request;
        std::ostream request_stream(&request);
        request_stream << "GET " << uri_path_ << " HTTP/1.0\r\n";
        request_stream << "Host: " << server_ << "\r\n";
        request_stream << "Accept: */*\r\n";
        request_stream << "Connection: close\r\n\r\n";

        // Send the request.
        boost::asio::async_write(*socket_,
                                 request.data(),
                                 [&](const boost::system::error_code& ec,
                                     std::size_t) { error = ec; });
        run(error, timeout_);

        // Read the response status line. The response streambuf will
        // automatically grow to accommodate the entire line. The growth may be
        // limited by passing a maximum size to the streambuf constructor. Read
        // until EOF
        end_time = std::chrono::steady_clock::now() + timeout_;
        while (!error) {
            boost::asio::async_read(
              *socket_,
              response_.prepare(1024),
              boost::asio::transfer_at_least(1),
              [&](const boost::system::error_code& ec, std::size_t bytes_read) {
                  error = ec;
                  if (error) {
                      return;
                  }
                  response_.commit(bytes_read);
              });

            run(error, end_time - std::chrono::steady_clock::now());
        }

        // Check that response is OK.
        std::string httpVersion;
        response_stream_ >> httpVersion;
        unsigned int statusCode;
        response_stream_ >> statusCode;
        std::string statusMessage;
        std::getline(response_stream_, statusMessage);
        if (!response_stream_ || httpVersion.substr(0, 5) != "HTTP/") {
            throw client::exception::io("openConnection", "Invalid response");
        }
        if (statusCode != 200) {
            std::stringstream out;
            out << "Response returned with status: " << statusCode
                << " Status message:" << statusMessage;
            throw client::exception::io("SyncHttpsClient::openConnection",
                                        out.str());
            ;
        }

        // Process the response headers.
        std::string header;
        while (std::getline(response_stream_, header) && header != "\r")
            ;

    } catch (std::exception& e) {
        close();
        auto message =
          (boost::format(
             "Could not retrieve response from https://%1%%2%. Error:%3%") %
           server_ % uri_path_ % e.what())
            .str();

        if (!secret_removal_.empty())
            boost::replace_all(message, secret_removal_, "<SECRET_REMOVAL>");

        throw client::exception::io("SyncHttpsClient::openConnection",
                                    std::move(message));
    }
    return response_stream_;
}

void
SyncHttpsClient::run(boost::system::error_code& error,
                     std::chrono::steady_clock::duration timeout)
{
    // Restart the io_context, as it may have been left in the "stopped" state
    // by a previous operation.
    io_service_.restart();

    // Block until the asynchronous operation has completed, or timed out. If
    // the pending asynchronous operation is a composed operation, the deadline
    // applies to the entire operation, rather than individual operations on
    // the socket.
    io_service_.run_for(timeout);

    // If the asynchronous operation completed successfully then the io_context
    // would have been stopped due to running out of work. If it was not
    // stopped, then the io_context::run_for call must have timed out.
    if (!io_service_.stopped()) {
        // Close the socket to cancel the outstanding asynchronous operation.
        socket_->lowest_layer().close();

        // Run the io_context again until the operation completes.
        io_service_.run();
    }

    if (error && (error.value() != boost::asio::error::eof &&
                  error.value() != boost::asio::ssl::error::stream_truncated)) {
        throw std::system_error(error);
    }
}

void
SyncHttpsClient::close()
{
    boost::system::error_code ignored;
    socket_->lowest_layer().close(ignored);
}
} // namespace util
} // namespace hazelcast
#endif // HZ_BUILD_WITH_SSL

namespace hazelcast {
namespace util {
Clearable::~Clearable() = default;
}
} // namespace hazelcast

namespace hazelcast {
namespace util {
int
HashUtil::hash_to_index(int hash, int length)
{
    // Not Preconditions::check_positive: its message argument would allocate a
    // string on every call, and this runs for every keyed operation.
    if (length <= 0) {
        throw client::exception::illegal_argument(
          "Preconditions::checkPositive", "mod must be larger than 0");
    }

    if (hash == INT_MIN) {
        hash = 0;
    } else {
        hash = std::abs(hash);
    }

    return hash % length;
}
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
Destroyable::~Destroyable() = default;
}
} // namespace hazelcast

namespace hazelcast {
namespace util {
Closeable::~Closeable() = default;
}
} // namespace hazelcast

namespace hazelcast {
namespace util {
int64_t
get_current_thread_id()
{
    // Asked for with every request that carries the id of its thread
    static thread_local const int64_t id =
      std::hash<std::thread::id>{}(std::this_thread::get_id());
    return id;
}

void
sleep(int seconds)
{
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
}

int
localtime(const time_t* clock, struct tm* result)
{
    int returnCode = -1;
#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
    returnCode = localtime_s(result, clock);
#else
    if (NULL != localtime_r(clock, result)) {
        returnCode = 0;
    }
#endif

    return returnCode;
}

int
hz_snprintf(char* str, size_t len, const char* format, ...)
{
    va_list args;
    va_start(args, format);

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
    int result = vsnprintf_s(str, len, _TRUNCATE, format, args);
    if (result < 0) {
        return len > 0 ? (int)(len - 1) : 0;
    }
    va_end(args);
    return result;
#else
    int result = vsnprintf(str, len, format, args);
    va_end(args);
    return result;
#endif
}

void
git_date_to_hazelcast_log_date(std::string& date)
{
    // convert the date string from "2016-04-20" to 20160420
    date.erase(std::remove(date.begin(), date.end(), '"'), date.end());
    if (date != "NOT_FOUND") {
        date.erase(std::remove(date.begin(), date.end(), '-'), date.end());
    }
}

constexpr std::size_t striped_counter::STRIPES;

std::size_t
striped_counter::stripe_of_this_thread()
{
    static std::atomic<std::size_t> next_stripe{ 0 };
    thread_local const std::size_t stripe = next_stripe.fetch_add(1) % STRIPES;
    return stripe;
}

struct read_section::reader
{
    /// Odd while the thread is in a section; changes with every section
    std::atomic<std::uint64_t> state{ 0 };
    /// The nested sections; used by the thread only
    int depth{ 0 };
    std::atomic<bool> has_thread{ true };
    reader* next{ nullptr };
    /// No cache line is shared with another reader, nor fetched together with
    /// the one of another reader
    char padding[128];
};

namespace {
/// All readers. They are never freed; a new thread takes the one of a thread
/// which has ended.
std::atomic<read_section::reader*> first_reader{ nullptr };

read_section::reader*
take_reader()
{
    for (auto* each = first_reader.load(std::memory_order_acquire); each;
         each = each->next) {
        bool taken = false;
        if (!each->has_thread.load(std::memory_order_relaxed) &&
            each->has_thread.compare_exchange_strong(
              taken, true, std::memory_order_acquire)) {
            return each;
        }
    }
    auto* added = new read_section::reader;
    added->next = first_reader.load(std::memory_order_relaxed);
    // seq_cst: a thread which does not see this reader removed its object
    // before the first section of the reader begins
    while (!first_reader.compare_exchange_weak(
      added->next, added, std::memory_order_seq_cst)) {
    }
    return added;
}

thread_local read_section::reader* reader_of_this_thread = nullptr;
/// The thread is ending: another object of it may still read
thread_local bool reader_returned = false;

void
return_reader()
{
    if (auto* reader = reader_of_this_thread) {
        reader_of_this_thread = nullptr;
        reader->has_thread.store(false, std::memory_order_release);
    }
}

struct reader_return
{
    ~reader_return()
    {
        reader_returned = true;
        return_reader();
    }
};

BOOST_NOINLINE read_section::reader&
new_reader_of_this_thread()
{
    if (!reader_returned) {
        static thread_local reader_return at_thread_exit;
        (void)at_thread_exit;
    }
    reader_of_this_thread = take_reader();
    return *reader_of_this_thread;
}
} // namespace

read_section::read_section()
  : reader_(reader_of_this_thread ? *reader_of_this_thread
                                  : new_reader_of_this_thread())
{
    if (reader_.depth++ == 0) {
        // seq_cst, like the loads of the pointers that follow
        reader_.state.exchange(reader_.state.load(std::memory_order_relaxed) +
                                 1,
                               std::memory_order_seq_cst);
    }
}

read_section::~read_section()
{
    if (--reader_.depth == 0) {
        reader_.state.store(reader_.state.load(std::memory_order_relaxed) + 1,
                            std::memory_order_release);
        if (reader_returned) {
            // Another object of the ending thread reads: nothing returns the
            // reader after this section
            return_reader();
        }
    }
}

removed_objects::~removed_objects()
{
    free_all(handed_over_.load(std::memory_order_relaxed));
    free_all(added_);
    free_all(waiting_);
    free_all(unused_);
}

void
removed_objects::add(std::unique_ptr<object> removed, bool has_many_objects)
{
    // Handed over without the mutex. Threads that remove at the same time
    // would sleep for it and be woken up, which takes far longer than what is
    // done with it.
    auto* handed_over = removed.release();
    handed_over->next_removed_ = handed_over_.load(std::memory_order_relaxed);
    while (!handed_over_.compare_exchange_weak(
      handed_over->next_removed_, handed_over, std::memory_order_seq_cst)) {
    }

    object* freed = nullptr;
    {
        std::unique_lock<std::mutex> guard(mutex_, std::defer_lock);
        if (has_many_objects) {
            guard.lock();
        } else if (!guard.try_lock()) {
            // The thread which has the mutex has taken the object, or the next
            // call takes it
            return;
        }
        // All of them were removed before this point, which is what the
        // search for open sections needs
        std::size_t handed_over_count = 0;
        for (auto* each =
               handed_over_.exchange(nullptr, std::memory_order_seq_cst);
             each;) {
            auto* next = each->next_removed_;
            each->next_removed_ = added_;
            added_ = each;
            each = next;
            ++handed_over_count;
        }
        unchecked_ += handed_over_count;

        if (has_many_objects) {
            find_unused();
            std::swap(freed, unused_);
        } else {
            if (!unused_ && unchecked_ * READERS_PER_REMOVAL >= readers_) {
                find_unused();
            }
            // Also for the calls which left their object to this one. It may
            // have none: the call before took it.
            std::size_t most =
              FREED_PER_REMOVAL * (std::max<std::size_t>)(handed_over_count, 1);
            for (std::size_t i = 0; i < most && unused_; ++i) {
                auto* taken = unused_;
                unused_ = taken->next_removed_;
                taken->next_removed_ = freed;
                freed = taken;
            }
        }
    }
    // Without the mutex: a destructor may take long
    free_all(freed);
}

void
removed_objects::find_unused()
{
    unchecked_ = 0;
    sections_.erase(
      std::remove_if(sections_.begin(),
                     sections_.end(),
                     [](const std::pair<const read_section::reader*,
                                        std::uint64_t>& section) {
                         return section.first->state.load(
                                  std::memory_order_seq_cst) != section.second;
                     }),
      sections_.end());
    if (!sections_.empty()) {
        return;
    }
    move_all(waiting_, unused_);
    if (find_open_sections()) {
        std::swap(added_, waiting_);
        if (sections_.empty()) {
            move_all(waiting_, unused_);
        }
    }
}

void
removed_objects::move_all(object*& from, object*& to)
{
    if (!to) {
        std::swap(from, to);
        return;
    }
    if (!from) {
        return;
    }
    auto* last = from;
    while (last->next_removed_) {
        last = last->next_removed_;
    }
    last->next_removed_ = to;
    to = from;
    from = nullptr;
}

bool
removed_objects::find_open_sections()
{
    readers_ = 0;
    try {
        for (auto* each = first_reader.load(std::memory_order_seq_cst); each;
             each = each->next) {
            ++readers_;
            auto state = each->state.load(std::memory_order_seq_cst);
            if (state % 2) {
                sections_.emplace_back(each, state);
            }
        }
        return true;
    } catch (const std::bad_alloc&) {
        sections_.clear();
        return false;
    }
}

void
removed_objects::free_all(object* first)
{
    while (first) {
        std::unique_ptr<object> each(first);
        first = each->next_removed_;
    }
}

namespace {
/// With the address sanitizer, a read or a write of these bytes is reported
inline void
forbid_use(void* memory, std::size_t size)
{
#ifdef HZ_BLOCKS_WITH_ASAN
    ASAN_POISON_MEMORY_REGION(memory, size);
#else
    (void)memory;
    (void)size;
#endif
}

inline void
allow_use(void* memory, std::size_t size)
{
#ifdef HZ_BLOCKS_WITH_ASAN
    ASAN_UNPOISON_MEMORY_REGION(memory, size);
#else
    (void)memory;
    (void)size;
#endif
}

/// What a thread has of the blocks of thread_blocks
struct block_home
{
    struct free_block
    {
        free_block* next;
    };

    /// Before each block
    struct alignas(std::max_align_t) header
    {
        /// Null for a block which no thread keeps
        block_home* home;
        /// The size with the header, in units of GRAIN
        std::size_t size_class;
    };

    static constexpr std::size_t GRAIN = 64;
    static constexpr std::size_t CLASSES =
      (thread_blocks::MAX_SIZE + sizeof(header) + GRAIN - 1) / GRAIN;

    /// In `returned` of a home without a thread: no block is handed back
    static free_block* closed()
    {
        static free_block mark{ nullptr };
        return &mark;
    }

    static header* header_of(free_block* block)
    {
        return reinterpret_cast<header*>(block) - 1;
    }

    /// The bytes of a block behind its header
    static std::size_t room_of(const header* start)
    {
        return start->size_class * GRAIN - sizeof(header);
    }

    /// A free block: all but its pointer must not be used
    static free_block* as_free(void* memory)
    {
        // The block may have been shorter than the pointer
        allow_use(memory, sizeof(free_block));
        auto* block = new (memory) free_block;
        forbid_use(block + 1, room_of(header_of(block)) - sizeof(free_block));
        return block;
    }

    static void free_to_allocator(free_block* block)
    {
        auto* start = header_of(block);
        allow_use(block, room_of(start));
        ::operator delete(start);
    }

    /// Only for the thread of the home. At the limit, the size of which it
    /// has most gives a block away, so that blocks of a size which the thread
    /// no longer uses do not keep the others out.
    void keep_or_free(free_block* block)
    {
        const auto index = header_of(block)->size_class - 1;
        if (kept_count >= thread_blocks::MAX_KEPT) {
            const auto most = static_cast<std::size_t>(
              std::max_element(kept_of_size.begin(), kept_of_size.end()) -
              kept_of_size.begin());
            if (kept_of_size[most] <= kept_of_size[index] + 1U) {
                free_to_allocator(block);
                return;
            }
            free_to_allocator(take_kept(most));
        }
        block->next = kept[index];
        kept[index] = block;
        ++kept_of_size[index];
        ++kept_count;
    }

    /// Only for the thread of the home
    free_block* take_kept(std::size_t index)
    {
        auto* block = kept[index];
        kept[index] = block->next;
        --kept_of_size[index];
        --kept_count;
        return block;
    }

    /// Only for the thread of the home
    void take_returned()
    {
        std::int64_t taken = 0;
        auto* block = returned.exchange(nullptr, std::memory_order_acquire);
        while (block) {
            auto* next = block->next;
            keep_or_free(block);
            ++taken;
            block = next;
        }
        returned_count.fetch_sub(taken, std::memory_order_relaxed);
    }

    /// By the thread of the home, when it ends
    void close()
    {
        std::int64_t freed = 0;
        auto* block = returned.exchange(closed(), std::memory_order_acquire);
        while (block) {
            auto* next = block->next;
            free_to_allocator(block);
            ++freed;
            block = next;
        }
        returned_count.fetch_sub(freed, std::memory_order_relaxed);
        for (std::size_t index = 0; index < CLASSES; ++index) {
            while (kept[index]) {
                free_to_allocator(take_kept(index));
            }
        }
        has_thread.store(false, std::memory_order_release);
    }

    /// The blocks which other threads handed back, the last one first
    std::atomic<free_block*> returned{ nullptr };
    /// The length of `returned`, but a thread counts a block after it handed
    /// it back
    std::atomic<std::int64_t> returned_count{ 0 };
    std::atomic<bool> has_thread{ true };
    block_home* next{ nullptr };
    /// What the thread of the home writes is on no cache line which those
    /// write that hand blocks back to this home, or to one beside it
    char padding[64];
    /// Free blocks by size class
    std::array<free_block*, CLASSES> kept{};
    std::array<std::uint16_t, CLASSES> kept_of_size{};
    std::size_t kept_count{ 0 };
    char end_padding[64];
};

constexpr std::size_t block_home::GRAIN;
constexpr std::size_t block_home::CLASSES;

/// All homes. They are never freed, since a block may be freed after every
/// other object of the library; a new thread takes the one of a thread which
/// has ended.
std::atomic<block_home*> first_home{ nullptr };

block_home*
take_home()
{
    for (auto* each = first_home.load(std::memory_order_acquire); each;
         each = each->next) {
        bool taken = false;
        if (!each->has_thread.load(std::memory_order_relaxed) &&
            each->has_thread.compare_exchange_strong(
              taken, true, std::memory_order_acquire)) {
            each->returned.store(nullptr, std::memory_order_relaxed);
            return each;
        }
    }
    auto* added = new block_home;
    added->next = first_home.load(std::memory_order_relaxed);
    while (!first_home.compare_exchange_weak(
      added->next, added, std::memory_order_release)) {
    }
    return added;
}

thread_local block_home* home_of_this_thread = nullptr;
/// The thread is ending: another object of it may still allocate
thread_local bool home_returned = false;

struct home_return
{
    ~home_return()
    {
        home_returned = true;
        if (auto* home = home_of_this_thread) {
            home_of_this_thread = nullptr;
            home->close();
        }
    }
};

BOOST_NOINLINE block_home*
new_home_of_this_thread()
{
    if (home_returned) {
        return nullptr;
    }
    static thread_local home_return at_thread_exit;
    (void)at_thread_exit;
    home_of_this_thread = take_home();
    return home_of_this_thread;
}
} // namespace

constexpr std::size_t thread_blocks::MAX_SIZE;
constexpr std::size_t thread_blocks::MAX_KEPT;
constexpr std::size_t thread_blocks::MAX_RETURNED;

void*
thread_blocks::allocate(std::size_t size)
{
    using header = block_home::header;
    block_home* home = nullptr;
    std::size_t size_class = 0;
    if (size <= MAX_SIZE) {
        size_class =
          (size + sizeof(header) + block_home::GRAIN - 1) / block_home::GRAIN;
        home =
          home_of_this_thread ? home_of_this_thread : new_home_of_this_thread();
    }
    if (!home) {
        if (size > (std::numeric_limits<std::size_t>::max)() - sizeof(header)) {
            throw std::bad_alloc();
        }
        auto* plain =
          static_cast<header*>(::operator new(size + sizeof(header)));
        plain->home = nullptr;
        return plain + 1;
    }
    const auto index = size_class - 1;
    if (!home->kept[index] && home->returned.load(std::memory_order_relaxed)) {
        home->take_returned();
    }
    const auto room = size_class * block_home::GRAIN - sizeof(header);
    void* memory;
    if (home->kept[index]) {
        memory = home->take_kept(index);
    } else {
        auto* added =
          static_cast<header*>(::operator new(size_class * block_home::GRAIN));
        added->home = home;
        added->size_class = size_class;
        memory = added + 1;
    }
    // The bytes which a block has beyond the size are not for the caller
    allow_use(memory, size);
    forbid_use(static_cast<char*>(memory) + size, room - size);
    return memory;
}

void
thread_blocks::release(void* memory) noexcept
{
    auto* start = static_cast<block_home::header*>(memory) - 1;
    auto* home = start->home;
    if (!home) {
        ::operator delete(start);
        return;
    }
    auto* block = block_home::as_free(memory);
    if (home == home_of_this_thread) {
        home->keep_or_free(block);
        return;
    }
    const bool has_room = home->returned_count.load(std::memory_order_relaxed) <
                          static_cast<std::int64_t>(MAX_RETURNED);
    block->next = home->returned.load(std::memory_order_relaxed);
    do {
        if (!has_room || block->next == block_home::closed()) {
            block_home::free_to_allocator(block);
            return;
        }
    } while (!home->returned.compare_exchange_weak(block->next,
                                                   block,
                                                   std::memory_order_release,
                                                   std::memory_order_relaxed));
    home->returned_count.fetch_add(1, std::memory_order_relaxed);
}

std::size_t
thread_blocks::kept_by_this_thread() noexcept
{
    return home_of_this_thread ? home_of_this_thread->kept_count : 0;
}

std::size_t
thread_blocks::returned_to_this_thread() noexcept
{
    std::size_t count = 0;
    if (auto* home = home_of_this_thread) {
        // Only this thread takes blocks out
        for (auto* block = home->returned.load(std::memory_order_acquire);
             block;
             block = block->next) {
            ++count;
        }
    }
    return count;
}

std::size_t
thread_blocks::most_threads() noexcept
{
    std::size_t count = 0;
    for (auto* each = first_home.load(std::memory_order_acquire); each;
         each = each->next) {
        ++count;
    }
    return count;
}

int64_t
current_time_millis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

int64_t
coarse_time_millis()
{
#ifdef CLOCK_REALTIME_COARSE
    timespec now;
    if (clock_gettime(CLOCK_REALTIME_COARSE, &now) == 0) {
        return static_cast<int64_t>(now.tv_sec) * 1000 +
               now.tv_nsec / (1000 * 1000);
    }
#endif
    return current_time_millis();
}

int64_t
current_time_nanos()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

int32_t
random_below(int32_t bound)
{
    static thread_local std::minstd_rand generator{ std::random_device{}() };
    return std::uniform_int_distribution<int32_t>(0, bound - 1)(generator);
}

int32_t
get_available_core_count()
{
    auto count = static_cast<int32_t>(std::thread::hardware_concurrency());
#ifdef __linux__
    // hardware_concurrency counts the cores of the host, also if the process
    // may only run on some of them (taskset, a cpuset of a container)
    cpu_set_t cores;
    if (sched_getaffinity(0, sizeof(cores), &cores) == 0) {
        count = CPU_COUNT(&cores);
    }
#endif
    // Without control groups there is no quota. The count is 0 if unknown.
    const auto quota = get_cpu_quota("/proc/self/cgroup", "/sys/fs/cgroup");
    return quota > 0 && (count == 0 || quota < count) ? quota : count;
}

int64_t
times_pushed_off_its_processor()
{
#if defined(__linux__) && defined(RUSAGE_THREAD)
    rusage usage;
    if (getrusage(RUSAGE_THREAD, &usage) == 0) {
        return static_cast<int64_t>(usage.ru_nivcsw);
    }
#endif
    return 0;
}

int32_t
get_cpu_quota(const std::string& cgroups_of_process,
              const std::string& cgroup_root)
{
    int64_t cores = 0;
    std::ifstream lines(cgroups_of_process);
    std::string line;
    while (std::getline(lines, line)) {
        // <id>:<controllers>:<path>, without controllers for version 2
        const auto first = line.find(':');
        const auto second =
          first == std::string::npos ? first : line.find(':', first + 1);
        if (second == std::string::npos) {
            continue;
        }
        const auto controllers =
          "," + line.substr(first + 1, second - first - 1) + ",";
        const bool is_version_2 = controllers == ",,";
        if (!is_version_2 && controllers.find(",cpu,") == std::string::npos) {
            continue;
        }

        // The groups above have limits too. In a container the path may be the
        // one of the host, and only its root can be found.
        const auto root = cgroup_root + (is_version_2 ? "" : "/cpu");
        auto group = line.substr(second + 1);
        while (true) {
            // They stay 0 for a word such as "max" and if there is no file
            int64_t quota = 0, period = 0;
            if (is_version_2) {
                std::ifstream(root + group + "/cpu.max") >> quota >> period;
            } else {
                std::ifstream(root + group + "/cpu.cfs_quota_us") >> quota;
                std::ifstream(root + group + "/cpu.cfs_period_us") >> period;
            }
            if (quota > 0 && period > 0) {
                const auto limit = 1 + (quota - 1) / period;
                cores = cores == 0 ? limit : std::min(cores, limit);
            }
            const auto parent = group.rfind('/');
            if (parent == std::string::npos) {
                break;
            }
            group.erase(parent);
        }
    }
    return static_cast<int32_t>(std::min<int64_t>(cores, INT32_MAX));
}

std::string
StringUtil::time_to_string(std::chrono::steady_clock::time_point t)
{
    using namespace std::chrono;

    if (!t.time_since_epoch().count()) {
        return std::string("never");
    }

    auto system_time =
      system_clock::now() +
      duration_cast<system_clock::duration>(t - steady_clock::now());
    auto msecs =
      duration_cast<milliseconds>(system_time.time_since_epoch()).count() %
      1000;

    auto brokenTime = system_clock::to_time_t(system_time);
    struct tm localBrokenTime;
    int result = util::localtime(&brokenTime, &localBrokenTime);
    assert(!result);
    boost::ignore_unused_variable_warning(result);

    std::ostringstream oss;
    char time_buffer[80];
    std::strftime(
      time_buffer, sizeof(time_buffer), "%Y-%m-%d %H:%M:%S", &localBrokenTime);
    oss << time_buffer;
    oss << '.' << std::setfill('0') << std::setw(3) << msecs;

    return oss.str();
}

int
Int64Util::number_of_leading_zeros(int64_t i)
{
    // HD, Figure 5-6
    if (i == 0)
        return 64;
    int n = 1;
    int64_t x = (int64_t)(i >> 32);
    if (x == 0) {
        n += 32;
        x = (int64_t)i;
    }
    if (x >> 16 == 0) {
        n += 16;
        x <<= 16;
    }
    if (x >> 24 == 0) {
        n += 8;
        x <<= 8;
    }
    if (x >> 28 == 0) {
        n += 4;
        x <<= 4;
    }
    if (x >> 30 == 0) {
        n += 2;
        x <<= 2;
    }
    n -= (int)(x >> 31);
    return n;
}
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
SyncHttpClient::SyncHttpClient(const std::string& server_ip,
                               const std::string& uri_path)
  : server_(server_ip)
  , uri_path_(uri_path)
  , socket_(io_service_)
  , response_stream_(&response_)
{
}

std::istream&
SyncHttpClient::open_connection()
{
    try {
        // Get a list of endpoints corresponding to the server name.
        boost::asio::ip::tcp::resolver resolver(io_service_);
        auto endpoints = resolver.resolve(server_, "http");

        boost::asio::connect(socket_, endpoints);

        socket_.lowest_layer().set_option(boost::asio::ip::tcp::no_delay(true));

        // Form the request. We specify the "Connection: close" header so that
        // the server will close the socket after transmitting the response.
        // This will allow us to treat all data up until the EOF as the content.
        boost::asio::streambuf request;
        std::ostream request_stream(&request);
        request_stream << "GET " << uri_path_ << " HTTP/1.0\r\n";
        request_stream << "Host: " << server_ << "\r\n";
        request_stream << "Accept: */*\r\n";
        request_stream << "Connection: close\r\n\r\n";

        // Send the request.
        boost::asio::write(socket_, request.data());

        // Read the response status line. The response streambuf will
        // automatically grow to accommodate the entire line. The growth may be
        // limited by passing a maximum size to the streambuf constructor.
        boost::asio::read_until(socket_, response_, "\r\n");

        // Check that response is OK.
        std::string httpVersion;
        response_stream_ >> httpVersion;
        unsigned int statusCode;
        response_stream_ >> statusCode;
        std::string statusMessage;
        std::getline(response_stream_, statusMessage);
        if (!response_stream_ || httpVersion.substr(0, 5) != "HTTP/") {
            throw client::exception::io("openConnection", "Invalid response");
        }
        if (statusCode != 200) {
            std::stringstream out;
            out << "Response returned with status: " << statusCode
                << " Status message:" << statusMessage;
            throw client::exception::io("SyncHttpClient::openConnection",
                                        out.str());
            ;
        }

        // Read the response headers, which are terminated by a blank line.
        boost::asio::read_until(socket_, response_, "\r\n\r\n");

        // Process the response headers.
        std::string header;
        while (std::getline(response_stream_, header) && header != "\r")
            ;

        // Read until EOF
        boost::system::error_code error;
        size_t bytesRead;
        while ((bytesRead = boost::asio::read(socket_,
                                              response_.prepare(1024),
                                              boost::asio::transfer_at_least(1),
                                              error))) {
            response_.commit(bytesRead);
        }

        if (error != boost::asio::error::eof) {
            throw boost::system::system_error(error);
        }

        return response_stream_;
    } catch (boost::system::system_error& e) {
        std::ostringstream out;
        out << "Could not retrieve response from http://" << server_
            << uri_path_ << " Error:" << e.what();
        throw client::exception::io("SyncHttpClient::openConnection",
                                    out.str());
    }
}
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
void
IOUtil::close_resource(Closeable* closable, const char* close_reason)
{
    if (closable != NULL) {
        try {
            closable->close(close_reason);
        } catch (client::exception::iexception&) {
            // suppress
        }
    }
}

template<>
bool
IOUtil::to_value(const std::string& str)
{
    return str == "true" || str == "1";
}
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
namespace concurrent {
namespace locks {

void
LockSupport::park_nanos(int64_t nanos)
{
    if (nanos <= 0) {
        return;
    }

    std::condition_variable conditionVariable;
    std::mutex mtx;
    std::unique_lock<std::mutex> lock(mtx);
    conditionVariable.wait_for(lock, std::chrono::nanoseconds(nanos));
}
} // namespace locks
} // namespace concurrent
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
namespace concurrent {
BackoffIdleStrategy::BackoffIdleStrategy(int64_t max_spins,
                                         int64_t max_yields,
                                         int64_t min_park_period_ns,
                                         int64_t max_park_period_ns)
{
    Preconditions::check_not_negative(max_spins,
                                      "maxSpins must be positive or zero");
    Preconditions::check_not_negative(max_yields,
                                      "maxYields must be positive or zero");
    Preconditions::check_not_negative(
      min_park_period_ns, "minParkPeriodNs must be positive or zero");
    Preconditions::check_not_negative(
      max_park_period_ns - min_park_period_ns,
      "maxParkPeriodNs must be greater than or equal to minParkPeriodNs");
    this->yield_threshold_ = max_spins;
    this->park_threshold_ = max_spins + max_yields;
    this->min_park_period_ns_ = min_park_period_ns;
    this->max_park_period_ns_ = max_park_period_ns;
    this->max_shift_ = Int64Util::number_of_leading_zeros(min_park_period_ns) -
                       Int64Util::number_of_leading_zeros(max_park_period_ns);
}

bool
BackoffIdleStrategy::idle(int64_t n)
{
    if (n < yield_threshold_) {
        return false;
    }
    if (n < park_threshold_) {
        std::this_thread::yield();
        return false;
    }
    int64_t time = park_time(n);
    locks::LockSupport::park_nanos(time);
    return time == max_park_period_ns_;
}

int64_t
BackoffIdleStrategy::park_time(int64_t n) const
{
    const int64_t proposedShift = n - park_threshold_;
    const int64_t allowedShift = min<int64_t>(max_shift_, proposedShift);
    return proposedShift > max_shift_ ? max_park_period_ns_
           : proposedShift < max_shift_
             ? min_park_period_ns_ << allowedShift
             : (min)(min_park_period_ns_ << allowedShift, max_park_period_ns_);
}
} // namespace concurrent
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
const std::string&
Preconditions::check_has_text(const std::string& argument,
                              const std::string& error_message)
{
    if (argument.empty()) {
        throw client::exception::illegal_argument("", error_message);
    }

    return argument;
}

void
Preconditions::check_ssl(const std::string& source_method)
{
#ifndef HZ_BUILD_WITH_SSL
    throw client::exception::invalid_configuration(
      source_method,
      "You should compile with "
      "HZ_BUILD_WITH_SSL flag. You should also have the openssl installed on "
      "your machine and you need "
      "to link with the openssl library.");
#endif
}

void
Preconditions::check_true(bool expression, const std::string& error_message)
{
    if (!expression) {
        throw client::exception::illegal_argument(error_message);
    }
}
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {
const int AddressHelper::MAX_PORT_TRIES = 3;
const int AddressHelper::INITIAL_FIRST_PORT = 5701;

std::vector<client::address>
AddressHelper::get_socket_addresses(const std::string& address, logger& lg)
{
    const AddressHolder addressHolder =
      AddressUtil::get_address_holder(address, -1);
    std::string scopedAddress = get_scoped_hostname(addressHolder);

    int port = addressHolder.get_port();
    int maxPortTryCount = 1;
    if (port == -1) {
        maxPortTryCount = MAX_PORT_TRIES;
    }
    return get_possible_socket_addresses(
      port, scopedAddress, maxPortTryCount, lg);
}

std::string
AddressHelper::get_scoped_hostname(const AddressHolder& addressHolder)
{
    const std::string scopedAddress =
      !addressHolder.get_scope_id().empty()
        ? addressHolder.get_address() + '%' + addressHolder.get_scope_id()
        : addressHolder.get_address();
    return scopedAddress;
}

std::vector<client::address>
AddressHelper::get_possible_socket_addresses(int port,
                                             const std::string& scoped_address,
                                             int port_try_count,
                                             logger& lg)
{
    std::unique_ptr<boost::asio::ip::address> inetAddress;
    try {
        inetAddress.reset(new boost::asio::ip::address(
          AddressUtil::get_by_name(scoped_address)));
    } catch (client::exception::unknown_host& ignored) {
        HZ_LOG(lg,
               finest,
               boost::str(
                 boost::format("Address %1% ip number is not available %2%") %
                 scoped_address % ignored.what()));
    }

    int possiblePort = port;
    if (possiblePort == -1) {
        possiblePort = INITIAL_FIRST_PORT;
    }
    std::vector<client::address> addresses;

    if (!inetAddress.get()) {
        for (int i = 0; i < port_try_count; i++) {
            try {
                addresses.push_back(
                  client::address(scoped_address, possiblePort + i));
            } catch (client::exception::unknown_host& ignored) {
                HZ_LOG(lg,
                       finest,
                       boost::str(
                         boost::format(
                           "Address [%1%] ip number is not available. %2%") %
                         scoped_address % ignored.what()));
            }
        }
    } else if (inetAddress->is_v4() || inetAddress->is_v6()) {
        for (int i = 0; i < port_try_count; i++) {
            if (inetAddress->is_v4()) {
                addresses.push_back(
                  client::address(scoped_address, possiblePort + i));
            } else {
                addresses.push_back(
                  client::address(scoped_address,
                                  possiblePort + i,
                                  inetAddress->to_v6().scope_id()));
            }
        }
    }
    // TODO: Add ip v6 addresses using interfaces as done in Java client.

    return addresses;
}

AddressHolder::AddressHolder(const std::string& address,
                             const std::string& scope_id,
                             int port)
  : address_(address)
  , scope_id_(scope_id)
  , port_(port)
{
}

std::ostream&
operator<<(std::ostream& os, const AddressHolder& holder)
{
    os << "AddressHolder [" << holder.address_ + "]:" << holder.port_;
    return os;
}

const std::string&
AddressHolder::get_address() const
{
    return address_;
}

const std::string&
AddressHolder::get_scope_id() const
{
    return scope_id_;
}

int
AddressHolder::get_port() const
{
    return port_;
}
} // namespace util
} // namespace hazelcast

//-----------------------------------------------------------------------------
// MurmurHash3 was written by Austin Appleby, and is placed in the public
// domain. The author hereby disclaims copyright to this source code.

// Note - The x86 and x64 versions do _not_ produce the same results, as the
// algorithms are optimized for their respective platforms. You can still
// compile and run any of them on any platform, but your performance with the
// non-native version will be less than optimal.

//-----------------------------------------------------------------------------
// Platform-specific functions and macros

// Microsoft Visual Studio

#if defined(_MSC_VER)

#define FORCE_INLINE __forceinline

#define ROTL32(x, y) _rotl(x, y)
#define ROTL64(x, y) _rotl64(x, y)

#define BIG_CONSTANT(x) (x)

// Other compilers

#else // defined(_MSC_VER)

#define FORCE_INLINE inline __attribute__((always_inline))

FORCE_INLINE uint32_t
rotl32(uint32_t x, int8_t r)
{
    return (x << r) | (x >> (32 - r));
}

FORCE_INLINE uint64_t
rotl64(uint64_t x, int8_t r)
{
    return (x << r) | (x >> (64 - r));
}

#define ROTL32(x, y) rotl32(x, y)
#define ROTL64(x, y) rotl64(x, y)

#define BIG_CONSTANT(x) (x##LLU)

#endif // !defined(_MSC_VER)

//-----------------------------------------------------------------------------
// Block read - if your platform needs to do endian-swapping or can only
// handle aligned reads, do the conversion here

namespace hazelcast {
namespace util {
FORCE_INLINE uint32_t
getblock32(const uint32_t* p, int i)
{
    return *(p + i);
}

FORCE_INLINE uint64_t
getblock64(const uint64_t* p, int i)
{
    return *(p + i);
}

//-----------------------------------------------------------------------------
// Finalization mix - force all bits of a hash block to avalanche

FORCE_INLINE uint32_t
fmix32(uint32_t h)
{
    h ^= h >> 16;
    h *= 0x85ebca6b;
    h ^= h >> 13;
    h *= 0xc2b2ae35;
    h ^= h >> 16;

    return h;
}

//----------

FORCE_INLINE uint64_t
fmix64(uint64_t k)
{
    k ^= k >> 33;
    k *= BIG_CONSTANT(0xff51afd7ed558ccd);
    k ^= k >> 33;
    k *= BIG_CONSTANT(0xc4ceb9fe1a85ec53);
    k ^= k >> 33;

    return k;
}

//-----------------------------------------------------------------------------
int
murmur_hash3_x86_32(const void* key, int len)
{
    uint32_t DEFAULT_MURMUR_SEED = 0x01000193;
    uint32_t hash = 0;
    murmur_hash3_x86_32(key, len, DEFAULT_MURMUR_SEED, (void*)&hash);
    return hash;
}

void
murmur_hash3_x86_32(const void* key, int len, uint32_t seed, void* out)
{
    const uint8_t* data = (const uint8_t*)key;
    const int nblocks = len / 4;

    uint32_t h1 = seed;

    const uint32_t c1 = 0xcc9e2d51;
    const uint32_t c2 = 0x1b873593;

    //----------
    // body

    const uint32_t* blocks = (const uint32_t*)(data + nblocks * 4);

    for (int i = -nblocks; i; i++) {
        uint32_t k1 = getblock32(blocks, i);

        k1 *= c1;
        k1 = ROTL32(k1, 15);
        k1 *= c2;

        h1 ^= k1;
        h1 = ROTL32(h1, 13);
        h1 = h1 * 5 + 0xe6546b64;
    }

    //----------
    // tail

    const uint8_t* tail = (const uint8_t*)(data + nblocks * 4);

    uint32_t k1 = 0;

    switch (len & 3) {
        case 3:
            k1 ^= tail[2] << 16;
        case 2:
            k1 ^= tail[1] << 8;
        case 1:
            k1 ^= tail[0];
            k1 *= c1;
            k1 = ROTL32(k1, 15);
            k1 *= c2;
            h1 ^= k1;
    };

    //----------
    // finalization

    h1 ^= len;

    h1 = fmix32(h1);

    *(uint32_t*)out = h1;
}

//-----------------------------------------------------------------------------
} // namespace util
} // namespace hazelcast
//-----------------------------------------------------------------------------

//  Copyright (c) 2015 ihsan demir. All rights reserved.
//

namespace hazelcast {
namespace util {
const std::shared_ptr<exception_util::runtime_exception_factory>
  exception_util::hazelcastExceptionFactory(
    new class hazelcast_exception_factory());

void
exception_util::rethrow(std::exception_ptr e)
{
    return rethrow(e, hazelcast_exception_factory());
}

void
exception_util::rethrow(
  std::exception_ptr e,
  const std::shared_ptr<exception_util::runtime_exception_factory>&
    runtime_exception_factory)
{
    try {
        std::rethrow_exception(e);
    } catch (client::exception::iexception& ie) {
        if (ie.is_runtime()) {
            std::rethrow_exception(e);
        }

        int32_t errorCode = ie.get_error_code();
        if (errorCode == client::protocol::EXECUTION) {
            try {
                std::rethrow_if_nested(ie);
            } catch (...) {
                rethrow(std::current_exception(), runtime_exception_factory);
            }
        }

        runtime_exception_factory->rethrow(e, "");
    }
}

const std::shared_ptr<exception_util::runtime_exception_factory>&
exception_util::hazelcast_exception_factory()
{
    return hazelcastExceptionFactory;
}

exception_util::runtime_exception_factory::~runtime_exception_factory() =
  default;

void
exception_util::hazelcast_exception_factory::rethrow(
  std::exception_ptr throwable,
  const std::string& message)
{
    try {
        std::rethrow_exception(throwable);
    } catch (...) {
        std::throw_with_nested(boost::enable_current_exception(
          client::exception::hazelcast_("hazelcast_Factory::create", message)));
    }
}
} // namespace util
} // namespace hazelcast

namespace hazelcast {
namespace util {

ByteBuffer::ByteBuffer(char* buffer, size_t capacity)
  : pos_(0)
  , lim_(capacity)
  , capacity_(capacity)
  , buffer_(buffer)
{
}

ByteBuffer&
ByteBuffer::flip()
{
    lim_ = pos_;
    pos_ = 0;
    return *this;
}

ByteBuffer&
ByteBuffer::compact()
{
    memcpy(buffer_, ix(), (size_t)remaining());
    pos_ = remaining();
    lim_ = capacity_;
    return *this;
}

ByteBuffer&
ByteBuffer::clear()
{
    pos_ = 0;
    lim_ = capacity_;
    return *this;
}

size_t
ByteBuffer::remaining() const
{
    return lim_ - pos_;
}

bool
ByteBuffer::has_remaining() const
{
    return pos_ < lim_;
}

size_t
ByteBuffer::position() const
{
    return pos_;
}

int
ByteBuffer::read_int()
{
    char a = read_byte();
    char b = read_byte();
    char c = read_byte();
    char d = read_byte();
    return (0xff000000 & (a << 24)) | (0x00ff0000 & (b << 16)) |
           (0x0000ff00 & (c << 8)) | (0x000000ff & d);
}

void
ByteBuffer::write_int(int v)
{
    write_byte(char(v >> 24));
    write_byte(char(v >> 16));
    write_byte(char(v >> 8));
    write_byte(char(v));
}

short
ByteBuffer::read_short()
{
    byte a = read_byte();
    byte b = read_byte();
    return (short)((0xff00 & (a << 8)) | (0x00ff & b));
}

void
ByteBuffer::write_short(short v)
{
    write_byte(char(v >> 8));
    write_byte(char(v));
}

byte
ByteBuffer::read_byte()
{
    byte b = (byte)buffer_[pos_];
    safe_increment_position(1);
    return b;
}

void
ByteBuffer::write_byte(char c)
{
    buffer_[pos_] = c;
    safe_increment_position(1);
}

void*
ByteBuffer::ix() const
{
    return (void*)(buffer_ + pos_);
}

void
ByteBuffer::safe_increment_position(size_t t)
{
    assert(pos_ + t <= capacity_);
    pos_ += t;
}

hz_thread_pool::hz_thread_pool()
  : pool_(new boost::asio::thread_pool())
{
}

hz_thread_pool::hz_thread_pool(size_t num_threads)
  : pool_(new boost::asio::thread_pool(num_threads))
{
}

hz_thread_pool::~hz_thread_pool()
{
    // Running work, and queued work while it is dropped, may still use the
    // members. End both before the members go away.
    closed_ = true;
    {
        std::lock_guard<std::mutex> lock(frequent_mutex_);
        is_stopped_ = true;
    }
    pool_->stop();
    pool_->join();
    pool_.reset();
    // Work which is dropped may submit other work, which then runs right away
    auto dropped = std::move(frequent_);
    dropped.clear();
}

void
hz_thread_pool::close()
{
    {
        std::lock_guard<std::shared_timed_mutex> guard(close_mutex_);
        if (closed_.exchange(true)) {
            return;
        }
    }
    pool_->join();
}

bool
hz_thread_pool::closed()
{
    return closed_;
}

void
hz_thread_pool::submit(boost::executors::work&& closure)
{
    {
        std::shared_lock<std::shared_timed_mutex> guard(close_mutex_);
        if (!closed_) {
            boost::asio::post(*pool_, closure);
            return;
        }
    }
    closure();
}

void
hz_thread_pool::submit_frequent(boost::executors::work&& closure)
{
    if (!try_submit_frequent(closure)) {
        closure();
    }
}

bool
hz_thread_pool::try_submit_frequent(boost::executors::work& closure)
{
    std::shared_lock<std::shared_timed_mutex> guard(close_mutex_);
    if (closed_) {
        return false;
    }
    std::unique_lock<std::mutex> lock(frequent_mutex_);
    frequent_.push_back(std::move(closure));
    wake_one_if_needed(lock);
    return true;
}

void
hz_thread_pool::wake_one_if_needed(std::unique_lock<std::mutex>& lock)
{
    if (is_waking_ || is_stopped_ || frequent_.empty()) {
        lock.unlock();
        return;
    }
    is_waking_ = true;
    lock.unlock();
    try {
        boost::asio::post(*pool_, [this]() { run_frequent(); });
    } catch (...) {
        // Or no thread would be woken up any more
        lock.lock();
        is_waking_ = false;
        lock.unlock();
        throw;
    }
}

hz_thread_pool::frequent_work_state
hz_thread_pool::get_frequent_work_state()
{
    std::lock_guard<std::mutex> lock(frequent_mutex_);
    return { frequent_.size(), started_ };
}

hz_thread_pool::busy_check::busy_check(clock::duration limit,
                                       clock::duration pause)
  : limit_(limit)
  , pause_(pause)
{
}

bool
hz_thread_pool::busy_check::is_due(const frequent_work_state& state,
                                   clock::time_point now)
{
    if (state.waiting == 0) {
        is_waiting_ = false;
        return false;
    }
    if (!is_waiting_ || state.started != started_) {
        is_waiting_ = true;
        started_ = state.started;
        since_ = now;
        return false;
    }
    if (now - since_ < limit_ || (was_reported_ && now - reported_ < pause_)) {
        return false;
    }
    was_reported_ = true;
    reported_ = now;
    return true;
}

void
hz_thread_pool::run_frequent()
{
    // Other work of the pool, such as a timer, gets its turn after this many
    constexpr int MAX_IN_A_ROW = 64;

    std::unique_lock<std::mutex> lock(frequent_mutex_);
    is_waking_ = false;
    for (int i = 0; i < MAX_IN_A_ROW && !frequent_.empty() && !is_stopped_;
         ++i) {
        {
            auto next = std::move(frequent_.front());
            frequent_.pop_front();
            ++started_;
            // This work may block, so another thread takes what is left
            wake_one_if_needed(lock);
            next();
        }
        lock.lock();
    }
    // If work is left, another thread is on its way: woken above, or by the one
    // who submitted it since
}

void
hz_thread_pool::submit_after(const std::chrono::milliseconds& delay,
                             boost::executors::work&& closure)
{
    {
        std::shared_lock<std::shared_timed_mutex> guard(close_mutex_);
        if (!closed_) {
            auto timer =
              std::make_shared<boost::asio::steady_timer>(*pool_, delay);
            // the handler owns the timer: destroying a timer cancels it
            timer->async_wait(
              [timer, closure](boost::system::error_code ec) mutable {
                  if (!ec) {
                      closure();
                  }
              });
            return;
        }
    }
    closure();
}

bool
hz_thread_pool::try_executing_one()
{
    return true;
}

boost::asio::thread_pool::executor_type
hz_thread_pool::get_executor() const
{
    return pool_->get_executor();
}

bool
hz_thread_pool::running_in_this_thread() const
{
    return pool_->get_executor().running_in_this_thread();
}
} // namespace util
} // namespace hazelcast

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(pop)
#endif
