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
#include <cmath>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <ostream>
#include <string>
#include <future>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <boost/thread/barrier.hpp>
#include <boost/thread/latch.hpp>

#include <gtest/gtest.h>

#ifdef HZ_BUILD_WITH_SSL
#include <openssl/crypto.h>
#endif

#include <hazelcast/client/client_config.h>
#include <hazelcast/client/client_properties.h>
#include <hazelcast/client/connection/ClientConnectionManagerImpl.h>
#include <hazelcast/client/connection/Connection.h>
#include <hazelcast/client/connection/AddressProvider.h>
#include <hazelcast/client/connection/write_group.h>
#include <hazelcast/client/spi/impl/discovery/remote_address_provider.h>
#include <hazelcast/client/entry_event.h>
#include <hazelcast/client/exception/protocol_exceptions.h>
#include <hazelcast/client/hazelcast_client.h>
#include <hazelcast/client/imap.h>
#include <hazelcast/client/impl/Partition.h>
#include <hazelcast/client/initial_membership_event.h>
#include <hazelcast/client/internal/nearcache/impl/store/NearCacheObjectRecordStore.h>
#include <hazelcast/client/iset.h>
#include <hazelcast/client/item_listener.h>
#include <hazelcast/client/itopic.h>
#include <hazelcast/client/multi_map.h>
#include <hazelcast/client/pipelining.h>
#include <hazelcast/client/protocol/ClientMessage.h>
#include <hazelcast/client/spi/impl/ClientResponseHandler.h>
#include <hazelcast/client/reliable_topic.h>
#include <hazelcast/client/serialization_config.h>
#include <hazelcast/client/serialization/serialization.h>
#include <hazelcast/client/spi/ClientContext.h>
#include <hazelcast/client/spi/impl/ClientExecutionServiceImpl.h>
#include <hazelcast/client/spi/impl/ClientInvocation.h>
#include <hazelcast/client/spi/impl/ClientInvocationServiceImpl.h>
#include <hazelcast/client/spi/impl/sequence/CallIdSequence.h>
#include <hazelcast/client/topic/reliable_listener.h>
#include <hazelcast/logger.h>
#include <hazelcast/util/AddressHelper.h>
#include <hazelcast/util/finally.h>
#include <hazelcast/util/MurmurHash3.h>
#include <hazelcast/util/read_section.h>
#include <hazelcast/util/thread_blocks.h>
#include <hazelcast/util/Util.h>

#include "ClientTest.h"
#include "HazelcastServer.h"
#include "HazelcastServerFactory.h"
#include "TestHelperFunctions.h"
#include "serialization/Serializables.h"
#include "CountDownLatchWaiter.h"
#include "remote_controller_client.h"
#include "hazelcast/client/protocol/codec/builtin/sql_page_codec.h"
#include "hazelcast/client/spi/impl/ClientInvocationServiceImpl.h"
#include "hazelcast/client/spi/impl/sequence/CallIdSequence.h"

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(push)
#pragma warning(disable : 4996) // for unsafe getenv
#endif

namespace hazelcast {
namespace client {
namespace test {
class BasicClientNearCacheTest
  : public ClientTest
  , public ::testing::WithParamInterface<config::in_memory_format>
{
public:
    static void SetUpTestSuite()
    {
        instance = new HazelcastServer(default_server_factory());
        instance2 = new HazelcastServer(default_server_factory());
    }

    static void TearDownTestSuite()
    {
        delete instance2;
        delete instance;
        instance2 = nullptr;
        instance = nullptr;
    }

    void SetUp() override
    {
        near_cache_config_ = NearCacheTestUtils::create_near_cache_config(
          GetParam(), get_test_name());
    }

    void TearDown() override
    {
        if (near_cached_map_) {
            near_cached_map_->destroy().get();
        }
        if (no_near_cache_map_) {
            no_near_cache_map_->destroy().get();
        }
        if (client_) {
            client_->shutdown().get();
        }
        if (near_cached_client_) {
            near_cached_client_->shutdown().get();
        }
    }

protected:
    /**
     * Provides utility methods for unified Near Cache tests.
     */
    class NearCacheTestUtils : public ClientTest
    {
    public:
        /**
         * Creates a {@link NearCacheConfig} with a given {@link
         * InMemoryFormat}.
         *
         * @param inMemoryFormat the {@link InMemoryFormat} to set
         * @return the {@link NearCacheConfig}
         */
        static config::near_cache_config create_near_cache_config(
          config::in_memory_format in_memory_format,
          const std::string& map_name)
        {
            config::near_cache_config nearCacheConfig;
            nearCacheConfig.set_name(map_name)
              .set_in_memory_format(in_memory_format)
              .set_invalidate_on_change(true);

            return nearCacheConfig;
        }

        /**
         * Configures the {@link EvictionConfig} of the given {@link
         * NearCacheConfig}.
         *
         * @param nearCacheConfig the {@link NearCacheConfig} to configure
         * @param evictionPolicy  the {@link EvictionPolicy} to set
         * @param maxSizePolicy   the {@link MaxSizePolicy} to set
         * @param maxSize         the max size to set
         */
        static void set_eviction_config(
          config::near_cache_config& near_cache_config,
          config::eviction_policy eviction_policy,
          typename config::eviction_config::max_size_policy max_size_policy,
          int max_size)
        {
            near_cache_config.get_eviction_config()
              .set_eviction_policy(eviction_policy)
              .set_maximum_size_policy(max_size_policy)
              .set_size(max_size);
        }

        /**
         * Asserts the {@link NearCacheStats} for expected values.
         *
         * @param stats                   stats of the near cache
         * @param expectedOwnedEntryCount the expected owned entry count
         * @param expectedHits            the expected Near Cache hits
         * @param expectedMisses          the expected Near Cache misses
         */
        static void assert_near_cache_stats(monitor::near_cache_stats& stats,
                                            int64_t expected_owned_entry_count,
                                            int64_t expected_hits,
                                            int64_t expected_misses)
        {
            assert_near_cache_stats(stats,
                                    expected_owned_entry_count,
                                    expected_hits,
                                    expected_misses,
                                    0,
                                    0);
        }

        /**
         * Asserts the {@link NearCacheStats} for expected values.
         *
         * @param stats                   stats of the near cache
         * @param expectedOwnedEntryCount the expected owned entry count
         * @param expectedHits            the expected Near Cache hits
         * @param expectedMisses          the expected Near Cache misses
         * @param expectedEvictions       the expected Near Cache evictions
         * @param expectedExpirations     the expected Near Cache expirations
         */
        static void assert_near_cache_stats(monitor::near_cache_stats& stats,
                                            int64_t expected_owned_entry_count,
                                            int64_t expected_hits,
                                            int64_t expected_misses,
                                            int64_t expected_evictions,
                                            int64_t expected_expirations)
        {
            assert_equals_format(
              "Near Cache entry count should be %ld, but was %ld ",
              expected_owned_entry_count,
              stats.get_owned_entry_count(),
              stats);
            assert_equals_format("Near Cache hits should be %ld, but were %ld ",
                                 expected_hits,
                                 stats.get_hits(),
                                 stats);
            assert_equals_format(
              "Near Cache misses should be %ld, but were %ld ",
              expected_misses,
              stats.get_misses(),
              stats);
            assert_equals_format(
              "Near Cache evictions should be %ld, but were %ld ",
              expected_evictions,
              stats.get_evictions(),
              stats);
            assert_equals_format(
              "Near Cache expirations should be %ld, but were %ld ",
              expected_expirations,
              stats.get_expirations(),
              stats);
        }

        static void assert_equals_format(const char* message_format,
                                         int64_t expected,
                                         int64_t actual,
                                         monitor::near_cache_stats& stats)
        {
            char buf[300];
            hazelcast::util::hz_snprintf(
              buf, 300, message_format, expected, actual);
            ASSERT_EQ(expected, actual)
              << buf << "(" << stats.to_string() << ")";
        }

        NearCacheTestUtils() = delete;

        NearCacheTestUtils(const NearCacheTestUtils&) = delete;
    };

    /**
     * The default count to be inserted into the Near Caches.
     */
    static const int DEFAULT_RECORD_COUNT;

    void create_context()
    {
        create_no_near_cache_context();
        create_near_cache_context();
    }

    void create_no_near_cache_context()
    {
        if (client_) {
            client_->shutdown().get();
        }
        client_ = std::unique_ptr<hazelcast_client>(
          new hazelcast_client{ new_client(get_config()).get() });
        no_near_cache_map_ = client_->get_map(get_test_name()).get();
    }

    void create_near_cache_context()
    {
        near_cached_client_config_ = get_config();
        near_cached_client_config_.add_near_cache_config(near_cache_config_);
        if (near_cached_client_) {
            near_cached_client_->shutdown().get();
        }

        near_cached_client_ =
          std::unique_ptr<hazelcast_client>(new hazelcast_client{
            new_client(std::move(near_cached_client_config_)).get() });
        near_cached_map_ = near_cached_client_->get_map(get_test_name()).get();
        spi::ClientContext clientContext(*near_cached_client_);
        near_cache_manager_ = &clientContext.get_near_cache_manager();
        near_cache_ =
          near_cache_manager_->get_near_cache<serialization::pimpl::data,
                                              serialization::pimpl::data,
                                              serialization::pimpl::data>(
            get_test_name());
        this->stats_ =
          near_cache_ ? near_cache_->get_near_cache_stats() : nullptr;
    }

    void test_contains_key(bool use_near_cached_map_for_removal)
    {
        create_no_near_cache_context();

        // populate map
        no_near_cache_map_->put<int, std::string>(1, "value1").get();
        no_near_cache_map_->put<int, std::string>(2, "value2").get();
        no_near_cache_map_->put<int, std::string>(3, "value3").get();

        create_near_cache_context();

        // populate Near Cache
        near_cached_map_->get<int, std::string>(1).get();
        near_cached_map_->get<int, std::string>(2).get();
        near_cached_map_->get<int, std::string>(3).get();

        ASSERT_TRUE(near_cached_map_->contains_key(1).get());
        ASSERT_TRUE(near_cached_map_->contains_key(2).get());
        ASSERT_TRUE(near_cached_map_->contains_key(3).get());
        ASSERT_FALSE(near_cached_map_->contains_key(5).get());

        // remove a key which is in the Near Cache
        auto adapter = use_near_cached_map_for_removal ? near_cached_map_
                                                       : no_near_cache_map_;
        adapter->remove<int, std::string>(1).get();

        WAIT_TRUE_EVENTUALLY(check_contain_keys());
        ASSERT_FALSE(near_cached_map_->contains_key(1).get());
        ASSERT_TRUE(near_cached_map_->contains_key(2).get());
        ASSERT_TRUE(near_cached_map_->contains_key(3).get());
        ASSERT_FALSE(near_cached_map_->contains_key(5).get());
    }

    bool check_contain_keys()
    {
        return !near_cached_map_->contains_key(1).get() &&
               near_cached_map_->contains_key(2).get() &&
               near_cached_map_->contains_key(3).get() &&
               !near_cached_map_->contains_key(5).get();
    }

    void assert_near_cache_invalidation_requests(
      monitor::near_cache_stats& stat,
      int64_t invalidation_requests)
    {
        if (near_cache_config_.is_invalidate_on_change() &&
            invalidation_requests > 0) {
            monitor::impl::NearCacheStatsImpl& nearCacheStatsImpl =
              (monitor::impl::NearCacheStatsImpl&)stat;
            ASSERT_EQ_EVENTUALLY(
              invalidation_requests,
              nearCacheStatsImpl.get_invalidation_requests());
            nearCacheStatsImpl.reset_invalidation_events();
        }
    }

    void populate_map()
    {
        char buf[30];
        for (int i = 0; i < DEFAULT_RECORD_COUNT; i++) {
            hazelcast::util::hz_snprintf(buf, 30, "value-%d", i);
            no_near_cache_map_->put<int, std::string>(i, buf).get();
        }

        assert_near_cache_invalidation_requests(*stats_, DEFAULT_RECORD_COUNT);
    }

    void populate_near_cache()
    {
        char buf[30];
        for (int i = 0; i < DEFAULT_RECORD_COUNT; i++) {
            auto value = near_cached_map_->get<int, std::string>(i).get();
            ASSERT_TRUE(value.has_value());
            hazelcast::util::hz_snprintf(buf, 30, "value-%d", i);
            ASSERT_EQ(buf, value.value());
        }
    }

    std::shared_ptr<serialization::pimpl::data> get_near_cache_key(int key)
    {
        spi::ClientContext clientContext(*client_);
        return clientContext.get_serialization_service().to_shared_data<int>(
          &key);
    }

    int64_t get_expected_misses_with_local_update_policy()
    {
        if (near_cache_config_.get_local_update_policy() ==
            config::near_cache_config::CACHE) {
            // we expect the first and second get() to be hits, since the value
            // should be already be cached
            return stats_->get_misses();
        }
        // we expect the first get() to be a miss, due to the replaced /
        // invalidated value
        return stats_->get_misses() + 1;
    }

    int64_t get_expected_hits_with_local_update_policy()
    {
        if (near_cache_config_.get_local_update_policy() ==
            config::near_cache_config::CACHE) {
            // we expect the first and second get() to be hits, since the value
            // should be already be cached
            return stats_->get_hits() + 2;
        }
        // we expect the second get() to be a hit, since it should be served
        // from the Near Cache
        return stats_->get_hits() + 1;
    }

    bool check_misses_and_hits(int64_t& expected_misses,
                               int64_t& expected_hits,
                               boost::optional<std::string>& value)
    {
        expected_misses = get_expected_misses_with_local_update_policy();
        expected_hits = get_expected_hits_with_local_update_policy();

        value = near_cached_map_->get<int, std::string>(1).get();
        if (!value.has_value() || value.value() != "newValue") {
            return false;
        }
        value = near_cached_map_->get<int, std::string>(1).get();
        if (!value.has_value() || value.value() != "newValue") {
            return false;
        }

        return expected_hits == stats_->get_hits() &&
               expected_misses == stats_->get_misses();
    }

    void when_put_all_is_used_then_near_cache_should_be_invalidated(
      bool use_near_cache_adapter)
    {
        create_no_near_cache_context();

        create_near_cache_context();

        populate_map();

        populate_near_cache();

        std::unordered_map<int, std::string> invalidationMap;
        char buf[30];
        for (int i = 0; i < DEFAULT_RECORD_COUNT; i++) {
            hazelcast::util::hz_snprintf(buf, 30, "value-%d", i);
            invalidationMap[i] = buf;
        }

        // this should invalidate the Near Cache
        auto adapter =
          use_near_cache_adapter ? near_cached_map_ : no_near_cache_map_;
        adapter->put_all<int, std::string>(invalidationMap).get();

        WAIT_EQ_EVENTUALLY(0, near_cache_->size());
        ASSERT_EQ(0, near_cache_->size())
          << "Invalidation is not working on putAll()";
    }

    client_config client_config_;
    client_config near_cached_client_config_;
    config::near_cache_config near_cache_config_;
    std::unique_ptr<hazelcast_client> client_;
    std::unique_ptr<hazelcast_client> near_cached_client_;
    std::shared_ptr<imap> no_near_cache_map_;
    std::shared_ptr<imap> near_cached_map_;
    hazelcast::client::internal::nearcache::NearCacheManager*
      near_cache_manager_;
    std::shared_ptr<hazelcast::client::internal::nearcache::NearCache<
      serialization::pimpl::data,
      serialization::pimpl::data>>
      near_cache_;
    std::shared_ptr<monitor::near_cache_stats> stats_;
    static HazelcastServer* instance;
    static HazelcastServer* instance2;
};

const int BasicClientNearCacheTest::DEFAULT_RECORD_COUNT = 1000;
HazelcastServer* BasicClientNearCacheTest::instance = nullptr;
HazelcastServer* BasicClientNearCacheTest::instance2 = nullptr;

/**
 * Checks that the Near Cache keys are correctly checked when {@link
 * DataStructureAdapter#contains_key(Object)} is used.
 *
 * This variant uses the {@link NearCacheTestContext#nearCacheAdapter}, so there
 * is no Near Cache invalidation necessary.
 */
TEST_P(BasicClientNearCacheTest, testContainsKey_withUpdateOnNearCacheAdapter)
{
    test_contains_key(true);
}

/**
 * Checks that the memory costs are calculated correctly.
 *
 * This variant uses the noNearCacheMap(client with no near cache), so we need
 * to configure Near Cache invalidation.
 */
TEST_P(BasicClientNearCacheTest, testContainsKey_withUpdateOnDataAdapter)
{
    near_cache_config_.set_invalidate_on_change(true);
    test_contains_key(false);
}

/**
 * Checks that the Near Cache never returns its internal {@link
 * NearCache#NULL_OBJECT} to the public API.
 */
TEST_P(BasicClientNearCacheTest,
       whenEmptyMap_thenPopulatedNearCacheShouldReturnNull_neverNULLOBJECT)
{
    create_context();

    for (int i = 0; i < DEFAULT_RECORD_COUNT; i++) {
        // populate Near Cache
        ASSERT_FALSE(
          (near_cached_map_->get<int, std::string>(i).get().has_value()))
          << "Expected null from original data structure for key " << i;
        // fetch value from Near Cache
        ASSERT_FALSE(
          (near_cached_map_->get<int, std::string>(i).get().has_value()))
          << "Expected null from Near cached data structure for key " << i;

        // fetch internal value directly from Near Cache
        std::shared_ptr<serialization::pimpl::data> key = get_near_cache_key(i);
        auto value = near_cache_->get(key);
        if (value) {
            // the internal value should either be `null` or `NULL_OBJECT`
            ASSERT_EQ(near_cache_->NULL_OBJECT, near_cache_->get(key))
              << "Expected NULL_OBJECT in Near Cache for key " << i;
        }
    }
}

/**
 * Checks that the Near Cache updates value for keys which are already in the
 * Near Cache, even if the Near Cache is full an the eviction is disabled (via
 * {@link com.hazelcast.config.EvictionPolicy#NONE}.
 *
 * This variant uses the {@link NearCacheTestContext#nearCacheAdapter}, so there
 * is no Near Cache invalidation necessary.
 */
TEST_P(
  BasicClientNearCacheTest,
  whenCacheIsFull_thenPutOnSameKeyShouldUpdateValue_withUpdateOnNearCacheAdapter)
{
    int size = DEFAULT_RECORD_COUNT / 2;
    NearCacheTestUtils::set_eviction_config(
      near_cache_config_,
      config::NONE,
      config::eviction_config::ENTRY_COUNT,
      size);
    create_no_near_cache_context();

    create_near_cache_context();

    populate_map();

    populate_near_cache();

    ASSERT_EQ(size, near_cache_->size());
    auto value = near_cached_map_->get<int, std::string>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("value-1", value.value());

    near_cached_map_->put<int, std::string>(1, "newValue").get();

    // wait for the invalidation to be processed
    ASSERT_EQ(size - 1, near_cache_->size());
    ASSERT_EQ(1, stats_->get_invalidations());
    auto stats_impl =
      std::static_pointer_cast<monitor::impl::NearCacheStatsImpl>(stats_);
    // two from local and one from remote
    ASSERT_EQ_EVENTUALLY(3, stats_impl->get_invalidation_requests());

    int64_t expectedMisses = get_expected_misses_with_local_update_policy();
    int64_t expectedHits = get_expected_hits_with_local_update_policy();

    value = near_cached_map_->get<int, std::string>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("newValue", value.value());
    value = near_cached_map_->get<int, std::string>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("newValue", value.value());

    NearCacheTestUtils::assert_near_cache_stats(
      *stats_, size, expectedHits, expectedMisses);
}

/**
 * Checks that the Near Cache updates value for keys which are already in the
 * Near Cache, even if the Near Cache is full an the eviction is disabled (via
 * {@link com.hazelcast.config.EvictionPolicy#NONE}.
 *
 * This variant uses the {@link NearCacheTestContext#dataAdapter}, so we need to
 * configure Near Cache invalidation.
 */
TEST_P(
  BasicClientNearCacheTest,
  whenCacheIsFull_thenPutOnSameKeyShouldUpdateValue_withUpdateOnDataAdapter)
{
    int size = DEFAULT_RECORD_COUNT / 2;
    NearCacheTestUtils::set_eviction_config(
      near_cache_config_,
      config::NONE,
      config::eviction_config::ENTRY_COUNT,
      size);
    near_cache_config_.set_invalidate_on_change(true);

    create_no_near_cache_context();

    create_near_cache_context();

    populate_map();

    populate_near_cache();

    ASSERT_EQ(size, near_cache_->size());
    auto value = near_cached_map_->get<int, std::string>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("value-1", value.value());

    no_near_cache_map_->put<int, std::string>(1, "newValue").get();

    // we have to use assertTrueEventually since the invalidation is done
    // asynchronously
    int64_t expectedMisses = 0;
    int64_t expectedHits = 0;
    WAIT_TRUE_EVENTUALLY(
      check_misses_and_hits(expectedMisses, expectedHits, value));
    SCOPED_TRACE("whenCacheIsFull_thenPutOnSameKeyShouldUpdateValue_"
                 "withUpdateOnDataAdapter");
    NearCacheTestUtils::assert_near_cache_stats(
      *stats_, size, expectedHits, expectedMisses);
}

/**
 * Checks that the Near Cache values are eventually invalidated when {@link
 * DataStructureAdapter#putAll(Map)} is used.
 *
 * This variant uses the nearCacheMap, so there is no Near Cache invalidation
 * necessary.
 */
TEST_P(
  BasicClientNearCacheTest,
  whenPutAllIsUsed_thenNearCacheShouldBeInvalidated_withUpdateOnNearCacheAdapter)
{
    when_put_all_is_used_then_near_cache_should_be_invalidated(true);
}

/**
 * Checks that the Near Cache values are eventually invalidated when {@link
 * DataStructureAdapter#putAll(Map)} is used.
 *
 * This variant uses the noNearCacheMap, so we need to configure Near Cache
 * invalidation.
 */
TEST_P(
  BasicClientNearCacheTest,
  whenPutAllIsUsed_thenNearCacheShouldBeInvalidated_withUpdateOnDataAdapter)
{
    near_cache_config_.set_invalidate_on_change(true);
    when_put_all_is_used_then_near_cache_should_be_invalidated(false);
}

/**
 * Checks that the {@link com.hazelcast.monitor.NearCacheStats} are calculated
 * correctly.
 */
TEST_P(BasicClientNearCacheTest, testNearCacheStats)
{
    create_no_near_cache_context();

    create_near_cache_context();

    // populate map
    populate_map();

    {
        SCOPED_TRACE("testNearCacheStats when near cache is empty");
        NearCacheTestUtils::assert_near_cache_stats(*stats_, 0, 0, 0);
    }

    // populate Near Cache. Will cause misses and will increment the owned entry
    // count
    populate_near_cache();
    {
        SCOPED_TRACE(
          "testNearCacheStats when near cache is initially populated");
        NearCacheTestUtils::assert_near_cache_stats(
          *stats_, DEFAULT_RECORD_COUNT, 0, DEFAULT_RECORD_COUNT);
    }

    // make some hits
    populate_near_cache();
    {
        SCOPED_TRACE(
          "testNearCacheStats when near cache is hit after being populated.");
        NearCacheTestUtils::assert_near_cache_stats(*stats_,
                                                    DEFAULT_RECORD_COUNT,
                                                    DEFAULT_RECORD_COUNT,
                                                    DEFAULT_RECORD_COUNT);
    }
}

TEST_P(BasicClientNearCacheTest, testNearCacheEviction)
{
    NearCacheTestUtils::set_eviction_config(
      near_cache_config_,
      config::LRU,
      config::eviction_config::ENTRY_COUNT,
      DEFAULT_RECORD_COUNT);
    create_no_near_cache_context();

    create_near_cache_context();

    // all Near Cache implementations use the same eviction algorithm, which
    // evicts a single entry
    int64_t expectedEvictions = 1;

    // populate map with an extra entry
    populate_map();
    char buf[20];
    hazelcast::util::hz_snprintf(buf, 20, "value-%d", DEFAULT_RECORD_COUNT);
    no_near_cache_map_->put<int, std::string>(DEFAULT_RECORD_COUNT, buf).get();

    // populate Near Caches
    populate_near_cache();

    // we expect (size + the extra entry - the expectedEvictions) entries in the
    // Near Cache
    int64_t expectedOwnedEntryCount =
      DEFAULT_RECORD_COUNT + 1 - expectedEvictions;
    int64_t expectedHits = stats_->get_hits();
    int64_t expectedMisses = stats_->get_misses() + 1;

    // trigger eviction via fetching the extra entry
    near_cached_map_->get<int, std::string>(DEFAULT_RECORD_COUNT).get();

    int64_t evictions = stats_->get_evictions();
    ASSERT_GE(evictions, expectedEvictions)
      << "Near Cache eviction count didn't reach the desired value ("
      << expectedEvictions << " vs. " << evictions << ") ("
      << stats_->to_string();

    SCOPED_TRACE("testNearCacheEviction");

    NearCacheTestUtils::assert_near_cache_stats(*stats_,
                                                expectedOwnedEntryCount,
                                                expectedHits,
                                                expectedMisses,
                                                expectedEvictions,
                                                0);
}

TEST_P(BasicClientNearCacheTest, testSetCacheLocalEntries)
{
    /*set_cache_local_entries and is_cache_local_entries methods are deprecated,
    for codecoverage, these dummy tests are added*/
    EXPECT_FALSE(near_cache_config_.is_cache_local_entries());

    near_cache_config_.set_cache_local_entries(true);

    EXPECT_TRUE(near_cache_config_.is_cache_local_entries());

    near_cache_config_.set_cache_local_entries(false);

    EXPECT_FALSE(near_cache_config_.is_cache_local_entries());
}

INSTANTIATE_TEST_SUITE_P(ClientNearCacheTest,
                         BasicClientNearCacheTest,
                         ::testing::Values(config::BINARY, config::OBJECT));
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
/// A key which can only be moved
struct move_only_key
{
    explicit move_only_key(int32_t number)
      : number(number)
    {
    }

