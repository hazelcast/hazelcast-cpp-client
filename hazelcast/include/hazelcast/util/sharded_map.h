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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "hazelcast/util/read_section.h"

namespace hazelcast {
namespace util {

/// How a sharded_map keeps a key: as it is
template<typename K>
class plain_key
{
public:
    explicit plain_key(const K& key)
      : key_(key)
    {
    }

    const K& get() const { return key_; }

    bool equals(const K& key) const { return std::equal_to<K>()(key_, key); }

private:
    K key_;
};

/**
 * A map which many threads read at the same time. A read takes no lock and
 * writes to nothing that the threads share, so the threads do not take cache
 * lines from each other. Writers take the mutex of one of the shards over which
 * the entries are spread by the hash of the key. What they remove is freed
 * when no thread reads it any more, see removed_objects.
 *
 * An operation on one key is atomic. The ones on the whole map go from shard to
 * shard, so they may miss a change which another thread makes meanwhile.
 *
 * @tparam StoredKey what an entry keeps of its key: made of the key, copied
 * when a shard grows, returns the key with get(), and tells whether it equals()
 * what a lookup is for: another key, or whatever else the caller of find has
 * @tparam SHARD_BITS the shards are 2 to the power of this, and each takes 120
 * bytes also when it is empty. They spread the writers; 0 is enough for a map
 * that hardly ever changes.
 */
template<typename K,
         typename V,
         typename Hash = std::hash<K>,
         typename StoredKey = plain_key<K>,
         std::size_t SHARD_BITS = 7>
class sharded_map
{
public:
    using entry_type = std::pair<K, std::shared_ptr<V>>;

    sharded_map() = default;

    virtual ~sharded_map()
    {
        for (auto& shard : shards_) {
            delete shard.entries.load(std::memory_order_relaxed);
        }
    }

    sharded_map(const sharded_map&) = delete;
    sharded_map& operator=(const sharded_map&) = delete;

    bool contains_key(const K& key) const
    {
        read_section section;
        return find(key) != nullptr;
    }

    /// @return null if there is no such key
    std::shared_ptr<V> get(const K& key) const
    {
        read_section section;
        auto* found = find(key);
        return found ? *found : nullptr;
    }

    /**
     * The caller must have a read_section: the result may be used until that
     * ends, even if the entry is removed meanwhile.
     *
     * @return null if there is no such key
     */
    const std::shared_ptr<V>* find(const K& key) const
    {
        return find(key, Hash()(key));
    }

    /// @param hash what Hash returns for the key which equals key
    template<typename Lookup>
    const std::shared_ptr<V>* find(const Lookup& key, std::size_t hash) const
    {
        auto mixed = mix(hash);
        auto* entries = shard_of(mixed).entries.load(std::memory_order_seq_cst);
        if (!entries) {
            return nullptr;
        }
        for (auto* each =
               entries->bucket_of(mixed).load(std::memory_order_seq_cst);
             each;
             each = each->next.load(std::memory_order_seq_cst)) {
            if (each->mixed_hash == mixed && each->key.equals(key)) {
                return &each->value;
            }
        }
        return nullptr;
    }

    /// @return the previous value, null if there was none
    std::shared_ptr<V> put(const K& key, std::shared_ptr<V> value)
    {
        auto mixed = mix(Hash()(key));
        std::unique_ptr<node> added(new node(mixed, key, std::move(value)));
        std::unique_ptr<removed_objects::object> outgrown;
        std::unique_ptr<node> replaced;
        std::shared_ptr<V> previous;
        auto& shard = shard_of(mixed);
        {
            std::lock_guard<std::mutex> guard(shard.mutex);
            auto* entries = make_room(shard, outgrown);
            auto* link = link_to(*entries, key, mixed);
            replaced.reset(link->load(std::memory_order_relaxed));
            if (replaced) {
                previous = replaced->value;
                added->next.store(
                  replaced->next.load(std::memory_order_relaxed),
                  std::memory_order_relaxed);
            } else {
                ++shard.size;
                size_.fetch_add(1, std::memory_order_relaxed);
            }
            link->store(added.release(), std::memory_order_seq_cst);
        }
        free_later(std::move(outgrown), true);
        free_later(std::move(replaced));
        return previous;
    }

