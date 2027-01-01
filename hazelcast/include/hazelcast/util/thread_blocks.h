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

#include <cstddef>
#include <type_traits>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {

/**
 * Memory for objects which one thread allocates for a call and another thread
 * often frees, such as the invocation and its result when a continuation runs
 * on the user executor. The thread which frees a block of another thread hands
 * it back to that thread, which uses it for a later call. So the freeing thread
 * does not go into the memory arena of the allocating thread, where it would
 * hold up the allocations of that thread.
 *
 * A block which its own thread frees waits for the next allocation of that
 * thread. A thread keeps up to MAX_KEPT blocks for itself, and other threads
 * hand MAX_RETURNED blocks back to it before it takes them, or a few more if
 * several do so at the same moment. The blocks beyond that are freed as
 * without this class, and so are all blocks of more than MAX_SIZE bytes. At
 * its limit a thread frees a block of the size of which it keeps most, so
 * blocks of a size which it no longer uses make room for the others. So a
 * thread holds 128 free blocks at most, which are 131 KB if all have the
 * largest size and 74 KB if they are the invocations and results of map
 * calls; a thread which waits for each of its calls holds the two of one
 * call, 1.2 KB.
 *
 * A thread which ends frees the blocks it holds, and nothing is handed back to
 * it afterwards. A block in use stays valid after the thread which allocated
 * it has ended. What remains of the thread are the heads of its lists, 330
 * bytes: they are never freed, and a thread which begins later takes them.
 *
 * With the address sanitizer the bytes of a free block may not be used, nor
 * those which a block has beyond the size that was asked for: a use after
 * free and an overrun are reported as for memory of the allocator.
 */
class HAZELCAST_API thread_blocks
{
public:
    /// The largest size which is kept: a block of 1,024 bytes with its header
    static constexpr std::size_t MAX_SIZE = 1008;
    static constexpr std::size_t MAX_KEPT = 64;
    static constexpr std::size_t MAX_RETURNED = 64;

    /// @return memory for size bytes, aligned for every type without an
    /// extended alignment
    static void* allocate(std::size_t size);

    /// @param block of allocate; any thread may free it
    static void release(void* block) noexcept;

    /// The number of blocks which the calling thread has for its allocations,
    /// without those which other threads handed back since it last looked
    static std::size_t kept_by_this_thread() noexcept;

    /// The number of blocks which other threads handed back to the calling
    /// thread and which it did not take yet
    static std::size_t returned_to_this_thread() noexcept;

    /// The largest number of threads which had blocks at the same time
    static std::size_t most_threads() noexcept;
};

/// Whether a block is aligned for the type. It is not for a type with an
/// extended alignment, and where std::max_align_t has 8 bytes, not for a type
/// which holds a 128 bit integer.
template<typename T>
struct fits_thread_block
  : std::integral_constant<bool, alignof(T) <= alignof(std::max_align_t)>
{};

/// Allocates every object in a block of thread_blocks
template<typename T>
struct thread_block_allocator
{
    using value_type = T;

    thread_block_allocator() = default;

    template<typename U>
    thread_block_allocator(const thread_block_allocator<U>&) noexcept
    {
    }

    T* allocate(std::size_t count)
    {
        static_assert(fits_thread_block<T>::value,
                      "a block is not aligned for the type: use another "
                      "allocator for it");
        return static_cast<T*>(thread_blocks::allocate(count * sizeof(T)));
    }

    void deallocate(T* block, std::size_t) noexcept
    {
        thread_blocks::release(block);
    }
};

template<typename T, typename U>
bool
operator==(const thread_block_allocator<T>&,
           const thread_block_allocator<U>&) noexcept
{
    return true;
}

template<typename T, typename U>
bool
operator!=(const thread_block_allocator<T>&,
           const thread_block_allocator<U>&) noexcept
{
    return false;
}

} // namespace util
} // namespace hazelcast