    move_only_key(move_only_key&&) = default;
    move_only_key& operator=(move_only_key&&) = default;

    bool operator==(const move_only_key& rhs) const
    {
        return number == rhs.number;
    }

    int32_t number;
};

/// A value which cannot be assigned
struct constant_value
{
    const int32_t number;
};

/// A value with an extended alignment
struct alignas(32) wide_value
{
    int32_t number;
};
} // namespace test

namespace serialization {
template<>
struct hz_serializer<test::move_only_key> : identified_data_serializer
{
    static int32_t get_factory_id() { return 666; }
    static int32_t get_class_id() { return 101; }

    static void write_data(const test::move_only_key& key,
                           object_data_output& out)
    {
        out.write<int32_t>(key.number);
    }

    static test::move_only_key read_data(object_data_input& in)
    {
        return test::move_only_key(in.read<int32_t>());
    }
};

template<>
struct hz_serializer<test::constant_value> : identified_data_serializer
{
    static int32_t get_factory_id() { return 666; }
    static int32_t get_class_id() { return 102; }

    static void write_data(const test::constant_value& value,
                           object_data_output& out)
    {
        out.write<int32_t>(value.number);
    }

    static test::constant_value read_data(object_data_input& in)
    {
        return test::constant_value{ in.read<int32_t>() };
    }
};

template<>
struct hz_serializer<test::wide_value> : identified_data_serializer
{
    static int32_t get_factory_id() { return 666; }
    static int32_t get_class_id() { return 103; }

    static void write_data(const test::wide_value& value,
                           object_data_output& out)
    {
        out.write<int32_t>(value.number);
    }

    static test::wide_value read_data(object_data_input& in)
    {
        return test::wide_value{ in.read<int32_t>() };
    }
};
} // namespace serialization
} // namespace client
} // namespace hazelcast

namespace std {
template<>
struct hash<hazelcast::client::test::move_only_key>
{
    size_t operator()(const hazelcast::client::test::move_only_key& key) const
    {
        return std::hash<int32_t>()(key.number);
    }
};
} // namespace std

namespace hazelcast {
namespace client {
namespace test {
class ClientMapNearCacheTest : public ClientTest
{
protected:
    /**
     * The default name used for the data structures which have a Near Cache.
     */
    static constexpr const char* DEFAULT_NEAR_CACHE_NAME = "defaultNearCache";

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        instance2 = new HazelcastServer(default_server_factory());
    }

    static void TearDownTestCase()
    {
        delete instance2;
        delete instance;
        instance2 = nullptr;
        instance = nullptr;
    }

    void TearDown() override
    {
        if (map_) {
            map_->destroy().get();
        }
    }

    static config::near_cache_config new_no_invalidation_near_cache_config()
    {
        config::near_cache_config config(new_near_cache_config());
        config.set_in_memory_format(config::OBJECT);
        config.set_invalidate_on_change(false);
        return config;
    }

    static config::near_cache_config new_near_cache_config()
    {
        return config::near_cache_config();
    }

    static std::unique_ptr<client_config> new_client_config()
    {
        return std::unique_ptr<client_config>(new client_config(get_config()));
    }

    std::shared_ptr<imap> get_near_cached_map_from_client(
      config::near_cache_config config)
    {
        std::string mapName = DEFAULT_NEAR_CACHE_NAME;

        config.set_name(mapName);

        client_config_ = new_client_config();
        client_config_->add_near_cache_config(config);

        if (client_ != nullptr) {
            client_->shutdown().get();
        }
        client_.reset(
          new hazelcast_client(new_client(std::move(*client_config_)).get()));
        map_ = client_->get_map(mapName).get();
        return map_;
    }

    static std::shared_ptr<monitor::near_cache_stats> get_near_cache_stats(
      imap& m)
    {
        return m.get_local_map_stats().get_near_cache_stats();
    }

    static void assert_that_owned_entry_count_equals(imap& client_map,
                                                     int64_t expected)
    {
        ASSERT_EQ(expected,
                  get_near_cache_stats(client_map)->get_owned_entry_count());
    }

    /**
     * The responses of the calls are handled after the last handle of the map
     * is gone. AddressSanitizer reports a continuation that uses the map then.
     */
    static void drop_the_map_before_the_responses(
      const std::function<void(imap&)>& send_calls,
      const std::function<void()>& read_results)
    {
        auto near_cache = new_no_invalidation_near_cache_config();
        near_cache.set_name(get_test_name());
        auto config = get_config();
        config.add_near_cache_config(near_cache);
        config.set_executor_pool_size(1);
        auto client = new_client(std::move(config)).get();
        auto map = client.get_map(get_test_name()).get();
        map->put(1, 1).get();

        // Keeps the only thread that runs what follows a call
        auto started = std::make_shared<boost::latch>(1);
        auto dropped = std::make_shared<boost::latch>(1);
        boost::asio::post(spi::ClientContext(client)
                            .get_client_execution_service()
                            .get_user_executor()
                            .get_executor(),
                          [started, dropped]() {
                              started->count_down();
                              dropped->wait_for(boost::chrono::seconds(60));
                          });
        ASSERT_OPEN_EVENTUALLY(*started);
        spi::ClientContext context(client);
        auto last_call = [&]() {
            return context.get_call_id_sequence()->get_last_call_id();
        };
        auto call = last_call();
        send_calls(*map);
        // The member has answered them before the map is destroyed there
        while (++call <= last_call()) {
            ASSERT_TRUE_EVENTUALLY(
              !context.get_invocation_service().get_invocation(call));
        }
        auto destroyed = map->destroy();
        map.reset();
        dropped->count_down();
        destroyed.get();
        // Without the client the results can not be read
        read_results();
        client.shutdown().get();
    }

    std::unique_ptr<client_config> client_config_;
    config::near_cache_config near_cache_config_;
    std::unique_ptr<hazelcast_client> client_;
    std::shared_ptr<imap> map_;
    static HazelcastServer* instance;
    static HazelcastServer* instance2;
};

HazelcastServer* ClientMapNearCacheTest::instance = nullptr;
HazelcastServer* ClientMapNearCacheTest::instance2 = nullptr;

TEST_F(ClientMapNearCacheTest, testGetAllChecksNearCacheFirst)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());

    std::unordered_set<int> keys;
    int size = 1003;
    for (int i = 0; i < size; i++) {
        map->put(i, i).get();
        keys.insert(i);
    }
    // populate Near Cache
    for (int i = 0; i < size; i++) {
        map->get<int, int>(i).get();
    }
    // getAll() generates the Near Cache hits
    map->get_all<int, int>(keys).get();

    auto stats = get_near_cache_stats(*map);
    ASSERT_EQ(size, stats->get_owned_entry_count());
    ASSERT_EQ(size, stats->get_hits());
}

TEST_F(ClientMapNearCacheTest, testReadDuringOwnWriteKeepsNoOldValue)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    auto other_client = new_client().get();
    auto other_map = other_client.get_map(DEFAULT_NEAR_CACHE_NAME).get();
    auto to_void = [](auto future) {
        return future.then(boost::launch::sync,
                           [](decltype(future) f) { f.get(); });
    };
    using timeout = std::chrono::milliseconds;
    struct write
    {
        std::string name;
        std::function<boost::future<void>()> send;
        boost::optional<int> value_after;
    };
    std::vector<write> writes{
        { "put", [&]() { return to_void(map->put(1, 2)); }, 2 },
        { "set", [&]() { return map->set(1, 2); }, 2 },
        { "try_put",
          [&]() { return to_void(map->try_put(1, 2, timeout(60000))); },
          2 },
        { "put_transient",
          [&]() { return map->put_transient(1, 2, timeout(0)); },
          2 },
        { "replace", [&]() { return to_void(map->replace(1, 2)); }, 2 },
        { "replace if same",
          [&]() { return to_void(map->replace(1, 1, 2)); },
          2 },
        { "remove",
          [&]() { return to_void(map->remove<int, int>(1)); },
          boost::none },
        { "remove if same",
          [&]() { return to_void(map->remove(1, 1)); },
          boost::none },
        { "delete_entry", [&]() { return map->delete_entry(1); }, boost::none },
        { "try_remove",
          [&]() { return to_void(map->try_remove(1, timeout(60000))); },
          boost::none },
        { "evict", [&]() { return to_void(map->evict(1)); }, boost::none },
    };

    for (auto& w : writes) {
        map->put(1, 1).get();
        // The write waits on the member for the lock, a read does not
        other_map->lock(1).get();
        auto done = w.send();
        auto value = map->get<int, int>(1).get();
        other_map->unlock(1).get();
        done.get();

        ASSERT_EQ(boost::make_optional(1), value) << w.name;
        ASSERT_EQ(w.value_after, (map->get<int, int>(1).get())) << w.name;
    }
    other_client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testReadDuringOwnPutIfAbsentKeepsNoOldValue)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    auto other_client = new_client().get();
    auto other_map = other_client.get_map(DEFAULT_NEAR_CACHE_NAME).get();

    other_map->lock(1).get();
    auto done = map->put_if_absent(1, 2);
    // The near cache also keeps that there is no value
    auto value = map->get<int, int>(1).get();
    other_map->unlock(1).get();
    done.get();

    ASSERT_FALSE(value.has_value());
    ASSERT_EQ(boost::make_optional(2), (map->get<int, int>(1).get()));
    other_client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testReadDuringOwnFailedWriteKeepsNoOldValue)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    auto other_client = new_client().get();
    auto other_map = other_client.get_map(DEFAULT_NEAR_CACHE_NAME).get();

    map->put(1, 1).get();
    other_map->lock(1).get();
    auto done = map->set(1, 2);
    ASSERT_EQ(boost::make_optional(1), (map->get<int, int>(1).get()));
    // The member fails the writes that wait for a lock of the map
    other_map->destroy().get();
    ASSERT_THROW(done.get(), exception::distributed_object_destroyed);

    ASSERT_FALSE((map->get<int, int>(1).get().has_value()));
    other_client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testReadSentAfterOwnRemoveAllKeepsNoOldValue)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());

    for (int round = 0; round < 100; ++round) {
        map->put(0, 1).get();
        auto removed = map->remove_all(query::equal_predicate(
          *client_, query::query_constants::KEY_ATTRIBUTE_NAME, 0));
        // Often reads the value before the member removes it
        map->get<int, int>(0).get();
        removed.get();

        ASSERT_FALSE((map->get<int, int>(0).get().has_value()))
          << "round " << round;
    }
}

TEST_F(ClientMapNearCacheTest, testWritesInFlightKeepTheMap)
{
    boost::future<boost::optional<int>> written;
    boost::future<std::unordered_map<int, boost::optional<int>>> processed;
    boost::future<void> cleared;
    drop_the_map_before_the_responses(
      [&](imap& map) {
          written = map.put<int, int>(1, 2);
          // An int is no entry processor, so this fails
          processed = map.execute_on_keys<int, int>({ 1 }, 5);
          cleared = map.clear();
      },
      [&]() {
          EXPECT_NO_THROW(written.get());
          EXPECT_THROW(processed.get(), exception::iexception);
          EXPECT_NO_THROW(cleared.get());
      });
}

TEST_F(ClientMapNearCacheTest, testReadsInFlightKeepTheMap)
{
    boost::future<boost::optional<int>> with_mark;
    boost::future<boost::optional<int>> without_mark;
    drop_the_map_before_the_responses(
      [&](imap& map) {
          // The first read has the mark of the partition
          with_mark = map.get<int, int>(1);
          without_mark = map.get<int, int>(1);
      },
      [&]() {
          EXPECT_EQ(boost::make_optional(1), with_mark.get());
          EXPECT_EQ(boost::make_optional(1), without_mark.get());
      });
}

TEST_F(ClientMapNearCacheTest, testThenRunsOnTheUserExecutorForEveryFuture)
{
    auto near_cache = new_no_invalidation_near_cache_config();
    near_cache.set_name(get_test_name());
    auto config = get_config();
    config.add_near_cache_config(near_cache);
    config.set_executor_pool_size(1);
    auto client = new_client(std::move(config)).get();
    spi::ClientContext context(client);
    boost::promise<std::thread::id> id;
    context.get_client_execution_service().get_user_executor().submit(
      [&id]() { id.set_value(std::this_thread::get_id()); });
    auto user_thread = id.get_future().get();
    // A get() of the continuation could run it on this thread. The wait()
    // leaves it to the user executor, so any other thread is wrong.
    auto check = [user_thread](const std::string& what, auto future) {
        future.wait();
        auto ran_on = future.then(
          [](decltype(future)) { return std::this_thread::get_id(); });
        ran_on.wait();
        EXPECT_EQ(user_thread, ran_on.get()) << what;
    };

    check("get_map", client.get_map("plain"));
    check("get_map again", client.get_map("plain"));
    check("get_map with a near cache", client.get_map(get_test_name()));
    for (auto& name : { std::string("plain"), get_test_name() }) {
        auto map = client.get_map(name).get();
        check(name + " put", map->put(1, 1));
        check(name + " get", map->get<int, int>(1));
        check(name + " get again", map->get<int, int>(1));
        check(name + " contains_key", map->contains_key(1));
        check(name + " contains_key again", map->contains_key(1));
        check(name + " set", map->set(1, 2));
        check(name + " put_all", map->put_all<int, int>({ { 1, 1 } }));
        check(name + " put_all of nothing", map->put_all<int, int>({}));
        check(name + " get_all", map->get_all<int, int>({ 1, 2 }));
        check(name + " get_all again", map->get_all<int, int>({ 1 }));
        check(name + " get_all of nothing", map->get_all<int, int>({}));
        check(name + " remove", map->remove<int, int>(1));
        check(name + " remove_all",
              map->remove_all(query::equal_predicate(
                client, query::query_constants::KEY_ATTRIBUTE_NAME, 1)));
        // An int is no entry processor, but nothing is sent without a key
        check(name + " execute_on_keys of nothing",
              map->execute_on_keys<int, int>(std::unordered_set<int>{}, 5));
        check(name + " lock", map->lock(1));
        check(name + " unlock", map->unlock(1));
        check(name + " force_unlock", map->force_unlock(1));
        check(name + " evict_all", map->evict_all());
        check(name + " flush", map->flush());
        check(name + " clear", map->clear());
        auto registration =
          map->add_entry_listener(entry_listener(), false).share();
        check(name + " add_entry_listener", registration);
        check(name + " remove_entry_listener",
              map->remove_entry_listener(registration.get()));
    }
    auto check_items = [&](const std::string& what, auto collection) {
        auto added =
          collection->add_item_listener(item_listener(), true).share();
        check(what + " add_item_listener", added);
        check(what + " remove_item_listener",
              collection->remove_item_listener(added.get()));
    };
    check_items("queue", client.get_queue("queue").get());
    check_items("list", client.get_list("list").get());
    check_items("set", client.get_set("set").get());
    auto check_entries = [&](const std::string& what, auto map) {
        auto added = map->add_entry_listener(entry_listener(), true).share();
        check(what + " add_entry_listener", added);
        check(what + " remove_entry_listener",
              map->remove_entry_listener(added.get()));
    };
    check_entries("multi_map", client.get_multi_map("multi_map").get());
    check_entries("replicated_map",
                  client.get_replicated_map("replicated_map").get());
    auto topic = client.get_topic("topic").get();
    auto subscribed = topic->add_message_listener(topic::listener()).share();
    check("topic add_message_listener", subscribed);
    check("topic remove_message_listener",
          topic->remove_message_listener(subscribed.get()));
    auto ids = client.get_flake_id_generator("ids").get();
    check("new_id that fetches", ids->new_id());
    check("new_id", ids->new_id());
    check("pn_counter reset", client.get_pn_counter("counter").get()->reset());
    auto transaction = client.new_transaction_context();
    check("begin_transaction", transaction.begin_transaction());
    check("rollback_transaction", transaction.rollback_transaction());

    // After the shutdown there is no user executor: a new thread runs it
    auto near_cached = client.get_map(get_test_name()).get();
    near_cached->put(1, 1).get();
    near_cached->get<int, int>(1).get();
    auto hit = near_cached->get<int, int>(1);
    auto call = client.get_map("plain").get()->put(1, 2);
    call.wait();
    check("destroy", client.get_map("plain").get()->destroy());
    near_cached.reset();
    client.shutdown().get();
    auto thread_after_shutdown = [](const std::string& what, auto future) {
        auto ran_on = future.then(
          [](decltype(future)) { return std::this_thread::get_id(); });
        if (ran_on.wait_for(boost::chrono::seconds(60)) !=
            boost::future_status::ready) {
            ADD_FAILURE() << what << ": the continuation did not run";
            return std::this_thread::get_id();
        }
        return ran_on.get();
    };
    for (auto id :
         { thread_after_shutdown("a hit of the near cache", std::move(hit)),
           thread_after_shutdown("a call", std::move(call)) }) {
        EXPECT_NE(std::this_thread::get_id(), id);
    }
}

TEST_F(ClientMapNearCacheTest, testReadSentAfterOwnWriteIsNoHit)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    auto stats = get_near_cache_stats(*map);
    map->put(1, 0).get();

    for (int i = 1; i <= 100; ++i) {
        map->get<int, int>(1).get();
        auto hits = stats->get_hits();
        map->get<int, int>(1).get();
        ASSERT_EQ(hits + 1, stats->get_hits());

        // The near cache has the old value until the write is sent
        auto written = map->set(1, i);
        auto read = map->get<int, int>(1);
        ASSERT_EQ(hits + 1, stats->get_hits());

        written.get();
        read.get();
        ASSERT_EQ(boost::make_optional(i), (map->get<int, int>(1).get()));
    }
}

TEST_F(ClientMapNearCacheTest, testReadSentAfterOwnPutAllFindsNewValue)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    constexpr int key = 7;
    std::unordered_map<int, int> entries;
    for (int i = 0; i < 300; ++i) {
        entries.emplace(i, 0);
    }
    map->put_all(entries).get();

    // Puts the value into the near cache again as soon as it is gone
    std::atomic<bool> stop{ false };
    std::atomic<bool> has_failed{ false };
    std::thread reader([&]() {
        try {
            while (!stop) {
                map->get<int, int>(key).get();
            }
        } catch (const std::exception&) {
            has_failed = true;
        }
    });

    int old_values = 0;
    {
        hazelcast::util::finally end_reader([&]() {
            stop = true;
            reader.join();
        });
        for (int i = 1; i <= 500; ++i) {
            for (auto& entry : entries) {
                entry.second = i;
            }
            auto written = map->put_all(entries);
            // The put_all is on its way, but not completed
            if (map->get<int, int>(key).get() != boost::make_optional(i)) {
                ++old_values;
            }
            written.get();
        }
    }

    ASSERT_FALSE(has_failed);
    ASSERT_EQ(0, old_values);
}

TEST_F(ClientMapNearCacheTest, testOwnClearAndEvictAllClearNearCache)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());

    map->put(1, 1).get();
    ASSERT_EQ(boost::make_optional(1), (map->get<int, int>(1).get()));
    map->clear().get();
    ASSERT_FALSE((map->get<int, int>(1).get().has_value()));

    map->put(1, 1).get();
    ASSERT_EQ(boost::make_optional(1), (map->get<int, int>(1).get()));
    map->evict_all().get();
    ASSERT_FALSE((map->get<int, int>(1).get().has_value()));
}

TEST_F(ClientMapNearCacheTest, testGetAllPopulatesNearCache)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());

    std::unordered_set<int> keys;
    int size = 1214;
    for (int i = 0; i < size; i++) {
        map->put(i, i).get();
        keys.insert(i);
    }
    // populate Near Cache
    for (int i = 0; i < size; i++) {
        map->get<int, int>(i).get();
    }
    // getAll() generates the Near Cache hits
    map->get_all<int, int>(keys).get();

    assert_that_owned_entry_count_equals(*map, size);
}

TEST_F(ClientMapNearCacheTest, testGetFindsWhatGetAllPutIntoNearCache)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());

    std::unordered_set<int> keys;
    int size = 1000;
    for (int i = 0; i < size; i++) {
        map->put(i, 2 * i).get();
        keys.insert(i);
    }

    ASSERT_EQ(static_cast<size_t>(size),
              (map->get_all<int, int>(keys).get().size()));

    for (int i = 0; i < size; i++) {
        auto value = map->get<int, int>(i).get();
        ASSERT_TRUE(value.has_value());
        ASSERT_EQ(2 * i, *value);
    }
    ASSERT_EQ(size, get_near_cache_stats(*map)->get_hits());
}

TEST_F(ClientMapNearCacheTest, testGetAllBesideGetsAndPutsReturnsTheValues)
{
    auto map = get_near_cached_map_from_client(new_near_cache_config());
    const int size = 100;
    std::unordered_set<int> keys;
    for (int i = 0; i < size; ++i) {
        map->put(i, 2 * i).get();
        keys.insert(i);
    }

    std::atomic<bool> stop{ false };
    std::atomic<int> wrong{ 0 };
    auto run = [&](std::function<void(int)> call) {
        return std::thread([&, call]() {
            for (int i = 0; !stop; i = (i + 1) % size) {
                try {
                    call(i);
                } catch (std::exception&) {
                    ++wrong;
                }
            }
        });
    };
    // Every put writes the value that is there: it only invalidates
    auto writer = run([&](int i) { map->put(i, 2 * i).get(); });
    auto reader = run([&](int i) {
        if ((map->get<int, int>(i).get() != boost::make_optional(2 * i))) {
            ++wrong;
        }
    });
    for (int round = 0; round < 500; ++round) {
        try {
            auto entries = map->get_all<int, int>(keys).get();
            if (entries.size() != keys.size()) {
                ++wrong;
            }
            for (const auto& entry : entries) {
                if (entry.second != 2 * entry.first) {
                    ++wrong;
                }
            }
        } catch (std::exception& e) {
            ADD_FAILURE() << e.what();
            break;
        }
    }
    stop = true;
    writer.join();
    reader.join();

    ASSERT_EQ(0, wrong);
}

TEST_F(ClientMapNearCacheTest, testGetAllPopulatesNearCacheWithInvalidation)
{
    auto map = get_near_cached_map_from_client(new_near_cache_config());
    const int size = 1000;
    std::unordered_set<int> keys;
    for (int i = 0; i < size; ++i) {
        map->put(i, 2 * i).get();
        keys.insert(i);
    }

    // The invalidations of the puts may arrive after the first get_all
    auto all_are_hits = [&]() {
        auto hits_before = get_near_cache_stats(*map)->get_hits();
        map->get_all<int, int>(keys).get();
        return get_near_cache_stats(*map)->get_hits() - hits_before == size;
    };
    ASSERT_TRUE_EVENTUALLY(all_are_hits());
}

TEST_F(ClientMapNearCacheTest, testGetAllWithoutAReaderPopulatesNearCache)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    std::unordered_set<int> keys;
    for (int i = 0; i < 100; ++i) {
        map->put(i, i).get();
        keys.insert(i);
    }

    map->get_all<int, int>(keys);

    ASSERT_EQ_EVENTUALLY(100,
                         get_near_cache_stats(*map)->get_owned_entry_count());
}

TEST_F(ClientMapNearCacheTest, testGetAllOfCachedAbsentAndNewKeys)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    for (int i = 0; i < 20; ++i) {
        map->put(i, 2 * i).get();
    }
    for (int i = 0; i < 10; ++i) {
        map->get<int, int>(i).get();
    }
    // The near cache keeps that there is no value
    ASSERT_FALSE((map->get<int, int>(100).get()));

    // 10 cached entries, 10 that are not, and two keys without one
    std::unordered_set<int> keys{ 100, 101 };
    for (int i = 0; i < 20; ++i) {
        keys.insert(i);
    }
    auto entries = map->get_all<int, int>(keys).get();

    ASSERT_EQ(20U, entries.size());
    for (const auto& entry : entries) {
        ASSERT_EQ(2 * entry.first, entry.second);
    }
    // Every entry came back once, and is cached now
    auto hits = get_near_cache_stats(*map)->get_hits();
    for (int i = 0; i < 20; ++i) {
        ASSERT_EQ(2 * i, (map->get<int, int>(i).get().value()));
    }
    ASSERT_EQ(hits + 20, get_near_cache_stats(*map)->get_hits());
}

// That it compiles is a part of the test
TEST_F(ClientMapNearCacheTest, testGetAllOfTypesThatCannotBeCopiedOrAssigned)
{
    auto cached =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    auto plain = client_->get_map(get_test_name()).get();
    for (auto& map : { cached, plain }) {
        std::unordered_set<move_only_key> keys;
        for (int32_t i = 0; i < 10; ++i) {
            map->set(move_only_key(i), constant_value{ 2 * i }).get();
            keys.insert(move_only_key(i));
        }
        // From the members, and from the near cache where there is one
        for (int round = 0; round < 2; ++round) {
            auto entries =
              map->get_all<move_only_key, constant_value>(keys).get();
            ASSERT_EQ(10U, entries.size());
            for (const auto& entry : entries) {
                ASSERT_EQ(2 * entry.first.number, entry.second.number);
            }
        }
    }
    ASSERT_EQ(10, get_near_cache_stats(*cached)->get_hits());
    plain->destroy().get();
}