    /**
     * @param frees_now whether the call looks at all threads which read, so
     * that the entry is freed by this call unless one of them reads at this
     * moment. For a value which holds much.
     * @return the removed value, null if there was none
     */
    std::shared_ptr<V> remove(const K& key, bool frees_now = false)
    {
        auto mixed = mix(Hash()(key));
        auto& shard = shard_of(mixed);
        std::unique_ptr<node> removed;
        {
            std::lock_guard<std::mutex> guard(shard.mutex);
            auto* entries = shard.entries.load(std::memory_order_relaxed);
            if (!entries) {
                return nullptr;
            }
            auto* link = link_to(*entries, key, mixed);
            removed.reset(link->load(std::memory_order_relaxed));
            if (!removed) {
                return nullptr;
            }
            link->store(removed->next.load(std::memory_order_relaxed),
                        std::memory_order_seq_cst);
            --shard.size;
            size_.fetch_sub(1, std::memory_order_relaxed);
        }
        auto value = removed->value;
        free_later(std::move(removed), frees_now);
        return value;
    }

    std::vector<entry_type> entry_set() const
    {
        std::vector<entry_type> result;
        result.reserve(size());
        add_entries(result, [](const std::shared_ptr<V>&) { return true; });
        return result;
    }

    /**
     * The entries with a value that the caller looks for. The others are not
     * copied, so their reference counts are not written to and no key is made
     * for them.
     *
     * @param is_wanted called with the value of each entry while the mutex of
     * its shard is held
     */
    template<typename Predicate>
    std::vector<entry_type> entries_with(Predicate is_wanted) const
    {
        std::vector<entry_type> result;
        add_entries(result, is_wanted);
        return result;
    }

    void clear()
    {
        for (auto& shard : shards_) {
            std::unique_ptr<table> removed;
            {
                std::lock_guard<std::mutex> guard(shard.mutex);
                removed.reset(
                  shard.entries.exchange(nullptr, std::memory_order_seq_cst));
                size_.fetch_sub(shard.size, std::memory_order_relaxed);
                shard.size = 0;
            }
            free_later(std::move(removed), true);
        }
    }

    std::size_t size() const { return size_.load(std::memory_order_relaxed); }

    /**
     * Goes over the entries like a read, without a lock. The caller must have
     * a read_section: what the visitor is given may be used until that ends.
     *
     * @param place where to begin, any number
     * @param visitor called with the stored key and the value of an entry, the
     * value as a const reference to a shared pointer; returns whether to go on
     */
    template<typename Visitor>
    void visit_from(std::uint64_t place, Visitor visitor) const
    {
        for (std::size_t i = 0; i < SHARDS; ++i) {
            auto* entries =
              shard_of(place + i).entries.load(std::memory_order_seq_cst);
            for (std::size_t j = 0; entries && j <= entries->mask; ++j) {
                auto& bucket = entries->bucket_of(place + (j << SHARD_BITS));
                for (auto* each = bucket.load(std::memory_order_seq_cst); each;
                     each = each->next.load(std::memory_order_seq_cst)) {
                    if (!visitor(each->key, each->value)) {
                        return;
                    }
                }
            }
        }
    }

private:
    static constexpr std::size_t SHARDS = 1 << SHARD_BITS;

    /// An entry. All but next stays as it is.
    struct node final : public removed_objects::object
    {
        node(std::uint64_t mixed, const K& k, std::shared_ptr<V> v)
          : mixed_hash(mixed)
          , key(k)
          , value(std::move(v))
        {
        }

        /// For another table
        node(const node& rhs)
          : removed_objects::object()
          , mixed_hash(rhs.mixed_hash)
          , key(rhs.key)
          , value(rhs.value)
        {
        }

        std::atomic<node*> next{ nullptr };
        const std::uint64_t mixed_hash;
        const StoredKey key;
        const std::shared_ptr<V> value;
    };

    /// The entries of a shard; owns the nodes
    struct table final : public removed_objects::object
    {
        /// @param bucket_count a power of two
        explicit table(std::size_t bucket_count)
          : mask(bucket_count - 1)
          , buckets(new std::atomic<node*>[bucket_count])
        {
            for (std::size_t i = 0; i < bucket_count; ++i) {
                buckets[i].store(nullptr, std::memory_order_relaxed);
            }
        }

