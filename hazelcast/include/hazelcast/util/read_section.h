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
#include <mutex>
#include <utility>
#include <vector>

#include "hazelcast/util/export.h"

namespace hazelcast {
namespace util {

/**
 * As long as a thread has a read section, no object is freed which other
 * threads take out of a lock-free structure and hand to removed_objects. So the
 * thread may follow the pointers of the structure without a lock and without
 * counting references.
 *
 * Costs one atomic write to a cache line of the thread. A section must be
 * short, since removed objects of every structure wait for its end. Sections
 * may be nested. One must end on the thread where it began.
 */
class HAZELCAST_API read_section
{
public:
    read_section();
    ~read_section();

    read_section(const read_section&) = delete;
    read_section& operator=(const read_section&) = delete;

    /// What other threads see of a thread which reads
    struct reader;

private:
    reader& reader_;
};

/**
 * The objects which were taken out of a lock-free structure and which a thread
 * in a read section may still use. Each is freed by a later call of add, once
 * every section has ended which was open when the object was removed. A call
 * looks at the sections of all threads, which is expensive if other cores have
 * just written to them, so with many threads only every nth call does that.
 * A call that finds another one at work leaves its object to that one, or to
 * the next, and does not wait.
 * Without another removal the last objects stay until the structure is
 * destroyed.
 *
 * The structure has to load and store its pointers with
 * std::memory_order_seq_cst: a reader then either sees that an object is gone,
 * or is seen reading.
 */
class HAZELCAST_API removed_objects
{
public:
    /// Base of what a structure hands over
    class object
    {
    public:
        virtual ~object() = default;

    private:
        friend class removed_objects;
        object* next_removed_{ nullptr };
    };

    removed_objects() = default;

    /// No thread may use the structure any more
    ~removed_objects();

    removed_objects(const removed_objects&) = delete;
    removed_objects& operator=(const removed_objects&) = delete;

    /**
     * @param removed can no longer be reached by a section which begins now
     * @param has_many_objects whether it owns others, as a table does: then
     * this call looks at the sections and frees all that it may
     */
    void add(std::unique_ptr<object> removed, bool has_many_objects = false);

private:
    /// A call of add looks at this many readers on average
    static constexpr std::size_t READERS_PER_REMOVAL = 4;

    /**
     * A call of add frees this many objects for each one that it takes. If one
     * call freed all that the other threads have removed, these would remove
     * even more until it is done. And a call within a section keeps everything
     * else from being freed for as long as it takes.
     */
    static constexpr int FREED_PER_REMOVAL = 8;

    /// Moves what no section can use any more to unused_
    void find_unused();

    /// @return false if there was no memory to note them
    bool find_open_sections();

    static void move_all(object*& from, object*& to);

    static void free_all(object* first);

    /// What add was given and no call has taken yet. Not guarded by the mutex,
    /// which guards all that follows.
    std::atomic<object*> handed_over_{ nullptr };
    std::mutex mutex_;
    /// Removed after the sections below were looked up
    object* added_{ nullptr };
    /// Freed when none of the sections below is open any more
    object* waiting_{ nullptr };
    /// To be freed by the next calls of add
    object* unused_{ nullptr };
    /// A reader and what its state was
    std::vector<std::pair<const read_section::reader*, std::uint64_t>>
      sections_;
    /// The readers which the last search for open sections has seen
    std::size_t readers_{ 0 };
    /// The calls of add since the sections were looked at
    std::size_t unchecked_{ 0 };
};

} // namespace util
} // namespace hazelcast