TEST_F(ClientMapNearCacheTest,
       testGetAllFindsAValueAddedAfterItsAbsenceWasCached)
{
    auto map =
      get_near_cached_map_from_client(new_no_invalidation_near_cache_config());
    ASSERT_FALSE((map->get<int, int>(1).get()));

    auto other = new_client(get_config()).get();
    other.get_map(DEFAULT_NEAR_CACHE_NAME).get()->put(1, 10).get();

    auto entries = map->get_all<int, int>({ 1 }).get();
    ASSERT_EQ(1U, entries.size());
    ASSERT_EQ(10, entries.at(1));
    // The near cache has the value now
    ASSERT_EQ(boost::make_optional(10), (map->get<int, int>(1).get()));
    other.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testGetAllBesideOwnPutKeepsNoOldValue)
{
    for (bool invalidate_on_change : { true, false }) {
        auto config = new_near_cache_config();
        config.set_invalidate_on_change(invalidate_on_change);
        auto map = get_near_cached_map_from_client(config);
        const int size = 1000;
        std::unordered_set<int> keys;
        for (int i = 0; i < size; ++i) {
            keys.insert(i);
            map->put(i, 1).get();
            auto entries = map->get_all<int, int>({ i });
            map->put(i, 2).get();
            entries.get();
            ASSERT_EQ(2, (map->get<int, int>(i).get().value()))
              << "key " << i << ", invalidate on change "
              << invalidate_on_change;
        }
        if (!invalidate_on_change) {
            // No invalidation arrives late, so the count is exact. A mark that
            // a get_all had not freed would keep its key out.
            auto hits_before = get_near_cache_stats(*map)->get_hits();
            map->get_all<int, int>(keys).get();
            ASSERT_EQ(size,
                      get_near_cache_stats(*map)->get_hits() - hits_before);
        }
        map->destroy().get();
    }
}

/**
 * Reads that fail because the only member is gone.
 */
class near_cache_failed_read_test : public ClientTest
{
protected:
    near_cache_failed_read_test()
      : factory_("hazelcast/test/resources/serialization.xml")
      , server_(new HazelcastServer(factory_))
    {
    }

    hazelcast_client connect(config::near_cache_config near_cache)
    {
        near_cache.set_name(MAP_NAME);
        client_config config;
        config.set_cluster_name("serialization-dev");
        config.set_property(client_properties::INVOCATION_TIMEOUT_SECONDS, "1");
        config.add_near_cache_config(near_cache);
        return new_client(std::move(config)).get();
    }

    void check_reads_after_a_failed_one(bool invalidate_on_change)
    {
        config::near_cache_config near_cache;
        near_cache.set_invalidate_on_change(invalidate_on_change);
        auto client = connect(near_cache);
        auto map = client.get_map(MAP_NAME).get();
        server_->terminate();
        ASSERT_THROW((map->get<int, int>(1).get()), exception::iexception);
        server_.reset(new HazelcastServer(factory_));
        auto put_succeeds = [&]() {
            try {
                map->put<int, int>(1, 1).get();
                return true;
            } catch (exception::iexception&) {
                return false;
            }
        };
        ASSERT_TRUE_EVENTUALLY(put_succeeds());

        // The event of the put can still remove the record, so more than one
        // read may be needed
        auto stats = map->get_local_map_stats().get_near_cache_stats();
        auto hits_before = stats->get_hits();
        auto read_hits = [&]() {
            map->get<int, int>(1).get();
            return stats->get_hits() > hits_before;
        };
        ASSERT_TRUE_EVENTUALLY(read_hits());
        client.shutdown().get();
    }

    static constexpr const char* MAP_NAME = "map";

    HazelcastServerFactory factory_;
    std::unique_ptr<HazelcastServer> server_;
};

// Without the fix the read uses the freed map, which AddressSanitizer reports
TEST_F(near_cache_failed_read_test, a_read_in_flight_at_shutdown_keeps_the_map)
{
    auto client = connect(config::near_cache_config());
    auto map = client.get_map(MAP_NAME).get();
    server_->terminate();

    auto value = map->get<int, int>(1);
    auto entries = map->get_all<int, int>({ 2 });
    map.reset();
    client.shutdown().get();

    ASSERT_THROW(value.get(), exception::iexception);
    ASSERT_THROW(entries.get(), exception::iexception);
}

TEST_F(near_cache_failed_read_test, a_failed_read_does_not_keep_later_ones_out)
{
    check_reads_after_a_failed_one(false);
}

// The listener clears the near cache when it is registered again, and that does
// not free a mark
TEST_F(near_cache_failed_read_test,
       a_failed_read_does_not_keep_later_ones_out_with_a_listener)
{
    check_reads_after_a_failed_one(true);
}

TEST_F(ClientMapNearCacheTest, testRemoveAllNearCache)
{
    auto map = get_near_cached_map_from_client(new_near_cache_config());

    std::unordered_set<int> keys;
    int size = 1214;
    for (int i = 0; i < size; i++) {
        map->put(i, i).get();
        keys.insert(i);
    }
    // populate Near Cache
    for (int i = 0; i < size; i++) {
        map->get<int, int>(i).get();
    }

    map
      ->remove_all(query::equal_predicate(
        *client_, query::query_constants::KEY_ATTRIBUTE_NAME, 20))
      .get();

    assert_that_owned_entry_count_equals(*map, 0);
}

TEST_F(ClientMapNearCacheTest, testManyRequestsOfOneCallWithFewAtATime)
{
    auto config = get_config();
    config.set_property(client_properties::MAX_CONCURRENT_INVOCATIONS, "3");
    config.set_property(client_properties::BACKPRESSURE_BACKOFF_TIMEOUT_MILLIS,
                        "30000");
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map(get_test_name()).get();
    std::unordered_map<int, int> entries;
    std::unordered_set<int> keys;
    for (int i = 0; i < 100; ++i) {
        entries.emplace(i, 2 * i);
        keys.insert(i);
    }

    // Each has more requests than may be under way: the caller waits for the
    // responses of the first ones before it has sent the last ones
    auto put = map->put_all(entries);
    ASSERT_EQ(boost::future_status::ready,
              put.wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(put.get());
    auto got = map->get_all<int, int>(keys);
    ASSERT_EQ(boost::future_status::ready,
              got.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(entries, got.get());
    client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testManyRequestsOfOneCallFailIfClientMayNotWait)
{
    auto config = get_config();
    config.set_property(client_properties::MAX_CONCURRENT_INVOCATIONS, "20");
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map(get_test_name()).get();
    std::unordered_map<int, int> entries;
    std::unordered_set<int> keys;
    for (int i = 0; i < 1000; ++i) {
        entries.emplace(i, 2 * i);
        keys.insert(i);
    }

    ASSERT_THROW(map->put_all(entries).get(), exception::hazelcast_overload);

    // The requests that were sent before get their responses
    auto succeeds = [&]() {
        try {
            map->put<int, int>(-1, 1).get();
            return true;
        } catch (exception::hazelcast_overload&) {
            return false;
        }
    };
    ASSERT_TRUE_EVENTUALLY(succeeds());
    ASSERT_THROW((map->get_all<int, int>(keys).get()),
                 exception::hazelcast_overload);
    ASSERT_TRUE_EVENTUALLY(succeeds());
    client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testRequestsOfGroupKeepTheirOrder)
{
    auto client = new_client(get_config()).get();
    auto map = client.get_map(get_test_name()).get();
    std::vector<boost::future<void>> written;
    {
        connection::write_group group;
        for (int i = 0; i < 100; ++i) {
            written.push_back(map->set(1, i));
        }
        // They wait for the end of the group
        ASSERT_NE(boost::future_status::ready,
                  written.front().wait_for(boost::chrono::milliseconds(100)));
    }
    for (auto& each : written) {
        ASSERT_EQ(boost::future_status::ready,
                  each.wait_for(boost::chrono::seconds(60)));
        each.get();
    }

    ASSERT_EQ(boost::make_optional(99), (map->get<int, int>(1).get()));
    client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testRequestsOfGroupAreWrittenAfterException)
{
    auto client = new_client(get_config()).get();
    auto map = client.get_map(get_test_name()).get();
    boost::future<void> written;
    try {
        connection::write_group group;
        written = map->set(1, 7);
        throw std::runtime_error("while the group is open");
    } catch (std::runtime_error&) {
        // expected
    }

    ASSERT_EQ(boost::future_status::ready,
              written.wait_for(boost::chrono::seconds(30)));
    written.get();
    // The next requests are not kept
    ASSERT_EQ(nullptr, connection::write_group::of_this_thread());
    ASSERT_EQ(boost::make_optional(7), (map->get<int, int>(1).get()));
    client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testEveryCallEndsWhenBusyClientShutsDown)
{
    for (int round = 0; round < 5; ++round) {
        auto client = new_client(get_config()).get();
        auto map = client.get_map(get_test_name()).get();
        std::atomic<int> sent{ 0 };
        std::atomic<int> not_ended{ 0 };
        std::vector<std::thread> callers;
        for (int t = 0; t < 8; ++t) {
            callers.emplace_back([&, t]() {
                std::vector<boost::future<void>> calls;
                try {
                    while (true) {
                        for (int i = 0; i < 64; ++i) {
                            calls.push_back(map->set(t, i));
                            ++sent;
                        }
                        for (auto& call : calls) {
                            if (call.wait_for(boost::chrono::seconds(30)) !=
                                boost::future_status::ready) {
                                ++not_ended;
                                return;
                            }
                            call.get();
                        }
                        calls.clear();
                    }
                } catch (std::exception&) {
                    // The client is shut down
                }
                for (auto& call : calls) {
                    if (call.valid() && call.wait_for(boost::chrono::seconds(
                                          30)) != boost::future_status::ready) {
                        ++not_ended;
                    }
                }
            });
        }
        // The writers are in the middle of their writes and pauses
        WAIT_TRUE_EVENTUALLY(sent > 20000);
        const bool are_busy = sent > 20000;
        client.shutdown().get();
        for (auto& caller : callers) {
            caller.join();
        }
        ASSERT_TRUE(are_busy);
        ASSERT_EQ(0, not_ended);
    }
}

TEST_F(ClientMapNearCacheTest, testRecordsExpireAgainAndAgain)
{
    auto near_cache = new_near_cache_config();
    near_cache.set_name(get_test_name());
    near_cache.set_time_to_live_seconds(1);
    auto config = get_config();
    config.add_near_cache_config(near_cache);
    // One thread, so that an expiration that does not end stops all the others
    config.set_property(client_properties::INTERNAL_EXECUTOR_POOL_SIZE, "1");
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map(get_test_name()).get();
    auto stats = get_near_cache_stats(*map);

    // The task runs every 5 seconds
    for (int64_t round = 1; round <= 2; ++round) {
        map->get<int, int>(1).get();
        ASSERT_EQ(1, stats->get_owned_entry_count());

        // No other read of the key, since that would expire the record as well
        ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT(round, stats->get_expirations(), 30);
        ASSERT_EQ(0, stats->get_owned_entry_count());
    }
}

TEST_F(ClientMapNearCacheTest, testExpirationThatStartsAfterDestroy)
{
    auto near_cache = new_near_cache_config();
    near_cache.set_name(get_test_name());
    near_cache.set_time_to_live_seconds(1);
    auto config = get_config();
    config.add_near_cache_config(near_cache);
    // One thread, so that the test decides when the expiration starts
    config.set_property(client_properties::INTERNAL_EXECUTOR_POOL_SIZE, "1");
    auto client = new_client(std::move(config)).get();
    auto& service = spi::ClientContext(client).get_client_execution_service();
    auto map = client.get_map(get_test_name()).get();

    // Keeps the thread until the timer below and the one of the near cache (5
    // seconds) are due. Both waits then end at once, the earlier timer first.
    service.execute(
      []() { std::this_thread::sleep_for(std::chrono::seconds(6)); });
    auto started = std::make_shared<boost::latch>(1);
    auto destroyed = std::make_shared<boost::latch>(1);
    service.schedule(
      [started, destroyed]() {
          started->count_down();
          destroyed->wait_for(boost::chrono::seconds(30));
      },
      std::chrono::milliseconds(1));
    ASSERT_OPEN_EVENTUALLY(*started);

    // Too late for the cancel. Needs AddressSanitizer to fail.
    map->destroy().get();
    map.reset();
    destroyed->count_down();
    client.shutdown().get();
}

TEST_F(ClientMapNearCacheTest, testCancelledTimerIsNotArmedAgainByItsTask)
{
    auto client = new_client().get();
    auto& service = spi::ClientContext(client).get_client_execution_service();

    struct task_state
    {
        std::atomic<int> runs{ 0 };
        boost::latch started{ 1 };
        boost::latch cancelled{ 1 };
    };
    auto state = std::make_shared<task_state>();
    auto timer = service.schedule_with_repetition(
      [state]() {
          if (++state->runs == 1) {
              state->started.count_down();
              state->cancelled.wait_for(boost::chrono::seconds(30));
          }
      },
      std::chrono::milliseconds(1),
      std::chrono::milliseconds(1));

    ASSERT_OPEN_EVENTUALLY(state->started);
    service.cancel(timer);
    state->cancelled.count_down();

    ASSERT_EQ_ALL_THE_TIME(1, state->runs, 1);
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {

class ClientSetTest : public ClientTest
{
protected:
    void add_items(int count)
    {
        for (int i = 1; i <= count; ++i) {
            ASSERT_TRUE(
              set->add(std::string("item") + std::to_string(i)).get());
        }
    }

    void remove_items(int count)
    {
        for (int i = 1; i <= count; ++i) {
            ASSERT_TRUE(
              set->remove(std::string("item") + std::to_string(i)).get());
        }
    }

    void TearDown() override { set->clear().get(); }

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        client = new hazelcast_client{ new_client(get_config()).get() };
        set = client->get_set("MySet").get();
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
            client = nullptr;
        }
        delete instance;

        set = nullptr;
        instance = nullptr;
    }

    bool item_exists(const std::vector<std::string>& items,
                     const std::string& item) const
    {
        bool found = false;
        for (std::vector<std::string>::const_iterator it = items.begin();
             it != items.end();
             ++it) {
            if (item == *it) {
                found = true;
                break;
            }
        }
        return found;
    }

    static HazelcastServer* instance;
    static hazelcast_client* client;
    static std::shared_ptr<iset> set;
};

HazelcastServer* ClientSetTest::instance = nullptr;
hazelcast_client* ClientSetTest::client = nullptr;
std::shared_ptr<iset> ClientSetTest::set;

TEST_F(ClientSetTest, testAddAll)
{
    std::vector<std::string> l;
    l.emplace_back("item1");
    l.emplace_back("item2");

    ASSERT_TRUE(set->add_all(l).get());
    ASSERT_EQ(2, set->size().get());

    ASSERT_FALSE(set->add_all(l).get());
    ASSERT_EQ(2, set->size().get());
}

TEST_F(ClientSetTest, testAddRemove)
{
    add_items(3);
    ASSERT_EQ(3, set->size().get());

    ASSERT_FALSE(set->add("item3").get());
    ASSERT_EQ(3, set->size().get());

    ASSERT_FALSE(set->remove("item4").get());
    ASSERT_TRUE(set->remove("item3").get());
}

TEST_F(ClientSetTest, testContains)
{
    add_items(4);

    ASSERT_FALSE(set->contains("item5").get());
    ASSERT_TRUE(set->contains("item2").get());

    std::vector<std::string> l;
    l.emplace_back("item6");
    l.emplace_back("item3");
    ASSERT_FALSE(set->contains_all(l).get());
    ASSERT_TRUE(set->add("item6").get());
    ASSERT_TRUE(set->contains_all(l).get());
}

TEST_F(ClientSetTest, testToArray)
{
    add_items(4);
    ASSERT_FALSE(set->add("item4").get());

    std::vector<std::string> items = set->to_array<std::string>().get();

    ASSERT_EQ((size_t)4, items.size());
    ASSERT_TRUE(item_exists(items, "item1"));
    ASSERT_TRUE(item_exists(items, "item2"));
    ASSERT_TRUE(item_exists(items, "item3"));
    ASSERT_TRUE(item_exists(items, "item4"));
}

TEST_F(ClientSetTest, testRemoveRetainAll)
{
    add_items(4);
    std::vector<std::string> l;
    l.emplace_back("item4");
    l.emplace_back("item3");
    ASSERT_TRUE(set->remove_all(l).get());
    ASSERT_EQ(2, set->size().get());
    ASSERT_FALSE(set->remove_all(l).get());
    ASSERT_EQ(2, set->size().get());

    l.clear();
    l.emplace_back("item1");
    l.emplace_back("item2");
    ASSERT_FALSE(set->retain_all(l).get());
    ASSERT_EQ(2, set->size().get());

    l.clear();
    ASSERT_TRUE(set->retain_all(l).get());
    ASSERT_EQ(0, set->size().get());
}

TEST_F(ClientSetTest, testListener)
{
    boost::latch latch1(6);

    auto registrationId =
      set
        ->add_item_listener(
          item_listener().on_added(
            [&latch1](item_event&& item_event) { latch1.count_down(); }),
          true)
        .get();

    add_items(5);
    set->add("done").get();
    ASSERT_OPEN_EVENTUALLY(latch1);

    ASSERT_TRUE(set->remove_item_listener(registrationId).get());
}

TEST_F(ClientSetTest, testListenerOnRemoved)
{
    constexpr int num_of_entry = 5;
    boost::latch latch1(num_of_entry + 1);

    add_items(num_of_entry);
    set->add("done").get();

    auto registrationId =
      set
        ->add_item_listener(
          item_listener().on_removed(
            [&latch1](item_event&& item_event) { latch1.count_down(); }),
          true)
        .get();

    remove_items(num_of_entry);
    set->remove("done").get();
    ASSERT_OPEN_EVENTUALLY(latch1);

    EXPECT_TRUE(set->remove_item_listener(registrationId).get());
}

TEST_F(ClientSetTest, testIsEmpty)
{
    ASSERT_TRUE(set->is_empty().get());
    ASSERT_TRUE(set->add("item1").get());
    ASSERT_FALSE(set->is_empty().get());
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ReliableTopicTest : public ClientTest
{
protected:
    struct ListenerState
    {
        explicit ListenerState(int latch_count, int64_t start_sequence = -1)
          : latch1(latch_count)
          , latch_for_seq_id(latch_count)
          , latch_for_termination(latch_count)
          , latch_for_cancel(latch_count)
          , start_sequence(start_sequence)
        {
        }

        boost::latch latch1;
        boost::latch latch_for_seq_id;
        boost::latch latch_for_termination;
        boost::latch latch_for_cancel;
        int64_t start_sequence;
        std::vector<topic::message> messages;
        std::vector<int64_t> seq_ids;
    };

    topic::reliable_listener make_listener(std::shared_ptr<ListenerState> state,
                                           bool is_throw_exception = false,
                                           bool is_lvalue = false)
    {
        auto on_received = [state,
                            is_throw_exception](topic::message&& message) {
            state->messages.push_back(std::move(message));
            state->latch1.count_down();
            if (is_throw_exception) {
                BOOST_THROW_EXCEPTION(exception::cancellation(
                  "reliable_listener user_code::throw_exception", ""));
            }
        };

        auto on_store_sequence_id = [state](int64_t seq_no) {
            state->seq_ids.push_back(seq_no);
            state->latch_for_seq_id.count_down();
        };

        auto terminate_on_exception =
          [state](const exception::iexception& par_exception) -> bool {
            state->latch_for_termination.count_down();
            return true;
        };

        auto cancel_handler = [state]() -> bool {
            state->latch_for_cancel.count_down();
            return true;
        };

        if (is_lvalue) {
            topic::reliable_listener tmp_listener(false, state->start_sequence);
            return tmp_listener.on_received(std::move(on_received))
              .on_store_sequence_id(std::move(on_store_sequence_id))
              .terminate_on_exception(std::move(terminate_on_exception))
              .on_cancel(std::move(cancel_handler));
        } else {
            return topic::reliable_listener(false, state->start_sequence)
              .on_received(std::move(on_received))
              .on_store_sequence_id(std::move(on_store_sequence_id))
              .terminate_on_exception(std::move(terminate_on_exception))
              .on_cancel(std::move(cancel_handler));
        }
    }

protected:
    void TearDown() override
    {
        if (topic_) {
            topic_->destroy().get();
        }
    }

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        client = new hazelcast_client{ new_client(get_config()).get() };
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
            client = nullptr;
        }
        delete instance;

        instance = nullptr;
    }

    static HazelcastServer* instance;
    static hazelcast_client* client;
    std::shared_ptr<reliable_topic> topic_;
    std::string listener_id_;
};

HazelcastServer* ReliableTopicTest::instance = nullptr;
hazelcast_client* ReliableTopicTest::client = nullptr;

TEST_F(ReliableTopicTest, testBasics)
{
    ASSERT_NO_THROW(topic_ = client->get_reliable_topic("testBasics").get());
    ASSERT_EQ("testBasics", topic_->get_name());

    auto state = std::make_shared<ListenerState>(1);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    employee empl1("first", 20);
    ASSERT_NO_THROW(topic_->publish(empl1).get());

    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(1, state->messages.size());
    ASSERT_EQ("testBasics", state->messages[0].get_name());
    auto e = state->messages[0].get_message_object().get<employee>();
    ASSERT_TRUE(e.has_value());
    ASSERT_EQ(empl1, e.value());

    // remove listener
    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
    ASSERT_FALSE(topic_->remove_message_listener(listener_id_));

    ASSERT_OPEN_EVENTUALLY(state->latch_for_cancel);
}

TEST_F(ReliableTopicTest, testListenerSequence)
{
    ASSERT_NO_THROW(topic_ =
                      client->get_reliable_topic("testListenerSequence").get());

    employee empl1("first", 10);
    employee empl2("second", 20);

    ASSERT_NO_THROW(topic_->publish(empl1).get());
    ASSERT_NO_THROW(topic_->publish(empl2).get());

    auto state = std::make_shared<ListenerState>(1, 1);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(1, state->messages.size());
    auto e = state->messages[0].get_message_object().get<employee>();
    ASSERT_TRUE(e.has_value());
    ASSERT_EQ(empl2, e.value());

    // remove listener
    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));

    ASSERT_OPEN_EVENTUALLY(state->latch_for_cancel);
}

TEST_F(ReliableTopicTest, removeMessageListener_whenExisting)
{
    ASSERT_NO_THROW(
      topic_ =
        client->get_reliable_topic("removeMessageListener_whenExisting").get());

    employee empl1("first", 10);

    auto state = std::make_shared<ListenerState>(1);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    // remove listener
    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));

    ASSERT_NO_THROW(topic_->publish(empl1).get());

    ASSERT_EQ(boost::cv_status::timeout,
              state->latch1.wait_for(boost::chrono::seconds(2)));
    ASSERT_EQ(0, state->messages.size());

    ASSERT_OPEN_EVENTUALLY(state->latch_for_cancel);
}

TEST_F(ReliableTopicTest, removeMessageListener_whenNonExisting)
{
    ASSERT_NO_THROW(
      topic_ =
        client->get_reliable_topic("removeMessageListener_whenNonExisting")
          .get());

    // remove listener
    ASSERT_FALSE(topic_->remove_message_listener("abc"));
}

TEST_F(ReliableTopicTest, publishMultiple)
{
    ASSERT_NO_THROW(topic_ =
                      client->get_reliable_topic("publishMultiple").get());

    auto state = std::make_shared<ListenerState>(5);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    std::vector<std::string> items;
    for (int k = 0; k < 5; k++) {
        std::string item = std::to_string(k);
        topic_->publish(item).get();
        items.push_back(item);
    }

    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(5, state->messages.size());
    for (int k = 0; k < 5; k++) {
        const auto& msg = state->messages[k];
        auto val = msg.get_message_object().get<std::string>();
        ASSERT_TRUE(val.has_value());
        ASSERT_EQ(items[k], val.value());
    }

    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
}

TEST_F(ReliableTopicTest, testConfig)
{
    client_config clientConfig;
    clientConfig.get_network_config().add_address(
      address(remote_controller_address(), 5701));
    std::string topic_name("testConfig");
    config::reliable_topic_config relConfig(topic_name);
    relConfig.set_read_batch_size(2);
    clientConfig.add_reliable_topic_config(relConfig);

    auto& readedClientConfig =
      clientConfig.get_reliable_topic_config(topic_name);
    ASSERT_EQ(2, readedClientConfig.get_read_batch_size());
    ASSERT_EQ(topic_name, readedClientConfig.get_name());

    auto configClient = hazelcast::new_client(std::move(clientConfig)).get();

    ASSERT_NO_THROW(topic_ = configClient.get_reliable_topic(topic_name).get());

    auto state = std::make_shared<ListenerState>(5);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    std::vector<std::string> items;
    for (int k = 0; k < 5; k++) {
        std::string item = std::to_string(k);
        topic_->publish(item).get();
        items.push_back(item);
    }

    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(5, state->messages.size());
    for (int k = 0; k < 5; k++) {
        const auto& msg = state->messages[k];
        auto val = msg.get_message_object().get<std::string>();
        EXPECT_TRUE(val.has_value());
        EXPECT_EQ(items[k], val.value());
    }
    EXPECT_TRUE(topic_->remove_message_listener(listener_id_));
    topic_.reset();

    configClient.shutdown().get();
}