        ~table() override
        {
            for (std::size_t i = 0; i <= mask; ++i) {
                auto* each = buckets[i].load(std::memory_order_relaxed);
                while (each) {
                    std::unique_ptr<node> owned(each);
                    each = each->next.load(std::memory_order_relaxed);
                }
            }
        }

        std::atomic<node*>& bucket_of(std::uint64_t mixed) const
        {
            return buckets[static_cast<std::size_t>(mixed >> SHARD_BITS) &
                           mask];
        }

        const std::size_t mask;
        const std::unique_ptr<std::atomic<node*>[]> buckets;
    };

    struct shard_type
    {
        /// Null if there never was an entry, or after a clear
        std::atomic<table*> entries{ nullptr };
        mutable std::mutex mutex;
        std::size_t size{ 0 };
        /// Two shards share no cache line, except at their edges
        char padding[64];
    };

    /// The hash of a number may be the number itself: spreads it over the bits
    static std::uint64_t mix(std::size_t hash)
    {
        auto product =
          static_cast<std::uint64_t>(hash) * UINT64_C(0x9E3779B97F4A7C15);
        return product ^ (product >> 32);
    }

    shard_type& shard_of(std::uint64_t mixed)
    {
        return shards_[static_cast<std::size_t>(mixed % SHARDS)];
    }

    const shard_type& shard_of(std::uint64_t mixed) const
    {
        return shards_[static_cast<std::size_t>(mixed % SHARDS)];
    }

    /// The functions below are called with the mutex of the shard

    /// @return the pointer to the node of the key, or the one where it would be
    static std::atomic<node*>* link_to(const table& entries,
                                       const K& key,
                                       std::uint64_t mixed)
    {
        auto* link = &entries.bucket_of(mixed);
        for (auto* each = link->load(std::memory_order_relaxed);
             each && !(each->mixed_hash == mixed && each->key.equals(key));
             each = link->load(std::memory_order_relaxed)) {
            link = &each->next;
        }
        return link;
    }

    /// @param removed set to the table which became too small
    static table* make_room(shard_type& shard,
                            std::unique_ptr<removed_objects::object>& removed)
    {
        auto* entries = shard.entries.load(std::memory_order_relaxed);
        if (entries && 2 * shard.size <= entries->mask) {
            return entries;
        }
        std::unique_ptr<table> larger(
          new table(entries ? 2 * (entries->mask + 1) : 8));
        // Copies, since a thread may be on its way through the old nodes
        for_each_node(shard, [&](const node& each) {
            auto& bucket = larger->bucket_of(each.mixed_hash);
            std::unique_ptr<node> copy(new node(each));
            copy->next.store(bucket.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
            bucket.store(copy.release(), std::memory_order_relaxed);
            return true;
        });
        removed.reset(entries);
        entries = larger.release();
        shard.entries.store(entries, std::memory_order_seq_cst);
        return entries;
    }

    /// @param f returns whether to go on
    template<typename F>
    static void for_each_node(const shard_type& shard, F f)
    {
        auto* entries = shard.entries.load(std::memory_order_relaxed);
        for (std::size_t i = 0; entries && i <= entries->mask; ++i) {
            for (auto* each =
                   entries->buckets[i].load(std::memory_order_relaxed);
                 each;
                 each = each->next.load(std::memory_order_relaxed)) {
                if (!f(*each)) {
                    return;
                }
            }
        }
    }

    template<typename Predicate>
    void add_entries(std::vector<entry_type>& to, Predicate is_wanted) const
    {
        for (auto& shard : shards_) {
            std::lock_guard<std::mutex> guard(shard.mutex);
            for_each_node(shard, [&](const node& each) {
                if (is_wanted(each.value)) {
                    to.emplace_back(each.key.get(), each.value);
                }
                return true;
            });
        }
    }

    void free_later(std::unique_ptr<removed_objects::object> removed,
                    bool has_many_objects = false)
    {
        if (removed) {
            removed_.add(std::move(removed), has_many_objects);
        }
    }

    std::array<shard_type, SHARDS> shards_;
    std::atomic<std::size_t> size_{ 0 };
    removed_objects removed_;
};

} // namespace util
} // namespace hazelcast
