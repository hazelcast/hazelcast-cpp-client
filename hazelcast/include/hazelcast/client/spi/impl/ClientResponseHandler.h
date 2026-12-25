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
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "hazelcast/util/concurrency_detection.h"
#include "hazelcast/util/export.h"

namespace hazelcast {
class logger;

namespace client {
namespace protocol {
class ClientMessage;
}
namespace spi {
namespace impl {
class ClientInvocationServiceImpl;

/**
 * A response and the fields of its header which the thread that processes it
 * needs. The thread that read the response takes them out: it has these bytes
 * in its cache, and the thread that processes the response then does not have
 * to bring them into its own before the caller reads them.
 */
struct HAZELCAST_API ResponseEntry
{
    explicit ResponseEntry(std::shared_ptr<protocol::ClientMessage> response);

    int64_t correlation_id;
    int32_t message_type;
    uint16_t flags;
    int8_t number_of_backups;
    std::shared_ptr<protocol::ClientMessage> message;
};

class HAZELCAST_API ClientResponseHandler
{
public:
    /**
     * @param dynamic process a response on the IO thread unless concurrency
     * is detected
     */
    ClientResponseHandler(ClientInvocationServiceImpl& invocation_service,
                          logger& lg,
                          int thread_count,
                          bool dynamic,
                          std::chrono::microseconds spin,
                          const util::concurrency_detection& detection);

    /**
     * @param configured_micros the property; with -1 the time is chosen
     * @param core_count the CPU cores that the client may use, 0 if unknown
     * @return how long a response thread waits awake before it sleeps
     */
    static std::chrono::microseconds find_spin(int configured_micros,
                                               int core_count);

    /**
     * Whether a response thread waits awake for its next responses. It does
     * while they come close together: then to sleep and to be woken costs more
     * than the wait. And only while it keeps its processor: a thread that the
     * system pushes off runs where all processors are in use, and there the
     * wait takes the time which the calling threads need.
     *
     * @param spin how long the thread waits awake at most
     * @param elapsed the time in which the thread took the responses
     * @param taken the number of these responses
     * @param pushed_off how often the system took the processor from the
     * thread in that time
     */
    static bool waits_awake(std::chrono::microseconds spin,
                            std::chrono::nanoseconds elapsed,
                            int64_t taken,
                            int64_t pushed_off);

    void start();

    void shutdown();

    /**
     * @param busy whether the reading thread has no time to process responses
     * @return true if the response threads process the responses now
     */
    bool offloads(bool busy) const;

    /**
     * Processes the response on the calling thread
     * @param may_leave whether to leave a response with which there is much to
     * do to a response thread
     * @return false if it was left: then it has to be queued
     */
    bool process(std::shared_ptr<protocol::ClientMessage> message,
                 bool may_leave);

    /**
     * Queues the responses to one response thread, with one lock and at most
     * one wake-up, and clears them. A single response is processed on the
     * calling thread if the response threads are dynamic and none is awake.
     */
    void enqueue(
      std::vector<std::shared_ptr<protocol::ClientMessage>>& messages);

    bool running_in_this_thread() const;

private:
    struct ResponseQueue
    {
        /// Wakes the thread if it sleeps
        template<typename Iterator>
        void add(Iterator begin, Iterator end)
        {
            bool wake = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (; begin != end; ++begin) {
                    entries.emplace_back(*begin);
                }
                pending.store(true, std::memory_order_release);
                wake = sleeping.load(std::memory_order_relaxed);
            }
            if (wake) {
                cv.notify_one();
            }
        }

        std::mutex mutex;
        std::condition_variable cv;
        std::vector<ResponseEntry> entries;
        // Set with entries, so that the thread can watch for them unlocked
        std::atomic<bool> pending{ false };
        // Written with the mutex held: the thread waits on the cv
        std::atomic<bool> sleeping{ false };
    };

    void run(int thread_index);

    /**
     * The response thread that gets the next responses
     * @param awake set if the thread is awake and has nothing waiting
     */
    size_t pick_queue(bool& awake);

    bool process_response(const ResponseEntry& entry, bool may_leave);

    ClientInvocationServiceImpl& invocation_service_;
    logger& logger_;
    int thread_count_;
    bool dynamic_;
    const util::concurrency_detection& detection_;
    // How long a thread waits awake for responses before it sleeps
    std::chrono::microseconds spin_;
    std::vector<std::unique_ptr<ResponseQueue>> queues_;
    std::vector<std::thread> threads_;
    std::atomic<bool> running_{ false };
    std::atomic<size_t> next_queue_{ 0 };
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
