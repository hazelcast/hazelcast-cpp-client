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
#include <thread>

namespace hazelcast {
namespace util {

/**
 * Lets a thread use an object that may be destroyed meanwhile, e.g. a future of
 * the user reading a value with the serialization service of a client that the
 * user destroys. The owner closes the guard before destroying the object: no
 * thread enters any more, and close waits for the threads inside.
 */
class lifetime_guard
{
public:
    /// @return false if the guard is closed; then the object must not be used
    bool enter()
    {
        inside_.fetch_add(1);
        if (closed_.load()) {
            leave();
            return false;
        }
        return true;
    }

    void leave() { inside_.fetch_sub(1); }

    /// @return whether the object is about to be destroyed or already is
    bool is_closed() const { return closed_.load(std::memory_order_acquire); }

    void close()
    {
        closed_.store(true);
        while (inside_.load() != 0) {
            std::this_thread::yield();
        }
    }

private:
    std::atomic<int> inside_{ 0 };
    std::atomic<bool> closed_{ false };
};

} // namespace util
} // namespace hazelcast