TEST_F(ReliableTopicTest, testConfigWithSetNetworkMethod)
{
    client_config clientConfig;
    auto curr_network_config = clientConfig.get_network_config();
    curr_network_config.add_address(address(remote_controller_address(), 5701));

    // To increase the code coverage, set_network_config method is used instead
    // of get_network_config
    clientConfig.set_network_config(curr_network_config);

    std::string topic_name(get_test_name());
    config::reliable_topic_config relConfig(topic_name);
    relConfig.set_read_batch_size(2);
    clientConfig.add_reliable_topic_config(relConfig);

    auto& readedClientConfig =
      clientConfig.get_reliable_topic_config(topic_name);
    ASSERT_EQ(2, readedClientConfig.get_read_batch_size());
    ASSERT_EQ(topic_name, readedClientConfig.get_name());

    auto configClient = hazelcast::new_client(std::move(clientConfig)).get();

    ASSERT_NO_THROW(topic_ = configClient.get_reliable_topic(topic_name).get());

    auto state = std::make_shared<ListenerState>(5);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    std::vector<std::string> items;
    for (int k = 0; k < 5; k++) {
        std::string item = std::to_string(k);
        topic_->publish(item).get();
        items.push_back(item);
    }

    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(5, state->messages.size());
    for (int k = 0; k < 5; k++) {
        const auto& msg = state->messages[k];
        auto val = msg.get_message_object().get<std::string>();
        ASSERT_TRUE(val.has_value());
        ASSERT_EQ(items[k], val.value());
    }
    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
    topic_.reset();

    configClient.shutdown().get();
}

TEST_F(ReliableTopicTest, testMessageFieldSetCorrectly)
{
    ASSERT_NO_THROW(
      topic_ =
        client->get_reliable_topic("testMessageFieldSetCorrectly").get());

    auto state = std::make_shared<ListenerState>(1);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    auto timeBeforePublish = std::chrono::system_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    topic_->publish<int>(3).get();
    auto timeAfterPublish = std::chrono::system_clock::now();
    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(1, state->messages.size());
    const auto& msg = state->messages[0];
    auto val = msg.get_message_object().get<int>();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ(3, val.value());

    ASSERT_LE(timeBeforePublish, msg.get_publish_time());
    ASSERT_GE(timeAfterPublish, msg.get_publish_time());
    ASSERT_EQ(topic_->get_name(), msg.get_source());
    ASSERT_EQ(nullptr, msg.get_publishing_member());

    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
}

TEST_F(ReliableTopicTest, testAlwaysStartAfterTail)
{
    ASSERT_NO_THROW(
      topic_ = client->get_reliable_topic("testAlwaysStartAfterTail").get());
    ASSERT_NO_THROW(topic_->publish(1).get());
    ASSERT_NO_THROW(topic_->publish(2).get());
    ASSERT_NO_THROW(topic_->publish(3).get());

    auto state = std::make_shared<ListenerState>(3);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    std::vector<int> expectedValues = { 4, 5, 6 };
    // spawn a thread for publishing new data
    std::thread([=]() {
        for (auto val : expectedValues) {
            topic_->publish(val).get();
        }
    }).detach();

    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(expectedValues.size(), state->messages.size());

    for (std::size_t i = 0; i < expectedValues.size(); i++) {
        auto received_val = state->messages[i].get_message_object().get<int>();
        auto expected_val = expectedValues[i];
        ASSERT_TRUE(received_val.has_value());
        ASSERT_EQ(expected_val, received_val.value());
    }

    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
}

TEST_F(ReliableTopicTest, testSequenceId)
{
    ASSERT_NO_THROW(topic_ =
                      client->get_reliable_topic("testSequenceId").get());

    int64_t start_seq = 0;
    int msg_count = 5;
    auto state = std::make_shared<ListenerState>(msg_count);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state)));

    for (int k = 0; k < 5; k++) {
        std::string item = std::to_string(k);
        topic_->publish(item).get();
    }

    ASSERT_OPEN_EVENTUALLY(state->latch_for_seq_id);
    ASSERT_EQ(msg_count, state->seq_ids.size());
    for (int k = 0; k < msg_count; k++) {
        auto curr_seq_id = state->seq_ids[k];
        ASSERT_EQ(curr_seq_id, start_seq + k);
    }

    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
}

TEST_F(ReliableTopicTest, testSequenceIdForLvalue)
{
    ASSERT_NO_THROW(
      topic_ = client->get_reliable_topic("testSequenceIdForLvalue").get());

    int64_t start_seq = 0;
    int msg_count = 5;
    auto state = std::make_shared<ListenerState>(msg_count);
    ASSERT_NO_THROW(listener_id_ = topic_->add_message_listener(
                      make_listener(state, false, true)));

    for (int k = 0; k < 5; k++) {
        std::string item = std::to_string(k);
        topic_->publish(item).get();
    }

    ASSERT_OPEN_EVENTUALLY(state->latch_for_seq_id);
    ASSERT_EQ(msg_count, state->seq_ids.size());
    for (int k = 0; k < msg_count; k++) {
        auto curr_seq_id = state->seq_ids[k];
        ASSERT_EQ(curr_seq_id, start_seq + k);
    }

    ASSERT_TRUE(topic_->remove_message_listener(listener_id_));
}

TEST_F(ReliableTopicTest, testTerminateCase)
{
    ASSERT_NO_THROW(topic_ =
                      client->get_reliable_topic("testTerminateCase").get());

    auto state = std::make_shared<ListenerState>(1);
    ASSERT_NO_THROW(listener_id_ =
                      topic_->add_message_listener(make_listener(state, true)));

    std::string item = std::to_string(0);
    ASSERT_NO_THROW(topic_->publish(item).get());

    ASSERT_OPEN_EVENTUALLY(state->latch_for_termination);
    ASSERT_OPEN_EVENTUALLY(state->latch_for_cancel);

    // listener is removed when the exception occured
}

TEST_F(ReliableTopicTest, testTerminateCaseForLValue)
{
    ASSERT_NO_THROW(
      topic_ = client->get_reliable_topic("testTerminateCaseForLValue").get());

    auto state = std::make_shared<ListenerState>(1);
    ASSERT_NO_THROW(listener_id_ = topic_->add_message_listener(
                      make_listener(state, true, true)));

    std::string item = std::to_string(0);
    ASSERT_NO_THROW(topic_->publish(item).get());

    ASSERT_OPEN_EVENTUALLY(state->latch_for_termination);
    ASSERT_OPEN_EVENTUALLY(state->latch_for_cancel);

    // listener is removed when the exception occured
}

} // namespace test
} // namespace client
} // namespace hazelcast

using namespace hazelcast::client;

namespace hazelcast {
namespace client {
namespace test {
namespace performance {
class SimpleMapTest : public ClientTest
{
protected:
    static const int THREAD_COUNT = 40;
    static const int ENTRY_COUNT = 10000;
    static const int VALUE_SIZE = 10;
    static const int STATS_SECONDS = 10;
    static const int GET_PERCENTAGE = 40;
    static const int PUT_PERCENTAGE = 40;

    class Stats
    {
    public:
        Stats()
          : get_count(0)
          , put_count(0)
          , remove_count(0)
        {
        }

        Stats(const Stats& rhs)
          : get_count(const_cast<Stats&>(rhs).get_count.load())
          , put_count(const_cast<Stats&>(rhs).put_count.load())
          , remove_count(const_cast<Stats&>(rhs).remove_count.load())
        {
        }

        Stats get_and_reset()
        {
            Stats newOne(*this);
            get_count = 0;
            put_count = 0;
            remove_count = 0;
            return newOne;
        }

        mutable std::atomic<int64_t> get_count;
        mutable std::atomic<int64_t> put_count;
        mutable std::atomic<int64_t> remove_count;

        void print() const
        {
            std::cerr << "Total = " << total() << ", puts = " << put_count
                      << " , gets = " << get_count
                      << " , removes = " << remove_count << std::endl;
        }

        int total() const
        {
            return (int)get_count + (int)put_count + (int)remove_count;
        }
    };

    class StatsPrinterTask
    {
    public:
        explicit StatsPrinterTask(Stats& stats)
          : stats_(stats)
        {
        }

        void run()
        {
            while (true) {
                try {
                    hazelcast::util::sleep((unsigned int)STATS_SECONDS);
                    const Stats statsNow = stats_.get_and_reset();
                    statsNow.print();
                    std::cerr << "Operations per Second : "
                              << statsNow.total() / STATS_SECONDS << std::endl;
                } catch (std::exception& e) {
                    std::cerr << e.what() << std::endl;
                }
            }
        }

        const std::string get_name() const { return "StatPrinterTask"; }

    private:
        Stats& stats_;
    };

    class Task
    {
    public:
        Task(Stats& stats,
             std::shared_ptr<imap> map,
             std::shared_ptr<logger> lg)
          : stats_(stats)
          , map_(map)
          , logger_(std::move(lg))
        {
        }

        void run()
        {
            std::vector<char> value(VALUE_SIZE);
            bool running = true;
            int getCount = 0;
            int putCount = 0;
            int removeCount = 0;

            int updateIntervalCount = 1000;
            while (running) {
                int key = rand() % ENTRY_COUNT;
                int operation = (rand() % 100);
                try {
                    if (operation < GET_PERCENTAGE) {
                        map_->get<int, std::vector<char>>(key).get();
                        ++getCount;
                    } else if (operation < GET_PERCENTAGE + PUT_PERCENTAGE) {
                        map_->put<int, std::vector<char>>(key, value).get();
                        ++putCount;
                    } else {
                        map_->remove<int, std::vector<char>>(key).get();
                        ++removeCount;
                    }
                    update_stats(
                      updateIntervalCount, getCount, putCount, removeCount);
                } catch (hazelcast::client::exception::io& e) {
                    HZ_LOG(*logger_,
                           warning,
                           std::string("[SimpleMapTest io_exception] ") +
                             e.what());
                } catch (
                  hazelcast::client::exception::hazelcast_client_not_active&
                    e) {
                    HZ_LOG(*logger_,
                           warning,
                           std::string("[SimpleMapTest::run] ") + e.what());
                } catch (hazelcast::client::exception::iexception& e) {
                    HZ_LOG(*logger_,
                           warning,
                           std::string("[SimpleMapTest::run] ") + e.what());
                } catch (...) {
                    HZ_LOG(*logger_,
                           warning,
                           "[SimpleMapTest:run] unknown exception!");
                    running = false;
                    throw;
                }
            }
        }

        const std::string get_name() { return "SimpleMapTest Task"; }

    private:
        void update_stats(int update_interval_count,
                          int& get_count,
                          int& put_count,
                          int& remove_count) const
        {
            if ((get_count + put_count + remove_count) %
                  update_interval_count ==
                0) {
                int64_t current = stats_.get_count;
                stats_.get_count = current + get_count;
                get_count = 0;

                current = stats_.put_count;
                stats_.put_count = current + put_count;
                put_count = 0;

                current = stats_.remove_count;
                stats_.remove_count = current + remove_count;
                remove_count = 0;
            }
        }

        Stats& stats_;
        std::shared_ptr<imap> map_;
        std::shared_ptr<logger> logger_;
    };

    static void start(const HazelcastServer& server)
    {
        std::cerr << "Starting Test with  " << std::endl;
        std::cerr << "      Thread Count: " << THREAD_COUNT << std::endl;
        std::cerr << "       Entry Count: " << ENTRY_COUNT << std::endl;
        std::cerr << "        Value Size: " << VALUE_SIZE << std::endl;
        std::cerr << "    Get Percentage: " << GET_PERCENTAGE << std::endl;
        std::cerr << "    Put Percentage: " << PUT_PERCENTAGE << std::endl;
        std::cerr << " Remove Percentage: "
                  << (100 - (PUT_PERCENTAGE + GET_PERCENTAGE)) << std::endl;
        client_config clientConfig;
        clientConfig.set_property(client_properties::PROP_HEARTBEAT_TIMEOUT,
                                  "10");
        auto member = server.get_member();
        clientConfig.get_connection_strategy_config()
          .get_retry_config()
          .set_cluster_connect_timeout(std::chrono::seconds(10));
        clientConfig.get_network_config().add_address(
          address(member.host, member.port));

        Stats stats;
        auto lg = std::make_shared<logger>("SimpleMapTest",
                                           "SimpleMapTest",
                                           logger::level::finest,
                                           logger::default_handler);

        auto monitor = std::async([&]() { StatsPrinterTask(stats).run(); });

        auto hazelcastClient = new_client(std::move(clientConfig)).get();

        auto map = hazelcastClient.get_map("cppDefault").get();

        std::vector<std::future<void>> futures;
        for (int i = 0; i < THREAD_COUNT; i++) {
            futures.push_back(
              std::async([&]() { Task(stats, map, lg).run(); }));
        }

        monitor.wait();

        hazelcastClient.shutdown().get();
    }
};

TEST_F(SimpleMapTest, DISABLED_testThroughput)
{
    HazelcastServer server(default_server_factory());

    start(server);
}

} // namespace performance
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class IssueTest : public ClientTest
{
public:
    IssueTest();

protected:
    boost::latch latch1_;
    boost::latch latch2_;
    entry_listener issue864_map_listener_;
};

IssueTest::IssueTest()
  : latch1_(1)
  , latch2_(1)
  , issue864_map_listener_()
{
    issue864_map_listener_
      .on_added([this](entry_event&& event) {
          auto key = event.get_key().get<int>().value();
          ASSERT_TRUE(1 == key || 2 == key);
          if (key == 1) {
              // The received event should be the addition of key value: 1, 10
              ASSERT_EQ(10, event.get_value().get<int>().value());
              this->latch1_.count_down();
          } else {
              // The received event should be the addition of key value: 2, 20
              ASSERT_EQ(20, event.get_value().get<int>().value());
              this->latch2_.try_count_down();
          }
      })
      .on_updated([this](entry_event&& event) {
          ASSERT_EQ(2, event.get_key().get<int>().value());
          ASSERT_EQ(20, event.get_value().get<int>().value());
          this->latch1_.count_down();
      });
}

TEST_F(IssueTest, testOperationRedo_smartRoutingDisabled)
{
    HazelcastServer hz1(default_server_factory());
    HazelcastServer hz2(default_server_factory());

    client_config clientConfig(get_config());
    clientConfig.set_redo_operation(true);
    clientConfig.get_network_config().set_smart_routing(false);

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    auto map = client.get_map("m").get();
    int expected = 1000;
    std::thread t;
    for (int i = 0; i < expected; i++) {
        if (i == 5) {
            t = std::thread([&]() { hz1.shutdown(); });
        }
        map->put(i, i).get();
    }
    t.join();
    ASSERT_EQ(expected, map->size().get());

    client.shutdown().get();
}

// The client can get an event before it knows the member that sent it, and
// after that member has left.
TEST_F(IssueTest, events_of_an_unknown_member_should_be_delivered)
{
    HazelcastServer server(default_server_factory());
    hazelcast_client client{ new_client(get_config()).get() };
    spi::ClientContext context(client);
    auto unknown = context.random_uuid();
    std::vector<boost::uuids::uuid> members;

    impl::item_event_handler<protocol::codec::set_addlistener_handler>
      item_handler("my_set",
                   context.get_logger(),
                   context.get_client_cluster_service(),
                   context.get_serialization_service(),
                   item_listener()
                     .on_added([&members](item_event&& event) {
                         members.push_back(event.get_member().get_uuid());
                     })
                     .on_removed([&members](item_event&& event) {
                         members.push_back(event.get_member().get_uuid());
                     }),
                   true);
    boost::optional<serialization::pimpl::data> item(
      context.get_serialization_service().to_data(1));
    EXPECT_NO_THROW(item_handler.handle_item(
      item, unknown, static_cast<int32_t>(item_event_type::ADDED)));
    EXPECT_NO_THROW(item_handler.handle_item(
      item, unknown, static_cast<int32_t>(item_event_type::REMOVED)));

    impl::EntryEventHandler<protocol::codec::map_addentrylistener_handler>
      entry_handler("my_map",
                    context.get_client_cluster_service(),
                    context.get_serialization_service(),
                    entry_listener()
                      .on_map_cleared([&members](map_event&& event) {
                          members.push_back(event.get_member().get_uuid());
                      })
                      .on_map_evicted([&members](map_event&& event) {
                          members.push_back(event.get_member().get_uuid());
                      }),
                    true,
                    context.get_logger());
    for (auto type :
         { entry_event::type::CLEAR_ALL, entry_event::type::EVICT_ALL }) {
        EXPECT_NO_THROW(entry_handler.handle_entry(boost::none,
                                                   boost::none,
                                                   boost::none,
                                                   boost::none,
                                                   static_cast<int32_t>(type),
                                                   unknown,
                                                   1));
    }

    EXPECT_EQ(std::vector<boost::uuids::uuid>(4, unknown), members);
    client.shutdown().get();
}

class replicated_map_event_test : public ClientTest
{
protected:
    using handler_t = protocol::codec::replicatedmap_addentrylistener_handler;

    static std::shared_ptr<handler_t> create_handler(
      spi::ClientContext& context,
      const std::string& name,
      entry_listener&& listener)
    {
        return std::make_shared<replicated_map::EntryEventHandler<handler_t>>(
          name,
          context.get_client_cluster_service(),
          context.get_serialization_service(),
          std::move(listener),
          context.get_logger());
    }

    static void fire_clear_event(handler_t& handler, boost::uuids::uuid member)
    {
        handler.handle_entry(boost::none,
                             boost::none,
                             boost::none,
                             boost::none,
                             static_cast<int32_t>(entry_event::type::CLEAR_ALL),
                             member,
                             1);
    }
};

TEST_F(replicated_map_event_test,
       clear_event_of_an_unknown_member_should_be_delivered)
{
    HazelcastServer server(default_server_factory());
    hazelcast_client client{ new_client(get_config()).get() };
    spi::ClientContext context(client);
    auto unknown = context.random_uuid();
    const std::string name("my_map");
    std::vector<boost::uuids::uuid> members;
    auto handler = create_handler(
      context,
      name,
      entry_listener().on_map_cleared([&members](map_event&& event) {
          members.push_back(event.get_member().get_uuid());
      }));

    EXPECT_NO_THROW(fire_clear_event(*handler, unknown));

    EXPECT_EQ(std::vector<boost::uuids::uuid>(1, unknown), members);
    client.shutdown().get();
}

// The proxy, and the name in it, can be gone when an event is handled.
TEST_F(replicated_map_event_test, handler_should_keep_the_name_of_the_map)
{
    HazelcastServer server(default_server_factory());
    hazelcast_client client{ new_client(get_config()).get() };
    spi::ClientContext context(client);
    std::string name("my_map");
    std::string name_of_event;
    auto handler = create_handler(
      context,
      name,
      entry_listener().on_map_cleared([&name_of_event](map_event&& event) {
          name_of_event = event.get_name();
      }));

    name = "freed!";
    EXPECT_NO_THROW(fire_clear_event(*handler, context.random_uuid()));

    EXPECT_EQ("my_map", name_of_event);
    client.shutdown().get();
}

TEST_F(IssueTest, testListenerSubscriptionOnSingleServerRestart)
{
    HazelcastServer server(default_server_factory());

    // Start a client
    client_config clientConfig = get_config();
    clientConfig.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(10));

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    // Get a map
    auto map = client.get_map("IssueTest_map").get();

    // Subscribe client to entry added event
    map->add_entry_listener(std::move(issue864_map_listener_), true).get();

    // Put a key, value to the map
    ASSERT_FALSE(map->put(1, 10).get().has_value());

    ASSERT_OPEN_EVENTUALLY(latch1_);

    // Restart the server
    ASSERT_TRUE(server.shutdown());
    HazelcastServer server2(default_server_factory());

    // Verify that the listener receives a 2nd entry. The client registers it
    // again after it has connected, and an entry that is put earlier sends no
    // event, so put it until the event comes. Only a new key sends an added
    // event, so delete it first.
    auto received = boost::cv_status::timeout;
    for (int i = 0; i < 1200 && received == boost::cv_status::timeout; ++i) {
        map->delete_entry(2).get();
        map->put(2, 20).get();
        received = latch2_.wait_for(boost::chrono::milliseconds(100));
    }
    ASSERT_EQ(boost::cv_status::no_timeout, received);

    // Shut down the server
    ASSERT_TRUE(server2.shutdown());

