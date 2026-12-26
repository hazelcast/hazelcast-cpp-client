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
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include <boost/unordered/concurrent_flat_map.hpp>

namespace hazelcast {
namespace client {
namespace spi {
namespace impl {

/**
 * The invocations which wait for a response, by correlation id.
 *
 * Correlation ids are consecutive numbers, so an id leads straight to a slot
 * of a table, and each slot has a cache line of its own. A thread which
 * registers an invocation and the thread which later takes it out share that
 * one line and nothing else: no counter and no lock that other invocations
 * use. An invocation whose slot is taken by an older one goes to a map
 * instead, which is the rare case of more invocations in flight than slots, or
 * of a very long-running one.
 */
template<typename T>
class invocation_registry
{
public:
    invocation_registry()
      : storage_(new char[(SLOTS + 1) * CACHE_LINE])
      , slots_(first_cache_line(storage_.get()))
    {
        for (std::size_t i = 0; i < SLOTS; ++i) {
            new (&slots_[i]) slot;
        }
    }

    ~invocation_registry()
    {
        for (std::size_t i = 0; i < SLOTS; ++i) {
            slots_[i].~slot();
        }
    }

    invocation_registry(const invocation_registry&) = delete;
    invocation_registry& operator=(const invocation_registry&) = delete;

    void insert_or_assign(int64_t id, const std::shared_ptr<T>& invocation)
    {
        auto& s = slot_of(id);
        {
            slot_lock lock(s);
            auto current = s.id.load(std::memory_order_relaxed);
            if (current == id || (current == EMPTY && !overflow_has(id))) {
                s.invocation = invocation;
                s.id.store(id, std::memory_order_release);
                return;
            }
        }
        overflow_size_.fetch_add(1);
        if (!overflow_.insert_or_assign(id, invocation)) {
            overflow_size_.fetch_sub(1);
        }
    }

    /// @return the invocation, or null if there is none with the id
    std::shared_ptr<T> get(int64_t id)
    {
        auto& s = slot_of(id);
        if (s.id.load(std::memory_order_acquire) == id) {
            slot_lock lock(s);
            if (s.id.load(std::memory_order_relaxed) == id) {
                return s.invocation;
            }
        }
        std::shared_ptr<T> result;
        if (overflow_size_.load(std::memory_order_acquire) != 0) {
            overflow_.visit(
              id, [&result](const auto& entry) { result = entry.second; });
        }
        return result;
    }

    /// @return whether there was an invocation with the id
    bool erase(int64_t id)
    {
        auto& s = slot_of(id);
        if (s.id.load(std::memory_order_acquire) == id) {
            std::shared_ptr<T> removed;
            slot_lock lock(s);
            if (s.id.load(std::memory_order_relaxed) == id) {
                // Dropped after the lock is released
                removed = std::move(s.invocation);
                s.id.store(EMPTY, std::memory_order_release);
                return true;
            }
        }
        if (overflow_size_.load(std::memory_order_acquire) != 0 &&
            overflow_.erase(id) > 0) {
            overflow_size_.fetch_sub(1);
            return true;
        }
        return false;
    }

    /// @return the invocations registered at some moment during the call
    std::vector<std::pair<int64_t, std::shared_ptr<T>>> snapshot()
    {
        std::vector<std::pair<int64_t, std::shared_ptr<T>>> result;
        for (std::size_t i = 0; i < SLOTS; ++i) {
            auto& s = slots_[i];
            if (s.id.load(std::memory_order_acquire) == EMPTY) {
                continue;
            }
            slot_lock lock(s);
            auto id = s.id.load(std::memory_order_relaxed);
            if (id != EMPTY) {
                result.emplace_back(id, s.invocation);
            }
        }
        if (overflow_size_.load(std::memory_order_acquire) != 0) {
            overflow_.cvisit_all(
              [&result](const auto& entry) { result.push_back(entry); });
        }
        return result;
    }

private:
    static constexpr int64_t EMPTY = 0;
    static constexpr std::size_t SLOTS = 1024;
    static constexpr std::size_t CACHE_LINE = 64;

    struct slot
    {
        std::atomic<bool> locked{ false };
        /// EMPTY, or the correlation id of the invocation. Written with the
        /// lock held.
        std::atomic<int64_t> id{ EMPTY };
        std::shared_ptr<T> invocation;
        char padding[CACHE_LINE - 2 * sizeof(std::atomic<int64_t>) -
                     sizeof(std::shared_ptr<T>)];
    };

    /// The storage has one cache line to spare for this.
    static slot* first_cache_line(char* storage)
    {
        static_assert(sizeof(slot) == CACHE_LINE, "a slot is one cache line");
        auto address = reinterpret_cast<std::uintptr_t>(storage);
        auto aligned = (address + CACHE_LINE - 1) / CACHE_LINE * CACHE_LINE;
        return reinterpret_cast<slot*>(aligned);
    }

    /// Held for a short time only: at most for a lookup in the map, or while a
    /// snapshot adds the invocation
    class slot_lock
    {
    public:
        explicit slot_lock(slot& s)
          : slot_(s)
        {
            while (slot_.locked.exchange(true, std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        }

        ~slot_lock() { slot_.locked.store(false, std::memory_order_release); }

    private:
        slot& slot_;
    };

    /// An id which is in the map stays there when it is assigned again, so
    /// that it is never in two places.
    bool overflow_has(int64_t id)
    {
        return overflow_size_.load(std::memory_order_acquire) != 0 &&
               overflow_.contains(id);
    }

    slot& slot_of(int64_t id)
    {
        return slots_[static_cast<std::size_t>(id) & (SLOTS - 1)];
    }

    std::unique_ptr<char[]> storage_;
    slot* slots_;
    boost::concurrent_flat_map<int64_t, std::shared_ptr<T>> overflow_;
    /// Lets the usual call skip the map
    std::atomic<int64_t> overflow_size_{ 0 };
};

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
