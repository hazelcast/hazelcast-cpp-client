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

#include <condition_variable>
#include <mutex>

namespace hazelcast {
namespace util {

/**
 * Lets a thread that the client does not know use what the client owns, as the
 * thread of boost::when_all does, which reads values with the serialization
 * service. The client closes the guard before it is destroyed: no thread enters
 * any more, and close waits for the threads inside. Such a thread shares the
 * ownership of the guard, since it can go on when the client is gone.
 */
class lifetime_guard
{
public:
    /// @return false if the guard is closed; then the client must not be used
    bool enter()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (closed_) {
            return false;
        }
        ++inside_;
        return true;
    }

    void leave()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (--inside_ == 0) {
            empty_.notify_all();
        }
    }

    void close()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        closed_ = true;
        empty_.wait(lock, [this]() { return inside_ == 0; });
    }

private:
    std::mutex mutex_;
    std::condition_variable empty_;
    int inside_ = 0;
    bool closed_ = false;
};

} // namespace util
} // namespace hazelcast