    client.shutdown().get();
}

TEST_F(IssueTest, ringbuffer_should_ask_again_for_its_capacity_after_a_failure)
{
    auto config = get_config();
    config.set_property("hazelcast.client.invocation.timeout.seconds", "1");
    std::unique_ptr<HazelcastServer> server(
      new HazelcastServer(default_server_factory()));
    auto client = new_client(std::move(config)).get();
    auto rb = client.get_ringbuffer("ring").get();
    server->terminate();
    ASSERT_ANY_THROW(rb->capacity().get());

    server.reset(new HazelcastServer(default_server_factory()));
    int64_t capacity = 0;
    for (int i = 0; i < 60 && capacity == 0; ++i) {
        try {
            capacity = rb->capacity().get();
        } catch (const exception::iexception&) {
            // Not connected yet
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    }
    ASSERT_LT(0, capacity);
    client.shutdown().get();
}

TEST_F(IssueTest, testIssue221)
{
    // start a server
    HazelcastServer server(default_server_factory());

    // start a client
    auto config = get_config();
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(3));
    hazelcast_client client{ new_client(std::move(config)).get() };

    auto map = client.get_map("Issue221_test_map").get();

    server.shutdown();

    ASSERT_THROW((map->get<int, int>(1).get()),
                 exception::hazelcast_client_not_active);

    client.shutdown().get();
}

TEST_F(IssueTest, near_cached_maps_should_be_created_with_one_free_user_thread)
{
    HazelcastServer server(default_server_factory());
    // The client uses it until it is destroyed
    boost::latch release(1);
    auto config = get_config();
    config.set_executor_pool_size(2);
    config.add_near_cache_config(config::near_cache_config("near_map"));
    config.add_near_cache_config(config::near_cache_config("near_replicated"));
    auto client = new_client(std::move(config)).get();
    // The client cannot be destroyed while its thread waits
    std::shared_ptr<void> release_at_exit(
      nullptr, [&release](void*) { release.try_count_down(); });
    spi::ClientContext context(client);
    context.get_client_execution_service().get_user_executor().submit(
      [&release]() { release.wait(); });

    // The other thread initializes the maps. It waits for the registration of
    // the invalidation listener, which has to end without a user thread.
    auto map = client.get_map("near_map");
    auto replicated_map = client.get_replicated_map("near_replicated");
    auto map_status = map.wait_for(boost::chrono::seconds(60));
    auto replicated_map_status =
      replicated_map.wait_for(boost::chrono::seconds(60));
    release.try_count_down();

    ASSERT_EQ(boost::future_status::ready,
              client.shutdown().wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(boost::future_status::ready, map_status);
    ASSERT_EQ(boost::future_status::ready, replicated_map_status);
    ASSERT_NO_THROW(map.get());
    ASSERT_NO_THROW(replicated_map.get());
}

TEST_F(IssueTest, client_should_reconnect_while_all_user_threads_wait_for_calls)
{
    constexpr int USER_THREADS = 2;
    std::unique_ptr<HazelcastServer> server(
      new HazelcastServer(default_server_factory()));
    auto config = get_config();
    config.set_executor_pool_size(USER_THREADS);
    auto client = new_client(std::move(config)).get();
    auto disconnected = std::make_shared<boost::latch>(1);
    client.add_lifecycle_listener(lifecycle_listener().on_disconnected(
      [disconnected]() { disconnected->try_count_down(); }));
    auto map = client.get_map("map").get();
    auto waiting = std::make_shared<boost::latch>(USER_THREADS);
    auto go = std::make_shared<boost::latch>(1);
    auto ended = std::make_shared<boost::latch>(USER_THREADS);
    spi::ClientContext context(client);
    for (int i = 0; i < USER_THREADS; ++i) {
        context.get_client_execution_service().get_user_executor().submit(
          [=]() {
              waiting->count_down();
              go->wait();
              EXPECT_NO_THROW((map->get<int, int>(1).get()));
              ended->count_down();
          });
    }
    ASSERT_OPEN_EVENTUALLY(*waiting);

    EXPECT_TRUE(server->shutdown());
    EXPECT_EQ(boost::cv_status::no_timeout,
              disconnected->wait_for(boost::chrono::seconds(60)));
    // The calls start when there is no connection
    go->count_down();
    server.reset(new HazelcastServer(default_server_factory()));

    // The calls would end with an exception after two minutes
    EXPECT_EQ(boost::cv_status::no_timeout,
              ended->wait_for(boost::chrono::seconds(60)));
}

TEST_F(IssueTest, listener_should_be_added_and_removed_with_no_free_user_thread)
{
    HazelcastServer server(default_server_factory());
    // The client uses it until it is destroyed
    boost::latch release(1);
    auto config = get_config();
    config.set_executor_pool_size(1);
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map("my_map").get();
    // The client cannot be destroyed while its thread waits
    std::shared_ptr<void> release_at_exit(
      nullptr, [&release](void*) { release.try_count_down(); });
    spi::ClientContext context(client);
    context.get_client_execution_service().get_user_executor().submit(
      [&release]() { release.wait(); });

    auto added = map->add_entry_listener(entry_listener(), false);
    auto added_status = added.wait_for(boost::chrono::seconds(60));
    if (added_status != boost::future_status::ready) {
        release.try_count_down();
    }
    auto removed = map->remove_entry_listener(added.get());
    auto removed_status = removed.wait_for(boost::chrono::seconds(60));
    release.try_count_down();

    ASSERT_EQ(boost::future_status::ready,
              client.shutdown().wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(boost::future_status::ready, added_status);
    ASSERT_EQ(boost::future_status::ready, removed_status);
    ASSERT_TRUE(removed.get());
}

TEST_F(IssueTest, listener_should_be_removed_at_the_limit_of_concurrent_calls)
{
    HazelcastServer server(default_server_factory());
    auto config = get_config();
    config.set_property("hazelcast.client.max.concurrent.invocations", "1");
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map("my_map").get();
    auto queue = client.get_queue("never-offered-to").get();
    auto id = map->add_entry_listener(entry_listener(), false).get();

    // The one call that is allowed, it does not end before the shutdown. A call
    // that the client makes for itself can have the place for a moment.
    boost::future<boost::optional<int>> take;
    for (int i = 0; i < 6000 && !take.valid(); ++i) {
        try {
            take = queue->take<int>();
        } catch (const exception::hazelcast_overload&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    ASSERT_TRUE(take.valid());
    auto removed = map->remove_entry_listener(id);

    ASSERT_EQ(boost::future_status::ready,
              removed.wait_for(boost::chrono::seconds(60)));
    ASSERT_TRUE(removed.get());
    client.shutdown().get();
}

TEST_F(IssueTest, new_id_tells_that_the_limit_of_concurrent_calls_is_reached)
{
    HazelcastServer server(default_server_factory());
    auto config = get_config();
    config.set_property("hazelcast.client.max.concurrent.invocations", "1");
    config.set_property("hazelcast.client.invocation.backoff.timeout.millis",
                        "0");
    auto client = new_client(std::move(config)).get();
    auto queue = client.get_queue("never-offered-to").get();
    auto ids = client.get_flake_id_generator("ids").get();

    // The one call that is allowed, it does not end before the shutdown. A call
    // that the client makes for itself can have the place for a moment.
    boost::future<boost::optional<int>> take;
    for (int i = 0; i < 6000 && !take.valid(); ++i) {
        try {
            take = queue->take<int>();
        } catch (const exception::hazelcast_overload&) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    ASSERT_TRUE(take.valid());

    auto id = ids->new_id();
    ASSERT_EQ(boost::future_status::ready,
              id.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(id.get(), exception::hazelcast_overload);
    client.shutdown().get();
}

TEST_F(IssueTest, issue_888)
{
    // start a server
    HazelcastServer server(default_server_factory());

    auto hz = hazelcast::new_client().get();
    auto map = hz.get_map("testmap").get();
    map->put<std::string, std::string>("12", "hello").get();
    map->put<std::string, std::string>("23", "world").get();
    map->put<std::string, std::string>("34", "!!!!").get();

    std::vector<std::string> myKeys{ "12", "34" };

    auto v = map
               ->entry_set<std::string, std::string>(query::in_predicate(
                 hz, query::query_constants::KEY_ATTRIBUTE_NAME, myKeys))
               .get();

    ASSERT_EQ(2, v.size());

    ASSERT_NO_THROW(map
                      ->remove_all(query::in_predicate(
                        hz, query::query_constants::KEY_ATTRIBUTE_NAME, myKeys))
                      .get());
    hz.shutdown().get();
}

TEST_F(IssueTest,
       invocation_should_not_block_indefinitely_during_client_shutdown)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    auto map = hz.get_map("my_map").get();

    ASSERT_NO_THROW(map->put(1, 5).get());

    std::thread t([&]() { hz.shutdown(); });

    try {
        int i = 0;
        while (true) {
            map->put(++i, 5).get();
        }
    } catch (std::exception&) {
        // ignore
    }

    try {
        map->put(10, 5).get();
    } catch (std::exception&) {
        // ignore
    }

    t.join();
    hz.shutdown().get();
}

/// The destroyed objects are dropped while their calls are in flight
class destroyed_object_test : public ClientTest
{
protected:
    destroyed_object_test()
      : server_(default_server_factory())
      , client_(connect())
    {
    }

    static hazelcast_client connect()
    {
        auto config = get_config();
        // One thread receives all responses and also handles them
        config.set_property(client_properties::IO_THREAD_COUNT, "1");
        config.set_property(client_properties::RESPONSE_THREAD_COUNT, "0");
        config::near_cache_config near_cache("replicated");
        // Without a listener, whose removal needs a response
        near_cache.set_invalidate_on_change(false);
        config.add_near_cache_config(near_cache);
        return new_client(std::move(config)).get();
    }

    ~destroyed_object_test() override
    {
        // If the test ended early
        release_->try_count_down();
        client_.shutdown().get();
    }

    /// No response is handled until release_the_responses
    void hold_the_responses_back()
    {
        auto held = std::make_shared<boost::latch>(1);
        auto release = release_;
        spi::ClientContext context(client_);
        auto request = protocol::codec::client_ping_encode();
        spi::impl::ClientInvocation::invoke(
          spi::impl::ClientInvocation::create(context, request, ""),
          spi::impl::make_handled_result<void>(
            [held, release](protocol::ClientMessage&) {
                held->count_down();
                release->wait();
            },
            [](const boost::exception_ptr&) {}));
        held->wait();
    }

    void release_the_responses() { release_->count_down(); }

    /// The destroy() can overtake the call at the member. For a counter that is
    /// gone the member then answers that its state is lost.
    template<typename T>
    static void expect_a_result(boost::future<T>& f)
    {
        ASSERT_EQ(boost::future_status::ready,
                  f.wait_for(boost::chrono::seconds(60)));
        try {
            f.get();
        } catch (const exception::distributed_object_destroyed&) {
        } catch (const exception::consistency_lost&) {
        } catch (const std::exception& e) {
            ADD_FAILURE() << e.what();
        }
    }

    HazelcastServer server_;
    hazelcast_client client_;
    std::shared_ptr<boost::latch> release_{ std::make_shared<boost::latch>(1) };
};

TEST_F(destroyed_object_test, stays_while_its_calls_use_it)
{
    auto counter = client_.get_pn_counter("counter").get();
    counter->add_and_get(1).get();
    auto generator = client_.get_flake_id_generator("generator").get();
    hold_the_responses_back();

    auto value = counter->get();
    auto sum = counter->add_and_get(1);
    auto id = generator->new_id();
    auto counter_destroyed = counter->destroy();
    auto generator_destroyed = generator->destroy();
    std::weak_ptr<pn_counter> weak_counter = counter;
    std::weak_ptr<flake_id_generator> weak_generator = generator;
    counter.reset();
    generator.reset();
    EXPECT_FALSE(weak_counter.expired());
    EXPECT_FALSE(weak_generator.expired());
    release_the_responses();

    expect_a_result(value);
    expect_a_result(sum);
    expect_a_result(id);
    // The futures hold what follows a call, and that holds the object
    value = {};
    sum = {};
    id = {};
    ASSERT_TRUE_EVENTUALLY(weak_counter.expired());
    ASSERT_TRUE_EVENTUALLY(weak_generator.expired());
}

// It is AddressSanitizer that reports a use of the object.
TEST_F(destroyed_object_test, is_not_needed_to_deserialize_a_result)
{
    client_.get_map("map").get()->put<int, std::string>(1, "value").get();
    client_.get_queue("queue").get()->offer(std::string("value")).get();
    client_.get_ringbuffer("ringbuffer").get()->add(std::string("value")).get();
    client_.get_ringbuffer("ringbuffer").get()->read_many(0, 1, 1).get();
    hold_the_responses_back();

    std::vector<boost::future<void>> destroyed;
    boost::future<boost::optional<std::string>> value, element;
    boost::future<std::vector<std::string>> values;
    boost::future<rb::read_result_set> items;
    {
        auto map = client_.get_map("map").get();
        value = map->get<int, std::string>(1);
        values = map->values<std::string>();
        destroyed.push_back(map->destroy());
        auto queue = client_.get_queue("queue").get();
        element = queue->poll<std::string>();
        destroyed.push_back(queue->destroy());
        auto ringbuffer = client_.get_ringbuffer("ringbuffer").get();
        // Does not wait for an item if the ringbuffer is a new one
        items = ringbuffer->read_many(0, 0, 1);
        destroyed.push_back(ringbuffer->destroy());
    }
    release_the_responses();

    expect_a_result(value);
    expect_a_result(values);
    expect_a_result(element);
    expect_a_result(items);
}

// It is AddressSanitizer that reports a use of the object.
TEST_F(destroyed_object_test, replicated_map_puts_a_value_into_its_near_cache)
{
    auto map = client_.get_replicated_map("replicated").get();
    map->put<int, std::string>(1, "value").get();
    hold_the_responses_back();

    auto value = map->get<int, std::string>(1);
    auto destroyed = map->destroy();
    map.reset();
    release_the_responses();

    expect_a_result(value);
}

// It is AddressSanitizer that reports a use of the object.
TEST_F(destroyed_object_test, is_not_needed_to_read_a_page)
{
    auto map = client_.get_map("paged").get();
    for (int i = 0; i < 5; ++i) {
        map->put<int, std::string>(i, "value").get();
    }
    auto for_keys = map->new_paging_predicate<int, std::string>(3);
    auto for_values = map->new_paging_predicate<int, std::string>(3);
    auto for_entries = map->new_paging_predicate<int, std::string>(3);
    hold_the_responses_back();

    auto keys = map->key_set(for_keys);
    auto values = map->values(for_values);
    auto entries = map->entry_set(for_entries);
    auto destroyed = map->destroy();
    map.reset();
    release_the_responses();

    expect_a_result(keys);
    expect_a_result(values);
    expect_a_result(entries);
}

// Destroys the last copy of a client, on a thread that the test can give up.
// A thread of the client runs `in_shutdown` before the shutdown ends.
static boost::future<void>
drop_last_copy(std::unique_ptr<hazelcast_client> client,
               std::function<void()> in_shutdown)
{
    auto dropped = std::make_shared<boost::promise<void>>();
    auto result = dropped->get_future();
    spi::ClientContext context(*client);

    client->add_lifecycle_listener(
      lifecycle_listener().on_shutting_down([=]() mutable {
          try {
              context.get_hazelcast_client_implementation();
          } catch (std::bad_weak_ptr&) {
              // Going on could abort the process, and all tests with it. Fail
              // the test and leave this thread and the client behind.
              dropped->set_exception(boost::current_exception());
              for (;;) {
                  std::this_thread::sleep_for(std::chrono::hours(1));
              }
          }
          context.get_client_execution_service().execute(in_shutdown);
      }));

    // What it holds must not outlive the client
    in_shutdown = nullptr;

    auto last_copy = client.release();
    std::thread([=]() {
        delete last_copy;
        dropped->set_value();
    }).detach();

    return result;
}

TEST_F(IssueTest, dropping_the_last_copy_should_shut_down_with_reconnect_off)
{
    HazelcastServer server(default_server_factory());
    client_config config;
    config.get_connection_strategy_config().set_reconnect_mode(
      config::client_connection_strategy_config::OFF);
    auto shuts_itself_down = std::make_shared<std::atomic<bool>>(false);
    config.get_logger_config().handler([=](const std::string&,
                                           const std::string&,
                                           logger::level,
                                           const std::string& message) {
        if (message.find("RECONNECT MODE is off") != std::string::npos) {
            *shuts_itself_down = true;
        }
    });
    std::unique_ptr<hazelcast_client> hz(
      new hazelcast_client(new_client(std::move(config)).get()));
    // the client keeps the listener, and so this object, until it is destroyed
    auto shut_down = std::make_shared<std::atomic<bool>>(false);
    hz->add_lifecycle_listener(
      lifecycle_listener().on_shutdown([shut_down]() { *shut_down = true; }));
    auto queue = hz->get_queue("empty_queue").get();
    auto call_in_flight = queue->take<int>();

    auto dropped = drop_last_copy(std::move(hz), []() {});

    ASSERT_EQ(boost::future_status::ready,
              dropped.wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(dropped.get());
    ASSERT_TRUE(*shut_down);
    ASSERT_EQ(1, shut_down.use_count());
    // The last connection was closed by the shutdown, not lost
    ASSERT_FALSE(*shuts_itself_down);
    ASSERT_EQ(boost::future_status::ready,
              call_in_flight.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(call_in_flight.get(), exception::hazelcast_client_not_active);
}

TEST_F(IssueTest, the_future_of_new_client_keeps_no_copy_of_the_client)
{
    HazelcastServer server(default_server_factory());
    // The shared state of the future lives as long as this object. Without it,
    // the thread that new_client() started keeps the state until it ends,
    // which is soon after the client is there, but not at a time that a test
    // can choose.
    auto created = new_client();
    auto shut_down = std::make_shared<std::atomic<bool>>(false);
    {
        hazelcast_client hz(created.get());
        hz.add_lifecycle_listener(lifecycle_listener().on_shutdown(
          [shut_down]() { *shut_down = true; }));
    }

    // It was the only copy, so its destructor has shut the client down
    ASSERT_TRUE(*shut_down);
}

TEST_F(IssueTest, dropping_the_last_copy_should_shut_down_while_reconnecting)
{
    HazelcastServer server(default_server_factory());
    auto disconnected = std::make_shared<boost::latch>(1);
    std::unique_ptr<hazelcast_client> hz(
      new hazelcast_client(new_client().get()));
    hz->add_lifecycle_listener(lifecycle_listener().on_disconnected(
      [disconnected]() { disconnected->try_count_down(); }));
    spi::ClientContext context(*hz);
    auto connection =
      context.get_connection_manager().get_active_connections().at(0);
    ASSERT_TRUE(server.shutdown());
    ASSERT_OPEN_EVENTUALLY(*disconnected);

    // An urgent call, as the registration of a listener on a new connection
    auto urgent_call =
      std::make_shared<boost::future<protocol::ClientMessage>>();
    auto invoke = [=, connection = std::move(connection)]() mutable {
        auto request = protocol::codec::client_ping_encode();
        *urgent_call =
          spi::impl::ClientInvocation::create(context, request, "", connection)
            ->invoke_urgent();
    };
    auto dropped = drop_last_copy(std::move(hz), std::move(invoke));

    ASSERT_EQ(boost::future_status::ready,
              dropped.wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(dropped.get());
    ASSERT_EQ(boost::future_status::ready,
              urgent_call->wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(urgent_call->get(), exception::hazelcast_client_not_active);
}

// The last copy of a client, which a thread of the client drops
struct last_copy
{
    explicit last_copy(client_config config)
      : client(new hazelcast_client(new_client(std::move(config)).get()))
    {
        // the client keeps the listener, and so this object
        auto held_by_client = std::make_shared<int>(0);
        client_alive = held_by_client;
        client->add_lifecycle_listener(
          lifecycle_listener().on_starting([held_by_client]() {}));
    }

    void drop()
    {
        // What the test thread still holds must not outlive the client. With a
        // limit: the test thread itself gets here if the client did not leave
        // the call to one of its threads, and then nobody would open the latch.
        released.wait_for(boost::chrono::seconds(60));
        waited_for = client->get_lifecycle_service().running_in_this_thread();
        if (waited_for) {
            client.reset();
        } else {
            // The test fails. If this is a thread of the client all the same,
            // the shutdown would wait for it, so another thread drops the copy.
            std::thread([](std::unique_ptr<hazelcast_client>) {},
                        std::move(client))
              .detach();
        }
        dropped.count_down();
    }

    std::unique_ptr<hazelcast_client> client;
    std::weak_ptr<int> client_alive;
    // the test thread no longer uses anything of the client
    boost::latch released{ 1 };
    boost::latch dropped{ 1 };
    // if the shutdown of the client waits for the thread that called drop()
    std::atomic<bool> waited_for{ false };
    // if drop() was called by a thread that delivers responses
    std::atomic<bool> on_response_thread{ false };
};

static void
assert_client_goes_away(const std::shared_ptr<last_copy>& copy)
{
    copy->released.try_count_down();
    ASSERT_EQ(boost::cv_status::no_timeout,
              copy->dropped.wait_for(boost::chrono::seconds(60)));
    ASSERT_TRUE(copy->waited_for);
    ASSERT_TRUE_EVENTUALLY(copy->client_alive.expired());
}

TEST_F(IssueTest, last_copy_can_be_dropped_on_a_thread_of_the_client)
{
    HazelcastServer server(default_server_factory());
    using copy_ptr = std::shared_ptr<last_copy>;
    std::vector<std::pair<std::string, std::function<void(copy_ptr)>>> threads{
        { "user executor, with a continuation",
          [](copy_ptr copy) {
              auto queue = copy->client->get_queue("empty_queue").get();
              queue->take<int>().then(
                boost::launch::sync,
                [copy](boost::future<boost::optional<int>>) { copy->drop(); });
              queue->offer(1).get();
          } },
        { "event executor, with a listener",
          [](copy_ptr copy) {
              auto queue = copy->client->get_queue("queue").get();
              queue
                ->add_item_listener(item_listener().on_added(
                                      [copy](item_event&&) { copy->drop(); }),
                                    false)
                .get();
              queue->offer(1).get();
          } },
        { "internal executor",
          [](copy_ptr copy) {
              spi::ClientContext context(*copy->client);
              context.get_client_execution_service().execute(
                [copy]() { copy->drop(); });
          } },
        { "IO thread",
          [](copy_ptr copy) {
              spi::ClientContext context(*copy->client);
              auto connection =
                context.get_connection_manager().get_active_connections().at(0);
              boost::asio::post(connection->get_socket().get_executor(),
                                [copy]() { copy->drop(); });
          } },
        // A response handler runs on the thread that delivers the response. A
        // continuation would not do: it runs on the user executor.
        { "response thread",
          [](copy_ptr copy) {
              spi::ClientContext context(*copy->client);
              auto request = protocol::codec::client_ping_encode();
              spi::impl::ClientInvocation::invoke(
                spi::impl::ClientInvocation::create(context, request, ""),
                spi::impl::make_handled_result<void>(
                  [copy](protocol::ClientMessage&) {
                      copy->on_response_thread =
                        spi::ClientContext(*copy->client)
                          .get_invocation_service()
                          .running_in_this_thread();
                      copy->drop();
                  },
                  [](const boost::exception_ptr&) {}));
          } }
    };

    for (auto& thread : threads) {
        SCOPED_TRACE(thread.first);
        const bool is_for_response_thread = thread.first == "response thread";
        client_config config;
        if (is_for_response_thread) {
            // Otherwise the thread that reads the connection delivers the
            // response of a client that nothing else uses
            config.set_property(client_properties::RESPONSE_THREAD_DYNAMIC,
                                "false");
        }
        auto copy = std::make_shared<last_copy>(std::move(config));
        thread.second(copy);
        ASSERT_NO_FATAL_FAILURE(assert_client_goes_away(copy));
        ASSERT_EQ(is_for_response_thread, copy->on_response_thread);
    }
}

TEST_F(IssueTest, last_copy_can_be_dropped_in_a_listener_when_it_reconnects)
{
    std::unique_ptr<HazelcastServer> server(
      new HazelcastServer(default_server_factory()));
    auto copy = std::make_shared<last_copy>(client_config());
    copy->client->add_lifecycle_listener(
      lifecycle_listener().on_connected([copy]() { copy->drop(); }));

    ASSERT_TRUE(server->shutdown());
    server.reset(new HazelcastServer(default_server_factory()));

    assert_client_goes_away(copy);
}

TEST_F(IssueTest, last_copy_can_be_dropped_while_the_client_shuts_itself_down)
{
    for (bool completed : { false, true }) {
        SCOPED_TRACE(completed ? "SHUTDOWN" : "SHUTTING_DOWN");
        HazelcastServer server(default_server_factory());
        client_config config;
        config.get_connection_strategy_config().set_reconnect_mode(
          config::client_connection_strategy_config::OFF);
        auto copy = std::make_shared<last_copy>(std::move(config));
        lifecycle_listener listener;
        if (completed) {
            listener.on_shutdown([copy]() { copy->drop(); });
        } else {
            listener.on_shutting_down([copy]() { copy->drop(); });
        }
        copy->client->add_lifecycle_listener(std::move(listener));

        ASSERT_TRUE(server.shutdown());

        ASSERT_NO_FATAL_FAILURE(assert_client_goes_away(copy));
    }
}

TEST_F(IssueTest,
       last_copy_can_be_dropped_while_its_lifecycle_service_shuts_down)
{
    HazelcastServer server(default_server_factory());
    auto copy = std::make_shared<last_copy>(client_config());
    std::weak_ptr<client::impl::hazelcast_client_instance_impl> client =
      spi::ClientContext(*copy->client).get_hazelcast_client_implementation();
    auto holders = std::make_shared<std::atomic<long>>(0);
    copy->client->add_lifecycle_listener(
      lifecycle_listener()
        .on_shutting_down([copy]() { copy->drop(); })
        .on_shutdown([=]() { *holders = client.use_count(); }));
    auto& service = copy->client->get_lifecycle_service();
    copy->released.count_down();
    // Has no copy of the client, only a reference to its service
    std::thread([&service]() { service.shutdown(); }).detach();

    ASSERT_NO_FATAL_FAILURE(assert_client_goes_away(copy));
    // The function that runs the shutdown, and the thread that the drop started
    ASSERT_GE(*holders, 2);
}

TEST_F(IssueTest, dropping_the_last_copy_should_wait_for_the_own_shutdown)
{
    HazelcastServer server(default_server_factory());
    client_config config;
    config.get_connection_strategy_config().set_reconnect_mode(
      config::client_connection_strategy_config::OFF);
    struct state
    {
        std::unique_ptr<hazelcast_client> client;
        boost::latch shutting_down{ 1 };
        boost::latch go_on{ 1 };
        std::atomic<bool> shut_down{ false };
        boost::promise<bool> shut_down_after_drop;
    };
    auto s = std::make_shared<state>();
    s->client.reset(new hazelcast_client(new_client(std::move(config)).get()));
    s->client->add_lifecycle_listener(
      lifecycle_listener()
        .on_shutting_down([s]() {
            s->shutting_down.count_down();
            s->go_on.wait();
        })
        .on_shutdown([s]() { s->shut_down = true; }));

    ASSERT_TRUE(server.shutdown());
    ASSERT_OPEN_EVENTUALLY(s->shutting_down);
    std::thread([s]() {
        s->client.reset();
        s->shut_down_after_drop.set_value(s->shut_down);
    }).detach();
    auto dropped = s->shut_down_after_drop.get_future();
    auto early = dropped.wait_for(boost::chrono::milliseconds(200));
    s->go_on.count_down();

    ASSERT_EQ(boost::future_status::timeout, early);
    ASSERT_EQ(boost::future_status::ready,
              dropped.wait_for(boost::chrono::seconds(60)));
    ASSERT_TRUE(dropped.get());
}

TEST_F(IssueTest, shutdown_should_not_use_the_destroyed_client_object)
{
    HazelcastServer server(default_server_factory());
    // keeps the client alive after the copy below is destroyed
    auto hz = new_client().get();
    std::unique_ptr<hazelcast_client> hz_copy(new hazelcast_client(hz));

    auto shutdown_future = hz_copy->shutdown();
    hz_copy.reset();

    ASSERT_NO_THROW(shutdown_future.get());
    ASSERT_FALSE(hz.get_lifecycle_service().is_running());
}

TEST_F(IssueTest, shutdown_should_keep_a_proxy_until_its_calls_have_failed)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    // The application keeps no handle of the queue
    std::weak_ptr<iqueue> queue = client.get_queue("never-offered-to").get();
    auto proxy_was_alive = queue.lock()->take<int>().then(
      boost::launch::sync, [queue](boost::future<boost::optional<int>> f) {
          EXPECT_THROW(f.get(), exception::hazelcast_client_not_active);
          return !queue.expired();
      });
    ASSERT_FALSE(proxy_was_alive.is_ready());

    client.shutdown().get();

    ASSERT_TRUE(proxy_was_alive.is_ready());
    ASSERT_TRUE(proxy_was_alive.get());
    ASSERT_TRUE(queue.expired());
}

TEST_F(IssueTest, shutdown_should_destroy_client_with_no_copy_left)
{
    HazelcastServer server(default_server_factory());
    std::unique_ptr<hazelcast_client> hz(
      new hazelcast_client(new_client().get()));
    // the client keeps the listener, and so this object, until it is destroyed
    auto held_by_client = std::make_shared<int>(0);
    std::weak_ptr<int> client_alive = held_by_client;
    hz->add_lifecycle_listener(
      lifecycle_listener().on_shutdown([held_by_client]() {}));
    held_by_client.reset();
    ASSERT_FALSE(client_alive.expired());

    auto shutdown_future = hz->shutdown();
    hz.reset();

    ASSERT_NO_THROW(shutdown_future.get());
    ASSERT_TRUE(client_alive.expired());
}

TEST_F(IssueTest, shutdown_should_end_while_a_proxy_is_being_created)
{
    HazelcastServer server(default_server_factory());
    boost::latch disconnected(1);
    auto client = new_client(get_config()).get();
    client.add_lifecycle_listener(lifecycle_listener().on_disconnected(
      [&disconnected]() { disconnected.try_count_down(); }));
    server.terminate();
    ASSERT_OPEN_EVENTUALLY(disconnected);

    // Tried again until the shutdown, since there is no connection
    auto map = client.get_map("my_map");
    auto shutdown_future = client.shutdown();

    ASSERT_EQ(boost::future_status::ready,
              shutdown_future.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(map.get(), exception::hazelcast_client_not_active);
}

TEST_F(IssueTest, shutdown_should_wait_for_a_near_cached_map_being_created)
{
    HazelcastServer server(default_server_factory());
    // The client uses them until it is destroyed
    boost::latch release(1);
    boost::latch shut_down(1);
    auto config = get_config();
    config.set_executor_pool_size(1);
    config.add_near_cache_config(config::near_cache_config("near"));
    auto client = new_client(std::move(config)).get();
    client.add_lifecycle_listener(lifecycle_listener().on_shutdown(
      [&shut_down]() { shut_down.try_count_down(); }));

    // The only user thread is busy, so the map is not initialized when the
    // member has answered
    spi::ClientContext context(client);
    context.get_client_execution_service().get_user_executor().submit(
      [&release]() { release.wait(); });
    auto map = client.get_map("near");
    auto call_id = context.get_call_id_sequence()->get_last_call_id();
    auto answered = [&]() {
        return !context.get_invocation_service().get_invocation(call_id);
    };
    for (int i = 0; i < 600 && !answered(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    EXPECT_TRUE(answered());

    auto shutdown_future = client.shutdown();
    // It is fired after the listener service has stopped, which the map needs
    auto too_early = shut_down.wait_for(boost::chrono::seconds(2));
    release.count_down();

    ASSERT_EQ(boost::future_status::ready,
              shutdown_future.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(boost::cv_status::timeout, too_early);
    ASSERT_NO_THROW(map.get());
}

TEST_F(IssueTest, shutdown_should_end_while_a_proxy_is_destroyed_and_created)
{
    HazelcastServer server(default_server_factory());
    boost::latch disconnected(1);
    auto client = new_client(get_config()).get();
    client.add_lifecycle_listener(lifecycle_listener().on_disconnected(
      [&disconnected]() { disconnected.try_count_down(); }));
    auto stale_map = client.get_map("my_map").get();
    stale_map->destroy().get();
    server.terminate();
    ASSERT_OPEN_EVENTUALLY(disconnected);

    // Tried again until the shutdown, and the destroy() waits for it
    auto map = client.get_map("my_map");
    // Not std::async: the destructor of its future waits
    auto destroyed = boost::async(boost::launch::async, [stale_map]() {
        try {
            stale_map->destroy().get();
        } catch (const exception::iexception&) {
            // The map could not be created
        }
    });
    // Too short a time could hide the defect, but not fail the test
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto shutdown_future = client.shutdown();

    ASSERT_EQ(boost::future_status::ready,
              shutdown_future.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(map.get(), exception::hazelcast_client_not_active);
    ASSERT_EQ(boost::future_status::ready,
              destroyed.wait_for(boost::chrono::seconds(60)));
}

TEST_F(IssueTest, add_listener_after_shutdown_throws)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    auto map = hz.get_map(get_test_name()).get();
    hz.shutdown().get();

    auto id = map->add_entry_listener(entry_listener(), false);

    ASSERT_EQ(boost::future_status::ready,
              id.wait_for(boost::chrono::seconds(120)));
    ASSERT_THROW(id.get(), exception::hazelcast_client_not_active);
}

TEST_F(IssueTest, add_listener_while_shutting_down_throws)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    auto map = hz.get_map(get_test_name()).get();
    boost::future<boost::uuids::uuid> id;
    hz.add_lifecycle_listener(lifecycle_listener().on_shutting_down(
      [&]() { id = map->add_entry_listener(entry_listener(), false); }));

    hz.shutdown().get();

    ASSERT_EQ(boost::future_status::ready,
              id.wait_for(boost::chrono::seconds(120)));
    ASSERT_THROW(id.get(), exception::hazelcast_client_not_active);
}

TEST_F(IssueTest, remove_unknown_listener_after_shutdown_returns_false)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    auto map = hz.get_map(get_test_name()).get();
    hz.shutdown().get();

    auto removed =
      map->remove_entry_listener(boost::uuids::random_generator()());

    ASSERT_EQ(boost::future_status::ready,
              removed.wait_for(boost::chrono::seconds(120)));
    ASSERT_FALSE(removed.get());
}

TEST_F(IssueTest, remove_listener_after_shutdown_returns_true)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    auto map = hz.get_map(get_test_name()).get();
    auto id = map->add_entry_listener(entry_listener(), false).get();
    hz.shutdown().get();

    auto removed = map->remove_entry_listener(id);

    ASSERT_EQ(boost::future_status::ready,
              removed.wait_for(boost::chrono::seconds(120)));
    ASSERT_TRUE(removed.get());
}

TEST_F(IssueTest, execute_after_shutdown_runs_the_work)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    hz.shutdown().get();

    bool ran = false;
    spi::ClientContext(hz).get_client_execution_service().execute(
      [&ran]() { ran = true; });

    ASSERT_TRUE(ran);
}

TEST_F(IssueTest, schedule_after_shutdown_runs_the_work)
{
    HazelcastServer server(default_server_factory());
    auto hz = new_client().get();
    hz.shutdown().get();

    bool ran = false;
    spi::ClientContext(hz).get_client_execution_service().schedule(
      [&ran]() { ran = true; }, std::chrono::milliseconds(1));

    ASSERT_TRUE(ran);
}

/// get_map() and the like of an object that the client has already
class proxy_lookup_test : public ClientTest
{
protected:
    /// The second call notes that the proxy is asked for again, so the calls
    /// after it get the future of their thread
    static std::shared_ptr<imap> ask_twice(hazelcast_client& client,
                                           const std::string& name)
    {
        client.get_map(name).get();
        return client.get_map(name).get();
    }

    /// Where the value of the future is: the same for two futures of one state
    template<typename T>
    static const void* value_place(
      const boost::shared_future<std::shared_ptr<T>>& future)
    {
        return &future.get();
    }

    /// Whether the thread is given the future which is kept for its stripe
    static bool gets_kept_future(hazelcast_client& client,
                                 const std::string& name)
    {
        return value_place(client.get_map(name)) ==
               value_place(client.get_map(name));
    }

    /// @return what a thread runs: an exception which leaves the body is
    /// counted, where it would end the test binary
    template<typename Body>
    std::function<void()> counting_failures(Body body)
    {
        return [this, body]() {
            try {
                body();
            } catch (...) {
                ++failed_;
            }
        };
    }

    /// Sets the flag and joins the threads however the test ends
    struct joined_at_end
    {
        std::atomic<bool>& done;
        std::vector<std::thread>& threads;

        ~joined_at_end()
        {
            done = true;
            for (auto& each : threads) {
                if (each.joinable()) {
                    each.join();
                }
            }
        }
    };

    std::atomic<int> failed_{ 0 };
};

TEST_F(proxy_lookup_test, a_thread_gets_the_same_future_again)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    auto map = ask_twice(client, name);

    auto first = client.get_map(name);
    auto second = client.get_map(name);

    ASSERT_EQ(map.get(), first.get().get());
    ASSERT_EQ(value_place(first), value_place(second));
    map->destroy().get();
}

TEST_F(proxy_lookup_test, the_pointers_of_a_thread_do_not_count_on_the_proxy)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    auto map = ask_twice(client, name);

    std::vector<std::shared_ptr<imap>> more;
    for (int i = 0; i < 10; ++i) {
        more.push_back(client.get_map(name).get());
    }

    // They do not share the count of the proxy, which all threads would
    // write to otherwise, and those of one thread share one. Not use_count():
    // a thread of the client may still drop a reference of the creation.
    for (const auto& each : more) {
        ASSERT_EQ(map.get(), each.get());
        ASSERT_TRUE(map.owner_before(each) || each.owner_before(map));
        ASSERT_FALSE(more.front().owner_before(each) ||
                     each.owner_before(more.front()));
    }
    // The proxy lives as long as one of them
    std::weak_ptr<imap> weak = map;
    map->destroy().get();
    map.reset();
    ASSERT_FALSE(weak.expired());
    ASSERT_EQ(name, more.front()->get_name());
}

TEST_F(proxy_lookup_test, a_destroyed_proxy_is_not_given_out_again)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    auto old = ask_twice(client, name);
    ASSERT_EQ(old.get(), client.get_map(name).get().get());

    old->destroy().get();

    auto fresh = ask_twice(client, name);
    ASSERT_NE(old.get(), fresh.get());
    ASSERT_EQ(fresh.get(), client.get_map(name).get().get());
    fresh->destroy().get();
}

TEST_F(proxy_lookup_test, a_proxy_is_not_given_out_after_shutdown)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    ask_twice(client, name);
    auto before = client.get_map(name);
    ASSERT_EQ(value_place(before), value_place(client.get_map(name)));

    client.shutdown().get();

    ASSERT_THROW(client.get_map(name).get(),
                 exception::hazelcast_client_not_active);
    ASSERT_EQ(name, before.get()->get_name());
}

// A future that does not keep the proxy alive would pass, too, unless
// AddressSanitizer reports the use of the proxy
TEST_F(proxy_lookup_test, a_future_can_be_read_after_the_client_is_destroyed)
{
    HazelcastServer server(default_server_factory());
    boost::shared_future<std::shared_ptr<imap>> kept;
    boost::future<std::string> continued;
    const auto name = random_map_name();
    {
        auto client = new_client(get_config()).get();
        ask_twice(client, name);
        kept = client.get_map(name);
        ASSERT_EQ(value_place(kept), value_place(client.get_map(name)));
        continued = client.get_map(name).then(
          boost::launch::deferred,
          [](boost::shared_future<std::shared_ptr<imap>> f) {
              return f.get()->get_name();
          });
        client.shutdown().get();
    }

    ASSERT_EQ(name, kept.get()->get_name());
    ASSERT_EQ(name, continued.get());
    // A continuation without a policy has no user executor to run on
    ASSERT_EQ(name,
              kept
                .then([](boost::shared_future<std::shared_ptr<imap>> f) {
                    return f.get()->get_name();
                })
                .get());
}

TEST_F(proxy_lookup_test, every_continuation_of_a_shared_future_runs_once)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    auto map = ask_twice(client, name);
    // All of them are continuations of the one future of this thread
    ASSERT_TRUE(gets_kept_future(client, name));
    // A continuation may run after a failed assertion has ended the test
    auto runs = std::make_shared<std::atomic<int>>(0);
    auto count = [runs, name]() {
        return [runs, name](boost::shared_future<std::shared_ptr<imap>> f) {
            ++*runs;
            return f.get()->get_name() == name;
        };
    };

    std::vector<boost::future<bool>> results;
    for (int i = 0; i < 25; ++i) {
        results.push_back(client.get_map(name).then(count()));
        results.push_back(
          client.get_map(name).then(boost::launch::sync, count()));
        results.push_back(
          client.get_map(name).then(boost::launch::async, count()));
        results.push_back(
          client.get_map(name).then(boost::launch::deferred, count()));
    }

    for (auto& each : results) {
        // A deferred one runs when it is read
        ASSERT_NE(boost::future_status::timeout,
                  each.wait_for(boost::chrono::seconds(120)));
        ASSERT_TRUE(each.get());
    }
    ASSERT_EQ(100, runs->load());
    map->destroy().get();
}

TEST_F(proxy_lookup_test, a_future_for_another_type_is_not_the_cached_one)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    auto map = ask_twice(client, name);
    auto& manager = spi::ClientContext(client).get_proxy_manager();
    const std::string service = imap::SERVICE_NAME;

    auto as_map = manager.ready_proxy_future<imap>(service, name);
    auto as_base = manager.ready_proxy_future<proxy::IMapImpl>(service, name);

    ASSERT_TRUE(as_map.valid());
    ASSERT_TRUE(as_base.valid());
    ASSERT_EQ(value_place(as_map),
              value_place(manager.ready_proxy_future<imap>(service, name)));
    // The cached future is one of pointers to imap
    ASSERT_NE(value_place(as_map), value_place(as_base));
    ASSERT_EQ(static_cast<proxy::IMapImpl*>(map.get()), as_base.get().get());
    ASSERT_FALSE(
      manager.ready_proxy_future<imap>(service, random_map_name()).valid());
    map->destroy().get();
}

TEST_F(proxy_lookup_test, a_near_cached_map_has_a_future_of_its_thread_too)
{
    HazelcastServer server(default_server_factory());
    const auto name = random_map_name();
    auto config = get_config();
    config.add_near_cache_config(config::near_cache_config(name));
    auto client = new_client(std::move(config)).get();
    auto map = ask_twice(client, name);

    auto first = client.get_map(name);
    auto second = client.get_map(name);

    ASSERT_EQ(map.get(), first.get().get());
    ASSERT_EQ(value_place(first), value_place(second));
    ASSERT_NE(nullptr, map->get_local_map_stats().get_near_cache_stats());
    map->put(1, 2).get();
    auto value = first.get()->get<int, int>(1).get();
    ASSERT_EQ(2, value.value());
    map->destroy().get();
    ASSERT_NE(map.get(), client.get_map(name).get().get());
}

// The lock of the creation gives all of them one proxy. What the threads do
// beside it without a lock is checked by a run under ThreadSanitizer only.
TEST_F(proxy_lookup_test, all_threads_get_the_proxy_which_one_of_them_creates)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    constexpr int THREADS = 8;
    boost::barrier start(THREADS);
    std::vector<std::vector<std::shared_ptr<imap>>> seen(THREADS);

    std::vector<std::thread> threads;
    for (int i = 0; i < THREADS; ++i) {
        threads.emplace_back([&, i]() {
            start.wait();
            counting_failures([&]() {
                for (int n = 0; n < 200; ++n) {
                    seen[i].push_back(client.get_map(name).get());
                }
            })();
        });
    }
    for (auto& each : threads) {
        each.join();
    }

    ASSERT_EQ(0, failed_.load());
    auto map = client.get_map(name).get();
    for (const auto& of_thread : seen) {
        for (const auto& each : of_thread) {
            ASSERT_EQ(map.get(), each.get());
        }
    }
    map->destroy().get();
}

// A reader which is given a future or a proxy that was freed is found by
// AddressSanitizer, a data race in the slots of the futures by a run under
// ThreadSanitizer: the counts below stay as they are in both cases.
TEST_F(proxy_lookup_test, threads_ask_while_the_proxy_is_destroyed_and_created)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    ask_twice(client, name);
    std::atomic<bool> done{ false };
    std::atomic<int> wrong{ 0 };
    std::atomic<int> kept{ 0 };

    std::vector<std::thread> readers;
    joined_at_end at_end{ done, readers };
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back(counting_failures([&]() {
            while (!done) {
                auto future = client.get_map(name);
                auto map = future.get();
                if (!map || map->get_name() != name) {
                    ++wrong;
                }
                if (value_place(future) == value_place(client.get_map(name))) {
                    ++kept;
                }
            }
        }));
    }
    for (int i = 0; i < 100; ++i) {
        client.get_map(name).get()->destroy().get();
    }
    done = true;
    for (auto& each : readers) {
        each.join();
    }

    ASSERT_EQ(0, failed_.load());
    ASSERT_EQ(0, wrong.load());
    // The readers had the futures of their stripes between the removals
    ASSERT_LT(0, kept.load());
    client.get_map(name).get()->destroy().get();
}

TEST_F(proxy_lookup_test, a_client_keeps_a_bounded_number_of_futures)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    constexpr auto STRIPES = spi::ProxyManager::FUTURE_STRIPES;
    constexpr auto LIMIT = spi::ProxyManager::MAX_CACHED_FUTURES;
    // One map more than the futures of all stripes are enough for
    const auto maps = LIMIT / STRIPES + 1;
    const auto prefix = random_map_name();
    std::vector<std::shared_ptr<imap>> proxies;
    for (std::size_t i = 0; i < maps; ++i) {
        proxies.push_back(ask_twice(client, prefix + std::to_string(i)));
    }
    std::mutex mutex;
    std::unordered_set<const void*> kept;
    std::size_t not_kept = 0;
    std::size_t wrong = 0;

    // One after the other: each new thread has the next stripe
    for (std::size_t t = 0; t < STRIPES; ++t) {
        std::thread(counting_failures([&]() {
            for (std::size_t i = 0; i < maps; ++i) {
                const auto name = prefix + std::to_string(i);
                auto first = client.get_map(name);
                auto second = client.get_map(name);
                std::lock_guard<std::mutex> guard(mutex);
                if (first.get() != proxies[i] || second.get() != proxies[i]) {
                    ++wrong;
                }
                if (value_place(first) == value_place(second)) {
                    kept.insert(value_place(first));
                } else {
                    ++not_kept;
                }
            }
        }))
          .join();
    }

    ASSERT_EQ(0, failed_.load());
    ASSERT_EQ(0U, wrong);
    ASSERT_EQ(LIMIT, kept.size());
    ASSERT_EQ(STRIPES * maps - LIMIT, not_kept);
    auto& manager = spi::ClientContext(client).get_proxy_manager();
    ASSERT_EQ(LIMIT, manager.cached_future_count());
    proxies.push_back(ask_twice(client, prefix));
    ASSERT_FALSE(gets_kept_future(client, prefix));
    ASSERT_EQ(LIMIT, manager.cached_future_count());

    // The futures of a destroyed proxy make room for others
    for (auto& each : proxies) {
        each->destroy().get();
    }
    const auto keeps_a_future = [&]() {
        const auto name = random_map_name();
        auto map = ask_twice(client, name);
        const auto is_kept = gets_kept_future(client, name);
        map->destroy().get();
        return is_kept;
    };
    // A removal beside a thread of the client which reads leaves its entry
    // to the next removal, so each try makes one
    ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT(true, keeps_a_future(), 20);
    ASSERT_LE(manager.cached_future_count(), STRIPES);
}

TEST_F(proxy_lookup_test, the_threads_of_a_stripe_share_its_future)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    auto& manager = spi::ClientContext(client).get_proxy_manager();
    constexpr auto STRIPES = spi::ProxyManager::FUTURE_STRIPES;
    const auto name = random_map_name();
    ask_twice(client, name);

    // One after the other: thread STRIPES has the stripe of thread 0 again
    std::vector<boost::shared_future<std::shared_ptr<imap>>> one_by_one;
    for (std::size_t t = 0; t <= STRIPES; ++t) {
        std::thread(counting_failures(
                      [&]() { one_by_one.push_back(client.get_map(name)); }))
          .join();
    }
    ASSERT_EQ(0, failed_.load());
    std::unordered_set<const void*> places;
    for (const auto& each : one_by_one) {
        places.insert(value_place(each));
    }
    ASSERT_EQ(value_place(one_by_one.front()), value_place(one_by_one.back()));
    ASSERT_EQ(STRIPES, places.size());
    ASSERT_EQ(STRIPES, manager.cached_future_count());

    // Two threads of each stripe at the same time. For a map which was asked
    // for twice both may add the future of the stripe, and one of them is
    // first. For a map which was asked for once, several may note that it is
    // asked for again, and the futures which the first ones get must stay.
    constexpr std::size_t THREADS = 2 * STRIPES;
    constexpr std::size_t MAPS = 20;
    std::vector<std::string> asked_twice, asked_once;
    for (std::size_t m = 0; m < MAPS; ++m) {
        asked_twice.push_back(random_map_name());
        ask_twice(client, asked_twice.back());
        asked_once.push_back(random_map_name());
        client.get_map(asked_once.back()).get();
    }
    using futures = std::vector<boost::shared_future<std::shared_ptr<imap>>>;
    std::vector<futures> of_twice(THREADS, futures(MAPS));
    std::vector<futures> of_once(THREADS, futures(MAPS));
    std::vector<futures> of_once_later(THREADS, futures(MAPS));
    boost::barrier start(THREADS);
    std::vector<std::thread> threads;
    for (std::size_t t = 0; t < THREADS; ++t) {
        threads.emplace_back([&, t]() {
            for (std::size_t m = 0; m < MAPS; ++m) {
                start.wait();
                counting_failures(
                  [&]() { of_twice[t][m] = client.get_map(asked_twice[m]); })();
                start.wait();
                counting_failures([&]() {
                    client.get_map(asked_once[m]);
                    of_once[t][m] = client.get_map(asked_once[m]);
                })();
                start.wait();
                counting_failures([&]() {
                    of_once_later[t][m] = client.get_map(asked_once[m]);
                })();
            }
        });
    }
    for (auto& each : threads) {
        each.join();
    }

    ASSERT_EQ(0, failed_.load());
    for (std::size_t m = 0; m < MAPS; ++m) {
        std::unordered_set<const void*> of_map_twice, of_map_once;
        for (std::size_t t = 0; t < THREADS; ++t) {
            of_map_twice.insert(value_place(of_twice[t][m]));
            of_map_once.insert(value_place(of_once_later[t][m]));
            ASSERT_EQ(value_place(of_once[t][m]),
                      value_place(of_once_later[t][m]));
        }
        ASSERT_EQ(STRIPES, of_map_twice.size());
        ASSERT_EQ(STRIPES, of_map_once.size());
    }
    // The thread which was second gave back what it had reserved
    ASSERT_EQ(STRIPES * (1 + 2 * MAPS), manager.cached_future_count());
}

/// Threads which have read and stay. The more a process has, the more rarely
/// a removal looks for what it may free, unless it is told to.
class idle_reader_threads
{
public:
    explicit idle_reader_threads(std::size_t count)
      : reading_(count)
    {
        for (std::size_t i = 0; i < count; ++i) {
            threads_.emplace_back([this]() {
                {
                    util::read_section section;
                }
                reading_.count_down();
                stop_.wait();
            });
        }
        reading_.wait();
    }

    ~idle_reader_threads()
    {
        stop_.count_down();
        for (auto& each : threads_) {
            each.join();
        }
    }

private:
    boost::latch reading_;
    boost::latch stop_{ 1 };
    std::vector<std::thread> threads_;
};

TEST_F(proxy_lookup_test, a_destroyed_proxy_is_freed_with_its_futures)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    auto& manager = spi::ClientContext(client).get_proxy_manager();
    idle_reader_threads readers(64);
    std::vector<std::weak_ptr<imap>> destroyed;

    for (int i = 0; i < 8; ++i) {
        const auto name = random_map_name();
        auto map = ask_twice(client, name);
        ASSERT_TRUE(gets_kept_future(client, name));
        destroyed.push_back(map);
        map->destroy().get();
    }
    // A removal beside a thread of the client which reads leaves its entry
    // to the next one
    ask_twice(client, random_map_name())->destroy().get();

    // The leak check of the sanitizer is off in the builds of the tests, and
    // a future which is not freed keeps its proxy
    for (const auto& each : destroyed) {
        ASSERT_TRUE_EVENTUALLY(each.expired());
    }
    ASSERT_EQ(0U, manager.cached_future_count());
}

TEST_F(proxy_lookup_test, the_futures_of_a_thread_do_not_keep_a_proxy_for_ever)
{
    HazelcastServer server(default_server_factory());
    std::weak_ptr<imap> shut_down;
    {
        auto client = new_client(get_config()).get();
        const auto name = random_map_name();
        auto map = ask_twice(client, name);
        ASSERT_TRUE(gets_kept_future(client, name));
        shut_down = map;
        client.shutdown().get();
    }

    // The leak check of the sanitizer is off in the builds of the tests
    ASSERT_TRUE_EVENTUALLY(shut_down.expired());
}

TEST_F(proxy_lookup_test, objects_of_one_name_are_told_apart_by_their_service)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    const auto name = random_map_name();
    auto map = ask_twice(client, name);
    client.get_queue(name).get();
    auto queue = client.get_queue(name).get();

    auto map_again = client.get_map(name);
    auto queue_again = client.get_queue(name);

    ASSERT_EQ(map.get(), map_again.get().get());
    ASSERT_EQ(queue.get(), queue_again.get().get());
    ASSERT_NE(static_cast<const void*>(map.get()),
              static_cast<const void*>(queue.get()));
    ASSERT_EQ(value_place(map_again), value_place(client.get_map(name)));
    ASSERT_EQ(value_place(queue_again), value_place(client.get_queue(name)));

    // One is destroyed, the other one stays
    queue->destroy().get();
    ASSERT_EQ(value_place(map_again), value_place(client.get_map(name)));
    auto new_queue = client.get_queue(name).get();
    ASSERT_NE(queue.get(), new_queue.get());
    new_queue->destroy().get();
    map->destroy().get();
}

class call_memory_test : public ClientTest
{
protected:
    /// The blocks which the calling thread has again of those it allocated
    static std::size_t blocks_of_this_thread()
    {
        return util::thread_blocks::kept_by_this_thread() +
               util::thread_blocks::returned_to_this_thread();
    }
};

TEST_F(call_memory_test, a_thread_gets_the_memory_of_its_call_again)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    auto map = client.get_map(random_map_name()).get();
    map->put<int, int>(1, 1).get();

    std::thread([&map] {
        try {
            map->get<int, int>(1).get();
            // The invocation and the result, whichever thread freed them
            ASSERT_EQ_EVENTUALLY(2U, blocks_of_this_thread());

            // The next call uses them
            map->get<int, int>(1).get();
            ASSERT_EQ_EVENTUALLY(2U, blocks_of_this_thread());
        } catch (...) {
            ADD_FAILURE() << "the call failed";
        }
    }).join();
    map->destroy().get();
}

TEST_F(call_memory_test, a_value_with_an_extended_alignment_has_no_block)
{
    static_assert(!util::fits_thread_block<wide_value>::value,
                  "the value needs more than a block has");
    static_assert(util::fits_thread_block<std::string>::value, "a string fits");
#ifndef __cpp_aligned_new
    // The memory of such a result comes from new, as it did before the
    // blocks, and C++14 aligns that for std::max_align_t only. Where the
    // compiler uses instructions which need the alignment of the value, the
    // call fails by where the memory lies. So here the calls only compile.
    if (alignof(wide_value) > alignof(std::max_align_t)) {
        GTEST_SKIP() << "new does not align for the value";
    }
#endif
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    auto map = client.get_map(random_map_name()).get();
    map->put<int, wide_value>(1, wide_value{ 7 }).get();

    std::thread([&map] {
        try {
            auto value = map->get<int, wide_value>(1).get();
            ASSERT_TRUE(value.has_value());
            ASSERT_EQ(7, value->number);
            ASSERT_EQ(0U, reinterpret_cast<std::uintptr_t>(&*value) % 32);
            // The invocation; the result came from the allocator
            ASSERT_EQ_EVENTUALLY(1U, blocks_of_this_thread());
            ASSERT_TRUE_ALL_THE_TIME(1U == blocks_of_this_thread(), 1);
        } catch (...) {
            ADD_FAILURE() << "the call failed";
        }
    }).join();
    map->destroy().get();
}

TEST_F(call_memory_test, a_thread_which_reads_the_call_of_another_hands_back)
{
    HazelcastServer server(default_server_factory());
    auto client = new_client(get_config()).get();
    auto map = client.get_map(random_map_name()).get();
    map->put<int, int>(1, 1).get();
    std::promise<boost::future<boost::optional<int>>> called;
    std::promise<void> read;

    std::thread caller([&] {
        try {
            called.set_value(map->get<int, int>(1));
        } catch (...) {
            called.set_exception(std::current_exception());
            return;
        }
        read.get_future().wait();
        ASSERT_EQ_EVENTUALLY(2U,
                             util::thread_blocks::returned_to_this_thread());
        ASSERT_EQ(0U, util::thread_blocks::kept_by_this_thread());
    });
    int value = 0;
    try {
        // The future ends here, on a thread which did not make the call
        value = called.get_future().get().get().value_or(0);
    } catch (...) {
        ADD_FAILURE() << "the call failed";
    }
    read.set_value();
    caller.join();

    ASSERT_EQ(1, value);
    map->destroy().get();
}

TEST_F(IssueTest, testIssue753)
{
    HazelcastServer server(default_server_factory());

    auto hz = new_client().get();

    auto map = hz.get_map("my_map").get();

    ASSERT_NO_THROW(map->put(1, 5).get());
    auto result = map->get<int, int>(1)
                    .then(boost::launch::async,
                          [](boost::future<boost::optional<int>> f) {
                              return 3 * f.get().value();
                          })
                    .get();

    ASSERT_EQ(3 * 5, result);

    boost::latch success_deferred(1);
    map->lock<int>(1)
      .then(boost::launch::deferred, [](boost::future<void> f) { f.get(); })
      .then(boost::launch::deferred,
            [&](boost::future<void> f) {
                map->unlock<int>(1).get();
                success_deferred.count_down();
            })
      .get();

    ASSERT_OPEN_EVENTUALLY(success_deferred);

    boost::latch success_async_deferred(1);
    map->lock<int>(1)
      .then(boost::launch::async, [](boost::future<void> f) { f.get(); })
      .then(boost::launch::deferred,
            [&](boost::future<void> f) {
                map->unlock<int>(1).get();
                success_async_deferred.count_down();
            })
      .get();

    ASSERT_OPEN_EVENTUALLY(success_async_deferred);

    hz.shutdown().get();
}

TEST_F(
  IssueTest,
  issue_980_frequent_heartbeat_should_not_interleave_data_messages_causing_corrupt_data)
{
    HazelcastServer server(default_server_factory());

    hazelcast::client::client_config config;
    config.set_property("hazelcast_client_heartbeat_interval", "10");
    config.set_property("hazelcast_client_heartbeat_timeout", "50000");

    auto hz = hazelcast::new_client(std::move(config)).get();

    auto map = hz.get_map("large-payload-test-map").get();

    std::string str("abcdefghijklmnopqrstuvwxyz");
    std::string output_data;

    // prepare a string of at least 800K characters
    while (output_data.length() < 800000) {
        output_data += str;
    }

    // put data 100 times to keep the test short enough
    constexpr int num_iterations = 100;
    auto pipe =
      hazelcast::client::pipelining<std::string>::create(num_iterations);
    std::vector<boost::future<boost::optional<std::string>>> futures;
    for (int i = 0; i < num_iterations; ++i) {
        auto key = "testKeyForLargePayload_" + std::to_string(i);
        pipe->add(map->put(key, output_data));
    }

    ASSERT_NO_THROW(pipe->results());

    hz.shutdown().get();
}
TEST_F(IssueTest, TestIssue1005)
{
    HazelcastServerFactory fac("hazelcast/test/resources/lock-expiration.xml");
    HazelcastServer serv1(fac);
    HazelcastServer serv2(fac);
    HazelcastServer serv3(fac);
    client_config con;
    con.set_cluster_name("TestIssue1005");
    auto c = hazelcast::new_client(std::move(con)).get();
    auto exp_lock = c.get_cp_subsystem().get_lock("exp_lock").get();
    exp_lock->lock().get();
    exp_lock->unlock().get();
    std::this_thread::sleep_for(std::chrono::seconds(1));
    exp_lock->lock().get();
    exp_lock->unlock().get();

    c.shutdown().get();
}

TEST_F(IssueTest, TestIssue1196)
{
    client_config conf;
    hazelcast::client::config::near_cache_config n1;
    hazelcast::client::config::near_cache_config n2;

    n1.set_name("no-name");
    n2.set_name("pat*");
    n2.set_max_idle_seconds(11);

    conf.add_near_cache_config(n1);
    conf.add_near_cache_config(n2);

    ASSERT_NE(conf.get_near_cache_config("pattern"), nullptr);
    EXPECT_EQ(conf.get_near_cache_config("pattern")->get_max_idle_seconds(),
              11);
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
HazelcastServer::HazelcastServer(HazelcastServerFactory& factory)
  : factory_(factory)
  , is_started_(false)
  , is_shutdown_(false)
  , logger_(std::make_shared<logger>("HazelcastServer",
                                     "HazelcastServer",
                                     logger::level::info,
                                     logger::default_handler))
{
    start();
}

bool
HazelcastServer::start()
{
    bool expected = false;
    if (!is_started_.compare_exchange_strong(expected, true)) {
        return true;
    }

    try {
        member_ = factory_.start_server();
        is_started_ = true;
        return true;
    } catch (exception::illegal_state& e) {
        HZ_LOG(*logger_,
               severe,
               boost::str(boost::format("Could not start new member!!! %1%") %
                          e.what()));
        is_started_ = false;
        return false;
    }
}

bool
HazelcastServer::shutdown()
{
    bool expected = false;
    if (!is_shutdown_.compare_exchange_strong(expected, true)) {
        return false;
    }

    if (!is_started_) {
        return true;
    }

    if (!factory_.shutdown_server(member_)) {
        return false;
    }

    is_started_ = false;
    return true;
}

bool
HazelcastServer::terminate()
{
    bool expected = false;
    if (!is_shutdown_.compare_exchange_strong(expected, true)) {
        return false;
    }

    if (!is_started_) {
        return true;
    }

    if (!factory_.terminate_server(member_)) {
        return false;
    }

    is_started_ = false;
    return true;
}

HazelcastServer::~HazelcastServer()
{
    shutdown();
}

const remote::Member&
HazelcastServer::get_member() const
{
    return member_;
}

const std::string&
HazelcastServer::cluster_id() const
{
    return factory_.get_cluster_id();
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {

CountDownLatchWaiter&
CountDownLatchWaiter::add(boost::latch& latch1)
{
    latches_.push_back(&latch1);
    return *this;
}

boost::cv_status
CountDownLatchWaiter::wait_for(boost::chrono::steady_clock::duration duration)
{
    if (latches_.empty()) {
        return boost::cv_status::no_timeout;
    }

    auto end = boost::chrono::steady_clock::now() + duration;
    for (auto& l : latches_) {
        auto waitDuration = end - boost::chrono::steady_clock::now();
        auto status = l->wait_for(waitDuration);
        if (boost::cv_status::timeout == status) {
            return boost::cv_status::timeout;
        }
    }
    return boost::cv_status::no_timeout;
}

void
CountDownLatchWaiter::reset()
{
    latches_.clear();
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {

TEST(VersionTest, test_client_version)
{
    ASSERT_EQ(HAZELCAST_VERSION, version());
}

namespace {
struct BufferedMessageHandler
{
    std::shared_ptr<protocol::ClientMessage> msg;

    void handle_client_message(
      const std::shared_ptr<protocol::ClientMessage>& message)
    {
        msg = message;
    }
};
} // namespace

class ClientMessageBuilderTest : public ::testing::Test
{
protected:
    /// Longer than a message whose buffer is kept for the next one
    static constexpr size_t LONG_MESSAGE = 16 * 1024;

    /// Reads a whole message with this correlation id through the builder,
    /// with this many bytes after its header
    std::shared_ptr<protocol::ClientMessage> read(int64_t correlation_id,
                                                  size_t more_bytes = 0)
    {
        protocol::ClientMessage message(
          protocol::ClientMessage::REQUEST_HEADER_LEN + more_bytes, true);
        message.set_correlation_id(correlation_id);
        auto bytes = message.get_buffer()[0];
        bytes.resize(bytes.size() + more_bytes);
        util::ByteBuffer buffer(reinterpret_cast<char*>(bytes.data()),
                                bytes.size());
        handler_.msg.reset();
        while (buffer.has_remaining() && builder_.on_data(buffer)) {
        }
        auto read = std::move(handler_.msg);
        read->wrap_for_read();
        return read;
    }

    BufferedMessageHandler handler_;
    protocol::ClientMessageBuilder<BufferedMessageHandler> builder_{ handler_ };
};

// Reading a message into one nobody holds any more allocates nothing
TEST_F(ClientMessageBuilderTest, a_released_message_is_read_into_again)
{
    auto first = read(1);
    auto* address = first.get();
    first.reset();

    auto second = read(2);

    ASSERT_EQ(address, second.get());
    ASSERT_EQ(2, second->get_correlation_id());
    ASSERT_EQ(protocol::ClientMessage::REQUEST_HEADER_LEN, second->size());
}

TEST_F(ClientMessageBuilderTest, a_held_message_is_not_read_into)
{
    auto first = read(1);

    auto second = read(2);

    ASSERT_NE(first.get(), second.get());
    ASSERT_EQ(1, first->get_correlation_id());
    ASSERT_EQ(2, second->get_correlation_id());
}

// A message keeps its bytes until another one is read into it. A long one is
// not read into again, so it must go when its last holder lets go of it.
TEST_F(ClientMessageBuilderTest, released_long_messages_are_freed_at_a_read)
{
    ASSERT_GT(LONG_MESSAGE + 0,
              protocol::ClientMessage::LARGEST_REUSED_LENGTH + 0);
    std::vector<std::shared_ptr<protocol::ClientMessage>> held;
    std::vector<std::weak_ptr<protocol::ClientMessage>> released;
    for (int i = 0; i < 100; ++i) {
        held.push_back(read(i, LONG_MESSAGE));
        released.emplace_back(held.back());
    }
    held.clear();

    read(100);

    for (const auto& message : released) {
        ASSERT_TRUE(message.expired());
    }
}

TEST_F(ClientMessageBuilderTest, a_held_long_message_stays_and_keeps_no_other)
{
    auto held = read(1, LONG_MESSAGE);
    auto other = read(2, LONG_MESSAGE);
    std::weak_ptr<protocol::ClientMessage> released = other;
    other.reset();

    read(3);

    ASSERT_TRUE(released.expired());
    ASSERT_EQ(1, held->get_correlation_id());
    ASSERT_EQ(protocol::ClientMessage::REQUEST_HEADER_LEN + LONG_MESSAGE,
              held->size());
}

// Each read looks at a few held messages only, and at other ones each time
TEST_F(ClientMessageBuilderTest, many_held_long_messages_delay_a_free_briefly)
{
    std::vector<std::shared_ptr<protocol::ClientMessage>> held;
    for (int i = 0; i < 6; ++i) {
        held.push_back(read(i, LONG_MESSAGE));
    }
    std::weak_ptr<protocol::ClientMessage> released = read(6, LONG_MESSAGE);

    read(7);
    read(8);

    ASSERT_TRUE(released.expired());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ(i, held[i]->get_correlation_id());
    }
}

TEST(ClientMessageTest, testOperationNameGetSet)
{
    protocol::ClientMessage message(8);
    constexpr const char* operation_name = "OPERATION_NAME";
    message.set_operation_name(operation_name);
    ASSERT_EQ(message.get_operation_name(), operation_name);
}

TEST(ClientMessageTest, testOperationNameAfterRequestEncoding)
{
    auto request = protocol::codec::map_size_encode("map_name");
    ASSERT_EQ(request.get_operation_name(), "map.size");
}

TEST(ClientMessageTest, testFragmentedMessageHandling)
{
    std::ifstream file("hazelcast/test/resources/fragments_bytes.bin",
                       std::ios::in | std::ios::binary | std::ios::ate);
    ASSERT_TRUE(file.is_open());
    auto size = file.tellg();
    auto memblock = std::vector<char>(size);
    file.seekg(0, std::ios::beg);
    file.read(&memblock[0], size);
    file.close();

    util::ByteBuffer buffer(&memblock[0], size);

    BufferedMessageHandler handler;
    protocol::ClientMessageBuilder<BufferedMessageHandler> builder(handler);
    // it is important to check the ondata return value since there may be left
    // data less than a message header size, and this may cause an infinite
    // loop.
    while (buffer.has_remaining() && builder.on_data(buffer)) {
    }

    // the client message should be ready at this point
    // the expected message is
    ASSERT_TRUE(handler.msg);

    auto datas_opt = handler.msg->get_first_var_sized_field<std::vector<
      std::pair<serialization::pimpl::data, serialization::pimpl::data>>>();
    ASSERT_TRUE(datas_opt);
    auto& datas = datas_opt.value();
    ASSERT_EQ(10, datas.size());
    HazelcastServerFactory factory(
      "hazelcast/test/resources/serialization.xml");
    HazelcastServer member(factory);
    client_config conf;
    conf.set_cluster_name("serialization-dev");
    auto client = new_client(std::move(conf)).get();
    remote_controller_client().ping();

    serialization_config serializationConfig;
    serialization::pimpl::SerializationService ss{
        serializationConfig, spi::ClientContext{ client }.get_schema_service()
    };
    for (int32_t i = 0; i < 10; ++i) {
        ASSERT_EQ(i, ss.to_object<int32_t>(&datas[i].first));
        ASSERT_EQ(i, ss.to_object<int32_t>(&datas[i].second));
    }
    client.shutdown().get();
}

TEST(ClientMessageTest, test_encode_sql_query_id)
{
    // TODO this test can be removed once the query_id encoder is generated.
    protocol::ClientMessage msg;

    boost::uuids::uuid server_uuid = boost::uuids::uuid{
        { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }
    };
    boost::uuids::uuid client_uuid = boost::uuids::uuid{
        { 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36 }
    };

    msg.set(sql::impl::query_id{ server_uuid, client_uuid });

    const std::vector<unsigned char> expected_bytes{
        6,  0,  0,  0,  0,  16, // begin frame
        38, 0,  0,  0,  0,  0,  // query id frame header
        1,  2,  3,  4,  5,  6,  7,  8,
        9,  10, 11, 12, 13, 14, 15, 16, // server uuid
        21, 22, 23, 24, 25, 26, 27, 28,
        29, 30, 31, 32, 33, 34, 35, 36, // client uuid
        6,  0,  0,  0,  0,  8           // end frame
    };

    std::vector<unsigned char> actual_bytes;
    for (const auto& piece : msg.get_buffer()) {
        actual_bytes.insert(actual_bytes.end(), piece.begin(), piece.end());
    }

    EXPECT_EQ(expected_bytes, actual_bytes);
}

TEST(ClientMessageTest, reads_the_first_var_sized_field_in_place)
{
    std::vector<byte> bytes{ 0, 0, 0, 7, 255, 255, 255, 251, 1, 2, 3, 4 };
    protocol::ClientMessage msg(protocol::ClientMessage::REQUEST_HEADER_LEN);
    msg.set(serialization::pimpl::data(bytes), true);
    msg.wrap_for_read();

    auto field = msg.get_first_optional_var_sized_bytes();

    ASSERT_TRUE(field);
    EXPECT_EQ(bytes, std::vector<byte>(field->begin(), field->end()));
}

TEST(ClientMessageTest, reads_a_null_first_var_sized_field_as_none)
{
    protocol::ClientMessage msg(protocol::ClientMessage::REQUEST_HEADER_LEN);
    msg.set(static_cast<const serialization::pimpl::data*>(nullptr), true);
    msg.wrap_for_read();

    EXPECT_FALSE(msg.get_first_optional_var_sized_bytes());
}

TEST(ClientMessageTest, leaves_no_byte_of_a_request_unset)
{
    {
        // A message does not fill the space it takes, so the block that the
        // next message gets is likely to hold these bytes.
        protocol::ClientMessage used;
        std::memset(used.wr_ptr(1024), 0xFF, 1024);
    }

    protocol::ClientMessage msg(protocol::ClientMessage::REQUEST_HEADER_LEN +
                                protocol::ClientMessage::UUID_SIZE);
    msg.set(boost::uuids::nil_uuid());
    msg.set(std::string("ab"));

    const std::vector<unsigned char> expected_bytes = {
        39, 0,  0, 0, 0, 192,       // length and flags of the initial frame
        0,  0,  0, 0,               // message type
        0,  0,  0, 0, 0, 0,   0, 0, // correlation id
        0,  0,  0, 0,               // partition id
        1,                          // the uuid is nil
        0,  0,  0, 0, 0, 0,   0, 0, // the first half of the nil uuid
        0,  0,  0, 0, 0, 0,   0, 0, // the second half
        8,  0,  0, 0, 0, 0,         // length and flags of the string's frame
        97, 98,                     // the string
    };
    std::vector<unsigned char> actual_bytes;
    for (const auto& piece : msg.get_buffer()) {
        actual_bytes.insert(actual_bytes.end(), piece.begin(), piece.end());
    }
    EXPECT_EQ(expected_bytes, actual_bytes);
}

TEST(ClientMessageTest, a_response_entry_has_the_fields_of_the_header)
{
    const size_t header_length = protocol::ClientMessage::RESPONSE_HEADER_LEN;
    const size_t backups_offset =
      protocol::ClientMessage::RESPONSE_BACKUP_ACKS_FIELD_OFFSET;
    const uint16_t flags = protocol::ClientMessage::IS_EVENT_FLAG |
                           protocol::ClientMessage::BACKUP_EVENT_FLAG;

    auto msg = std::make_shared<protocol::ClientMessage>();
    auto header = msg->wr_ptr(header_length);
    std::memset(header, 0, header_length);
    msg->set_message_type(0x010200);
    msg->set_correlation_id(123456789012LL);
    msg->set_header_flags(flags);
    header[backups_offset] = 2;

    spi::impl::ResponseEntry entry(msg);
    ASSERT_EQ(123456789012LL, entry.correlation_id);
    ASSERT_EQ(0x010200, entry.message_type);
    ASSERT_EQ(flags, entry.flags);
    ASSERT_EQ(2, entry.number_of_backups);
    ASSERT_EQ(msg, entry.message);
}

namespace {
/// Whether the bytes of the first buffer are a part of the message object
bool
has_its_bytes_inside(const protocol::ClientMessage& msg)
{
    const auto bytes =
      reinterpret_cast<std::uintptr_t>(msg.get_buffer()[0].data());
    const auto object = reinterpret_cast<std::uintptr_t>(&msg);
    return bytes >= object && bytes < object + sizeof(msg);
}
} // namespace

// A request with a key and no value needs no block beside its invocation
TEST(ClientMessageTest, a_short_message_is_kept_in_the_message_itself)
{
    protocol::ClientMessage msg;
    std::memset(msg.wr_ptr(100), 1, 100);
    std::memset(msg.wr_ptr(20), 2, 20);

    ASSERT_EQ(1U, msg.get_buffer().size());
    ASSERT_EQ(120U, msg.get_buffer()[0].size());
    ASSERT_TRUE(has_its_bytes_inside(msg));

    // A copy and a message it is moved to have the bytes at their own place
    protocol::ClientMessage copy(msg);
    protocol::ClientMessage moved(std::move(msg));
    for (const auto* each : { &copy, &moved }) {
        ASSERT_TRUE(has_its_bytes_inside(*each));
        ASSERT_EQ(1U, each->get_buffer().size());
        ASSERT_EQ(120U, each->get_buffer()[0].size());
        ASSERT_EQ(1, each->get_buffer()[0][0]);
        ASSERT_EQ(1, each->get_buffer()[0][99]);
        ASSERT_EQ(2, each->get_buffer()[0][100]);
        ASSERT_EQ(2, each->get_buffer()[0][119]);
    }
}

TEST(ClientMessageTest, the_bytes_inside_and_the_first_block_have_their_limits)
{
    constexpr auto INSIDE = protocol::ClientMessage::INLINE_DATA_SIZE;
    constexpr auto BLOCK = protocol::ClientMessage::EXPECTED_DATA_BLOCK_SIZE;

    protocol::ClientMessage fits;
    fits.wr_ptr(INSIDE);
    ASSERT_TRUE(has_its_bytes_inside(fits));
    ASSERT_EQ(INSIDE, fits.get_buffer()[0].size());

    protocol::ClientMessage too_long;
    too_long.wr_ptr(INSIDE + 1);
    ASSERT_FALSE(has_its_bytes_inside(too_long));
    ASSERT_EQ(1U, too_long.get_buffer().size());

    protocol::ClientMessage fills_block;
    fills_block.wr_ptr(100);
    fills_block.wr_ptr(BLOCK - 100);
    ASSERT_EQ(1U, fills_block.get_buffer().size());
    ASSERT_EQ(BLOCK, fills_block.get_buffer()[0].size());

    protocol::ClientMessage beyond_block;
    beyond_block.wr_ptr(100);
    beyond_block.wr_ptr(BLOCK - 99);
    ASSERT_EQ(2U, beyond_block.get_buffer().size());
    ASSERT_LE(beyond_block.get_buffer()[0].capacity(), INSIDE);
    ASSERT_EQ(100U, beyond_block.get_buffer()[0].size());
    ASSERT_EQ(BLOCK - 99, beyond_block.get_buffer()[1].size());
}

TEST(ClientMessageTest, a_message_that_outgrows_itself_stays_in_one_buffer)
{
    protocol::ClientMessage msg;
    std::memset(msg.wr_ptr(100), 1, 100);
    ASSERT_TRUE(has_its_bytes_inside(msg));

    std::memset(msg.wr_ptr(500), 2, 500);

    ASSERT_FALSE(has_its_bytes_inside(msg));
    ASSERT_EQ(1U, msg.get_buffer().size());
    ASSERT_EQ(600U, msg.get_buffer()[0].size());
    ASSERT_EQ(1, msg.get_buffer()[0][0]);
    ASSERT_EQ(1, msg.get_buffer()[0][99]);
    ASSERT_EQ(2, msg.get_buffer()[0][100]);
    ASSERT_EQ(2, msg.get_buffer()[0][599]);

    // The block has room for what a request usually has
    const auto* block = msg.get_buffer()[0].data();
    std::memset(msg.wr_ptr(400), 3, 400);
    ASSERT_EQ(1U, msg.get_buffer().size());
    ASSERT_EQ(block, msg.get_buffer()[0].data());
    ASSERT_EQ(2, msg.get_buffer()[0][599]);
    ASSERT_EQ(3, msg.get_buffer()[0][999]);
}

// The value goes to the buffer which the thread keeps for long values
TEST(ClientMessageTest, a_long_value_after_a_short_message_has_its_own_buffer)
{
    protocol::ClientMessage msg;
    std::memset(msg.wr_ptr(100), 1, 100);

    std::memset(msg.wr_ptr(3000), 2, 3000);

    ASSERT_EQ(2U, msg.get_buffer().size());
    ASSERT_EQ(100U, msg.get_buffer()[0].size());
    ASSERT_LE(msg.get_buffer()[0].capacity(),
              protocol::ClientMessage::INLINE_DATA_SIZE);
    ASSERT_EQ(1, msg.get_buffer()[0][0]);
    ASSERT_EQ(1, msg.get_buffer()[0][99]);
    ASSERT_EQ(3000U, msg.get_buffer()[1].size());
    ASSERT_EQ(2, msg.get_buffer()[1][0]);
    ASSERT_EQ(2, msg.get_buffer()[1][2999]);
}

TEST(ClientMessageTest, a_cleared_message_has_room_for_one_as_long)
{
    protocol::ClientMessage msg;
    std::memset(msg.wr_ptr(100), 1, 100);
    // does not fit the buffer that the first bytes took
    std::memset(msg.wr_ptr(2000), 2, 2000);
    ASSERT_EQ(2U, msg.get_buffer().size());

    msg.clear();
    ASSERT_EQ(1U, msg.get_buffer().size());
    ASSERT_TRUE(msg.get_buffer()[0].empty());

    std::memset(msg.wr_ptr(100), 1, 100);
    std::memset(msg.wr_ptr(2000), 2, 2000);
    ASSERT_EQ(1U, msg.get_buffer().size());
    ASSERT_EQ(2100U, msg.get_buffer()[0].size());
    ASSERT_EQ(1, msg.get_buffer()[0][99]);
    ASSERT_EQ(2, msg.get_buffer()[0][100]);
    ASSERT_EQ(2, msg.get_buffer()[0][2099]);
}

TEST(ClientMessageTest, a_cleared_message_does_not_keep_a_very_long_buffer)
{
    const size_t very_long = 100 * 1000;
    protocol::ClientMessage msg;
    std::memset(msg.wr_ptr(100), 1, 100);
    std::memset(msg.wr_ptr(very_long), 2, very_long);
    ASSERT_EQ(2U, msg.get_buffer().size());

    msg.clear();
    ASSERT_EQ(1U, msg.get_buffer().size());
    ASSERT_LT(msg.get_buffer()[0].capacity(), very_long);

    protocol::ClientMessage one_buffer;
    std::memset(one_buffer.wr_ptr(very_long), 2, very_long);
    one_buffer.clear();
    ASSERT_TRUE(one_buffer.get_buffer().empty());
}

TEST(ClientMessageTest, a_thread_reuses_the_long_buffer_of_a_message_it_freed)
{
    const auto long_buffer_of = [](size_t length) {
        std::unique_ptr<protocol::ClientMessage> msg(
          new protocol::ClientMessage);
        std::memset(msg->wr_ptr(100), 1, 100);
        // does not fit the buffer that the first bytes took
        std::memset(msg->wr_ptr(length), 2, length);
        return msg;
    };

    // takes what this thread may have kept from the tests before
    auto holds_older_buffer = long_buffer_of(5000);

    long_buffer_of(5000).reset();
    auto second = long_buffer_of(2000);
    ASSERT_EQ(2U, second->get_buffer().size());
    ASSERT_EQ(2000U, second->get_buffer()[1].size());
    ASSERT_EQ(2, second->get_buffer()[1][1999]);
    // With swap() in place of the assignment which takes the buffer of the
    // thread, this fails with Boost 1.83 only: there, swap() called on an
    // empty buffer that has its bytes inside leaves the block of the other
    // one where it is. Later versions move the block.
    ASSERT_GE(second->get_buffer()[1].capacity(), 5000U);

    // a thread keeps one buffer, and this one is in use
    auto third = long_buffer_of(2000);
    ASSERT_LT(third->get_buffer()[1].capacity(), 5000U);

    // the buffer of a message stays with the thread that frees the message
    std::thread([&]() { second.reset(); }).join();
    auto fourth = long_buffer_of(2000);
    ASSERT_LT(fourth->get_buffer()[1].capacity(), 5000U);

    // a very long buffer is not kept
    long_buffer_of(100 * 1000).reset();
    auto fifth = long_buffer_of(2000);
    ASSERT_LT(fifth->get_buffer()[1].capacity(), 100U * 1000);
}

TEST(ClientMessageTest, a_message_is_freed_after_the_buffer_of_its_thread)
{
    const auto long_message = []() {
        std::unique_ptr<protocol::ClientMessage> msg(
          new protocol::ClientMessage);
        std::memset(msg->wr_ptr(100), 1, 100);
        std::memset(msg->wr_ptr(3000), 2, 3000);
        return msg;
    };

    // Nothing to assert: an access to the buffer which the thread no longer
    // has is found by the address sanitizer.
    std::thread([&]() {
        struct frees_late
        {
            std::unique_ptr<protocol::ClientMessage> msg;
            std::function<std::unique_ptr<protocol::ClientMessage>()> another;

            ~frees_late()
            {
                msg.reset();
                another().reset();
            }
        };
        // Made before the thread keeps a buffer, so destroyed after it
        thread_local frees_late late;
        late.another = long_message;
        late.msg = long_message();
        long_message().reset();
    }).join();
}

TEST(ClientMessageTest, test_decode_sql_column_metadata)
{
    const unsigned char bytes[] = {
        6, 0, 0, 0, 0, 16,  11,  0,   0,  0,  0,   0, 1, 0, 0, 0, 0, 12,
        0, 0, 0, 0, 0, 102, 111, 111, 98, 97, 114, 6, 0, 0, 0, 0, 8,
    };

    protocol::ClientMessage msg;
    std::memcpy(msg.wr_ptr(sizeof(bytes)), bytes, sizeof(bytes));
    msg.wrap_for_read();

    auto col_metadata = msg.get<sql::sql_column_metadata>();

    EXPECT_EQ("foobar", col_metadata.name);
    EXPECT_EQ(sql::sql_column_type::boolean, col_metadata.type);
    EXPECT_EQ(false, col_metadata.nullable);
}

TEST(ClientMessageTest, test_decode_sql_page)
{
    const unsigned char bytes[] = {
        6,  0,  0,   0, 0, 16,  7,   0,   0,   0,   0, 0, 1, 14, 0,  0,
        0,  0,  0,   0, 0, 0,   0,   0,   0,   0,   0, 6, 0, 0,  0,  0,
        16, 9,  0,   0, 0, 0,   0,   102, 111, 111, 9, 0, 0, 0,  0,  0,
        98, 97, 114, 6, 0, 0,   0,   0,   8,   6,   0, 0, 0, 0,  16, 10,
        0,  0,  0,   0, 0, 116, 101, 115, 116, 6,   0, 0, 0, 0,  0,  6,
        0,  0,  0,   0, 8, 6,   0,   0,   0,   0,   8,
    };

    protocol::ClientMessage msg;
    std::memcpy(msg.wr_ptr(sizeof(bytes)), bytes, sizeof(bytes));
    msg.wrap_for_read();

    std::vector<sql::sql_column_metadata> columns_metadata{
        { "foo", sql::sql_column_type::varchar, true },
        { "test", sql::sql_column_type::varchar, true },
    };
    auto row_metadata =
      std::make_shared<sql::sql_row_metadata>(std::move(columns_metadata));
    auto page =
      protocol::codec::builtin::sql_page_codec::decode(msg, row_metadata);

    EXPECT_EQ(true, page->last());
    EXPECT_EQ((std::vector<sql::sql_column_type>{
                sql::sql_column_type::varchar,
                sql::sql_column_type::varchar,
              }),
              page->column_types());
    auto& all_rows = page->rows();
    ASSERT_EQ(2, all_rows.size());
    auto& row1 = all_rows[0];
    ASSERT_EQ(boost::make_optional<std::string>("foo"),
              row1.get_object<std::string>(0));
    ASSERT_EQ(boost::make_optional<std::string>("test"),
              row1.get_object<std::string>(1));

    auto& row2 = all_rows[1];
    ASSERT_EQ(boost::make_optional<std::string>("bar"),
              row2.get_object<std::string>(0));
    ASSERT_EQ(boost::make_optional<std::string>(""),
              row2.get_object<std::string>(1));
    ASSERT_THROW(row1.get_object<int32_t>(0), boost::bad_any_cast);
}

TEST(ClientMessageTest, test_decode_sql_page_with_null)
{
    const unsigned char bytes[] = {
        6,  0, 0, 0, 0, 16, 7, 0, 0, 0, 0, 0, 0,             // not the last
        10, 0, 0, 0, 0, 0,  0, 0, 0, 0,                      // one varchar
        6,  0, 0, 0, 0, 16, 9, 0, 0, 0, 0, 0, 'f', 'o', 'o', // list
        6,  0, 0, 0, 0, 4,  6, 0, 0, 0, 0, 8,                // null, end
        6,  0, 0, 0, 0, 8,                                   // end of page
    };

    protocol::ClientMessage msg;
    std::memcpy(msg.wr_ptr(sizeof(bytes)), bytes, sizeof(bytes));
    msg.wrap_for_read();

    auto page = protocol::codec::builtin::sql_page_codec::decode(
      msg,
      std::make_shared<sql::sql_row_metadata>(
        std::vector<sql::sql_column_metadata>{
          { "foo", sql::sql_column_type::varchar, true } }));

    EXPECT_FALSE(page->last());
    ASSERT_EQ(2, page->row_count());
    ASSERT_EQ(boost::make_optional<std::string>("foo"),
              page->rows()[0].get_object<std::string>(0));
    ASSERT_EQ(boost::none, page->rows()[1].get_object<std::string>(0));
}

// The race for the index is not forced. If two threads build it at the same
// time they corrupt memory. AddressSanitizer, which the Debug jobs have,
// reports that in every run (50 rounds: 30 of 30 on 4 cores). Without it a run
// crashes in one of some hundred rounds (50 rounds: 7 of 40 runs, 2000 rounds:
// 40 of 40).
TEST(SqlRowMetadataTest, columns_are_found_by_name_by_many_threads)
{
    std::vector<sql::sql_column_metadata> columns;
    for (int i = 0; i < 20; ++i) {
        columns.push_back({ "column" + std::to_string(i),
                            sql::sql_column_type::integer,
                            true });
    }
    // Fewer rounds on a slow machine, where the threads take long to start
    const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (int round = 0;
         round < 2000 && std::chrono::steady_clock::now() < deadline;
         ++round) {
        // The first search makes the index
        const sql::sql_row_metadata metadata(columns);
        std::vector<std::thread> threads;
        std::atomic<int> found{ 0 };
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&]() {
                for (std::size_t i = 0; i < columns.size(); ++i) {
                    auto it = metadata.find_column(columns[i].name);
                    if (it != metadata.end() && it->second == i) {
                        ++found;
                    }
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }
        ASSERT_EQ(4 * 20, found);
        ASSERT_EQ(metadata.end(), metadata.find_column("none"));
    }
}

TEST(SqlRowMetadataTest, a_copy_finds_its_own_columns)
{
    sql::sql_row_metadata first({ { "a", sql::sql_column_type::date, true } });
    ASSERT_NE(first.end(), first.find_column("a"));
    const sql::sql_row_metadata second(
      { { "b", sql::sql_column_type::date, true },
        { "a", sql::sql_column_type::date, true } });

    auto copy = second;
    ASSERT_EQ(second, copy);
    ASSERT_NE(copy.end(), copy.find_column("a"));
    ASSERT_EQ(1U, copy.find_column("a")->second);

    first = second;
    ASSERT_NE(first.end(), first.find_column("b"));
    ASSERT_EQ(1U, first.find_column("a")->second);
}

TEST(ClientMessageTest, the_buffers_of_a_response_with_many_frames_double)
{
    const size_t frame_len = 600, frames = 100;
    std::vector<char> bytes(frame_len * frames, 'x');
    for (size_t i = 0; i < frames; ++i) {
        protocol::ClientMessage::frame_header_type header{};
        header.frame_len = static_cast<int32_t>(frame_len);
        header.flags = i + 1 == frames ? protocol::ClientMessage::IS_FINAL_FLAG
                                       : protocol::ClientMessage::DEFAULT_FLAGS;
        std::memcpy(&bytes[i * frame_len], &header, sizeof(header));
        bytes[i * frame_len + 10] = static_cast<char>(i);
    }

    // all at once, and in pieces which end in the middle of a frame
    for (size_t piece : { bytes.size(), size_t(1000), size_t(77) }) {
        protocol::ClientMessage msg;
        bool is_final = false;
        size_t remaining_in_frame = 0;
        std::vector<char> pending;
        for (size_t read = 0; read < bytes.size();) {
            auto length = (std::min)(piece, bytes.size() - read);
            pending.insert(pending.end(),
                           bytes.begin() + read,
                           bytes.begin() + read + length);
            read += length;
            util::ByteBuffer buffer(pending.data(), pending.size());
            buffer.safe_increment_position(pending.size());
            buffer.flip();
            msg.fill_message_from(buffer, is_final, remaining_in_frame);
            pending.erase(pending.begin(), pending.end() - buffer.remaining());
        }

        ASSERT_TRUE(is_final);
        ASSERT_EQ(bytes.size(), msg.size());
        ASSERT_LT(msg.get_buffer().size(), 12U);
        msg.wrap_for_read();
        for (size_t i = 0; i < frames; ++i) {
            auto frame = msg.get_frame_bytes();
            ASSERT_EQ(frame_len - 6, frame.size());
            ASSERT_EQ(static_cast<hazelcast::byte>(i), frame[4]);
        }
    }
}

// Only the first buffer of a message has room for a few bytes without a
// block. Each later one is a block, or every short piece would get its own.
TEST(ClientMessageTest, a_request_with_many_short_entries_has_few_buffers)
{
    constexpr auto BLOCK = protocol::ClientMessage::EXPECTED_DATA_BLOCK_SIZE;
    constexpr size_t LONGEST_FRAME =
      protocol::ClientMessage::SIZE_OF_FRAME_LENGTH_AND_FLAGS + 50;
    std::vector<
      std::pair<serialization::pimpl::data, serialization::pimpl::data>>
      entries;
    for (int i = 0; i < 1000; ++i) {
        std::vector<hazelcast::byte> key(20), value(50);
        key[8] = static_cast<hazelcast::byte>(i);
        value[8] = static_cast<hazelcast::byte>(i >> 8);
        entries.emplace_back(serialization::pimpl::data(std::move(key)),
                             serialization::pimpl::data(std::move(value)));
    }

    auto msg = protocol::codec::map_putall_encode("map", entries, true);

    // 82 KB. A block is full when the next frame has no room in it.
    ASSERT_GT(msg.size(), 80U * 1000);
    ASSERT_LE(msg.get_buffer().size(),
              msg.size() / (BLOCK - LONGEST_FRAME) + 1);
    for (const auto& each : msg.get_buffer()) {
        ASSERT_GE(each.capacity(), BLOCK);
    }

    msg.wrap_for_read();
    msg.skip_frame();
    ASSERT_EQ("map", msg.get<std::string>());
    ASSERT_EQ(entries, (msg.get<decltype(entries)>()));
}

TEST(ClientMessageTest, a_request_with_many_values_has_few_buffers)
{
    const size_t count = 100;
    std::vector<serialization::pimpl::data> values;
    for (size_t i = 0; i < count; ++i) {
        std::vector<hazelcast::byte> bytes(600);
        bytes[8] = static_cast<hazelcast::byte>(i);
        values.emplace_back(std::move(bytes));
    }

    auto msg = protocol::codec::queue_addall_encode("queue", values);
    // 60 KB in buffers of 16 KB, and the one with the header
    ASSERT_LE(msg.get_buffer().size(), 5U);

    msg.wrap_for_read();
    msg.skip_frame();
    ASSERT_EQ("queue", msg.get<std::string>());
    ASSERT_EQ(values, msg.get<std::vector<serialization::pimpl::data>>());

    // A request with one long value has no more than the value needs. On a
    // thread of its own: this one may have kept a longer buffer to reuse.
    std::thread([]() {
        auto one = protocol::codec::queue_addall_encode(
          "queue",
          { serialization::pimpl::data(std::vector<hazelcast::byte>(5000)) });
        ASSERT_EQ(2U, one.get_buffer().size());
        ASSERT_LT(one.get_buffer()[1].capacity(), 5100U);
    }).join();

    // One buffer takes a few short values, among them one without bytes
    std::vector<serialization::pimpl::data> few{
        serialization::pimpl::data(std::vector<hazelcast::byte>(12)),
        serialization::pimpl::data(),
        serialization::pimpl::data(std::vector<hazelcast::byte>(12))
    };
    auto fewer = protocol::codec::queue_addall_encode("queue", few);
    ASSERT_EQ(1U, fewer.get_buffer().size());
}

TEST(ClientMessageTest, test_decode_sql_error)
{
    const unsigned char bytes[] = {
        6,  0,   0,   0,  0,   16,  27, 0,  0,   0,   0,   0,   42,  0,  0,
        0,  0,   235, 72, 204, 144, 69, 69, 157, 199, 201, 252, 246, 76, 74,
        22, 201, 185, 9,  0,   0,   0,  0,  0,   102, 111, 111, 9,   0,  0,
        0,  0,   0,   98, 97,  114, 6,  0,  0,   0,   0,   8,
    };

    protocol::ClientMessage msg;
    std::memcpy(msg.wr_ptr(sizeof(bytes)), bytes, sizeof(bytes));
    msg.wrap_for_read();

    auto err = msg.get<sql::impl::sql_error>();

    EXPECT_EQ(42, err.code);
    EXPECT_EQ(boost::optional<std::string>{ "foo" }, err.message);
    EXPECT_EQ(
      boost::uuids::string_generator{}("c79d4545-90cc-48eb-b9c9-164a4cf6fcc9"),
      err.originating_member_id);
    EXPECT_EQ(boost::optional<std::string>{ "bar" }, err.suggestion);
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {

TEST(MemberTest, every_constructor_should_set_the_address_and_the_uuid)
{
    // Not zero, so that a field that is not set shows. The uuid can show it
    // only with Boost before 1.86, which the nightly builds use.
    alignas(member) unsigned char memory[sizeof(member)];
    auto fill = [&memory]() {
        // volatile: the compiler may drop other writes before a placement new
        volatile unsigned char* bytes = memory;
        for (size_t i = 0; i < sizeof(memory); ++i) {
            bytes[i] = 0xAB;
        }
    };
    auto check = [&fill](member* m, int port, boost::uuids::uuid uuid) {
        EXPECT_EQ(address("localhost", port), m->get_address());
        EXPECT_EQ(uuid, m->get_uuid());
        m->~member();
        fill();
    };
    boost::uuids::uuid nil{};
    boost::uuids::uuid uuid{};
    uuid.data[0] = 1;
    address with_port("localhost", 5701);

    fill();
    check(new (memory) member(), 0, nil);
    check(new (memory) member(with_port), 5701, nil);
    check(new (memory) member(uuid), 0, uuid);
    check(new (memory) member(with_port, uuid, false, {}, {}), 5701, uuid);
}

TEST(hot_restart_test, test_membership_events)
{
    HazelcastServerFactory server_factory(
      "hazelcast/test/resources/hot-restart.xml");
    HazelcastServer server(server_factory);

    client_config conf;
    conf.set_cluster_name("hot-restart-test");

    auto client = new_client(std::move(conf)).get();

    boost::latch join{ 1 }, leave{ 1 };

    client.get_cluster().add_membership_listener(
      membership_listener()
        .on_joined([&join](const membership_event& ev) { join.count_down(); })
        .on_left([&leave](const membership_event& ev) { leave.count_down(); }));

    auto old_uuid = server.get_member().uuid;

    ASSERT_TRUE(server.shutdown());
    ASSERT_TRUE(server.start());

    ASSERT_EQ(old_uuid, server.get_member().uuid);

    ASSERT_TRUE_EVENTUALLY(client.get_lifecycle_service().is_running());

    ASSERT_OPEN_EVENTUALLY(leave);
    ASSERT_OPEN_EVENTUALLY(join);

    client.shutdown().get();
}

class connection_manager_translate : public ClientTest
{
public:
    static const address private_address;
    static const address public_address;

    class test_address_provider : public connection::AddressProvider
    {
    public:
        boost::optional<address> translate(const address& addr) override
        {
            if (addr == private_address) {
                return public_address;
            }

            return boost::none;
        }

        std::vector<address> load_addresses() override
        {
            return std::vector<address>{ { "localhost", 5701 } };
        }
    };

protected:
    static HazelcastServer* instance_;

    static void SetUpTestCase()
    {
        instance_ = new HazelcastServer(default_server_factory());
    }

    static void TearDownTestCase() { delete instance_; }
};

HazelcastServer* connection_manager_translate::instance_ = nullptr;
const address connection_manager_translate::private_address{ "localhost",
                                                             5701 };
const address connection_manager_translate::public_address{ "245.245.245.245",
                                                            5701 };

TEST_F(connection_manager_translate, test_translate_is_used)
{
    // given
    client_config config;
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(1));
    auto client = new_client(std::move(config)).get();
    spi::ClientContext ctx(client);
    connection::ClientConnectionManagerImpl connection_manager(
      ctx,
      std::unique_ptr<connection::AddressProvider>(
        new test_address_provider{}));

    // throws exception because it can't connect to the cluster using translated
    // public unreachable address
    ASSERT_THROW(connection_manager.start(), exception::illegal_state);

    client.shutdown().get();
}

TEST_F(connection_manager_translate,
       test_translate_is_used_when_member_has_public_client_address)
{
    // given
    client_config config;
    config.get_network_config().use_public_address(true);
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(1));
    auto client = new_client(std::move(config)).get();
    spi::ClientContext ctx(client);

    member m(
      public_address,
      ctx.get_hazelcast_client_implementation()->random_uuid(),
      false,
      {},
      { { endpoint_qualifier{ 1, "public" }, address{ "127.0.0.1", 5701 } } });

    auto conn = ctx.get_connection_manager().get_or_connect(m);
    ASSERT_TRUE(conn);

    client.shutdown().get();
}

TEST_F(connection_manager_translate,
       test_translate_is_not_used_when_public_ip_is_disabled)
{
    // given
    client_config config;
    config.get_network_config().use_public_address(false);
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(1));
    auto client = new_client(std::move(config)).get();
    spi::ClientContext ctx(client);

    member m(
      public_address,
      ctx.get_hazelcast_client_implementation()->random_uuid(),
      false,
      {},
      { { endpoint_qualifier{ 1, "public" }, address{ "127.0.0.1", 5701 } } });

    ASSERT_THROW(ctx.get_connection_manager().get_or_connect(m),
                 boost::system::system_error);

    client.shutdown().get();
}

TEST_F(connection_manager_translate, default_config_uses_private_addresses)
{
    ASSERT_FALSE(client_config().get_network_config().use_public_address());
}

TEST_F(
  connection_manager_translate,
  if_remote_adress_provider_cannot_translate_adress_translate_should_throw_an_exception)
{
    auto client = new_client().get();
    spi::ClientContext ctx(client);
    connection::ClientConnectionManagerImpl connection_manager(
      ctx,
      std::unique_ptr<connection::AddressProvider>(
        new spi::impl::discovery::remote_address_provider{
          []() { return std::unordered_map<address, address>{}; }, true }));

    std::random_device rand{};
    member dummy_member(
      address{ "255.255.255.255", 40000 },
      boost::uuids::basic_random_generator<std::random_device>{ rand }(),
      false,
      std::unordered_map<std::string, std::string>{},
      std::unordered_map<endpoint_qualifier, address>{});
    EXPECT_THROW(connection_manager.get_or_connect(dummy_member),
                 exception::hazelcast_);

    client.shutdown().get();
}

struct ClientStateOutput : ::testing::Test
{};

TEST_F(ClientStateOutput, test_output)
{
    using client_state = connection::ClientConnectionManagerImpl::client_state;

    auto to_string = [](client_state st) {
        std::stringstream ss;

        ss << st;

        return ss.str();
    };

    EXPECT_EQ(to_string(client_state::CONNECTED_TO_CLUSTER),
              "CONNECTED_TO_CLUSTER");
    EXPECT_EQ(to_string(client_state::DISCONNECTED_FROM_CLUSTER),
              "DISCONNECTED_FROM_CLUSTER");
    EXPECT_EQ(to_string(client_state::INITIAL), "INITIAL");
    EXPECT_EQ(to_string(client_state::INITIALIZED_ON_CLUSTER),
              "INITIALIZED_ON_CLUSTER");
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace thread_pool {

class ThreadPoolTest
  : public ClientTest
  , public testing::WithParamInterface<int32_t>
{
protected:
    struct ThreadState
    {
        explicit ThreadState(int latch_count)
          : latch1(latch_count)
        {
        }

        boost::latch latch1;
        std::set<boost::thread::id> thread_ids;
    };

protected:
    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
    }

    static void TearDownTestCase()
    {
        delete client;
        delete instance;

        client = nullptr;
        instance = nullptr;
    }

    static HazelcastServer* instance;
    static hazelcast_client* client;
};

HazelcastServer* ThreadPoolTest::instance = nullptr;
hazelcast_client* ThreadPoolTest::client = nullptr;

TEST_P(ThreadPoolTest, testEqualThreadAndJobs)
{
    int32_t num_of_thread = 5;
    int32_t num_of_jobs = GetParam();
    client_config config;
    config.set_executor_pool_size(num_of_thread);

    if (client != nullptr) {
        client->shutdown().get();
    }
    client = new hazelcast_client{ new_client(std::move(config)).get() };

    spi::ClientContext ctx(*client);
    auto state = std::make_shared<ThreadState>(num_of_jobs);
    std::mutex mutex_for_thread_id;
    uint32_t expected_thread_num = std::min(num_of_jobs, num_of_thread);
    boost::barrier sync_barrier(expected_thread_num);

    ASSERT_EQ(0, state->thread_ids.size());
    for (int i = 0; i < num_of_jobs; i++) {
        ctx.get_client_execution_service().get_user_executor().submit(
          [state, &mutex_for_thread_id, &sync_barrier]() {
              sync_barrier.count_down_and_wait();
              auto curr_thread_id = boost::this_thread::get_id();
              {
                  std::lock_guard<std::mutex> lg(mutex_for_thread_id);
                  state->thread_ids.insert(curr_thread_id);
              }
              state->latch1.count_down();
          });
    }
    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(expected_thread_num, state->thread_ids.size());
}

// Submits twice as many jobs as the configured pool size, so the assertion is
// an exact thread count rather than min(jobs, size). Each parameter differs
// from SCHEMA_REPLICATION_POOL_SIZE_DEFAULT, so every case fails if the
// property is ignored.
TEST_P(ThreadPoolTest, testSchemaReplicationPoolSizeIsHonoured)
{
    int32_t num_of_thread = GetParam();
    int32_t num_of_jobs = num_of_thread * 2;

    client_config config;
    config.set_property(client_properties::SCHEMA_REPLICATION_POOL_SIZE,
                        std::to_string(num_of_thread));

    auto local_client = new_client(std::move(config)).get();

    spi::ClientContext ctx(local_client);
    auto state = std::make_shared<ThreadState>(num_of_jobs);
    std::mutex mutex_for_thread_id;
    boost::barrier sync_barrier(num_of_thread);

    ASSERT_EQ(0, state->thread_ids.size());
    for (int i = 0; i < num_of_jobs; i++) {
        ctx.get_client_execution_service()
          .get_schema_replication_executor()
          .submit([state, &mutex_for_thread_id, &sync_barrier]() {
              sync_barrier.count_down_and_wait();
              auto curr_thread_id = boost::this_thread::get_id();
              {
                  std::lock_guard<std::mutex> lg(mutex_for_thread_id);
                  state->thread_ids.insert(curr_thread_id);
              }
              state->latch1.count_down();
          });
    }
    ASSERT_OPEN_EVENTUALLY(state->latch1);
    ASSERT_EQ(static_cast<size_t>(num_of_thread), state->thread_ids.size());

    local_client.shutdown().get();
}

INSTANTIATE_TEST_SUITE_P(ThreadPoolTestSuite,
                         ThreadPoolTest,
                         ::testing::Values(5, 10, 2));

TEST(schema_replication_pool_size_test, resolves_to_default_when_unset)
{
    client_properties properties({});

    ASSERT_EQ(
      3, properties.get_integer(properties.get_schema_replication_pool_size()));
}

TEST(schema_replication_pool_size_test, configured_value_overrides_default)
{
    client_properties properties(
      { { client_properties::SCHEMA_REPLICATION_POOL_SIZE, "7" } });

    ASSERT_EQ(
      7, properties.get_integer(properties.get_schema_replication_pool_size()));
}

} // namespace thread_pool
} // namespace test
} // namespace client
} // namespace hazelcast

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(pop)
#endif
