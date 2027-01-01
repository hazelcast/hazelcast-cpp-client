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
#include <chrono>
#include <climits>
#include <cmath>
#include <ctime>
#include <deque>
#include <functional>
#include <iostream>
#include <atomic>
#include <future>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <numeric>
#include <ostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/algorithm/string.hpp>
#include <boost/asio.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/thread/future.hpp>

#include <gtest/gtest.h>

#ifdef HZ_BUILD_WITH_SSL
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/x509.h>
#endif

#include <hazelcast/client/client_config.h>
#include <hazelcast/client/cluster.h>
#include <hazelcast/client/connection/ClientConnectionManagerImpl.h>
#include <hazelcast/client/connection/Connection.h>
#include <hazelcast/client/entry_event.h>
#include <hazelcast/client/exception/protocol_exceptions.h>
#include <hazelcast/client/hazelcast_client.h>
#include <hazelcast/client/imap.h>
#include <hazelcast/client/impl/Partition.h>
#include <hazelcast/client/initial_membership_event.h>
#include <hazelcast/client/itopic.h>
#include <hazelcast/client/lifecycle_listener.h>
#include <hazelcast/client/membership_listener.h>
#include <hazelcast/client/impl/auto_batcher.h>
#include <hazelcast/client/impl/id_batch.h>
#include <hazelcast/client/impl/vector_clock.h>
#include <hazelcast/client/multi_map.h>
#include <hazelcast/client/proxy/PNCounterImpl.h>
#include <hazelcast/client/reliable_topic.h>
#include <hazelcast/util/hz_thread_pool.h>
#include <hazelcast/client/serialization/pimpl/data_input.h>
#include <hazelcast/client/serialization/pimpl/data_output.h>
#include <hazelcast/client/serialization/serialization.h>
#include <hazelcast/client/socket_interceptor.h>
#include <hazelcast/client/socket.h>
#include <hazelcast/client/spi/ClientContext.h>
#include <hazelcast/logger.h>
#include <hazelcast/util/AddressHelper.h>
#include <hazelcast/util/AddressUtil.h>
#include <hazelcast/util/HashUtil.h>
#include <hazelcast/util/concurrency_detection.h>
#include <hazelcast/util/MurmurHash3.h>
#include <hazelcast/util/Util.h>

#ifdef HZ_BUILD_WITH_SSL
#include <hazelcast/client/internal/socket/SSLSocket.h>
#include <hazelcast/util/SyncHttpsClient.h>
#endif // HZ_BUILD_WITH_SSL

#include "ClientTest.h"
#include "HazelcastServer.h"
#include "HazelcastServerFactory.h"
#include "TestHelperFunctions.h"
#include "ringbuffer/StartsWithStringFilter.h"
#include "serialization/Serializables.h"
#include "remote_controller_client.h"

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(push)
#pragma warning(disable : 4996) // for unsafe getenv
#endif

namespace hazelcast {
namespace client {
namespace test {
extern std::shared_ptr<RemoteControllerClient> remoteController;

class ClientStatisticsTest : public ClientTest
{
protected:
    static const int STATS_PERIOD_SECONDS = 1;

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
    }

    static void TearDownTestCase()
    {
        delete instance;

        instance = nullptr;
    }

    static Response get_client_stats_from_server()
    {
        constexpr const char* script_template =
          ("clients = instance_0.getClientService().getConnectedClients()\n"
           "for client in clients:\n"
           "    if client.getName() == '%1%':\n"
           "        result = client.getClientAttributes()\n"
           "        break\n");

        std::string script =
          boost::str(boost::format(script_template) % get_test_name());

        Response response;
        remote_controller_client().executeOnController(
          response,
          default_server_factory().get_cluster_id(),
          script,
          Lang::PYTHON);
        return response;
    }

    static std::string unescape_special_characters(const std::string& value)
    {
        std::string escapedValue = boost::replace_all_copy(value, "\\,", ",");
        boost::replace_all(escapedValue, "\\=", "=");
        boost::replace_all(escapedValue, "\\\\", "\\");
        return escapedValue;
    }

    std::unordered_map<std::string, std::string> get_stats_from_response(
      const Response& stats_response)
    {
        std::unordered_map<std::string, std::string> statsMap;
        if (stats_response.success && !stats_response.result.empty()) {
            std::vector<std::string> keyValuePairs;
            boost::split(
              keyValuePairs, stats_response.result, boost::is_any_of(","));

            for (const auto& pair : keyValuePairs) {
                std::vector<std::string> keyValuePair;
                auto input = unescape_special_characters(pair);
                boost::split(keyValuePair, input, boost::is_any_of("="));

                if (keyValuePair.size() > 1) {
                    statsMap[keyValuePair[0]] = keyValuePair[1];
                } else {
                    statsMap[keyValuePair[0]] = "";
                }
            }
        }

        return statsMap;
    }

    std::unordered_map<std::string, std::string> get_stats()
    {
        auto statsResponse = get_client_stats_from_server();

        return get_stats_from_response(statsResponse);
    }

    bool verify_client_stats_from_server_is_not_empty()
    {
        auto response = get_client_stats_from_server();
        return response.success && !response.result.empty();
    }

    std::unique_ptr<hazelcast_client> create_hazelcast_client()
    {
        client_config clientConfig;

        clientConfig.set_instance_name(get_test_name());

        clientConfig.set_property(client_properties::STATISTICS_ENABLED, "true")
          .set_property(client_properties::STATISTICS_PERIOD_SECONDS,
                        std::to_string(STATS_PERIOD_SECONDS))
          // add IMap Near Cache config
          .add_near_cache_config(config::near_cache_config(get_test_name()));

        clientConfig.get_connection_strategy_config()
          .get_retry_config()
          .set_cluster_connect_timeout(std::chrono::seconds(20))
          .set_initial_backoff_duration(std::chrono::milliseconds(100))
          .set_max_backoff_duration(std::chrono::seconds(4))
          .set_multiplier(3)
          .set_jitter(0.8);

        return std::unique_ptr<hazelcast_client>(
          new hazelcast_client{ new_client(std::move(clientConfig)).get() });
    }

    void wait_for_first_statistics_collection()
    {
        ASSERT_TRUE_EVENTUALLY_WITH_TIMEOUT(
          verify_client_stats_from_server_is_not_empty(),
          3 * STATS_PERIOD_SECONDS);
    }

    std::string get_client_local_address(hazelcast_client& client)
    {
        spi::ClientContext clientContext(client);
        connection::ClientConnectionManagerImpl& connectionManager =
          clientContext.get_connection_manager();
        auto connection = connectionManager.get_random_connection();
        auto localSocketAddress = connection->get_local_socket_address();
        std::ostringstream localAddressString;
        localAddressString << localSocketAddress->get_host() << ":"
                           << localSocketAddress->get_port();
        return localAddressString.str();
    }

    bool is_stats_updated(const std::string& last_statistics_collection_time)
    {
        auto stats = get_stats();
        if (stats["lastStatisticsCollectionTime"] !=
            last_statistics_collection_time) {
            return true;
        }
        return false;
    }

    void produce_some_stats(hazelcast_client& client)
    {
        auto map = client.get_map(get_test_name()).get();
        produce_some_stats(map);
    }

    void produce_some_stats(std::shared_ptr<imap>& map)
    {
        auto nearCacheStatsImpl =
          std::static_pointer_cast<monitor::impl::NearCacheStatsImpl>(
            map->get_local_map_stats().get_near_cache_stats());

        auto invalidationRequests =
          nearCacheStatsImpl->get_invalidation_requests();

        map->put(5, 10).get();

        // 3 invalidation requests: Two locally during map->put and one from
        // server
        ASSERT_EQ_EVENTUALLY(invalidationRequests + 3,
                             nearCacheStatsImpl->get_invalidation_requests());

        ASSERT_EQ(10, (*map->get<int, int>(5).get()));
        ASSERT_EQ(10, (*map->get<int, int>(5).get()));
    }

    std::string to_string(
      const std::unordered_map<std::string, std::string>& map)
    {
        std::ostringstream out;
        out << "Map {" << std::endl;
        for (const auto& entry : map) {
            out << "\t\t(" << entry.first << " , " << entry.second << ")"
                << std::endl;
        }
        out << "}" << std::endl;

        return out.str();
    }

    static HazelcastServer* instance;
};

HazelcastServer* ClientStatisticsTest::instance = NULL;

TEST_F(ClientStatisticsTest, testClientStatisticsDisabledByDefault)
{

    client_config clientConfig;
    clientConfig.set_property(client_properties::STATISTICS_PERIOD_SECONDS,
                              "1");

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    // sleep twice the collection period
    std::this_thread::sleep_for(std::chrono::seconds(2));
    ;

    Response statsFromServer = get_client_stats_from_server();
    ASSERT_TRUE(statsFromServer.success);
    ASSERT_TRUE(statsFromServer.message.empty())
      << "Statistics should be disabled by default.";

    client.shutdown().get();
}

TEST_F(ClientStatisticsTest, testNoUpdateWhenDisabled)
{
    client_config clientConfig;
    clientConfig.set_property(client_properties::STATISTICS_ENABLED, "false")
      .set_property(client_properties::STATISTICS_PERIOD_SECONDS, "1");

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    ASSERT_TRUE_ALL_THE_TIME(get_stats().empty(), 2);

    client.shutdown().get();
}

TEST_F(ClientStatisticsTest, testClientStatisticsDisabledWithWrongValue)
{

    client_config clientConfig;
    clientConfig.set_property(client_properties::STATISTICS_ENABLED, "trueee");

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    // sleep twice the collection period
    std::this_thread::sleep_for(std::chrono::seconds(2));
    ;

    Response statsFromServer = get_client_stats_from_server();
    ASSERT_TRUE(statsFromServer.success);
    ASSERT_TRUE(statsFromServer.message.empty())
      << "Statistics should not be enabled with wrong value.";

    client.shutdown().get();
}

TEST_F(ClientStatisticsTest, testClientStatisticsContent)
{
    client_config clientConfig;
    std::string test_name = get_test_name();
    clientConfig.set_instance_name(test_name);
    clientConfig.add_near_cache_config(config::near_cache_config(test_name));
    clientConfig.set_property(client_properties::STATISTICS_ENABLED, "true")
      .set_property(client_properties::STATISTICS_PERIOD_SECONDS, "1");

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    // initialize near cache
    client.get_map(test_name).get();

    // sleep twice the collection period
    std::this_thread::sleep_for(std::chrono::seconds(2));
    ;

    Response statsFromServer;
    ASSERT_TRUE_EVENTUALLY(
      (statsFromServer = get_client_stats_from_server()).success &&
      !statsFromServer.result.empty());
    ASSERT_TRUE(statsFromServer.success);
    ASSERT_FALSE(statsFromServer.result.empty());

    std::string localAddress = get_client_local_address(client);

    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("clientName=") +
                                          client.get_name()));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find("lastStatisticsCollectionTime="));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find("enterprise=false"));
    ASSERT_NE(std::string::npos, statsFromServer.result.find("clientType=CPP"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("clientVersion=") +
                                          HAZELCAST_VERSION));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find("clusterConnectionTimestamp="));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("clientAddress=") +
                                          localAddress));

    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "creationTime"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "evictions"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "hits"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "lastPersistenceDuration"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "lastPersistenceKeyCount"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "lastPersistenceTime"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "lastPersistenceWrittenBytes"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "misses"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "ownedEntryCount"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "expirations"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "invalidations"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "invalidationRequests"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "ownedEntryMemoryCost"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "creationTime"));
    ASSERT_NE(std::string::npos,
              statsFromServer.result.find(std::string("nc.") + test_name + "." +
                                          "creationTime"));

    client.shutdown().get();
}

TEST_F(ClientStatisticsTest, testStatisticsCollectionNonDefaultPeriod)
{
    auto statsMap = get_stats();
    std::string previous_stat_time;
    if (!statsMap.empty()) {
        previous_stat_time = statsMap["clusterConnectionTimestamp"];
    }

    std::unique_ptr<hazelcast_client> client = create_hazelcast_client();

    int64_t clientConnectionTime = util::current_time_millis();

    // wait enough time for statistics collection
    wait_for_first_statistics_collection();
    ASSERT_TRUE_EVENTUALLY(previous_stat_time !=
                           get_stats()["clusterConnectionTimestamp"]);

    Response statsResponse = get_client_stats_from_server();
    ASSERT_TRUE(statsResponse.success);
    auto& stats = statsResponse.result;
    ASSERT_TRUE(!stats.empty());

    statsMap = get_stats_from_response(statsResponse);

    ASSERT_EQ(1U, statsMap.count("clusterConnectionTimestamp"))
      << "clusterConnectionTimestamp stat should exist (" << stats << ")";
    int64_t connectionTimeStat;
    ASSERT_NO_THROW(
      (connectionTimeStat = std::stoll(statsMap["clusterConnectionTimestamp"])))
      << "connectionTimeStat value is not in correct (" << stats << ")";

    ASSERT_EQ(1U, statsMap.count("clientAddress"))
      << "clientAddress stat should exist (" << stats << ")";
    std::string expectedClientAddress = get_client_local_address(*client);
    ASSERT_EQ(expectedClientAddress, statsMap["clientAddress"]);

    ASSERT_EQ(1U, statsMap.count("clientVersion"))
      << "clientVersion stat should exist (" << stats << ")";
    ASSERT_EQ(HAZELCAST_VERSION, statsMap["clientVersion"]);

    ASSERT_EQ(std::to_string(util::get_available_core_count()),
              statsMap["runtime.availableProcessors"])
      << stats;

    // time measured by us after client connection should be greater than the
    // connection time reported by the statistics
    ASSERT_GE(clientConnectionTime, connectionTimeStat)
      << "connectionTimeStat was " << connectionTimeStat
      << ", clientConnectionTime was " << clientConnectionTime << "(" << stats
      << ")";

    std::string mapHitsKey = "nc." + get_test_name() + ".hits";
    ASSERT_EQ(0U, statsMap.count(mapHitsKey))
      << mapHitsKey << " stat should not exist (" << stats << ")";

    ASSERT_EQ(1U, statsMap.count("lastStatisticsCollectionTime"))
      << "lastStatisticsCollectionTime stat should exist (" << stats << ")";
    std::string lastStatisticsCollectionTimeString =
      statsMap["lastStatisticsCollectionTime"];
    ASSERT_NO_THROW(
      (boost::lexical_cast<int64_t>(lastStatisticsCollectionTimeString)))
      << "lastStatisticsCollectionTime value is not in correct (" << stats
      << ")";

    // this creates empty map statistics
    auto map = client->get_map(get_test_name()).get();

    statsMap = get_stats();
    lastStatisticsCollectionTimeString =
      statsMap["lastStatisticsCollectionTime"];

    // wait enough time for statistics collection
    ASSERT_TRUE_EVENTUALLY(
      is_stats_updated(lastStatisticsCollectionTimeString));

    statsMap = get_stats();
    ASSERT_EQ(1U, statsMap.count(mapHitsKey))
      << mapHitsKey << " stat should exist (" << to_string(statsMap) << ")";
    ASSERT_EQ("0", statsMap[mapHitsKey])
      << "Expected 0 map hits (" << to_string(statsMap) << ")";

    // produce map stat
    produce_some_stats(map);

    statsMap = get_stats();
    lastStatisticsCollectionTimeString =
      statsMap["lastStatisticsCollectionTime"];

    // wait enough time for statistics collection
    ASSERT_TRUE_EVENTUALLY(
      is_stats_updated(lastStatisticsCollectionTimeString));

    statsMap = get_stats();
    ASSERT_EQ(1U, statsMap.count(mapHitsKey))
      << mapHitsKey << " stat should exist (" << to_string(statsMap) << ")";
    ASSERT_EQ("1", statsMap[mapHitsKey])
      << "Expected 1 map hits (" << to_string(statsMap) << ")";

    client->shutdown().get();
}

TEST_F(ClientStatisticsTest, testStatisticsPeriod)
{
    std::unique_ptr<hazelcast_client> client = create_hazelcast_client();

    // wait enough time for statistics collection
    wait_for_first_statistics_collection();

    std::unordered_map<std::string, std::string> initialStats = get_stats();

    // produce map stat
    produce_some_stats(*client);

    // wait enough time for statistics collection
    ASSERT_TRUE_EVENTUALLY(
      is_stats_updated(initialStats["lastStatisticsCollectionTime"]));

    ASSERT_NE(initialStats, get_stats())
      << "initial statistics should not be the same as current stats";

    client->shutdown().get();
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace rb {
StartsWithStringFilter::StartsWithStringFilter(const std::string& start_string)
  : start_string_(start_string)
{
}
} // namespace rb
} // namespace test

namespace serialization {
int32_t
hz_serializer<test::rb::StartsWithStringFilter>::get_factory_id()
{
    return 666;
}

int32_t
hz_serializer<test::rb::StartsWithStringFilter>::get_class_id()
{
    return 14;
}

void
hz_serializer<test::rb::StartsWithStringFilter>::write_data(
  const test::rb::StartsWithStringFilter& object,
  object_data_output& out)
{
    out.write(object.start_string_);
}

test::rb::StartsWithStringFilter
hz_serializer<test::rb::StartsWithStringFilter>::read_data(
  object_data_input& in)
{
    return test::rb::StartsWithStringFilter(in.read<std::string>());
}
} // namespace serialization
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace rb {
class RingbufferTest : public ClientTest
{
public:
    RingbufferTest()
    {
        for (int i = 0; i < 11; ++i) {
            items_.emplace_back(std::to_string(i));
        }
    }

protected:
    void SetUp() override
    {
        std::string testName = get_test_name();
        client_ringbuffer_ = client->get_ringbuffer(testName).get();
        client2_ringbuffer_ = client2->get_ringbuffer(testName).get();
    }

    void TearDown() override
    {
        if (client_ringbuffer_) {
            client_ringbuffer_->destroy().get();
        }
        if (client2_ringbuffer_) {
            client2_ringbuffer_->destroy().get();
        }
    }

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        client = new hazelcast_client{ new_client(get_config()).get() };
        client2 = new hazelcast_client{ new_client(get_config()).get() };
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
        }

        if (client2) {
            client2->shutdown().get();
            delete client2;
        }

        delete instance;

        client = nullptr;
        client2 = nullptr;
        instance = nullptr;
    }

    static HazelcastServer* instance;
    static hazelcast_client* client;
    static hazelcast_client* client2;
    std::shared_ptr<ringbuffer> client_ringbuffer_;
    std::shared_ptr<ringbuffer> client2_ringbuffer_;
    std::vector<std::string> items_;

    static constexpr int64_t CAPACITY = 10;
};

constexpr int64_t RingbufferTest::CAPACITY;

HazelcastServer* RingbufferTest::instance = nullptr;
hazelcast_client* RingbufferTest::client = nullptr;
hazelcast_client* RingbufferTest::client2 = nullptr;

// The race for the capacity is not forced, and a proxy has it only once. If
// two threads set the capacity at the same time they corrupt memory, which
// shows as a report of AddressSanitizer, as a crash or as a call that does not
// end, and only in one of some hundred rounds. So the test takes the rounds of
// four seconds. On 4 cores that found a proxy without its mutex in 15 of 20
// runs with AddressSanitizer, which the Debug jobs have, and in none of 20
// without it; 20 rounds found it in none of 50 runs.
TEST_F(RingbufferTest, first_calls_of_several_threads)
{
    const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(4);
    // The first read_many() of a proxy asks for the capacity
    for (int round = 0;
         round < 1000 && std::chrono::steady_clock::now() < deadline;
         ++round) {
        auto rb =
          client->get_ringbuffer(get_test_name() + std::to_string(round)).get();
        rb->add(1).get();
        auto start = std::make_shared<std::atomic<bool>>(false);
        std::vector<boost::future<int32_t>> counts;
        for (int i = 0; i < 8; ++i) {
            counts.push_back(boost::async(boost::launch::async, [start, rb]() {
                while (!*start) {
                    std::this_thread::yield();
                }
                return rb->read_many(0, 1, 10).get().read_count();
            }));
        }
        *start = true;
        for (auto& count : counts) {
            ASSERT_EQ(boost::future_status::ready,
                      count.wait_for(boost::chrono::seconds(60)));
            ASSERT_EQ(1, count.get());
        }
        rb->destroy().get();
    }
}

static_assert(std::is_copy_constructible<ringbuffer>::value,
              "a program may copy a ringbuffer");

TEST_F(RingbufferTest, add_with_overflow_policy)
{
    using hazelcast::client::rb::overflow_policy;

    ASSERT_EQ(0, client_ringbuffer_->add(1, overflow_policy::OVERWRITE).get());
    ASSERT_EQ(1, client_ringbuffer_->add(2, overflow_policy::FAIL).get());
    ASSERT_EQ(2, client_ringbuffer_->read_one<int>(1).get().value());

    // The policies differ only when the ringbuffer is full, and it is full
    // only if its items expire: the member has a time to live for this name
    auto full = client->get_ringbuffer("RingbufferTestFull").get();
    for (int64_t i = 0; i < CAPACITY; ++i) {
        ASSERT_EQ(i, full->add(0, overflow_policy::FAIL).get());
    }
    ASSERT_EQ(-1, full->add(11, overflow_policy::FAIL).get());
    ASSERT_EQ(CAPACITY, full->add(12, overflow_policy::OVERWRITE).get());
    ASSERT_EQ(12, full->read_one<int>(CAPACITY).get().value());
    full->destroy().get();
}

TEST_F(RingbufferTest, testAPI)
{
    std::shared_ptr<ringbuffer> rb =
      client->get_ringbuffer(get_test_name() + "2").get();
    ASSERT_EQ(CAPACITY, rb->capacity().get());
    ASSERT_EQ(0, rb->head_sequence().get());
    ASSERT_EQ(-1, rb->tail_sequence().get());
    ASSERT_EQ(0, rb->size().get());
    ASSERT_EQ(CAPACITY, rb->remaining_capacity().get());
    ASSERT_THROW(rb->read_one<employee>(-1).get(), exception::illegal_argument);
    ASSERT_THROW(rb->read_one<employee>(1).get(), exception::illegal_argument);

    employee employee1("First", 10);
    employee employee2("Second", 20);

    ASSERT_EQ(0, rb->add<employee>(employee1).get());
    ASSERT_EQ(CAPACITY, rb->capacity().get());
    ASSERT_EQ(CAPACITY, rb->remaining_capacity().get());
    ASSERT_EQ(0, rb->head_sequence().get());
    ASSERT_EQ(0, rb->tail_sequence().get());
    ASSERT_EQ(1, rb->size().get());
    ASSERT_EQ(employee1, rb->read_one<employee>(0).get().value());
    ASSERT_THROW(rb->read_one<employee>(2).get(), exception::illegal_argument);

    ASSERT_EQ(1, rb->add<employee>(employee2).get());
    ASSERT_EQ(CAPACITY, rb->capacity().get());
    ASSERT_EQ(CAPACITY, rb->remaining_capacity().get());
    ASSERT_EQ(0, rb->head_sequence().get());
    ASSERT_EQ(1, rb->tail_sequence().get());
    ASSERT_EQ(2, rb->size().get());
    ASSERT_EQ(employee1, rb->read_one<employee>(0).get().value());
    ASSERT_EQ(employee2, rb->read_one<employee>(1).get().value());
    ASSERT_THROW(rb->read_one<employee>(3).get(), exception::illegal_argument);

    // insert many employees to fill the ringbuffer capacity
    for (int i = 0; i < CAPACITY - 2; ++i) {
        employee eleman("name", 10 * (i + 2));
        ASSERT_EQ(i + 2, rb->add<employee>(eleman).get());
        ASSERT_EQ(CAPACITY, rb->capacity().get());
        ASSERT_EQ(CAPACITY, rb->remaining_capacity().get());
        ASSERT_EQ(0, rb->head_sequence().get());
        ASSERT_EQ(i + 2, rb->tail_sequence().get());
        ASSERT_EQ(i + 3, rb->size().get());
        ASSERT_EQ(eleman, rb->read_one<employee>(i + 2).get().value());
    }

    // verify that the head element is overriden on the first add
    employee latestEmployee("latest employee", 100);
    ASSERT_EQ(CAPACITY, rb->add<employee>(latestEmployee).get());
    ASSERT_EQ(CAPACITY, rb->capacity().get());
    ASSERT_EQ(CAPACITY, rb->remaining_capacity().get());
    ASSERT_EQ(1, rb->head_sequence().get());
    ASSERT_EQ(CAPACITY, rb->tail_sequence().get());
    ASSERT_EQ(CAPACITY, rb->size().get());
    ASSERT_EQ(latestEmployee, rb->read_one<employee>(CAPACITY).get().value());
}

TEST_F(RingbufferTest, readManyAsync_whenHitsStale_useHeadAsStartSequence)
{
    client2_ringbuffer_->add_all(items_,
                                 client::rb::overflow_policy::OVERWRITE);
    auto f = client_ringbuffer_->read_many<std::string>(1, 1, 10);
    auto rs = f.get();
    ASSERT_EQ(10, rs.read_count());
    ASSERT_EQ(std::string("1"), *rs.get_items()[0].get<std::string>());
    ASSERT_EQ(std::string("10"), *rs.get_items()[9].get<std::string>());
}

TEST_F(RingbufferTest, readOne_whenHitsStale_shouldNotBeBlocked)
{
    std::shared_ptr<boost::latch> latch1 = std::make_shared<boost::latch>(1);
    std::thread([=]() {
        try {
            client_ringbuffer_->read_one<std::string>(0).get();
            latch1->count_down();
        } catch (exception::stale_sequence&) {
            latch1->count_down();
        }
    }).detach();
    client2_ringbuffer_->add_all(items_,
                                 client::rb::overflow_policy::OVERWRITE);
    ASSERT_OPEN_EVENTUALLY(*latch1);
}

TEST_F(RingbufferTest, headSequence)
{
    for (int k = 0; k < 2 * CAPACITY; k++) {
        client2_ringbuffer_->add<std::string>("foo").get();
    }

    ASSERT_EQ(client2_ringbuffer_->head_sequence().get(),
              client_ringbuffer_->head_sequence().get());
}

TEST_F(RingbufferTest, tailSequence)
{
    for (int k = 0; k < 2 * CAPACITY; k++) {
        client2_ringbuffer_->add<std::string>("foo").get();
    }

    ASSERT_EQ(client2_ringbuffer_->tail_sequence().get(),
              client_ringbuffer_->tail_sequence().get());
}

TEST_F(RingbufferTest, size)
{
    client2_ringbuffer_->add<std::string>("foo").get();

    ASSERT_EQ(client2_ringbuffer_->tail_sequence().get(),
              client_ringbuffer_->tail_sequence().get());
}

TEST_F(RingbufferTest, capacity)
{
    ASSERT_EQ(client2_ringbuffer_->capacity().get(),
              client_ringbuffer_->capacity().get());
}

TEST_F(RingbufferTest, remainingCapacity)
{
    client2_ringbuffer_->add<std::string>("foo").get();

    ASSERT_EQ(client2_ringbuffer_->remaining_capacity().get(),
              client_ringbuffer_->remaining_capacity().get());
}

TEST_F(RingbufferTest, add)
{
    client_ringbuffer_->add<std::string>("foo").get();
    auto value = client2_ringbuffer_->read_one<std::string>(0).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("foo", value.value());
}

TEST_F(RingbufferTest, add_all)
{
    std::vector<std::string> items;
    items.push_back("foo");
    items.push_back("bar");
    auto result =
      client_ringbuffer_->add_all(items, client::rb::overflow_policy::OVERWRITE)
        .get();

    ASSERT_EQ(client2_ringbuffer_->tail_sequence().get(), result);
    auto val0 = client2_ringbuffer_->read_one<std::string>(0).get();
    auto val1 = client2_ringbuffer_->read_one<std::string>(1).get();
    ASSERT_TRUE(val0);
    ASSERT_TRUE(val1);
    ASSERT_EQ(val0.value(), "foo");
    ASSERT_EQ(val1.value(), "bar");
    ASSERT_EQ(0, client2_ringbuffer_->head_sequence().get());
    ASSERT_EQ(1, client2_ringbuffer_->tail_sequence().get());
}

TEST_F(RingbufferTest, readOne)
{
    client2_ringbuffer_->add<std::string>("foo").get();
    auto value = client_ringbuffer_->read_one<std::string>(0).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("foo", value.value());
}

TEST_F(RingbufferTest, readMany_noFilter)
{
    client2_ringbuffer_->add<std::string>("1");
    client2_ringbuffer_->add<std::string>("2");
    client2_ringbuffer_->add<std::string>("3");

    auto rs = client_ringbuffer_->read_many(0, 3, 3).get();

    ASSERT_EQ(3, rs.read_count());
    auto& items = rs.get_items();
    ASSERT_EQ("1", items[0].get<std::string>().value());
    ASSERT_EQ("2", items[1].get<std::string>().value());
    ASSERT_EQ("3", items[2].get<std::string>().value());
}

// checks if the max count works. So if more results are available than needed,
// the surplus results should not be read.
TEST_F(RingbufferTest, readMany_maxCount)
{
    client2_ringbuffer_->add<std::string>("1").get();
    client2_ringbuffer_->add<std::string>("2").get();
    client2_ringbuffer_->add<std::string>("3").get();
    client2_ringbuffer_->add<std::string>("4").get();
    client2_ringbuffer_->add<std::string>("5").get();
    client2_ringbuffer_->add<std::string>("6").get();

    client::rb::read_result_set rs =
      client_ringbuffer_->read_many<std::string>(0, 3, 3).get();

    ASSERT_EQ(3, rs.read_count());
    auto& items1 = rs.get_items();
    ASSERT_EQ("1", items1[0].get<std::string>().value());
    ASSERT_EQ("2", items1[1].get<std::string>().value());
    ASSERT_EQ("3", items1[2].get<std::string>().value());
}

TEST_F(RingbufferTest, readManyAsync_withFilter)
{
    client2_ringbuffer_->add<std::string>("good1").get();
    client2_ringbuffer_->add<std::string>("bad1").get();
    client2_ringbuffer_->add<std::string>("good2").get();
    client2_ringbuffer_->add<std::string>("bad2").get();
    client2_ringbuffer_->add<std::string>("good3").get();
    client2_ringbuffer_->add<std::string>("bad3").get();

    StartsWithStringFilter filter("good");
    auto rs =
      client_ringbuffer_->read_many<StartsWithStringFilter>(0, 3, 3, &filter)
        .get();

    ASSERT_EQ(5, rs.read_count());
    auto const& items = rs.get_items();
    ASSERT_EQ("good1", items[0].get<std::string>().value());
    ASSERT_EQ("good2", items[1].get<std::string>().value());
    ASSERT_EQ("good3", items[2].get<std::string>().value());
}
} // namespace rb
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace {
std::vector<byte>
value_of_large_batch(int i)
{
    const std::size_t sizes[]{ 1, 8192, 100, 16384, 3, 16385, 700 };
    std::vector<byte> value(i % 100 == 0 ? 200000 + i : sizes[i % 7]);
    for (std::size_t p = 0; p < value.size(); ++p) {
        value[p] = static_cast<byte>(i * 31 + p * 7 + p / 251);
    }
    return value;
}

// Starts many calls at once. The sizes make a send end within a value now and
// then: some are around what goes into one TLS record, and some are larger than
// the send buffer of the socket. Each value has bytes of its own, so one that
// is lost, sent twice or out of place shows. How many requests wait for the
// writer at once is up to the member here; check_requests_that_waited makes it
// many.
void
check_large_batch(hazelcast_client& client)
{
    auto map = client.get_map("large_batch").get();
    constexpr int calls = 4000;

    std::vector<boost::future<void>> puts;
    puts.reserve(calls);
    for (int i = 0; i < calls; ++i) {
        puts.push_back(map->set(i, value_of_large_batch(i)));
    }
    for (auto& put : puts) {
        ASSERT_EQ(boost::future_status::ready,
                  put.wait_for(boost::chrono::seconds(120)));
        ASSERT_NO_THROW(put.get());
    }

    for (int i = 0; i < calls; ++i) {
        auto value = map->get<int, std::vector<byte>>(i).get();
        ASSERT_TRUE(value) << "value " << i;
        ASSERT_TRUE(value_of_large_batch(i) == *value) << "value " << i;
    }
}

// Writes and reads a value that is many times the buffers of the socket.
void
check_large_value(client_config config)
{
    config.get_network_config().get_socket_options().set_buffer_size_in_bytes(
      16 * 1024);
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map("large_value").get();
    const std::vector<byte> value(1024 * 1024, 7);
    auto put = map->set(1, value);
    ASSERT_EQ(boost::future_status::ready,
              put.wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(put.get());
    auto read = map->get<int, std::vector<byte>>(1).get();
    ASSERT_TRUE(read);
    ASSERT_TRUE(value == *read);
    client.shutdown().get();
}

// Stands between a client and a member and passes on what each of them sends.
// It can stop reading what the client sends, as a member does that is busy, and
// with TLS it can ask the client for a new handshake. The client talks TLS to
// the relay then, and the relay talks to the member without it.
template<typename Stream>
class relay
{
public:
    /// @param args what the stream to the client takes besides the io context
    template<typename... Args>
    explicit relay(int member_port, Args&&... args)
      : work_(boost::asio::make_work_guard(io_))
      , acceptor_(io_)
      , to_client_(io_, std::forward<Args>(args)...)
      , to_member_(io_)
      , member_port_(member_port)
    {
        const boost::asio::ip::tcp::endpoint local(
          boost::asio::ip::address_v4::loopback(), 0);
        acceptor_.open(local.protocol());
        // little, so that the socket of the client is full soon
        acceptor_.set_option(
          boost::asio::socket_base::receive_buffer_size(4096));
        acceptor_.bind(local);
        acceptor_.listen();
        port_ = acceptor_.local_endpoint().port();
        acceptor_.async_accept(to_client_.lowest_layer(),
                               [this](const boost::system::error_code& ec) {
                                   if (!ec) {
                                       accepted();
                                   }
                               });
        thread_ = std::thread([this]() { io_.run(); });
    }

    ~relay()
    {
        io_.stop();
        thread_.join();
    }

    int port() const { return port_; }

    /// Stops reading what the client sends. @return false if it did not
    bool pause()
    {
        return command([this](std::function<void()> done) {
            paused_ = true;
            if (reading_client_) {
                to_client_.lowest_layer().cancel();
            }
            done();
        });
    }

    bool resume()
    {
        return command([this](std::function<void()> done) {
            paused_ = false;
            if (!from_client_runs_) {
                read_client();
            }
            done();
        });
    }

    /// @return whether the client sent something that the relay did not read
    bool wait_for_unread_bytes()
    {
        return wait_for([this]() {
            boost::system::error_code ignored;
            return to_client_.lowest_layer().available(ignored) > 0;
        });
    }

#ifdef HZ_BUILD_WITH_SSL
    /// Asks the client for a new handshake (TLS 1.2).
    bool renegotiate()
    {
        return command([this](std::function<void()> done) {
            SSL_renegotiate(to_client_.native_handle());
            to_client_.async_handshake(
              boost::asio::ssl::stream_base::server,
              [done](const boost::system::error_code&) { done(); });
        });
    }

    /// @return whether the handshake which renegotiate asked for is done
    bool wait_for_new_handshake()
    {
        return wait_for([this]() {
            return SSL_renegotiate_pending(to_client_.native_handle()) == 0;
        });
    }
#endif // HZ_BUILD_WITH_SSL

private:
    /// Calls the function it gets when it is done
    using operation = std::function<void(std::function<void()>)>;

    template<typename F>
    static void handshake(boost::asio::ip::tcp::socket&, F done)
    {
        done(boost::system::error_code());
    }

#ifdef HZ_BUILD_WITH_SSL
    template<typename F>
    static void handshake(
      boost::asio::ssl::stream<boost::asio::ip::tcp::socket>& stream,
      F done)
    {
        stream.async_handshake(boost::asio::ssl::stream_base::server,
                               std::move(done));
    }
#endif // HZ_BUILD_WITH_SSL

    void accepted()
    {
        handshake(to_client_, [this](const boost::system::error_code& ec) {
            if (ec) {
                return;
            }
            to_member_.async_connect(
              boost::asio::ip::tcp::endpoint(
                boost::asio::ip::address_v4::loopback(),
                static_cast<unsigned short>(member_port_)),
              [this](const boost::system::error_code& failure) {
                  if (!failure) {
                      read_client();
                      read_member();
                  }
              });
        });
    }

    void read_client()
    {
        from_client_runs_ = !paused_;
        if (paused_) {
            return;
        }
        reading_client_ = true;
        to_client_.async_read_some(
          boost::asio::buffer(from_client_),
          [this](const boost::system::error_code& ec, std::size_t size) {
              reading_client_ = false;
              if (ec) {
                  from_client_runs_ = false;
                  if (!paused_) {
                      close(to_member_);
                  }
                  return;
              }
              boost::asio::async_write(
                to_member_,
                boost::asio::buffer(from_client_, size),
                [this](const boost::system::error_code& failure, std::size_t) {
                    from_client_runs_ = false;
                    if (!failure) {
                        read_client();
                    }
                });
          });
    }

    void read_member()
    {
        to_member_.async_read_some(
          boost::asio::buffer(from_member_),
          [this](const boost::system::error_code& ec, std::size_t size) {
              if (ec) {
                  close(to_client_.lowest_layer());
                  return;
              }
              write_to_client([this, size](std::function<void()> done) {
                  boost::asio::async_write(
                    to_client_,
                    boost::asio::buffer(from_member_, size),
                    [this, done](const boost::system::error_code& failure,
                                 std::size_t) {
                        done();
                        if (!failure) {
                            read_member();
                        }
                    });
              });
          });
    }

    template<typename Socket>
    static void close(Socket& socket)
    {
        boost::system::error_code ignored;
        socket.close(ignored);
    }

    // One operation at a time writes to the client or changes what is under
    // way with it
    void write_to_client(operation what)
    {
        operations_.push_back(std::move(what));
        if (!operation_runs_) {
            next_operation();
        }
    }

    void next_operation()
    {
        operation_runs_ = !operations_.empty();
        if (!operation_runs_) {
            return;
        }
        auto what = std::move(operations_.front());
        operations_.pop_front();
        what([this]() { next_operation(); });
    }

    // Runs the operation on the thread of the relay. @return false if it is
    // not done after some time
    bool command(operation what)
    {
        auto finished = std::make_shared<std::promise<void>>();
        boost::asio::post(io_, [this, what, finished]() {
            write_to_client([what, finished](std::function<void()> done) {
                what([finished, done]() {
                    finished->set_value();
                    done();
                });
            });
        });
        return finished->get_future().wait_for(std::chrono::seconds(30)) ==
               std::future_status::ready;
    }

    // @return whether the condition, checked on the thread of the relay, came
    // true in some time
    bool wait_for(std::function<bool()> condition)
    {
        const auto until =
          std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < until) {
            auto holds = std::make_shared<std::atomic<bool>>(false);
            if (!command([condition, holds](std::function<void()> done) {
                    *holds = condition();
                    done();
                })) {
                return false;
            }
            if (*holds) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    boost::asio::io_context io_;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type>
      work_;
    boost::asio::ip::tcp::acceptor acceptor_;
    Stream to_client_;
    boost::asio::ip::tcp::socket to_member_;
    const int member_port_;
    int port_{ 0 };
    std::array<char, 16 * 1024> from_client_;
    std::array<char, 16 * 1024> from_member_;
    bool paused_{ false };
    bool reading_client_{ false };
    // Whether a read from the client or the write of what it brought is under
    // way
    bool from_client_runs_{ false };
    std::deque<operation> operations_;
    bool operation_runs_{ false };
    std::thread thread_;
};

// For a client that has its one connection to the relay, and writes only what
// the test asks for.
client_config
config_with_relay(int port)
{
    client_config config;
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(30));
    config.get_network_config()
      .add_address(address("127.0.0.1", port))
      .set_smart_routing(false);
    // small, so that the socket is full soon when the relay does not read
    config.get_network_config().get_socket_options().set_buffer_size_in_bytes(
      16 * 1024);
    // No heartbeat: it would restart a writer that stopped too early
    config.set_property(client_properties::PROP_HEARTBEAT_INTERVAL, "600000");
    config.set_property(client_properties::PROP_HEARTBEAT_TIMEOUT, "600000");
    return config;
}

// Starts many calls while the relay does not read. The socket is full after
// some of them, and the requests of the others wait in the client: several
// times what one batch takes. Some values are larger than the buffers of the
// socket, so a send ends within a batch. Then the relay reads, and all requests
// have to arrive, unchanged and in the order of the calls, without any other
// call that could start the writer again.
template<typename Relay>
void
check_requests_that_waited(hazelcast_client& client, Relay& between)
{
    auto map = client.get_map("waited").get();
    auto list = client.get_list("waited").get();
    ASSERT_TRUE(between.pause());

    constexpr int calls = 3000;
    // Most of them small: the relay takes little at a time
    const auto value_of = [](int i) {
        const std::size_t sizes[]{ 1, 3000, 100, 700 };
        std::vector<byte> value(i % 100 == 0 ? 70000 + i : sizes[i % 4]);
        for (std::size_t p = 0; p < value.size(); ++p) {
            value[p] = static_cast<byte>(i * 31 + p * 7 + p / 251);
        }
        return value;
    };
    std::vector<boost::future<void>> sets;
    std::vector<boost::future<bool>> adds;
    sets.reserve(calls);
    adds.reserve(calls);
    for (int i = 0; i < calls; ++i) {
        sets.push_back(map->set(i, value_of(i)));
        adds.push_back(list->add(i));
    }
    ASSERT_NE(boost::future_status::ready,
              adds.back().wait_for(boost::chrono::milliseconds(100)));

    ASSERT_TRUE(between.resume());
    for (int i = 0; i < calls; ++i) {
        ASSERT_EQ(boost::future_status::ready,
                  sets[i].wait_for(boost::chrono::seconds(120)))
          << "set " << i;
        ASSERT_NO_THROW(sets[i].get());
        ASSERT_EQ(boost::future_status::ready,
                  adds[i].wait_for(boost::chrono::seconds(120)))
          << "add " << i;
        ASSERT_TRUE(adds[i].get());
    }

    for (int i = 0; i < calls; ++i) {
        auto value = map->get<int, std::vector<byte>>(i).get();
        ASSERT_TRUE(value) << "value " << i;
        ASSERT_TRUE(value_of(i) == *value) << "value " << i;
    }
    std::vector<int> in_order(calls);
    std::iota(in_order.begin(), in_order.end(), 0);
    ASSERT_EQ(in_order, list->to_array<int>().get());
}
} // namespace

#ifdef HZ_BUILD_WITH_SSL
class ssl_test_base : public ClientTest
{
protected:
    static constexpr const char* server1_public_key =
      "hazelcast/test/resources/server1-cert.pem";
    static constexpr const char* server1_ssl_xml =
      "hazelcast/test/resources/hazelcast-ssl-server1.xml";
    static constexpr const char* default_ca_xml =
      "hazelcast/test/resources/hazelcast-default-ca.xml";

    virtual client_config new_ssl_client_config(
      bool set_different_protocol = false) = 0;

    static client_config new_client_config()
    {
        client_config config;
        config.set_cluster_name(get_ssl_cluster_name());
        config.get_connection_strategy_config()
          .get_retry_config()
          .set_cluster_connect_timeout(std::chrono::seconds(0));
        return config;
    }

    void start_and_verify_client(client_config config = new_client_config())
    {
        auto client = new_client(std::move(config)).get();
        auto map = client.get_map("test").get();
        ASSERT_NO_THROW(map->put(5, std::vector<byte>(1024)).get());
        client.shutdown().get();
    }

    void test_ssl_disabled()
    {
        HazelcastServerFactory f(server1_ssl_xml);
        HazelcastServer instance(f);
        ASSERT_THROW(new_client(new_client_config()).get(),
                     exception::illegal_state);
    }

    void test_ssl_enabled_is_client_live()
    {
        HazelcastServerFactory f(server1_ssl_xml);
        HazelcastServer instance(f);
        auto config = new_client_config();
        config.get_network_config()
          .get_ssl_config()
          .set_enabled(true)
          .set_protocol(config::ssl_protocol::tlsv12)
          .add_verify_file(server1_public_key);

        start_and_verify_client(std::move(config));
    }

    void test_ssl_enabled_trust_default_certificates()
    {
        HazelcastServerFactory f(default_ca_xml);
        HazelcastServer instance(f);
        start_and_verify_client(new_ssl_client_config());
    }

    void test_ssl_enabled_dont_trust_self_signed_certificates()
    {
        HazelcastServerFactory f(server1_ssl_xml);
        HazelcastServer instance(f);
        ASSERT_THROW(new_client(new_ssl_client_config()).get(),
                     exception::illegal_state);
    }

    void test_ssl_enabled_with_protocol_mismatch()
    {
        HazelcastServerFactory f(server1_ssl_xml);
        HazelcastServer instance(f);
        auto config = new_ssl_client_config(true);
        ASSERT_THROW(new_client(std::move(config)).get(),
                     exception::illegal_state);
    }
};

TEST(ssl_config_test, try_deprecated_api_when_new_api_is_used)
{
    config::ssl_config c;
    c.set_context(boost::asio::ssl::context(boost::asio::ssl::context::sslv23));
    ASSERT_TRUE(c.is_enabled());
    ASSERT_THROW(c.set_enabled(true), exception::illegal_argument);
    ASSERT_THROW(c.set_enabled(false), exception::illegal_argument);
    ASSERT_THROW(c.add_verify_file("dummy"), exception::illegal_argument);
    ASSERT_THROW(c.set_protocol(config::sslv23), exception::illegal_argument);
    ASSERT_NO_THROW(c.set_cipher_list("dummy_ciphers"));
    ASSERT_EQ("dummy_ciphers", c.get_cipher_list());
}

TEST(ssl_config_test, try_new_api_when_deprecated_api_is_used)
{
    config::ssl_config c;
    c.set_enabled(true);
    ASSERT_THROW(c.set_context(boost::asio::ssl::context(
                   boost::asio::ssl::context::sslv23)),
                 exception::illegal_argument);
}

class ssl_deprecated_api_test : public ssl_test_base
{
protected:
    client_config new_ssl_client_config(bool set_different_protocol) override
    {
        auto config = new_client_config();
        config::ssl_config& sslConfig =
          config.get_network_config().get_ssl_config();
        sslConfig.set_enabled(true);
        if (set_different_protocol) {
            sslConfig.set_protocol(config::ssl_protocol::sslv23);
        } else {
            sslConfig.set_protocol(config::ssl_protocol::tlsv12);
        }
        return config;
    }
};

TEST_F(ssl_deprecated_api_test, ssl_disabled)
{
    test_ssl_disabled();
}

TEST_F(ssl_deprecated_api_test, ssl_enabled_is_client_live)
{
    test_ssl_enabled_is_client_live();
}

TEST_F(ssl_deprecated_api_test, ssl_enabled_trust_default_certificates)
{
    test_ssl_enabled_trust_default_certificates();
}

TEST_F(ssl_deprecated_api_test, ssl_enabled_dont_trust_self_signed_certificates)
{
    test_ssl_enabled_dont_trust_self_signed_certificates();
}

TEST_F(ssl_deprecated_api_test, ssl_enabled_with_protocol_mismatch)
{
    test_ssl_enabled_with_protocol_mismatch();
}

class ssl_test : public ssl_test_base
{
protected:
    client_config new_ssl_client_config(bool set_different_protocol) override
    {
        auto config = new_client_config();
        boost::asio::ssl::context::method method =
          set_different_protocol
            ? boost::asio::ssl::context::method::sslv23
            : boost::asio::ssl::context::method::tlsv12_client;
        boost::asio::ssl::context ctx(method);
        ctx.set_verify_mode(boost::asio::ssl::context::verify_peer);
        ctx.set_default_verify_paths();
        config.get_network_config().get_ssl_config().set_context(
          std::move(ctx));
        return config;
    }
};

TEST_F(ssl_test, ssl_disabled)
{
    test_ssl_disabled();
}

TEST_F(ssl_test, ssl_enabled_is_client_live)
{
    test_ssl_enabled_is_client_live();
}

TEST_F(ssl_test, ssl_enabled_trust_default_certificates)
{
    test_ssl_enabled_trust_default_certificates();
}

TEST_F(ssl_test, ssl_enabled_dont_trust_self_signed_certificates)
{
    test_ssl_enabled_dont_trust_self_signed_certificates();
}

TEST_F(ssl_test, ssl_enabled_with_protocol_mismatch)
{
    test_ssl_enabled_with_protocol_mismatch();
}

TEST_F(ssl_test, connect_without_any_certificate_if_no_verify_none)
{
    HazelcastServerFactory f(default_ca_xml);
    HazelcastServer instance(f);
    auto config = new_client_config();
    boost::asio::ssl::context ctx(boost::asio::ssl::context::tlsv12);
    config.get_network_config().get_ssl_config().set_context(std::move(ctx));
    start_and_verify_client(std::move(config));
}

TEST_F(ssl_test, writes_many_values_of_all_sizes_at_once)
{
    HazelcastServerFactory f(server1_ssl_xml);
    HazelcastServer instance(f);
    auto get_tls_config = []() {
        boost::asio::ssl::context ctx(boost::asio::ssl::context::tlsv12_client);
        ctx.set_verify_mode(boost::asio::ssl::verify_peer);
        ctx.load_verify_file(server1_public_key);
        auto config = new_client_config();
        config.get_network_config().get_ssl_config().set_context(
          std::move(ctx));
        return config;
    };

    auto client = new_client(get_tls_config()).get();
    check_large_batch(client);
    client.shutdown().get();

    check_large_value(get_tls_config());
}

// Accepts TCP connections and never sends a byte, so a TLS handshake with it
// gets no answer.
class silent_tcp_server
{
public:
    silent_tcp_server()
      : acceptor_(io_,
                  boost::asio::ip::tcp::endpoint(
                    boost::asio::ip::address_v4::loopback(),
                    0))
      , port_(acceptor_.local_endpoint().port())
    {
        accept_next();
        thread_ = std::thread([this]() { io_.run(); });
    }

    ~silent_tcp_server()
    {
        io_.stop();
        thread_.join();
    }

    int port() const { return port_; }

    int accepted() const { return accepted_count_; }

    // Returns true when the connections accepted so far are closed.
    bool close_accepted()
    {
        auto done = std::make_shared<std::promise<void>>();
        boost::asio::post(io_, [this, done]() {
            // the last one waits for the next connection
            for (auto s = accepted_.begin(); s != std::prev(accepted_.end());
                 ++s) {
                boost::system::error_code ignored;
                s->close(ignored);
            }
            done->set_value();
        });
        return done->get_future().wait_for(std::chrono::seconds(30)) ==
               std::future_status::ready;
    }

private:
    void accept_next()
    {
        accepted_.emplace_back(io_);
        acceptor_.async_accept(accepted_.back(),
                               [this](const boost::system::error_code& ec) {
                                   if (!ec) {
                                       ++accepted_count_;
                                       accept_next();
                                   }
                               });
    }

    boost::asio::io_context io_;
    boost::asio::ip::tcp::acceptor acceptor_;
    const int port_;
    std::atomic<int> accepted_count_{ 0 };
    std::list<boost::asio::ip::tcp::socket> accepted_;
    std::thread thread_;
};

TEST(ssl_connect_test,
     a_handshake_that_gets_no_answer_ends_at_the_connect_timeout)
{
    silent_tcp_server server;
    // shared, because the client may still log after a wait below failed
    auto log =
      std::make_shared<std::pair<std::mutex, std::vector<std::string>>>();
    client_config config;
    config.get_logger_config().handler([log](const std::string&,
                                             const std::string&,
                                             logger::level,
                                             const std::string& msg) {
        std::lock_guard<std::mutex> g{ log->first };
        log->second.push_back(msg);
    });
    // One io thread, so that the second attempt needs the thread that ran the
    // one that timed out.
    config.set_property(client_properties::IO_THREAD_COUNT, "1");
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(1));
    config.get_network_config()
      .add_address(address("127.0.0.1", server.port()))
      .set_connection_timeout(std::chrono::milliseconds(200));
    boost::asio::ssl::context ctx(boost::asio::ssl::context::tlsv12);
    config.get_network_config().get_ssl_config().set_context(std::move(ctx));

    auto client = hazelcast::new_client(std::move(config));

    ASSERT_EQ(boost::future_status::ready,
              client.wait_for(boost::chrono::seconds(30)));
    ASSERT_THROW(client.get(), exception::illegal_state);
    // more than one attempt reached the handshake, and it was the connect
    // timeout that ended them
    ASSERT_GE(server.accepted(), 2);
    const std::string timed_out =
      boost::system::system_error(
        boost::asio::error::make_error_code(boost::asio::error::timed_out),
        "connect")
        .what();
    std::lock_guard<std::mutex> g{ log->first };
    ASSERT_GE(std::count_if(log->second.begin(),
                            log->second.end(),
                            [&](const std::string& msg) {
                                return msg.find(timed_out) != std::string::npos;
                            }),
              2);
}

// Connects a socket to a peer that does not answer the handshake. The test
// runs the io context of the socket itself, so that it decides when the
// completion of a step runs.
class ssl_socket_connect_test : public ::testing::Test
{
protected:
    ssl_socket_connect_test()
      : work_(boost::asio::make_work_guard(io_))
      , resolver_(io_)
      , ssl_context_(boost::asio::ssl::context::tlsv12)
      , writers_({ &io_ })
      , socket_(io_,
                writers_,
                ssl_context_,
                address("127.0.0.1", server_.port()),
                options_,
                timeout_,
                resolver_)
    {
        // a connect that fails does not use the connection
        outcome_ = std::async(std::launch::async,
                              [this]() { socket_.connect(nullptr); });
    }

    // Runs what is left of the connect and returns the error it failed with.
    boost::system::error_code run_until_the_connect_failed()
    {
        work_.reset();
        io_.run_for(std::chrono::seconds(30));
        // the connecting thread returns after the io context finished
        if (outcome_.wait_for(std::chrono::seconds(30)) !=
            std::future_status::ready) {
            ADD_FAILURE() << "the connect did not end";
            return {};
        }
        try {
            outcome_.get();
            ADD_FAILURE() << "the connect did not fail";
        } catch (const boost::system::system_error& e) {
            return e.code();
        }
        return {};
    }

    silent_tcp_server server_;
    std::chrono::milliseconds timeout_{ 200 };
    // Before the io context, which is then destroyed first: it drops the
    // steps that are pending, and that ends a connect a failed test left.
    std::future<void> outcome_;
    boost::asio::io_context io_;
    boost::asio::executor_work_guard<boost::asio::io_context::executor_type>
      work_;
    boost::asio::ip::tcp::resolver resolver_;
    boost::asio::ssl::context ssl_context_;
    config::socket_options options_;
    internal::socket::write_threads writers_;
    internal::socket::SSLSocket socket_;
};

TEST_F(ssl_socket_connect_test,
       the_connect_timeout_starts_when_the_address_is_resolved)
{
    // the step that starts the lookup, and nothing after it
    ASSERT_EQ(1U, io_.run_one_for(std::chrono::seconds(30)));
    // the answer of the lookup waits for longer than the timeout
    std::this_thread::sleep_for(2 * timeout_);

    const auto resolved = std::chrono::steady_clock::now();
    ASSERT_EQ(boost::asio::error::timed_out, run_until_the_connect_failed());
    ASSERT_GE(std::chrono::steady_clock::now() - resolved, timeout_);
}

TEST_F(ssl_socket_connect_test,
       a_step_that_fails_when_the_timeout_expired_fails_the_attempt_once)
{
    const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (server_.accepted() < 1 &&
           std::chrono::steady_clock::now() < deadline) {
        io_.run_for(std::chrono::milliseconds(10));
    }
    ASSERT_EQ(1, server_.accepted());
    // the handshake starts
    io_.poll();
    // Both become due while the io context does not run: the handshake fails
    // and the timeout expires. On a host so slow that the timeout expired
    // before this point, the attempt has failed already and the test passes
    // without the two meeting.
    ASSERT_TRUE(server_.close_accepted());
    std::this_thread::sleep_for(2 * timeout_);

    boost::system::error_code failure;
    // an attempt that is finished twice throws in the io context
    ASSERT_NO_THROW(failure = run_until_the_connect_failed());
    ASSERT_TRUE(failure);
}

namespace {
// Processor time that the threads of the process took, in seconds
double
processor_time()
{
    return static_cast<double>(std::clock()) / CLOCKS_PER_SEC;
}
} // namespace

// A client that talks TLS 1.2 to a relay, which talks to a member without it.
class tls_relay_test : public ClientTest
{
protected:
    using tls_relay =
      relay<boost::asio::ssl::stream<boost::asio::ip::tcp::socket>>;

    tls_relay_test()
      : relay_context_(boost::asio::ssl::context::tlsv12_server)
      , instance_(default_server_factory())
    {
        relay_context_.use_certificate_file(certificate,
                                            boost::asio::ssl::context::pem);
        relay_context_.use_private_key_file(
          "hazelcast/test/resources/client1-key.pem",
          boost::asio::ssl::context::pem);
    }

    static client_config config_for(const tls_relay& between)
    {
        boost::asio::ssl::context context(
          boost::asio::ssl::context::tlsv12_client);
        context.set_verify_mode(boost::asio::ssl::verify_peer);
        context.load_verify_file(certificate);
        auto config = config_with_relay(between.port());
        config.get_network_config().get_ssl_config().set_context(
          std::move(context));
        return config;
    }

    static constexpr const char* certificate =
      "hazelcast/test/resources/client1-cert.pem";

    boost::asio::ssl::context relay_context_;
    HazelcastServer instance_;
};

constexpr const char* tls_relay_test::certificate;

TEST_F(tls_relay_test, writes_more_at_once_than_one_batch_takes)
{
    tls_relay between(instance_.get_member().port, relay_context_);
    auto client = new_client(config_for(between)).get();

    check_requests_that_waited(client, between);

    client.shutdown().get();
}

TEST_F(tls_relay_test, sends_what_the_socket_did_not_take_at_once)
{
    tls_relay between(instance_.get_member().port, relay_context_);
    auto client = new_client(config_for(between)).get();
    auto map = client.get_map("rest").get();

    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(between.pause());
        // All of it is encrypted at once, and it is more than the socket takes
        // while the relay does not read. Nothing else is written after it.
        auto set = map->set(i, std::vector<byte>(60000, static_cast<byte>(i)));
        ASSERT_TRUE(between.wait_for_unread_bytes());
        ASSERT_NE(boost::future_status::ready,
                  set.wait_for(boost::chrono::milliseconds(100)));

        ASSERT_TRUE(between.resume());
        ASSERT_EQ(boost::future_status::ready,
                  set.wait_for(boost::chrono::seconds(30)))
          << "value " << i;
        ASSERT_NO_THROW(set.get());
    }

    client.shutdown().get();
}

TEST_F(tls_relay_test, answers_a_new_handshake_while_it_writes_nothing)
{
    tls_relay between(instance_.get_member().port, relay_context_);
    auto client = new_client(config_for(between)).get();
    auto map = client.get_map("handshake").get();
    map->set(1, 1).get();

    // Only the reader of the client learns of it
    ASSERT_TRUE(between.renegotiate());
    ASSERT_TRUE(between.wait_for_new_handshake());

    ASSERT_EQ(1, (map->get<int, int>(1).get().value_or(0)));
    client.shutdown().get();
}

TEST_F(tls_relay_test, a_write_waits_for_a_new_handshake_without_work)
{
    tls_relay between(instance_.get_member().port, relay_context_);
    auto client = new_client(config_for(between)).get();
    auto map = client.get_map("handshake").get();
    map->set(1, 1).get();

    // The relay asks for a handshake, and does not read what the client says
    ASSERT_TRUE(between.pause());
    ASSERT_TRUE(between.renegotiate());
    ASSERT_TRUE(between.wait_for_unread_bytes());

    // What a thread takes that does not wait
    auto before = processor_time();
    const auto until =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < until) {
    }
    const auto busy = processor_time() - before;

    // OpenSSL writes nothing before the handshake is done, and the socket
    // takes bytes all the time
    before = processor_time();
    auto set = map->set(2, 2);
    ASSERT_NE(boost::future_status::ready,
              set.wait_for(boost::chrono::seconds(1)));
    const auto waiting = processor_time() - before;

    ASSERT_TRUE(between.resume());
    ASSERT_EQ(boost::future_status::ready,
              set.wait_for(boost::chrono::seconds(30)));
    ASSERT_NO_THROW(set.get());
    ASSERT_TRUE(between.wait_for_new_handshake());
    ASSERT_EQ(2, (map->get<int, int>(2).get().value_or(0)));
#if !defined(WIN32) && !defined(_WIN32) && !defined(WIN64) && !defined(_WIN64)
    // There std::clock is not the time of the processor
    ASSERT_LT(waiting, busy / 2);
#else
    (void)busy;
    (void)waiting;
#endif
    client.shutdown().get();
}

// A stream of the client against a server of asio, without a member. The server
// runs in its own thread and works with one operation after the other.
class tls_stream_test
  : public ::testing::TestWithParam<boost::asio::ssl::context::method>
{
protected:
    using server_stream =
      boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;

    tls_stream_test()
      : acceptor_(io_,
                  boost::asio::ip::tcp::endpoint(
                    boost::asio::ip::address_v4::loopback(),
                    0))
      , server_context_(make_server_context())
      , client_context_(boost::asio::ssl::context::tls_client)
      , server_(io_, server_context_)
      , strand_(io_)
    {
        client_context_.set_verify_mode(boost::asio::ssl::verify_peer);
    }

    static boost::asio::ssl::context make_server_context()
    {
        boost::asio::ssl::context context(GetParam());
        context.use_certificate_file(certificate,
                                     boost::asio::ssl::context::pem);
        context.use_private_key_file("hazelcast/test/resources/client1-key.pem",
                                     boost::asio::ssl::context::pem);
        return context;
    }

    static bool is_tls_1_3()
    {
        return GetParam() == boost::asio::ssl::context::tlsv13_server;
    }

    // @return the error of the client and the one of the server
    std::pair<boost::system::error_code, boost::system::error_code> connect()
    {
        client_.reset(new internal::socket::tls_stream(io_, client_context_));
        client_->lowest_layer().connect(acceptor_.local_endpoint());
        acceptor_.accept(server_.next_layer());
        auto of_server = std::async(std::launch::async, [this]() {
            boost::system::error_code ec;
            server_.handshake(boost::asio::ssl::stream_base::server, ec);
            return ec;
        });
        boost::system::error_code of_client = boost::asio::error::timed_out;
        client_->async_handshake(
          strand_,
          [&](const boost::system::error_code& ec) { of_client = ec; });
        io_.run_for(std::chrono::seconds(30));
        if (of_client) {
            // the server does not wait for more
            client_->lowest_layer().close();
        } else {
            client_->lowest_layer().non_blocking(true);
        }
        return { of_client, of_server.get() };
    }

    // The socket of the client does not block
    static void wait_a_little()
    {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }

    // Ends a loop that would wait for ever
    void check_time() const
    {
        if (std::chrono::steady_clock::now() > end_) {
            throw std::runtime_error("the test takes too long");
        }
    }

    // Closes the socket of the client, for which the thread of the server may
    // wait. Declared after the future of that thread, it ends the thread when
    // the test leaves early.
    struct closes_client
    {
        tls_stream_test& test;

        ~closes_client()
        {
            boost::system::error_code ignored;
            test.client_->lowest_layer().close(ignored);
        }
    };

    struct input
    {
        std::vector<unsigned char> bytes;
        boost::system::error_code of_socket;
        // that it has to wait for more is none
        boost::system::error_code of_stream;

        bool failed() const { return of_socket || of_stream; }
    };

    // Reads once from the socket, at most so many bytes, and decrypts all of
    // it
    input receive(std::size_t most = INT_MAX)
    {
        input in;
        in.of_socket = boost::asio::error::would_block;
        std::size_t received = 0;
        while (in.of_socket == boost::asio::error::would_block) {
            check_time();
            wait_a_little();
            received = client_->lowest_layer().read_some(
              boost::asio::buffer(client_->input_space(), most), in.of_socket);
        }
        if (in.of_socket) {
            return in;
        }
        client_->put_input(received);
        // smaller than a record, so that a part of one stays for the next turn
        std::vector<unsigned char> some(10000);
        while (!in.of_stream) {
            const auto size =
              client_->decrypt(some.data(), some.size(), in.of_stream);
            in.bytes.insert(in.bytes.end(), some.begin(), some.begin() + size);
        }
        if (in.of_stream == boost::asio::error::would_block) {
            in.of_stream.clear();
        }
        return in;
    }

    // Reads once from the socket, and decrypts all of it
    std::vector<unsigned char> read_some()
    {
        auto in = receive();
        if (in.failed()) {
            throw boost::system::system_error(in.of_socket ? in.of_socket
                                                           : in.of_stream);
        }
        return std::move(in.bytes);
    }

    // Writes all of it as the writer of a socket does.
    // @return how often it had to wait
    std::size_t write_all(std::vector<boost::asio::const_buffer> rest)
    {
        std::size_t next = 0;
        std::size_t waits = 0;
        while (next < rest.size() || !client_->all_sent()) {
            check_time();
            boost::system::error_code ec;
            auto written = client_->write_some(
              rest.data() + next, rest.data() + rest.size(), ec);
            while (next < rest.size() && written >= rest[next].size()) {
                written -= rest[next++].size();
            }
            if (next < rest.size()) {
                rest[next] += written;
            }
            if (ec == boost::asio::error::would_block) {
                ++waits;
                wait_a_little();
            } else if (ec) {
                throw boost::system::system_error(ec);
            }
        }
        return waits;
    }

    // Bytes that differ from place to place
    static std::vector<unsigned char> some_bytes(std::size_t size)
    {
        std::vector<unsigned char> bytes(size);
        for (std::size_t p = 0; p < size; ++p) {
            bytes[p] = static_cast<unsigned char>(p * 7 + p / 251);
        }
        return bytes;
    }

    static std::string name_of_tls_errors()
    {
        // By name: on Windows the library and the test each have a category
        // object
        return boost::asio::error::get_ssl_category().name();
    }

    static bool is_end_of_file(const boost::system::error_code& ec)
    {
        return ec.value() == boost::asio::error::eof &&
               ec.category().name() ==
                 std::string(boost::asio::error::get_misc_category().name());
    }

    static constexpr const char* certificate =
      "hazelcast/test/resources/client1-cert.pem";

    boost::asio::io_context io_;
    boost::asio::ip::tcp::acceptor acceptor_;
    boost::asio::ssl::context server_context_;
    boost::asio::ssl::context client_context_;
    server_stream server_;
    boost::asio::io_context::strand strand_;
    std::unique_ptr<internal::socket::tls_stream> client_;
    const std::chrono::steady_clock::time_point end_{
        std::chrono::steady_clock::now() + std::chrono::seconds(120)
    };
};

constexpr const char* tls_stream_test::certificate;

TEST_P(tls_stream_test, reads_and_writes_at_the_same_time)
{
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    std::vector<unsigned char> sent;
    std::vector<std::size_t> sizes;
    for (int i = 0; i < 600; ++i) {
        const std::size_t of_i[]{ 1, 100, 16384, 0, 16385, 40000, 700 };
        sizes.push_back(of_i[i % 7]);
        for (std::size_t p = 0; p < sizes.back(); ++p) {
            sent.push_back(static_cast<unsigned char>(i * 31 + p * 7));
        }
    }

    // Sends back what it gets, and asks for new keys now and then
    auto echo = std::async(std::launch::async, [&]() {
        std::vector<unsigned char> buffer(50000);
        std::size_t done = 0;
        for (int turn = 1; done < sent.size(); ++turn) {
            const auto size = server_.read_some(boost::asio::buffer(buffer));
            if (is_tls_1_3() && turn % 20 == 0) {
                SSL_key_update(server_.native_handle(),
                               SSL_KEY_UPDATE_REQUESTED);
            }
            boost::asio::write(server_, boost::asio::buffer(buffer, size));
            done += size;
        }
    });
    auto writer = std::async(std::launch::async, [&]() {
        std::vector<boost::asio::const_buffer> rest;
        const auto* from = sent.data();
        for (auto size : sizes) {
            rest.emplace_back(from, size);
            from += size;
        }
        write_all(std::move(rest));
    });

    std::vector<unsigned char> received;
    try {
        while (received.size() < sent.size()) {
            const auto some = read_some();
            received.insert(received.end(), some.begin(), some.end());
        }
    } catch (const std::exception& e) {
        ADD_FAILURE() << "the reader failed: " << e.what();
    }
    if (HasFailure()) {
        // ends the other two
        boost::system::error_code ignored;
        client_->lowest_layer().shutdown(
          boost::asio::ip::tcp::socket::shutdown_both, ignored);
    }
    EXPECT_NO_THROW(writer.get());
    if (HasFailure()) {
        // ends the server, which waits for what the writer did not send
        boost::system::error_code ignored;
        client_->lowest_layer().shutdown(
          boost::asio::ip::tcp::socket::shutdown_both, ignored);
    }
    ASSERT_NO_THROW(echo.get());
    ASSERT_TRUE(sent == received);
}

TEST_P(tls_stream_test, takes_part_in_a_new_handshake)
{
    if (is_tls_1_3()) {
        GTEST_SKIP() << "TLS 1.3 has no second handshake";
    }
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();
    ASSERT_FALSE(client_->has_output());

    const std::vector<unsigned char> byte{ 7 };
    auto at_server = std::async(std::launch::async, [&]() {
        std::vector<unsigned char> received(1);
        SSL_renegotiate(server_.native_handle());
        boost::asio::write(server_, boost::asio::buffer(byte));
        boost::asio::read(server_, boost::asio::buffer(received));
        return received;
    });
    closes_client at_the_end{ *this };
    std::vector<unsigned char> received;
    while (received.empty()) {
        received = read_some();
    }
    ASSERT_EQ(byte, received);
    // The reader caused it, and it goes without anything to write
    ASSERT_TRUE(client_->has_output());
    boost::system::error_code ec;
    ASSERT_EQ(0U, client_->write_some(nullptr, nullptr, ec));
    ASSERT_FALSE(ec);
    ASSERT_TRUE(client_->all_sent());

    // A write has to wait until the handshake is done, and each step of it
    // needs the reader
    const boost::asio::const_buffer buffer(byte.data(), byte.size());
    std::size_t written = client_->write_some(&buffer, &buffer + 1, ec);
    ASSERT_EQ(0U, written);
    ASSERT_EQ(boost::asio::error::would_block, ec);
    while (written == 0) {
        read_some();
        ec.clear();
        written = client_->write_some(&buffer, &buffer + 1, ec);
        ASSERT_TRUE(!ec || ec == boost::asio::error::would_block)
          << ec.message();
    }
    ASSERT_EQ(byte, at_server.get());
}

TEST_P(tls_stream_test, tells_the_peer_why_it_refuses_the_certificate)
{
    // the client trusts nobody
    auto connected = connect();
    // By name: on Windows the library and the test each have a category object
    const std::string ssl = boost::asio::error::get_ssl_category().name();

    ASSERT_EQ(ssl, connected.first.category().name());
    if (!is_tls_1_3()) {
        // with TLS 1.3 the server is done before the client checks
        ASSERT_EQ(ssl, connected.second.category().name());
    } else {
        std::vector<unsigned char> at_server(1);
        boost::system::error_code ec = connected.second;
        if (!ec) {
            server_.read_some(boost::asio::buffer(at_server), ec);
        }
        ASSERT_EQ(ssl, ec.category().name());
    }
}

TEST_P(tls_stream_test, writes_all_if_the_context_allows_partial_writes)
{
    // What a user may set on the context: then OpenSSL takes one record of
    // what it is given, and says how much that was
    SSL_CTX_set_mode(client_context_.native_handle(),
                     SSL_MODE_ENABLE_PARTIAL_WRITE);
    SSL_CTX_set_max_send_fragment(client_context_.native_handle(), 1024);
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    const auto sent = some_bytes(100000);
    auto at_server = std::async(std::launch::async, [&]() {
        std::vector<unsigned char> received(sent.size());
        boost::system::error_code ec;
        received.resize(
          boost::asio::read(server_, boost::asio::buffer(received), ec));
        return received;
    });
    closes_client at_the_end{ *this };

    // some small ones that share a record, and large ones
    write_all({ { sent.data(), 10 },
                { sent.data() + 10, 3000 },
                { sent.data() + 3010, 40000 },
                { sent.data() + 43010, sent.size() - 43010 } });
    // ends the read of the server if it did not get all
    boost::system::error_code ignored;
    client_->lowest_layer().shutdown(
      boost::asio::ip::tcp::socket::shutdown_send, ignored);
    const auto received = at_server.get();
    ASSERT_EQ(sent.size(), received.size());
    ASSERT_TRUE(sent == received);
}

TEST_P(tls_stream_test, writes_all_through_a_socket_that_is_full_often)
{
    client_context_.load_verify_file(certificate);
    // the peer has little room for what it did not read yet
    acceptor_.set_option(boost::asio::socket_base::receive_buffer_size(4096));
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();
    client_->lowest_layer().set_option(
      boost::asio::socket_base::send_buffer_size(4096));

    const auto sent = some_bytes(2000000);
    auto at_server = std::async(std::launch::async, [&]() {
        std::vector<unsigned char> received(sent.size());
        boost::system::error_code ec;
        received.resize(
          boost::asio::read(server_, boost::asio::buffer(received), ec));
        return received;
    });
    closes_client at_the_end{ *this };

    const auto waits = write_all({ { sent.data(), 500000 },
                                   { sent.data() + 500000, 100 },
                                   { sent.data() + 500100, 1499900 } });
    // ends the read of the server if it did not get all
    boost::system::error_code ignored;
    client_->lowest_layer().shutdown(
      boost::asio::ip::tcp::socket::shutdown_send, ignored);
    const auto received = at_server.get();
    ASSERT_EQ(sent.size(), received.size());
    ASSERT_TRUE(sent == received);
#ifdef __linux__
    // Elsewhere a socket may take more than its buffer has room for
    ASSERT_GT(waits, 10U);
#else
    (void)waits;
#endif
}

TEST_P(tls_stream_test, gives_all_of_a_record_to_a_reader_with_less_room)
{
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    // One record. The reader has room for 10,000 bytes at a time, and no more
    // bytes come from the socket for the rest that OpenSSL holds decrypted.
    const auto sent = some_bytes(16000);
    boost::asio::write(server_, boost::asio::buffer(sent));

    std::vector<unsigned char> received;
    while (received.size() < sent.size()) {
        const auto some = read_some();
        received.insert(received.end(), some.begin(), some.end());
    }
    ASSERT_TRUE(sent == received);
}

TEST_P(tls_stream_test, takes_no_old_error_of_openssl_for_its_own)
{
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    const auto sent = some_bytes(1000);
    boost::asio::write(server_, boost::asio::buffer(sent));
    // An error which another call of OpenSSL left to this thread
    const unsigned char no_certificate = 0;
    const unsigned char* at = &no_certificate;
    ASSERT_EQ(nullptr, d2i_X509(nullptr, &at, 1));
    ASSERT_NE(0UL, ERR_peek_error());

    // A part of a record: the stream has to wait for the rest, and that is no
    // error
    auto in = receive(100);
    ASSERT_FALSE(in.of_socket) << in.of_socket.message();
    ASSERT_FALSE(in.of_stream) << in.of_stream.message();
    ASSERT_TRUE(in.bytes.empty());
    auto received = in.bytes;
    while (received.size() < sent.size()) {
        in = receive();
        ASSERT_FALSE(in.of_socket) << in.of_socket.message();
        ASSERT_FALSE(in.of_stream) << in.of_stream.message();
        received.insert(received.end(), in.bytes.begin(), in.bytes.end());
    }
    ASSERT_TRUE(sent == received);
}

TEST_P(tls_stream_test, tells_the_end_that_the_peer_announced)
{
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    const auto sent = some_bytes(1000);
    auto at_server = std::async(std::launch::async, [&]() {
        boost::system::error_code ec;
        boost::asio::write(server_, boost::asio::buffer(sent), ec);
        // Says that no more data comes, and waits for the client to say so
        server_.shutdown(ec);
    });
    closes_client at_the_end{ *this };

    std::vector<unsigned char> received;
    input in;
    while (!in.failed()) {
        in = receive();
        received.insert(received.end(), in.bytes.begin(), in.bytes.end());
    }
    ASSERT_TRUE(sent == received);
    // What the peer said, and not that the connection ended
    ASSERT_FALSE(in.of_socket) << in.of_socket.message();
    ASSERT_TRUE(is_end_of_file(in.of_stream)) << in.of_stream.message();
}

TEST_P(tls_stream_test, gives_nothing_of_a_record_that_ends_early)
{
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    // The start of a record with 1000 bytes of data, and then the end of the
    // connection
    const unsigned char header[]{ 23, 3, 3, 0x03, 0xe8 };
    const std::vector<unsigned char> part(500, 1);
    boost::asio::write(server_.next_layer(), boost::asio::buffer(header));
    boost::asio::write(server_.next_layer(), boost::asio::buffer(part));
    server_.next_layer().close();

    input in;
    while (!in.failed()) {
        in = receive();
        ASSERT_TRUE(in.bytes.empty());
    }
    ASSERT_FALSE(in.of_stream) << in.of_stream.message();
    ASSERT_TRUE(is_end_of_file(in.of_socket)) << in.of_socket.message();
}

TEST_P(tls_stream_test, fails_for_bytes_that_the_peer_did_not_encrypt)
{
    client_context_.load_verify_file(certificate);
    auto connected = connect();
    ASSERT_FALSE(connected.first) << connected.first.message();
    ASSERT_FALSE(connected.second) << connected.second.message();

    // A record of data, as far as its first bytes say
    const unsigned char header[]{ 23, 3, 3, 0, 0x40 };
    const std::vector<unsigned char> body(0x40, 0x5a);
    boost::asio::write(server_.next_layer(), boost::asio::buffer(header));
    boost::asio::write(server_.next_layer(), boost::asio::buffer(body));

    input in;
    while (!in.failed()) {
        in = receive();
        ASSERT_TRUE(in.bytes.empty());
    }
    ASSERT_FALSE(in.of_socket) << in.of_socket.message();
    ASSERT_EQ(name_of_tls_errors(), in.of_stream.category().name());
}

TEST_P(tls_stream_test, fails_without_the_certificate_that_the_peer_wants)
{
    client_context_.load_verify_file(certificate);
    SSL_set_verify(server_.native_handle(),
                   SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
                   nullptr);
    auto connected = connect();

    ASSERT_EQ(name_of_tls_errors(), connected.second.category().name());
    if (!is_tls_1_3()) {
        ASSERT_EQ(name_of_tls_errors(), connected.first.category().name());
        return;
    }
    // With TLS 1.3 the client is done before the server looks for the
    // certificate, and its reader learns of it
    ASSERT_FALSE(connected.first) << connected.first.message();
    input in;
    while (!in.failed()) {
        in = receive();
        ASSERT_TRUE(in.bytes.empty());
    }
    ASSERT_FALSE(in.of_socket) << in.of_socket.message();
    ASSERT_EQ(name_of_tls_errors(), in.of_stream.category().name());
}

INSTANTIATE_TEST_SUITE_P(
  tls_versions,
  tls_stream_test,
  ::testing::Values(boost::asio::ssl::context::tlsv12_server,
                    boost::asio::ssl::context::tlsv13_server));

class mutual_authentication_test : public ssl_test
{
protected:
    static HazelcastServerFactory get_server_factory(bool required)
    {
        return HazelcastServerFactory(
          std::string("hazelcast/test/resources/hazelcast-ma-") +
          (required ? "required" : "optional") + ".xml");
    }

    using ssl_test::new_ssl_client_config;

    client_config new_ssl_client_config(boost::asio::ssl::context ctx)
    {
        auto config = new_client_config();
        ctx.set_verify_mode(boost::asio::ssl::context::verify_peer);
        ctx.set_default_verify_paths();
        config.get_network_config().get_ssl_config().set_context(
          std::move(ctx));
        return config;
    }

    static constexpr const char* server2_public_key =
      "hazelcast/test/resources/server2-cert.pem";
    static constexpr const char* client1_public_key =
      "hazelcast/test/resources/client1-cert.pem";
    static constexpr const char* client1_private_key =
      "hazelcast/test/resources/client1-key.pem";
    static constexpr const char* client2_public_key =
      "hazelcast/test/resources/client2-cert.pem";
    static constexpr const char* client2_private_key =
      "hazelcast/test/resources/client2-key.pem";
};

TEST_F(mutual_authentication_test, ma_required_client_and_server_authenticated)
{
    auto f = get_server_factory(true);
    HazelcastServer instance(f);
    client_config config = new_client_config();

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server1_public_key);
    ctx.use_certificate_file(client1_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client1_private_key,
                             boost::asio::ssl::context::pem);
    config.get_network_config().get_ssl_config().set_context(std::move(ctx));

    start_and_verify_client(std::move(config));
}

TEST_F(mutual_authentication_test, ma_required_server_not_authenticated)
{
    auto f = get_server_factory(true);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server2_public_key);
    ctx.use_certificate_file(client1_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client1_private_key,
                             boost::asio::ssl::context::pem);

    ASSERT_THROW(new_client(new_ssl_client_config(std::move(ctx))).get(),
                 exception::illegal_state);
}

TEST_F(mutual_authentication_test,
       ma_required_client_and_server_not_authenticated)
{
    auto f = get_server_factory(true);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server2_public_key);
    ctx.use_certificate_file(client2_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client2_private_key,
                             boost::asio::ssl::context::pem);

    ASSERT_THROW(new_client(new_ssl_client_config(std::move(ctx))).get(),
                 exception::illegal_state);
}

TEST_F(mutual_authentication_test, ma_optional_client_and_server_authenticated)
{
    auto f = get_server_factory(false);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server1_public_key);
    ctx.use_certificate_file(client1_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client1_private_key,
                             boost::asio::ssl::context::pem);

    start_and_verify_client(new_ssl_client_config(std::move(ctx)));
}

TEST_F(mutual_authentication_test, ma_optional_server_not_authenticated)
{
    auto f = get_server_factory(false);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server2_public_key);
    ctx.use_certificate_file(client1_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client1_private_key,
                             boost::asio::ssl::context::pem);

    ASSERT_THROW(new_client(new_ssl_client_config(std::move(ctx))).get(),
                 exception::illegal_state);
}

TEST_F(mutual_authentication_test, ma_optional_client_not_authenticated)
{
    auto f = get_server_factory(false);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server1_public_key);
    ctx.use_certificate_file(client2_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client2_private_key,
                             boost::asio::ssl::context::pem);

    ASSERT_THROW(new_client(new_ssl_client_config(std::move(ctx))).get(),
                 exception::illegal_state);
}

TEST_F(mutual_authentication_test,
       ma_optional_client_and_server_not_authenticated)
{
    auto f = get_server_factory(false);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server2_public_key);
    ctx.use_certificate_file(client2_public_key,
                             boost::asio::ssl::context::pem);
    ctx.use_private_key_file(client2_private_key,
                             boost::asio::ssl::context::pem);

    ASSERT_THROW(new_client(new_ssl_client_config(std::move(ctx))).get(),
                 exception::illegal_state);
}

TEST_F(mutual_authentication_test, ma_required_with_no_cert_file)
{
    auto f = get_server_factory(true);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server1_public_key);

    ASSERT_THROW(new_client(new_ssl_client_config(std::move(ctx))).get(),
                 exception::illegal_state);
}

TEST_F(mutual_authentication_test, ma_optional_with_no_cert_file)
{
    auto f = get_server_factory(false);
    HazelcastServer instance(f);

    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);
    ctx.load_verify_file(server1_public_key);

    start_and_verify_client(new_ssl_client_config(std::move(ctx)));
}

#endif // HZ_BUILD_WITH_SSL

class ClientConnectionTest : public ClientTest
{
protected:
#ifdef HZ_BUILD_WITH_SSL
    std::vector<hazelcast::client::internal::socket::SSLSocket::CipherInfo>
    get_ciphers(client_config config)
    {
        hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };
        spi::ClientContext context(hz);
        std::vector<std::shared_ptr<connection::Connection>> conns =
          context.get_connection_manager().get_active_connections();
        EXPECT_GT(conns.size(), (size_t)0);
        std::shared_ptr<connection::Connection> aConnection = conns[0];
        hazelcast::client::internal::socket::SSLSocket& socket =
          (hazelcast::client::internal::socket::SSLSocket&)
            aConnection->get_socket();
        return socket.get_ciphers();
    }

#endif
};

TEST_F(ClientConnectionTest, a_client_without_a_connection_timeout_connects)
{
    HazelcastServer instance(default_server_factory());
    client_config config = get_config();
    // no retry once a millisecond passed, so that none hides a failed attempt
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(0));
    config.get_network_config().set_connection_timeout(
      std::chrono::milliseconds(0));

    auto client = new_client(std::move(config)).get();

    ASSERT_TRUE(client.get_lifecycle_service().is_running());
    client.shutdown().get();
}

TEST_F(ClientConnectionTest, writes_many_values_of_all_sizes_at_once)
{
    HazelcastServer instance(default_server_factory());

    auto client = new_client(get_config()).get();
    check_large_batch(client);
    client.shutdown().get();

    check_large_value(get_config());
}

TEST_F(ClientConnectionTest, writes_more_at_once_than_one_batch_takes)
{
    HazelcastServer instance(default_server_factory());
    relay<boost::asio::ip::tcp::socket> between(instance.get_member().port);
    auto client = new_client(config_with_relay(between.port())).get();

    check_requests_that_waited(client, between);

    client.shutdown().get();
}

TEST_F(ClientConnectionTest, testTcpSocketTimeoutToOutsideNetwork)
{
    HazelcastServer instance(default_server_factory());
    client_config config;
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(2))
      .set_initial_backoff_duration(std::chrono::milliseconds(100));
    config.get_network_config().add_address(address("8.8.8.8", 5701));
    ASSERT_THROW(hazelcast_client client{ new_client(std::move(config)).get() },
                 exception::illegal_state);
}

#ifdef HZ_BUILD_WITH_SSL
TEST_F(ClientConnectionTest, testSslSocketTimeoutToOutsideNetwork)
{
    HazelcastServerFactory sslFactory(get_ssl_file_path());
    HazelcastServer instance(sslFactory);
    client_config config;
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(2))
      .set_initial_backoff_duration(std::chrono::milliseconds(100));
    boost::asio::ssl::context ctx(
      boost::asio::ssl::context::method::tlsv12_client);

    config.set_cluster_name(get_ssl_cluster_name())
      .get_network_config()
      .add_address(address("8.8.8.8", 5701))
      .get_ssl_config()
      .set_context(std::move(ctx));
    ASSERT_THROW(hazelcast_client client{ new_client(std::move(config)).get() },
                 exception::illegal_state);
}

TEST_F(ClientConnectionTest, testExcludedCipher)
{
    HazelcastServerFactory sslFactory(get_ssl_file_path());
    HazelcastServer instance(sslFactory);

    client_config config = get_config(true);
    config.get_network_config().get_ssl_config().set_cipher_list("HIGH");
    auto supportedCiphers = get_ciphers(std::move(config));

    std::string unsupportedCipher =
      supportedCiphers[supportedCiphers.size() - 1].name;
    config = get_config(true);
    config.get_network_config().get_ssl_config().set_cipher_list(
      std::string("HIGH:!") + unsupportedCipher);

    auto newCiphers = get_ciphers(std::move(config));

    for (std::vector<hazelcast::client::internal::socket::SSLSocket::
                       CipherInfo>::const_iterator it = newCiphers.begin();
         it != newCiphers.end();
         ++it) {
        ASSERT_NE(unsupportedCipher, it->name)
          << ", expected ciphers list lis:" << supportedCiphers.size()
          << ", actual size of new ciphers:" << newCiphers.size();
    }

    ASSERT_EQ(supportedCiphers.size() - 1, newCiphers.size());
}

#endif
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClusterTest
  : public ClientTest
  , public ::testing::WithParamInterface<std::function<client_config()>>
{
public:
    ClusterTest()
      : ssl_factory_(get_ssl_file_path())
    {
    }

protected:
    lifecycle_listener make_all_states_listener(boost::latch& starting,
                                                boost::latch& started,
                                                boost::latch& connected,
                                                boost::latch& disconnected,
                                                boost::latch& shutting_down,
                                                boost::latch& shutdown)
    {
        return lifecycle_listener()
          .on_starting([&starting]() { starting.count_down(); })
          .on_started([&started]() { started.count_down(); })
          .on_connected([&connected]() { connected.count_down(); })
          .on_disconnected([&disconnected]() { disconnected.count_down(); })
          .on_shutting_down([&shutting_down]() { shutting_down.count_down(); })
          .on_shutdown([&shutdown]() { shutdown.count_down(); });
    }

    std::unique_ptr<HazelcastServer> start_server(client_config& client_config)
    {
#ifdef HZ_BUILD_WITH_SSL
        if (client_config.get_network_config().get_ssl_config().is_enabled()) {
            return std::unique_ptr<HazelcastServer>(
              new HazelcastServer(ssl_factory_));
        }
#endif
        return std::unique_ptr<HazelcastServer>(
          new HazelcastServer(default_server_factory()));
    }

private:
    HazelcastServerFactory ssl_factory_;
};

TEST_P(ClusterTest, testBehaviourWhenClusterNotFound)
{
    auto c = GetParam()();
    c.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(3));
    ASSERT_THROW(hazelcast::new_client(std::move(c)).get(),
                 exception::illegal_state);
}

TEST_P(ClusterTest, testDummyClientBehaviourWhenClusterNotFound)
{
    auto clientConfig = GetParam()();
    clientConfig.get_network_config().set_smart_routing(false);
    auto c = GetParam()();
    clientConfig.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(3));
    ASSERT_THROW(hazelcast::new_client(std::move(clientConfig)).get(),
                 exception::illegal_state);
}

TEST_P(ClusterTest, testAllClientStates)
{
    auto clientConfig = GetParam()();
    std::unique_ptr<HazelcastServer> instance = start_server(clientConfig);

    auto networkConfig = clientConfig.get_network_config();
    clientConfig.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(1));
    boost::latch startingLatch(1);
    boost::latch startedLatch(1);
    boost::latch connectedLatch(1);
    boost::latch disconnectedLatch(1);
    boost::latch shuttingDownLatch(1);
    boost::latch shutdownLatch(1);
    auto listener = make_all_states_listener(startingLatch,
                                             startedLatch,
                                             connectedLatch,
                                             disconnectedLatch,
                                             shuttingDownLatch,
                                             shutdownLatch);
    clientConfig.add_listener(std::move(listener));

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    ASSERT_OPEN_EVENTUALLY(startingLatch);
    ASSERT_OPEN_EVENTUALLY(startedLatch);
    ASSERT_OPEN_EVENTUALLY(connectedLatch);

    instance->shutdown();

    ASSERT_OPEN_EVENTUALLY(disconnectedLatch);
    ASSERT_OPEN_EVENTUALLY(shuttingDownLatch);
    ASSERT_OPEN_EVENTUALLY(shutdownLatch);

    client.shutdown().get();
}

TEST_P(ClusterTest, testConnectionAttemptPeriod)
{
    client_config clientConfig = GetParam()();
    auto timeout = std::chrono::seconds(2);
    clientConfig.get_network_config().set_connection_timeout(
      std::chrono::milliseconds(500));
    config::connection_retry_config& retry_config =
      clientConfig.get_connection_strategy_config().get_retry_config();
    retry_config.set_cluster_connect_timeout(timeout)
      .set_initial_backoff_duration(std::chrono::milliseconds(100));
    clientConfig.get_network_config().add_address(address("8.8.8.8", 8000));

    auto start_time = std::chrono::steady_clock::now();
    ASSERT_THROW(hazelcast::new_client(std::move(clientConfig)).get(),
                 exception::illegal_state);
    ASSERT_GE(std::chrono::steady_clock::now() - start_time, timeout);
}

TEST_P(ClusterTest, testAllClientStatesWhenUserShutdown)
{
    auto clientConfig = GetParam()();
    std::unique_ptr<HazelcastServer> instance = start_server(clientConfig);

    boost::latch startingLatch(1);
    boost::latch startedLatch(1);
    boost::latch connectedLatch(1);
    boost::latch disconnectedLatch(1);
    boost::latch shuttingDownLatch(1);
    boost::latch shutdownLatch(1);
    auto listener = make_all_states_listener(startingLatch,
                                             startedLatch,
                                             connectedLatch,
                                             disconnectedLatch,
                                             shuttingDownLatch,
                                             shutdownLatch);
    clientConfig.add_listener(std::move(listener));

    clientConfig.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(3));
    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    ASSERT_OPEN_EVENTUALLY(startingLatch);
    ASSERT_OPEN_EVENTUALLY(startedLatch);
    ASSERT_OPEN_EVENTUALLY(connectedLatch);

    client.shutdown().get();

    ASSERT_OPEN_EVENTUALLY(shuttingDownLatch);
    ASSERT_OPEN_EVENTUALLY(shutdownLatch);
}

#ifdef HZ_BUILD_WITH_SSL
INSTANTIATE_TEST_SUITE_P(
  All,
  ClusterTest,
  ::testing::Values([]() { return ClientTest::get_config(); },
                    []() { return ClientTest::get_config(true); }));
#else
INSTANTIATE_TEST_SUITE_P(All, ClusterTest, ::testing::Values([]() {
                             return ClientTest::get_config();
                         }));
#endif
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class HeartbeatTest : public ClientTest
{};

TEST_F(HeartbeatTest, testPing)
{
    HazelcastServerFactory f("hazelcast/test/resources/short-heartbeat.xml");
    HazelcastServer instance(f);
    client_config config = get_config();
    config.set_cluster_name("short-heartbeat-cluster")
      .set_property("hazelcast_client_heartbeat_interval", "1");

    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    // sleep enough time so that the client ping is sent to the server
    std::this_thread::sleep_for(std::chrono::seconds(5));

    // perform a map put
    ASSERT_NO_THROW(hz.get_map("short-heartbeat-map").get()->put(1, 1));

    hz.shutdown().get();
}

// The heartbeat timer and the timer that connects to the other members are
// armed again by their own handlers on the client's thread pools, while
// shutdown() cancels them from the caller's thread. Under ThreadSanitizer this
// reported a data race on the timers before they were guarded.
TEST_F(HeartbeatTest, shutdown_while_the_timers_fire)
{
    HazelcastServerFactory f("hazelcast/test/resources/short-heartbeat.xml");
    HazelcastServer instance(f);
    client_config config = get_config();
    config.set_cluster_name("short-heartbeat-cluster")
      .set_property("hazelcast_client_heartbeat_interval", "1");
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    // the timer that connects to the members fires every second
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));

    hz.shutdown().get();
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class SocketInterceptorTest : public ClientTest
{};

socket_interceptor
make_socket_interceptor(boost::latch& l)
{
    return socket_interceptor().on_connect(
      [&l](const hazelcast::client::socket& connected_sock) {
          ASSERT_EQ("127.0.0.1", connected_sock.get_address().get_host());
          ASSERT_NE(0, connected_sock.get_address().get_port());
          l.count_down();
      });
}

#ifdef HZ_BUILD_WITH_SSL
TEST_F(SocketInterceptorTest, interceptSSLBasic)
{
    HazelcastServerFactory sslFactory(get_ssl_file_path());
    HazelcastServer instance(sslFactory);
    client_config config = get_config(true);
    boost::latch interceptorLatch(1);
    auto interceptor = make_socket_interceptor(interceptorLatch);
    config.set_socket_interceptor(std::move(interceptor));
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };
    interceptorLatch.wait_for(boost::chrono::seconds(2));
    hz.shutdown().get();
}

#endif

TEST_F(SocketInterceptorTest, interceptBasic)
{
    HazelcastServer instance(default_server_factory());
    client_config config = get_config();
    boost::latch interceptorLatch(1);
    auto interceptor = make_socket_interceptor(interceptorLatch);
    config.set_socket_interceptor(std::move(interceptor));
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };
    interceptorLatch.wait_for(boost::chrono::seconds(2));
    hz.shutdown().get();
}

TEST_F(SocketInterceptorTest, shutdown_should_end_after_the_interceptor_threw)
{
    HazelcastServer instance(default_server_factory());
    client_config config = get_config();
    auto calls = std::make_shared<std::atomic<int>>(0);
    config.set_socket_interceptor(socket_interceptor().on_connect(
      [calls](const hazelcast::client::socket&) {
          switch (++*calls) {
              case 1:
                  throw exception::io("test", "refused");
              case 2:
                  throw std::runtime_error("refused");
          }
      }));
    auto hz = hazelcast::new_client(std::move(config)).get();
    ASSERT_LE(3, *calls);

    ASSERT_EQ(boost::future_status::ready,
              hz.shutdown().wait_for(boost::chrono::seconds(60)));
}

TEST_F(SocketInterceptorTest,
       shutdown_should_end_after_a_different_partition_count)
{
    client_config config = get_config();
    config.get_connection_strategy_config().set_async_start(true);
    boost::latch third_attempt(3);
    config.set_socket_interceptor(socket_interceptor().on_connect(
      [&third_attempt](const hazelcast::client::socket&) {
          third_attempt.try_count_down();
      }));
    auto hz = hazelcast::new_client(std::move(config)).get();
    // As if the client had been connected to a cluster with one partition
    ASSERT_TRUE(spi::ClientContext(hz)
                  .get_partition_service()
                  .check_and_set_partition_count(1));
    HazelcastServer instance(default_server_factory());
    ASSERT_OPEN_EVENTUALLY(third_attempt);

    ASSERT_EQ(boost::future_status::ready,
              hz.shutdown().wait_for(boost::chrono::seconds(60)));
}

TEST_F(SocketInterceptorTest, client_should_work_if_a_lifecycle_listener_throws)
{
    HazelcastServer instance(default_server_factory());
    client_config config = get_config();
    auto calls = std::make_shared<std::atomic<int>>(0);
    auto fail = [calls]() {
        return [calls]() {
            ++*calls;
            throw std::runtime_error("listener");
        };
    };
    config.add_listener(lifecycle_listener()
                          .on_starting(fail())
                          .on_started(fail())
                          .on_connected(fail())
                          .on_shutting_down(fail())
                          .on_shutdown(fail()));
    auto started = hazelcast::new_client(std::move(config));
    ASSERT_EQ(boost::future_status::ready,
              started.wait_for(boost::chrono::seconds(60)));
    auto hz = started.get();

    auto map = hz.get_map("my_map");
    EXPECT_EQ(boost::future_status::ready,
              map.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(boost::future_status::ready,
              hz.shutdown().wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(map.get());
    ASSERT_EQ(5, *calls);
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class SocketOptionsTest : public ClientTest
{};

TEST_F(SocketOptionsTest, testConfiguration)
{
    HazelcastServer instance(default_server_factory());

    const int bufferSize = 2 * 1024;
    client_config clientConfig;
    clientConfig.get_network_config()
      .get_socket_options()
      .set_keep_alive(false)
      .set_reuse_address(true)
      .set_tcp_no_delay(false)
      .set_linger_seconds(5)
      .set_buffer_size_in_bytes(bufferSize);

    auto client = hazelcast::new_client(std::move(clientConfig)).get();

    config::socket_options& socketOptions =
      client.get_client_config().get_network_config().get_socket_options();
    ASSERT_FALSE(socketOptions.is_keep_alive());
    ASSERT_FALSE(socketOptions.is_tcp_no_delay());
    ASSERT_EQ(5, socketOptions.get_linger_seconds());
    ASSERT_EQ(bufferSize, socketOptions.get_buffer_size_in_bytes());

    client.shutdown().get();
}

TEST_F(SocketOptionsTest, testBufferSizeThatIsNotSetOnTheSocket)
{
    HazelcastServer instance(default_server_factory());

    for (int buffer_size : { 0, -1 }) {
        client_config config;
        config.get_network_config()
          .get_socket_options()
          .set_buffer_size_in_bytes(buffer_size);
        config.get_connection_strategy_config()
          .get_retry_config()
          .set_cluster_connect_timeout(std::chrono::seconds(10));

        auto connected = hazelcast::new_client(std::move(config));
        ASSERT_EQ(boost::future_status::ready,
                  connected.wait_for(boost::chrono::seconds(60)))
          << "buffer size " << buffer_size;
        auto client = connected.get();
        auto map = client.get_map(get_test_name()).get();
        // More than one read
        const std::string value(1000 * 1000, 'x');
        map->put(1, value).get();
        ASSERT_EQ(value, (map->get<int, std::string>(1).get().value()));
        client.shutdown().get();
    }
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientAuthenticationTest : public ClientTest
{};

TEST_F(ClientAuthenticationTest, testUserPasswordCredentials)
{
    HazelcastServerFactory factory(
      "hazelcast/test/resources/hazelcast-username-password.xml");
    HazelcastServer instance(factory);
    client_config config;
    config.set_cluster_name("username-pass-dev")
      .set_credentials(
        std::make_shared<security::username_password_credentials>("test-user",
                                                                  "test-pass"));
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    hz.shutdown().get();
}

TEST_F(ClientAuthenticationTest, testTokenCredentials)
{
    HazelcastServerFactory factory(
      "hazelcast/test/resources/hazelcast-token-credentials.xml");
    HazelcastServer instance(factory);
    std::vector<byte> my_token = { 'S', 'G', 'F', '6', 'Z', 'W' };
    client_config config;
    config.set_cluster_name("token-credentials-dev")
      .set_credentials(std::make_shared<security::token_credentials>(my_token));
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    hz.shutdown().get();
}

TEST_F(ClientAuthenticationTest, testIncorrectGroupName)
{
    HazelcastServer instance(default_server_factory());
    client_config config;
    config.set_cluster_name("invalid cluster");
    config.get_connection_strategy_config()
      .get_retry_config()
      .set_cluster_connect_timeout(std::chrono::seconds(3));

    ASSERT_THROW((hazelcast::new_client(std::move(config)).get()),
                 exception::illegal_state);
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientEndpointTest : public ClientTest
{
public:
    ClientEndpointTest()
      : instance_(default_server_factory())
      , client_(new_client().get())
    {
    }

protected:
    void TearDown() override
    {
        client_.shutdown().get();
        instance_.shutdown();
    }

    HazelcastServer instance_;
    hazelcast_client client_;
};

TEST_F(ClientEndpointTest, testConnectedClientEnpoint)
{
    ASSERT_EQ_EVENTUALLY(1, client_.get_cluster().get_members().size());
    const local_endpoint endpoint = client_.get_local_endpoint();
    spi::ClientContext context(client_);
    ASSERT_EQ(context.get_name(), endpoint.get_name());

    auto endpointAddress = endpoint.get_socket_address();
    ASSERT_TRUE(endpointAddress);
    connection::ClientConnectionManagerImpl& connectionManager =
      context.get_connection_manager();
    std::shared_ptr<connection::Connection> connection =
      connectionManager.get_random_connection();
    ASSERT_NOTNULL(connection.get(), connection::Connection);
    auto localAddress = connection->get_local_socket_address();
    ASSERT_TRUE(localAddress);
    ASSERT_EQ(*localAddress, *endpointAddress);
    ASSERT_EQ(connectionManager.get_client_uuid(), endpoint.get_uuid());
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class MemberAttributeTest : public ClientTest
{};

TEST_F(MemberAttributeTest, testInitialValues)
{
    HazelcastServer instance(default_server_factory());
    auto hazelcastClient = get_new_client();
    cluster cluster = hazelcastClient.get_cluster();
    std::vector<member> members = cluster.get_members();
    ASSERT_EQ(1U, members.size());
    member& member = members[0];
    std::string attribute_name = "test-member-attribute-name";
    ASSERT_TRUE(member.lookup_attribute(attribute_name));
    ASSERT_EQ("test-member-attribute-value",
              *member.get_attribute(attribute_name));

    hazelcastClient.shutdown().get();
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace crdt {
namespace pncounter {
class BasicPnCounterAPITest : public ClientTest
{
public:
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
        }

        delete instance;

        client = nullptr;
        instance = nullptr;
    }

    static HazelcastServer* instance;
    static hazelcast_client* client;
};

HazelcastServer* BasicPnCounterAPITest::instance = nullptr;
hazelcast_client* BasicPnCounterAPITest::client = nullptr;

TEST_F(BasicPnCounterAPITest, testGetStart)
{
    std::shared_ptr<pn_counter> pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(0, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testGetAndAdd)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(0, pnCounter->get_and_add(5).get());
}

TEST_F(BasicPnCounterAPITest, testAddAndGet)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(5, pnCounter->add_and_get(5).get());
}

TEST_F(BasicPnCounterAPITest, testGetAndAddExisting)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();

    ASSERT_EQ(0, pnCounter->get_and_add(2).get());
    ASSERT_EQ(2, pnCounter->get_and_add(3).get());
    ASSERT_EQ(5, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testGetAndIncrement)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(0, pnCounter->get_and_increment().get());
    ASSERT_EQ(1, pnCounter->get_and_increment().get());
    ASSERT_EQ(2, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testIncrementAndGet)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(1, pnCounter->increment_and_get().get());
    ASSERT_EQ(1, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testGetAndDecrementFromDefault)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(0, pnCounter->get_and_decrement().get());
    ASSERT_EQ(-1, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testGetAndDecrement)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(1, pnCounter->increment_and_get().get());
    ASSERT_EQ(1, pnCounter->get_and_decrement().get());
    ASSERT_EQ(0, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testDecrementAndGet)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(1, pnCounter->increment_and_get().get());
    ASSERT_EQ(0, pnCounter->decrement_and_get().get());
    ASSERT_EQ(-1, pnCounter->decrement_and_get().get());
    ASSERT_EQ(-1, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testGetAndSubtract)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(0, pnCounter->get_and_subtract(2).get());
    ASSERT_EQ(-2, pnCounter->get().get());
}

TEST_F(BasicPnCounterAPITest, testSubtractAndGet)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    ASSERT_EQ(-3, pnCounter->subtract_and_get(3).get());
}

TEST_F(BasicPnCounterAPITest, testReset)
{
    auto pnCounter =
      client
        ->get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();
    pnCounter->reset().get();
}

class PnCounterFunctionalityTest : public ClientTest
{
public:
    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        client = new hazelcast_client{ new_client().get() };
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
        }
        delete instance;

        client = nullptr;
        instance = nullptr;
    }

protected:
    static HazelcastServer* instance;
    static hazelcast_client* client;
};

HazelcastServer* PnCounterFunctionalityTest::instance = nullptr;
hazelcast_client* PnCounterFunctionalityTest::client = nullptr;

TEST_F(PnCounterFunctionalityTest, testSimpleReplication)
{
    const char* name =
      testing::UnitTest::GetInstance()->current_test_info()->name();
    std::shared_ptr<pn_counter> counter1 = client->get_pn_counter(name).get();
    std::shared_ptr<pn_counter> counter2 = client->get_pn_counter(name).get();

    ASSERT_EQ(5, counter1->add_and_get(5).get());

    ASSERT_EQ_EVENTUALLY(5, counter1->get().get());
    ASSERT_EQ_EVENTUALLY(5, counter2->get().get());
}

TEST_F(PnCounterFunctionalityTest, testParallelism)
{
    const char* name =
      testing::UnitTest::GetInstance()->current_test_info()->name();
    std::shared_ptr<pn_counter> counter1 = client->get_pn_counter(name).get();
    std::shared_ptr<pn_counter> counter2 = client->get_pn_counter(name).get();

    int parallelism = 5;
    int loopsPerThread = 100;
    std::atomic<int64_t> finalValue(0);

    std::vector<std::future<void>> futures;
    for (int i = 0; i < parallelism; i++) {
        futures.push_back(std::async([&]() {
            for (int j = 0; j < loopsPerThread; j++) {
                counter1->add_and_get(5).get();
                finalValue += 5;
                counter2->add_and_get(-2).get();
                finalValue += -2;
            }
        }));
    }

    boost::wait_for_all(futures.begin(), futures.end());

    int64_t finalExpectedValue = 3 * (int64_t)loopsPerThread * parallelism;
    ASSERT_EQ_EVENTUALLY(finalExpectedValue, counter1->get().get());
    ASSERT_EQ_EVENTUALLY(finalExpectedValue, counter2->get().get());
}

// What a PN counter compares the clock of a response with: it keeps the later
// one, and sends it with the next call.
TEST(vector_clock_test, is_after_a_clock_that_it_has_seen_and_passed)
{
    using clock = impl::vector_clock;
    using stamps = clock::timestamp_vector;
    const auto a = boost::uuids::random_generator()();
    const auto b = boost::uuids::random_generator()();

    ASSERT_FALSE(clock().is_after(clock()));
    ASSERT_TRUE(clock(stamps{ { a, 1 } }).is_after(clock()));
    ASSERT_FALSE(clock().is_after(clock(stamps{ { a, 1 } })));
    // The same clock
    ASSERT_FALSE(clock(stamps{ { a, 1 } }).is_after(clock(stamps{ { a, 1 } })));
    ASSERT_TRUE(clock(stamps{ { a, 2 } }).is_after(clock(stamps{ { a, 1 } })));
    ASSERT_FALSE(clock(stamps{ { a, 1 } }).is_after(clock(stamps{ { a, 2 } })));
    // One more replica
    ASSERT_TRUE(
      clock(stamps{ { a, 1 }, { b, 1 } }).is_after(clock(stamps{ { a, 1 } })));
    ASSERT_FALSE(
      clock(stamps{ { a, 1 } }).is_after(clock(stamps{ { a, 1 }, { b, 1 } })));
    // In whatever order the replicas are listed
    ASSERT_TRUE(clock(stamps{ { b, 1 }, { a, 2 } })
                  .is_after(clock(stamps{ { a, 1 }, { b, 1 } })));
    // Ahead for one replica, but it has not seen the other one
    ASSERT_FALSE(
      clock(stamps{ { a, 2 } }).is_after(clock(stamps{ { a, 1 }, { b, 1 } })));
    // Neither is after the other: each has seen what the other has not
    ASSERT_FALSE(clock(stamps{ { a, 2 }, { b, 1 } })
                   .is_after(clock(stamps{ { a, 1 }, { b, 2 } })));
    ASSERT_FALSE(clock(stamps{ { a, 1 } }).is_after(clock(stamps{ { b, 1 } })));
}

class ClientPNCounterNoDataMemberTest : public ClientTest
{};

TEST_F(ClientPNCounterNoDataMemberTest, noDataMemberExceptionIsThrown)
{
    HazelcastServerFactory factory(
      "hazelcast/test/resources/hazelcast-lite-member.xml");
    HazelcastServer instance(factory);

    client_config config;
    config.set_cluster_name("lite-dev");
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    auto pnCounter =
      hz.get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();

    ASSERT_THROW(pnCounter->add_and_get(5).get(),
                 exception::no_data_member_in_cluster);

    hz.shutdown().get();
}

/**
 * Client implementation for testing behaviour of {@link consistency_lost}
 */
namespace {
/// The clock of a counter with the same time on every replica
impl::vector_clock::timestamp_vector
clock_of(int replicas, int64_t timestamp)
{
    impl::vector_clock::timestamp_vector clock;
    for (int i = 0; i < replicas; ++i) {
        boost::uuids::uuid id{};
        id.begin()[0] = static_cast<uint8_t>(i + 1);
        id.begin()[15] = static_cast<uint8_t>(i + 1);
        clock.emplace_back(id, timestamp);
    }
    return clock;
}
} // namespace

TEST(ObservedVectorClockTest, should_keep_the_later_clock)
{
    impl::observed_vector_clock clock;
    ASSERT_TRUE(clock.get().empty());

    clock.update(clock_of(3, 5));
    ASSERT_EQ(clock_of(3, 5), clock.get());
    clock.update(clock_of(3, 4));
    ASSERT_EQ(clock_of(3, 5), clock.get());
    clock.update(clock_of(3, 6));
    ASSERT_EQ(clock_of(3, 6), clock.get());

    // More replicas than there is room for at first, and fewer again
    clock.update(clock_of(20, 7));
    ASSERT_EQ(clock_of(20, 7), clock.get());
    clock.update(clock_of(2, 7));
    ASSERT_EQ(clock_of(20, 7), clock.get());

    clock.reset();
    ASSERT_TRUE(clock.get().empty());
    clock.update(clock_of(2, 1));
    ASSERT_EQ(clock_of(2, 1), clock.get());
}

TEST(ObservedVectorClockTest, a_reader_should_see_a_whole_clock)
{
    constexpr int64_t UPDATES = 20000;
    impl::observed_vector_clock clock;
    clock.update(clock_of(1, 1));
    std::atomic<bool> stop{ false };
    std::vector<std::future<bool>> readers;
    for (int i = 0; i < 4; ++i) {
        readers.push_back(std::async(std::launch::async, [&]() {
            int64_t last = 0;
            while (!stop) {
                const auto seen = clock.get();
                if (seen.empty()) {
                    return false;
                }
                const auto now = seen.front().second;
                // As written below: the replicas follow from the time
                if (now < last ||
                    seen != clock_of(1 + now * 16 / UPDATES, now)) {
                    return false;
                }
                last = now;
            }
            return true;
        }));
    }
    for (int64_t i = 2; i < UPDATES; ++i) {
        clock.update(clock_of(1 + i * 16 / UPDATES, i));
    }
    stop = true;
    for (auto& reader : readers) {
        ASSERT_TRUE(reader.get());
    }
}

class ClientPNCounterConsistencyLostTest : public ClientTest
{
protected:
    boost::shared_ptr<member> get_current_target_replica_address(
      const std::shared_ptr<pn_counter>& pn_counter)
    {
        return pn_counter->get_current_target_replica_address();
    }

    void terminate_member(const member& address,
                          HazelcastServer& server1,
                          HazelcastServer& server2)
    {
        auto member1 = server1.get_member();
        if (boost::to_string(address.get_uuid()) == member1.uuid) {
            server1.terminate();
            return;
        }

        server2.terminate();
    }
};

TEST_F(ClientPNCounterConsistencyLostTest,
       consistencyLostExceptionIsThrownWhenTargetReplicaDisappears)
{
    HazelcastServerFactory factory(
      "hazelcast/test/resources/hazelcast-pncounter-consistency-lost-test.xml");
    HazelcastServer instance(factory);
    HazelcastServer instance2(factory);

    client_config config;
    config.set_cluster_name("consistency-lost-dev");
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    auto pnCounter =
      hz.get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();

    pnCounter->add_and_get(5).get();

    ASSERT_EQ(5, pnCounter->get().get());

    auto currentTarget = get_current_target_replica_address(pnCounter);

    terminate_member(*currentTarget, instance, instance2);

    ASSERT_THROW(pnCounter->add_and_get(5).get(), exception::consistency_lost);

    hz.shutdown().get();
}

TEST_F(ClientPNCounterConsistencyLostTest,
       every_replica_is_tried_once_with_one_user_thread)
{
    // The members do not replicate, so the others are behind the first target
    HazelcastServerFactory factory(
      "hazelcast/test/resources/hazelcast-pncounter-consistency-lost-test.xml");
    std::vector<std::unique_ptr<HazelcastServer>> members;
    for (int i = 0; i < 3; ++i) {
        members.push_back(std::make_unique<HazelcastServer>(factory));
    }
    client_config config;
    config.set_cluster_name("consistency-lost-dev");
    config.set_executor_pool_size(1);
    auto hz = hazelcast::new_client(std::move(config)).get();
    auto counter = hz.get_pn_counter(get_test_name()).get();
    counter->add_and_get(5).get();

    auto target =
      boost::to_string(get_current_target_replica_address(counter)->get_uuid());
    for (auto& m : members) {
        if (m->get_member().uuid == target) {
            m->terminate();
        }
    }
    // Both calls go to the lost member first: the thread that finds out and
    // chooses another one is busy
    auto busy = keep_user_thread_busy(hz);
    auto add = counter->add_and_get(5);
    auto get = counter->get();
    busy.reset();

    if (add.wait_for(boost::chrono::seconds(60)) !=
          boost::future_status::ready ||
        get.wait_for(boost::chrono::seconds(60)) !=
          boost::future_status::ready) {
        // Its shutdown could wait for the user thread for ever
        new hazelcast_client(hz);
        FAIL() << "a call does not end";
    }
    ASSERT_THROW(add.get(), exception::consistency_lost);
    ASSERT_THROW(get.get(), exception::consistency_lost);
    hz.shutdown().get();
}

TEST_F(ClientPNCounterConsistencyLostTest,
       driverCanContinueSessionByCallingReset)
{
    HazelcastServerFactory factory(
      "hazelcast/test/resources/hazelcast-pncounter-consistency-lost-test.xml");
    HazelcastServer instance(factory);
    HazelcastServer instance2(factory);

    client_config config;
    config.set_cluster_name("consistency-lost-dev");
    hazelcast_client hz{ hazelcast::new_client(std::move(config)).get() };

    auto pnCounter =
      hz.get_pn_counter(
          testing::UnitTest::GetInstance()->current_test_info()->name())
        .get();

    pnCounter->add_and_get(5).get();

    ASSERT_EQ(5, pnCounter->get().get());

    auto currentTarget = get_current_target_replica_address(pnCounter);

    terminate_member(*currentTarget, instance, instance2);

    pnCounter->reset().get();

    pnCounter->add_and_get(5).get();

    hz.shutdown().get();
}
} // namespace pncounter
} // namespace crdt

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class SimpleListenerTest
  : public ClientTest
  , public ::testing::WithParamInterface<std::function<client_config()>>
{
public:
    SimpleListenerTest() = default;

protected:
    membership_listener make_membership_listener(boost::latch& joined,
                                                 boost::latch& left)
    {
        return membership_listener()
          .on_joined(
            [&joined](const membership_event&) { joined.count_down(); })
          .on_left([&left](const membership_event&) { left.count_down(); });
    }

    membership_listener make_initial_membership_listener(boost::latch& joined,
                                                         boost::latch& left)
    {
        return membership_listener()
          .on_init([&joined](const initial_membership_event& event) {
              auto& members = event.get_members();
              if (members.size() == 1) {
                  joined.count_down();
              }
          })
          .on_joined(
            [&joined](const membership_event&) { joined.count_down(); })
          .on_left([&left](const membership_event&) { left.count_down(); });
    }
};

TEST_P(SimpleListenerTest, testSharedClusterListeners)
{
    HazelcastServer instance(default_server_factory());
    auto hazelcastClient = hazelcast::new_client(GetParam()()).get();
    cluster cluster = hazelcastClient.get_cluster();
    boost::latch memberAdded(1);
    boost::latch memberAddedInit(2);
    boost::latch memberRemoved(1);
    boost::latch memberRemovedInit(1);

    auto init_listener =
      make_initial_membership_listener(memberAddedInit, memberRemovedInit);
    auto listener = make_membership_listener(memberAdded, memberRemoved);

    auto initialListenerRegistrationId =
      cluster.add_membership_listener(std::move(init_listener));
    auto sampleListenerRegistrationId =
      cluster.add_membership_listener(std::move(listener));

    HazelcastServer instance2(default_server_factory());

    ASSERT_OPEN_EVENTUALLY(memberAdded);
    ASSERT_OPEN_EVENTUALLY(memberAddedInit);

    instance2.shutdown();

    ASSERT_OPEN_EVENTUALLY(memberRemoved);
    ASSERT_OPEN_EVENTUALLY(memberRemovedInit);

    instance.shutdown();

    ASSERT_TRUE(
      cluster.remove_membership_listener(initialListenerRegistrationId));
    ASSERT_TRUE(
      cluster.remove_membership_listener(sampleListenerRegistrationId));

    hazelcastClient.shutdown().get();
}

TEST_P(SimpleListenerTest, testClusterListeners)
{
    HazelcastServer instance(default_server_factory());
    auto hazelcastClient = hazelcast::new_client(GetParam()()).get();
    cluster cluster = hazelcastClient.get_cluster();
    boost::latch memberAdded(1);
    boost::latch memberAddedInit(2);
    boost::latch memberRemoved(1);
    boost::latch memberRemovedInit(1);

    auto init_listener =
      make_initial_membership_listener(memberAddedInit, memberRemovedInit);
    auto listener = make_membership_listener(memberAdded, memberRemoved);

    auto init_id = cluster.add_membership_listener(std::move(init_listener));
    auto id = cluster.add_membership_listener(std::move(listener));

    HazelcastServer instance2(default_server_factory());

    ASSERT_OPEN_EVENTUALLY(memberAdded);
    ASSERT_OPEN_EVENTUALLY(memberAddedInit);

    instance2.shutdown();

    ASSERT_OPEN_EVENTUALLY(memberRemoved);
    ASSERT_OPEN_EVENTUALLY(memberRemovedInit);

    instance.shutdown();

    ASSERT_TRUE(cluster.remove_membership_listener(init_id));
    ASSERT_TRUE(cluster.remove_membership_listener(id));

    hazelcastClient.shutdown().get();
}

TEST_P(SimpleListenerTest, testClusterListenersFromConfig)
{
    boost::latch memberAdded(1);
    boost::latch memberAddedInit(2);
    boost::latch memberRemoved(1);
    boost::latch memberRemovedInit(1);
    auto init_listener =
      make_initial_membership_listener(memberAddedInit, memberRemovedInit);
    auto listener = make_membership_listener(memberAdded, memberRemoved);

    client_config clientConfig = GetParam()();
    clientConfig.add_listener(std::move(init_listener));
    clientConfig.add_listener(std::move(listener));

    HazelcastServer instance(default_server_factory());
    auto hazelcastClient = hazelcast::new_client(std::move(clientConfig)).get();

    HazelcastServer instance2(default_server_factory());

    ASSERT_OPEN_EVENTUALLY(memberAdded);
    ASSERT_OPEN_EVENTUALLY(memberAddedInit);

    instance2.shutdown();

    ASSERT_OPEN_EVENTUALLY(memberRemoved);
    ASSERT_OPEN_EVENTUALLY(memberRemovedInit);

    instance.shutdown();

    hazelcastClient.shutdown().get();
}

TEST_P(SimpleListenerTest, testDeregisterListener)
{
    HazelcastServer instance(default_server_factory());
    client_config clientConfig = GetParam()();
    auto hazelcastClient = hazelcast::new_client(std::move(clientConfig)).get();

    auto map = hazelcastClient.get_map("testDeregisterListener").get();

    ASSERT_FALSE(map
                   ->remove_entry_listener(
                     spi::ClientContext(hazelcastClient).random_uuid())
                   .get());

    boost::latch map_clearedLatch(1);

    entry_listener listener;

    listener.on_map_cleared([&map_clearedLatch](map_event&& event) {
        ASSERT_EQ("testDeregisterListener", event.get_name());
        ASSERT_EQ(entry_event::type::CLEAR_ALL, event.get_event_type());
        const std::string& hostName =
          event.get_member().get_address().get_host();
        ASSERT_TRUE(hostName == "127.0.0.1" || hostName == "localhost");
        ASSERT_EQ(5701, event.get_member().get_address().get_port());
        ASSERT_EQ(1, event.get_number_of_entries_affected());
        std::cout << "Map cleared event received:" << event << std::endl;
        map_clearedLatch.count_down();
    });

    auto listenerRegistrationId =
      map->add_entry_listener(std::move(listener), true).get();
    map->put(1, 1).get();
    map->clear().get();
    ASSERT_OPEN_EVENTUALLY(map_clearedLatch);
    ASSERT_TRUE(map->remove_entry_listener(listenerRegistrationId).get());

    hazelcastClient.shutdown().get();
}

TEST_P(SimpleListenerTest, testEmptyListener)
{
    HazelcastServer instance(default_server_factory());
    auto hazelcastClient = hazelcast::new_client(GetParam()()).get();

    auto map = hazelcastClient.get_map("testEmptyListener").get();

    // empty listener with no handlers
    entry_listener listener;

    auto listenerRegistrationId =
      map->add_entry_listener(std::move(listener), true).get();

    // entry added
    ASSERT_EQ(boost::none, map->put(1, 1).get());
    // entry updated
    ASSERT_EQ(1, map->put(1, 2).get());
    // entry removed
    ASSERT_EQ(2, (map->remove<int, int>(1).get()));
    // map cleared
    map->clear().get();

    // wait to ensure events are triggered
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    ASSERT_TRUE(map->remove_entry_listener(listenerRegistrationId).get());

    hazelcastClient.shutdown().get();
}

INSTANTIATE_TEST_SUITE_P(
  All,
  SimpleListenerTest,
  ::testing::Values([]() { return ClientTest::get_config(); },
                    []() { return ClientTest::get_config(false, false); }));
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class FlakeIdGeneratorApiTest : public ClientTest
{
protected:
    virtual void SetUp()
    {
        ASSERT_TRUE(client);
        flake_id_generator_ =
          client
            ->get_flake_id_generator(
              testing::UnitTest::GetInstance()->current_test_info()->name())
            .get();
    }

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        client_config clientConfig = get_config();
        config::client_flake_id_generator_config flakeIdConfig("test*");
        flakeIdConfig.set_prefetch_count(10).set_prefetch_validity_duration(
          std::chrono::seconds(20));
        clientConfig.add_flake_id_generator_config(flakeIdConfig);
        client =
          new hazelcast_client{ new_client(std::move(clientConfig)).get() };
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
        }
        delete instance;

        client = nullptr;
        instance = nullptr;
    }

protected:
    static HazelcastServer* instance;
    static hazelcast_client* client;

    std::shared_ptr<flake_id_generator> flake_id_generator_;
};

HazelcastServer* FlakeIdGeneratorApiTest::instance = nullptr;
hazelcast_client* FlakeIdGeneratorApiTest::client = nullptr;

TEST_F(FlakeIdGeneratorApiTest, testStartingValue)
{
    ASSERT_NO_THROW(flake_id_generator_->new_id().get());
}

TEST_F(FlakeIdGeneratorApiTest, new_id_after_shutdown_throws)
{
    auto hz = new_client(get_config()).get();
    auto generator = hz.get_flake_id_generator(get_test_name()).get();
    hz.shutdown().get();

    auto id = generator->new_id();

    ASSERT_EQ(boost::future_status::ready,
              id.wait_for(boost::chrono::seconds(120)));
    ASSERT_THROW(id.get(), exception::hazelcast_client_not_active);
}

TEST_F(FlakeIdGeneratorApiTest, testSmoke)
{
    boost::latch startLatch(1);
    std::array<std::future<std::unordered_set<int64_t>>, 4> futures;
    constexpr size_t NUM_IDS_PER_THREAD = 100000;
    constexpr int NUM_THREADS = 4;

    for (int i = 0; i < NUM_THREADS; ++i) {
        futures[i] = std::async([&]() {
            std::unordered_set<int64_t> localIds;
            startLatch.wait();
            for (size_t j = 0; j < NUM_IDS_PER_THREAD; ++j) {
                localIds.insert(flake_id_generator_->new_id().get());
            }

            return localIds;
        });
    }

    startLatch.count_down();

    std::unordered_set<int64_t> allIds;
    for (auto& f : futures) {
        auto ids = f.get();
        allIds.insert(ids.begin(), ids.end());
    }

    // if there were duplicate IDs generated, there will be less items in the
    // set than expected
    ASSERT_EQ(4 * NUM_IDS_PER_THREAD, allIds.size());
}

TEST_F(FlakeIdGeneratorApiTest, testAddGetFlakeIdGeneratorIntegrity)
{
    client_config clientConfig = get_config();
    config::client_flake_id_generator_config flakeIdConfig("flake_config"),
      flakeIdConfig2("flake_config_2");

    flakeIdConfig.set_prefetch_count(10).set_prefetch_validity_duration(
      std::chrono::seconds(20));
    clientConfig.add_flake_id_generator_config(flakeIdConfig);

    const config::client_flake_id_generator_config* readed_flake_config =
      clientConfig.get_flake_id_generator_config("flake_config");

    EXPECT_EQ(readed_flake_config->get_name(), "flake_config");
    EXPECT_EQ(readed_flake_config->get_prefetch_count(), 10);
    EXPECT_EQ(readed_flake_config->get_prefetch_validity_duration(),
              std::chrono::seconds(20));

    flakeIdConfig2.set_prefetch_count(20).set_prefetch_validity_duration(
      std::chrono::seconds(30));

    clientConfig.add_flake_id_generator_config(flakeIdConfig2);
    readed_flake_config =
      clientConfig.get_flake_id_generator_config("flake_config_2");

    EXPECT_EQ(readed_flake_config->get_name(), "flake_config_2");
    EXPECT_EQ(readed_flake_config->get_prefetch_count(), 20);
    EXPECT_EQ(readed_flake_config->get_prefetch_validity_duration(),
              std::chrono::seconds(30));
}

// Server-free unit tests for the flake ID batching logic, ported from the
// Java client tests in package com.hazelcast.flakeidgen.impl
// (AutoBatcherTest, FlakeIdGenerator_IdBatchTest, FlakeIdConcurrencyTestUtil).
// The injectable id_batch supplier makes them deterministic without a cluster.

// Deterministic supplier mirroring AutoBatcherTest's IdBatchSupplier: each
// call yields a contiguous batch (base, base+1, ...) and advances the base.
// Also counts invocations to assert single-flight (no thundering herd).
class sequential_batch_supplier
{
public:
    boost::future<impl::id_batch> operator()(int32_t batch_size)
    {
        calls_.fetch_add(1);
        int64_t base = base_.fetch_add(batch_size);
        return boost::make_ready_future(impl::id_batch(base, 1, batch_size));
    }

    int calls() const { return calls_.load(); }

private:
    std::atomic<int64_t> base_{ 0 };
    std::atomic<int> calls_{ 0 };
};

// Ported from FlakeIdConcurrencyTestUtil.concurrentlyGenerateIds.
static std::unordered_set<int64_t>
concurrently_generate_ids(const std::function<int64_t()>& generator,
                          int num_threads = 4,
                          int ids_in_thread = 100000)
{
    boost::latch start_latch(1);
    std::vector<std::future<std::unordered_set<int64_t>>> futures;
    for (int i = 0; i < num_threads; ++i) {
        futures.push_back(std::async(std::launch::async, [&]() {
            std::unordered_set<int64_t> local_ids;
            local_ids.reserve(ids_in_thread);
            start_latch.wait();
            for (int j = 0; j < ids_in_thread; ++j) {
                local_ids.insert(generator());
            }
            return local_ids;
        }));
    }

    start_latch.count_down();
    std::unordered_set<int64_t> ids;
    for (auto& f : futures) {
        auto local = f.get();
        ids.insert(local.begin(), local.end());
    }

    // duplicates would shrink the set below the expected count
    EXPECT_EQ(static_cast<size_t>(num_threads) * ids_in_thread, ids.size());
    return ids;
}

/// For a pool that lives longer than what uses it
static std::shared_ptr<util::hz_thread_pool>
unowned(util::hz_thread_pool& pool)
{
    return { std::shared_ptr<void>(), &pool };
}

static impl::auto_batcher::id_batch_supplier
supply_from(const std::shared_ptr<sequential_batch_supplier>& supplier)
{
    return [supplier](int32_t size, auto on_batch, auto) {
        on_batch((*supplier)(size).get());
    };
}

/// @param f returns the future of a batch of the given size
template<typename F>
static impl::auto_batcher::id_batch_supplier
supply_from_futures(F f)
{
    return [f](int32_t size, auto on_batch, auto on_exception) mutable {
        f(size).then(boost::launch::sync,
                     [on_batch, on_exception](boost::future<impl::id_batch> b) {
                         if (b.has_exception()) {
                             on_exception(b.get_exception_ptr());
                         } else {
                             on_batch(b.get());
                         }
                     });
    };
}

TEST(HzThreadPoolTest, submit_on_a_closed_pool_runs_the_work)
{
    util::hz_thread_pool pool(1);
    pool.close();

    bool ran = false;
    pool.submit([&ran]() { ran = true; });

    ASSERT_TRUE(ran);
}

TEST(HzThreadPoolTest, submit_after_waits_for_the_delay)
{
    util::hz_thread_pool pool(1);
    boost::latch done(1);
    auto start = std::chrono::steady_clock::now();

    pool.submit_after(std::chrono::milliseconds(50),
                      [&done]() { done.count_down(); });

    ASSERT_OPEN_EVENTUALLY(done);
    ASSERT_GE(std::chrono::steady_clock::now() - start,
              std::chrono::milliseconds(50));
}

TEST(HzThreadPoolTest, close_waits_for_delayed_work)
{
    util::hz_thread_pool pool(1);
    std::atomic<bool> ran{ false };
    pool.submit_after(std::chrono::milliseconds(200), [&ran]() { ran = true; });

    pool.close();

    ASSERT_TRUE(ran);
}

// The race is not forced: many rounds make it likely, not certain.
TEST(HzThreadPoolTest, submit_during_close_loses_no_work)
{
    constexpr int ROUNDS = 500;
    constexpr int WORK_COUNT = 200;
    for (int round = 0; round < ROUNDS; ++round) {
        util::hz_thread_pool pool(1);
        std::atomic<int> ran{ 0 };
        boost::latch started(1);
        std::thread submitter([&]() {
            started.count_down();
            for (int i = 0; i < WORK_COUNT; ++i) {
                pool.submit([&ran]() { ++ran; });
                pool.submit_after(std::chrono::milliseconds(0),
                                  [&ran]() { ++ran; });
            }
        });

        started.wait();
        pool.close();
        submitter.join();

        ASSERT_EQ(2 * WORK_COUNT, ran.load()) << "round " << round;
    }
}

TEST(HzThreadPoolTest, work_can_use_the_pool_while_it_closes)
{
    // shared: a deadlocked thread must not outlive them
    auto pool = std::make_shared<util::hz_thread_pool>(1);
    auto done = std::make_shared<boost::latch>(1);
    pool->submit([pool, done]() {
        while (!pool->closed()) {
            std::this_thread::yield();
        }
        pool->submit([pool, done]() {
            pool->close();
            done->count_down();
        });
    });
    std::thread closer([pool]() { pool->close(); });

    bool finished = done->wait_for(boost::chrono::seconds(120)) ==
                    boost::cv_status::no_timeout;
    if (finished) {
        closer.join();
    } else {
        closer.detach();
    }

    ASSERT_TRUE(finished);
}

TEST(HzThreadPoolTest, destroying_the_pool_does_not_wait_for_delayed_work)
{
    std::atomic<bool> ran{ false };
    {
        util::hz_thread_pool pool(1);
        pool.submit_after(std::chrono::seconds(30), [&ran]() { ran = true; });
    }

    ASSERT_FALSE(ran);
}

// The race is not forced: many rounds make it likely, not certain. It fails on
// macOS only: a destroyed lock still works with libstdc++.
TEST(HzThreadPoolTest, work_can_use_the_pool_while_it_is_destroyed)
{
    constexpr int ROUNDS = 2000;
    constexpr int WORK_COUNT = 200;
    for (int round = 0; round < ROUNDS; ++round) {
        boost::latch started(1);
        util::hz_thread_pool pool(1);
        pool.submit([&]() {
            started.count_down();
            for (int i = 0; i < WORK_COUNT; ++i) {
                pool.submit([]() {});
            }
        });
        started.wait();
    }
}

TEST(HzThreadPoolTest, running_work_can_use_the_executor_during_destruction)
{
    boost::latch started(1);
    util::hz_thread_pool pool(1);
    pool.submit([&]() {
        started.count_down();
        while (!pool.closed()) {
            std::this_thread::yield();
        }
        // lets the destructor go on, so it must wait for this work
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        boost::asio::post(pool.get_executor(), []() {});
    });
    started.wait();
}

// A regression in the lifetime of the lock shows on macOS only, see above.
TEST(HzThreadPoolTest, queued_work_can_use_the_pool_while_it_is_destroyed)
{
    boost::future<void> result;
    {
        util::hz_thread_pool pool(1);
        // keeps the only thread busy until the pool stops, so the task stays
        // queued
        pool.submit([&pool]() {
            auto deadline =
              std::chrono::steady_clock::now() + std::chrono::seconds(30);
            while (!pool.closed() &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        });
        boost::packaged_task<void()> queued([]() {});
        result = queued.get_future().then(
          pool, [](boost::future<void> f) { f.get(); });
        pool.submit(std::move(queued));
    }

    ASSERT_EQ(boost::future_status::ready,
              result.wait_for(boost::chrono::seconds(120)));
}

TEST(HzThreadPoolTest, frequent_work_that_waits_for_other_work_gets_all_threads)
{
    constexpr int NUM_THREADS = 4;
    util::hz_thread_pool pool(NUM_THREADS);
    // Fewer rounds on a slow machine
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (int round = 0;
         round < 1000 && std::chrono::steady_clock::now() < deadline;
         ++round) {
        // shared: the threads may still use them when the round ends
        auto all_run = std::make_shared<boost::latch>(NUM_THREADS);
        auto done = std::make_shared<boost::latch>(NUM_THREADS);
        for (int i = 0; i < NUM_THREADS; ++i) {
            pool.submit_frequent([all_run, done]() {
                // Not count_down_and_wait(): the test may have opened the latch
                all_run->try_count_down();
                all_run->wait();
                done->count_down();
            });
        }
        const bool all_ran = done->wait_for(boost::chrono::seconds(120)) ==
                             boost::cv_status::no_timeout;
        if (!all_ran) {
            // The destructor of the pool waits for the threads that wait here
            for (int i = 0; i < NUM_THREADS; ++i) {
                all_run->try_count_down();
            }
        }
        ASSERT_TRUE(all_ran);
    }
}

TEST(HzThreadPoolTest, frequent_work_that_blocks_holds_up_no_other_work)
{
    constexpr int WORK_COUNT = 1000;
    boost::latch go(1);
    boost::latch done(WORK_COUNT);
    util::hz_thread_pool pool(4);
    for (int i = 0; i < 3; ++i) {
        pool.submit_frequent([&]() { go.wait(); });
    }

    for (int i = 0; i < WORK_COUNT; ++i) {
        pool.submit_frequent([&]() { done.count_down(); });
    }

    bool finished = done.wait_for(boost::chrono::seconds(120)) ==
                    boost::cv_status::no_timeout;
    go.count_down();
    ASSERT_TRUE(finished);
}

TEST(HzThreadPoolTest,
     one_thread_runs_frequent_work_in_the_order_of_its_arrival)
{
    std::vector<int> order;
    util::hz_thread_pool pool(1);
    for (int i = 0; i < 1000; ++i) {
        pool.submit_frequent([&order, i]() { order.push_back(i); });
    }
    pool.close();

    ASSERT_EQ(1000U, order.size());
    ASSERT_TRUE(std::is_sorted(order.begin(), order.end()));
}

TEST(HzThreadPoolTest, delayed_work_runs_beside_a_stream_of_frequent_work)
{
    std::atomic<bool> ran{ false };
    std::atomic<bool> ran_beside{ false };
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    boost::latch done(1);
    util::hz_thread_pool pool(1);
    // Each run submits the next one, so there is always some
    std::function<void()> next = [&]() {
        if (ran || std::chrono::steady_clock::now() > deadline) {
            ran_beside = ran.load();
            done.count_down();
            return;
        }
        pool.submit_frequent([&next]() { next(); });
    };
    pool.submit_after(std::chrono::milliseconds(1), [&ran]() { ran = true; });
    pool.submit_frequent([&next]() { next(); });

    ASSERT_OPEN_EVENTUALLY(done);
    ASSERT_TRUE(ran_beside);
}

TEST(HzThreadPoolTest, tells_that_all_threads_are_busy_while_work_waits)
{
    boost::latch go(1);
    boost::latch busy(2);
    util::hz_thread_pool pool(2);
    ASSERT_EQ(0U, pool.get_frequent_work_state().waiting);
    for (int i = 0; i < 2; ++i) {
        pool.submit_frequent([&]() {
            busy.count_down();
            go.wait();
        });
    }
    busy.wait();
    for (int i = 0; i < 3; ++i) {
        pool.submit_frequent([]() {});
    }

    auto state = pool.get_frequent_work_state();
    EXPECT_EQ(3U, state.waiting);
    EXPECT_EQ(state.started, pool.get_frequent_work_state().started);

    go.count_down();
    pool.close();
    ASSERT_EQ(0U, pool.get_frequent_work_state().waiting);
    ASSERT_LT(state.started, pool.get_frequent_work_state().started);
}

TEST(HzThreadPoolTest, reports_busy_threads_after_a_while_and_not_too_often)
{
    using std::chrono::seconds;
    util::hz_thread_pool::busy_check check(seconds(5), seconds(60));
    // Any time will do
    const util::hz_thread_pool::busy_check::clock::time_point start;
    auto is_due = [&](std::size_t waiting, uint64_t started, int second) {
        return check.is_due({ waiting, started }, start + seconds(second));
    };

    EXPECT_FALSE(is_due(1, 7, 0));
    EXPECT_FALSE(is_due(1, 7, 4));
    // A thread got to the work, so it starts again
    EXPECT_FALSE(is_due(1, 8, 6));
    EXPECT_FALSE(is_due(2, 8, 10));
    EXPECT_TRUE(is_due(2, 8, 11));
    EXPECT_FALSE(is_due(2, 8, 12));
    EXPECT_FALSE(is_due(2, 8, 70));
    EXPECT_TRUE(is_due(2, 8, 71));
    // Nothing waits any more, and then again
    EXPECT_FALSE(is_due(0, 8, 140));
    EXPECT_FALSE(is_due(1, 8, 141));
    EXPECT_TRUE(is_due(1, 8, 146));
}

TEST(HzThreadPoolTest, submit_frequent_on_a_closed_pool_runs_the_work)
{
    util::hz_thread_pool pool(1);
    pool.close();

    bool ran = false;
    pool.submit_frequent([&ran]() { ran = true; });

    ASSERT_TRUE(ran);
}

// The race is not forced: many rounds make it likely, not certain.
TEST(HzThreadPoolTest, submit_frequent_during_close_loses_no_work)
{
    constexpr int ROUNDS = 500;
    constexpr int WORK_COUNT = 200;
    // Fewer rounds on a slow machine
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (int round = 0;
         round < ROUNDS && std::chrono::steady_clock::now() < deadline;
         ++round) {
        util::hz_thread_pool pool(2);
        std::atomic<int> ran{ 0 };
        boost::latch started(1);
        std::thread submitter([&]() {
            started.count_down();
            for (int i = 0; i < WORK_COUNT; ++i) {
                pool.submit_frequent([&ran]() { ++ran; });
            }
        });

        started.wait();
        pool.close();
        submitter.join();

        ASSERT_EQ(WORK_COUNT, ran.load()) << "round " << round;
    }
}

// Work that is dropped with the pool may use the pool once more
TEST(HzThreadPoolTest, dropped_frequent_work_can_use_the_pool)
{
    constexpr int ROUNDS = 1000;
    // Fewer rounds on a slow machine
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (int round = 0;
         round < ROUNDS && std::chrono::steady_clock::now() < deadline;
         ++round) {
        util::hz_thread_pool pool(1);
        auto on_drop = [&pool](int*) { pool.submit_frequent([]() {}); };
        for (int i = 0; i < 100; ++i) {
            std::shared_ptr<int> guard(nullptr, on_drop);
            pool.submit_frequent([guard]() {});
        }
    }
}

// With one ID per batch some callers find the only ID of a batch taken. They
// must get one from a later batch. The race is not forced, but 100 rounds make
// it near certain.
TEST(AutoBatcherTest, lostRaceOnClosedPoolStillCompletes)
{
    constexpr int ROUNDS = 100;
    constexpr int NUM_THREADS = 4;
    constexpr int IDS_IN_THREAD = 10;
    for (int round = 0; round < ROUNDS; ++round) {
        util::hz_thread_pool pool(1);
        pool.close();
        auto supplier = std::make_shared<sequential_batch_supplier>();
        impl::auto_batcher batcher(1,
                                   std::chrono::milliseconds(600000),
                                   unowned(pool),
                                   supply_from(supplier));

        std::atomic<int> incomplete{ 0 };
        std::mutex ids_mutex;
        std::unordered_set<int64_t> ids;
        boost::latch start(NUM_THREADS);
        std::vector<std::thread> threads;
        for (int i = 0; i < NUM_THREADS; ++i) {
            threads.emplace_back([&]() {
                start.count_down_and_wait();
                for (int j = 0; j < IDS_IN_THREAD; ++j) {
                    // Another thread may have fetched the batch
                    auto id = batcher.new_id();
                    if (id.wait_for(boost::chrono::seconds(120)) !=
                        boost::future_status::ready) {
                        ++incomplete;
                        continue;
                    }
                    std::lock_guard<std::mutex> guard(ids_mutex);
                    ids.insert(id.get());
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }

        ASSERT_EQ(0, incomplete.load()) << "round " << round;
        ASSERT_EQ(static_cast<size_t>(NUM_THREADS) * IDS_IN_THREAD, ids.size())
          << "round " << round;
    }
}

TEST(AutoBatcherTest, when_validButUsedAll_then_fetchNew)
{
    util::hz_thread_pool pool(2);
    auto supplier = std::make_shared<sequential_batch_supplier>();
    impl::auto_batcher batcher(3,
                               std::chrono::milliseconds(10000),
                               unowned(pool),
                               supply_from(supplier));

    EXPECT_EQ(0, batcher.new_id().get());
    EXPECT_EQ(1, batcher.new_id().get());
    EXPECT_EQ(2, batcher.new_id().get());
    EXPECT_EQ(3, batcher.new_id().get());
}

TEST(AutoBatcherTest, when_notValid_then_fetchNew)
{
    util::hz_thread_pool pool(2);
    auto supplier = std::make_shared<sequential_batch_supplier>();
    impl::auto_batcher batcher(
      3, std::chrono::milliseconds(100), unowned(pool), supply_from(supplier));

    EXPECT_EQ(0, batcher.new_id().get());
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    EXPECT_EQ(3, batcher.new_id().get());
}

TEST(AutoBatcherTest, validityZeroNeverExpires)
{
    util::hz_thread_pool pool(2);
    auto supplier = std::make_shared<sequential_batch_supplier>();
    impl::auto_batcher batcher(
      3, std::chrono::milliseconds(0), unowned(pool), supply_from(supplier));

    int64_t prev = -1;
    for (int i = 0; i < 50; ++i) {
        int64_t id = batcher.new_id().get();
        ASSERT_NE(INT64_MIN, id);
        ASSERT_GT(id, prev);
        prev = id;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}

TEST(AutoBatcherTest, concurrencySmokeTest)
{
    constexpr int NUM_THREADS = 4;
    constexpr int IDS_IN_THREAD = 100000;
    util::hz_thread_pool pool(NUM_THREADS);
    auto supplier = std::make_shared<sequential_batch_supplier>();
    impl::auto_batcher batcher(3,
                               std::chrono::milliseconds(600000),
                               unowned(pool),
                               supply_from(supplier));

    auto ids = concurrently_generate_ids(
      [&]() { return batcher.new_id().get(); }, NUM_THREADS, IDS_IN_THREAD);

    for (int64_t i = 0; i < static_cast<int64_t>(ids.size()); ++i) {
        ASSERT_TRUE(ids.count(i) > 0) << "Missing ID: " << i;
    }
    // Single-flight: with coalescing the supplier is hit roughly
    // total/batch_size times, never once per generated id (thundering herd).
    ASSERT_LT(supplier->calls(), NUM_THREADS * IDS_IN_THREAD);
    ASSERT_LE(supplier->calls(), NUM_THREADS * IDS_IN_THREAD / 3 + 1000);
}

// Regression test for issue #1491: with more waiting callers than IDs in a
// batch, a caller had to wait for many batches, each of which nested one more
// future, until the completion of the chain overflowed the stack. The callers
// are served in the order of their calls now, and the next batch is fetched
// from an empty stack.
TEST(AutoBatcherTest, starvedWaiterDoesNotOverflowTheStack)
{
    constexpr int NUM_THREADS = 128;
    constexpr int IDS_IN_THREAD = 100;
    util::hz_thread_pool pool(4);
    auto supplier = std::make_shared<sequential_batch_supplier>();
    impl::auto_batcher batcher(3,
                               std::chrono::milliseconds(600000),
                               unowned(pool),
                               [supplier](int32_t s, auto on_batch, auto) {
                                   std::this_thread::sleep_for(
                                     std::chrono::milliseconds(1));
                                   on_batch((*supplier)(s).get());
                               });

    auto ids = concurrently_generate_ids(
      [&]() { return batcher.new_id().get(); }, NUM_THREADS, IDS_IN_THREAD);

    for (int64_t i = 0; i < static_cast<int64_t>(ids.size()); ++i) {
        ASSERT_TRUE(ids.count(i) > 0) << "Missing ID: " << i;
    }
}

/// Keeps the handlers of a fetch, so that a test decides when it completes
struct pending_fetches
{
    std::vector<std::pair<impl::auto_batcher::batch_handler,
                          impl::auto_batcher::exception_handler>>
      handlers;

    impl::auto_batcher::id_batch_supplier supplier()
    {
        return [this](int32_t, auto on_batch, auto on_exception) {
            handlers.emplace_back(on_batch, on_exception);
        };
    }
};

TEST(AutoBatcherTest, waitingCallersAreServedInTheOrderOfTheirCalls)
{
    util::hz_thread_pool pool(1);
    pending_fetches fetches;
    impl::auto_batcher batcher(
      3, std::chrono::milliseconds(0), unowned(pool), fetches.supplier());

    auto first = batcher.new_id();
    auto second = batcher.new_id();
    ASSERT_EQ(1U, fetches.handlers.size());
    ASSERT_FALSE(first.is_ready());

    fetches.handlers[0].first(impl::id_batch(10, 1, 3));

    ASSERT_EQ(10, first.get());
    ASSERT_EQ(11, second.get());
    ASSERT_EQ(12, batcher.new_id().get());
    ASSERT_EQ(1U, fetches.handlers.size());
}

TEST(AutoBatcherTest, aFailedFetchReachesEveryWaitingCaller)
{
    util::hz_thread_pool pool(1);
    pending_fetches fetches;
    impl::auto_batcher batcher(
      3, std::chrono::milliseconds(0), unowned(pool), fetches.supplier());
    auto first = batcher.new_id();
    auto second = batcher.new_id();

    fetches.handlers[0].second(
      boost::copy_exception(std::runtime_error("failed")));

    ASSERT_THROW(first.get(), std::runtime_error);
    ASSERT_THROW(second.get(), std::runtime_error);

    auto third = batcher.new_id();
    ASSERT_EQ(2U, fetches.handlers.size());
    fetches.handlers[1].first(impl::id_batch(20, 1, 3));
    ASSERT_EQ(20, third.get());
}

/// What a batcher is a part of, as the proxy of a flake id generator
struct batcher_owner : public std::enable_shared_from_this<batcher_owner>
{
    batcher_owner(util::hz_thread_pool& pool,
                  impl::auto_batcher::id_batch_supplier supplier)
      : batcher(1,
                std::chrono::milliseconds(0),
                unowned(pool),
                std::move(supplier),
                [this]() { return shared_from_this(); })
    {
    }

    impl::auto_batcher batcher;
};

TEST(AutoBatcherTest, theOwnerStaysUntilEveryWaitingCallerIsServed)
{
    util::hz_thread_pool pool(1);
    std::vector<impl::auto_batcher::batch_handler> handlers(2);
    boost::latch first_fetch(1);
    boost::latch second_fetch(1);
    std::atomic<int> fetch{ 0 };
    auto owner =
      std::make_shared<batcher_owner>(pool, [&](int32_t, auto on_batch, auto) {
          int i = fetch++;
          handlers[i] = on_batch;
          (i == 0 ? first_fetch : second_fetch).count_down();
      });
    auto first = owner->batcher.new_id();
    auto second = owner->batcher.new_id();
    std::weak_ptr<batcher_owner> dropped = owner;
    owner.reset();
    ASSERT_FALSE(dropped.expired());

    // One id for two callers: the next fetch starts on the pool
    first_fetch.wait();
    handlers[0](impl::id_batch(10, 1, 1));
    ASSERT_EQ(10, first.get());
    second_fetch.wait();
    ASSERT_FALSE(dropped.expired());

    handlers[1](impl::id_batch(20, 1, 1));
    ASSERT_EQ(20, second.get());
    ASSERT_TRUE_EVENTUALLY(dropped.expired());
}

TEST(AutoBatcherTest, theOwnerIsFreedAfterAFailedFetch)
{
    util::hz_thread_pool pool(1);
    pending_fetches fetches;
    auto owner = std::make_shared<batcher_owner>(pool, fetches.supplier());
    auto id = owner->batcher.new_id();
    std::weak_ptr<batcher_owner> dropped = owner;
    owner.reset();
    ASSERT_FALSE(dropped.expired());

    fetches.handlers[0].second(
      boost::copy_exception(std::runtime_error("failed")));

    ASSERT_THROW(id.get(), std::runtime_error);
    ASSERT_TRUE(dropped.expired());
}

TEST(AutoBatcherTest, aContinuationDoesNotRunOnTheThreadWhichDeliversTheBatch)
{
    util::hz_thread_pool pool(1);
    pending_fetches fetches;
    impl::auto_batcher batcher(
      3, std::chrono::milliseconds(0), unowned(pool), fetches.supplier());
    auto runs_on =
      batcher.new_id().then(boost::launch::sync, [](boost::future<int64_t> f) {
          f.get();
          return std::this_thread::get_id();
      });

    fetches.handlers[0].first(impl::id_batch(10, 1, 3));

    // This thread would run the continuation itself in the get
    runs_on.wait();
    ASSERT_NE(std::this_thread::get_id(), runs_on.get());
}

// The response of a batch request needs a thread of the user executor.
TEST(AutoBatcherTest, fetch_should_leave_the_only_user_thread_to_the_response)
{
    util::hz_thread_pool pool(1);
    boost::promise<impl::id_batch> response;
    impl::auto_batcher batcher(3,
                               std::chrono::milliseconds(600000),
                               unowned(pool),
                               supply_from_futures([&response](int32_t) {
                                   return response.get_future();
                               }));

    auto id = batcher.new_id();
    std::atomic<bool> responded{ false };
    auto respond = [&response, &responded]() {
        if (!responded.exchange(true)) {
            response.set_value(impl::id_batch(5, 1, 3));
        }
    };
    pool.submit(respond);
    auto status = id.wait_for(boost::chrono::seconds(60));
    // Releases the thread if it waits for the response
    respond();
    pool.close();

    ASSERT_EQ(boost::future_status::ready, status);
    ASSERT_EQ(5, id.get());
}

TEST(AutoBatcherTest, waiting_callers_should_share_a_fetch_and_its_failure)
{
    util::hz_thread_pool pool(1);
    std::atomic<int> calls{ 0 };
    boost::promise<impl::id_batch> failure;
    impl::auto_batcher batcher(3,
                               std::chrono::milliseconds(600000),
                               unowned(pool),
                               supply_from_futures([&](int32_t size) {
                                   return ++calls == 1
                                            ? failure.get_future()
                                            : boost::make_ready_future(
                                                impl::id_batch(5, 1, size));
                               }));

    auto first = batcher.new_id();
    auto second = batcher.new_id();
    failure.set_exception(std::runtime_error("expected"));

    ASSERT_EQ(boost::future_status::ready,
              first.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(boost::future_status::ready,
              second.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(first.get(), std::runtime_error);
    ASSERT_THROW(second.get(), std::runtime_error);
    ASSERT_EQ(1, calls);

    auto third = batcher.new_id();
    ASSERT_EQ(boost::future_status::ready,
              third.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(5, third.get());
    ASSERT_EQ(2, calls);
}

TEST(AutoBatcherTest, new_id_should_fail_after_the_executor_was_closed)
{
    util::hz_thread_pool pool(1);
    boost::promise<impl::id_batch> batch;
    impl::auto_batcher batcher(
      3,
      std::chrono::milliseconds(600000),
      unowned(pool),
      supply_from_futures([&batch](int32_t) { return batch.get_future(); }));
    // With a continuation the thread on which the fetch fails may not complete
    // the id: the batcher gives that to the executor, which is closed by then
    auto failed =
      batcher.new_id().then(boost::launch::sync, [](boost::future<int64_t> id) {
          try {
              id.get();
          } catch (std::runtime_error&) {
              return true;
          }
          return false;
      });
    pool.close();
    batch.set_exception(std::runtime_error("expected"));

    ASSERT_EQ(boost::future_status::ready,
              failed.wait_for(boost::chrono::seconds(60)));
    ASSERT_TRUE(failed.get());
}

TEST(AutoBatcherTest,
     a_caller_that_waits_gets_a_broken_promise_if_the_batcher_goes)
{
    util::hz_thread_pool pool(1);
    std::unique_ptr<impl::auto_batcher> batcher(
      new impl::auto_batcher(3,
                             std::chrono::milliseconds(600000),
                             unowned(pool),
                             [](int32_t, auto, auto) {
                                 // The batch never comes
                             }));
    auto id = batcher->new_id();

    batcher.reset();

    ASSERT_EQ(boost::future_status::ready,
              id.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(id.get(), boost::broken_promise);
}

TEST(AutoBatcherTest, supplier_that_throws_should_fail_the_id)
{
    util::hz_thread_pool pool(1);
    int calls = 0;
    impl::auto_batcher batcher(
      3,
      std::chrono::milliseconds(600000),
      unowned(pool),
      supply_from_futures(
        [&calls](int32_t size) -> boost::future<impl::id_batch> {
            if (++calls == 1) {
                throw std::runtime_error("expected");
            }
            return boost::make_ready_future(impl::id_batch(5, 1, size));
        }));
    boost::future<int64_t> failed;
    ASSERT_NO_THROW(failed = batcher.new_id());
    ASSERT_THROW(failed.get(), std::runtime_error);
    ASSERT_EQ(5, batcher.new_id().get());
}

TEST(AutoBatcherTest, batch_without_ids_should_be_fetched_again)
{
    util::hz_thread_pool pool(1);
    std::atomic<int> calls{ 0 };
    impl::auto_batcher batcher(
      3,
      std::chrono::milliseconds(600000),
      unowned(pool),
      supply_from_futures([&calls](int32_t size) {
          return boost::make_ready_future(
            impl::id_batch(5, 1, ++calls < 3 ? 0 : size));
      }));
    auto id = batcher.new_id();
    ASSERT_EQ(boost::future_status::ready,
              id.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ(5, id.get());
    ASSERT_EQ(3, calls);
}

TEST(FlakeIdBatchTest, getters)
{
    impl::id_batch b(5, 7, 9);
    EXPECT_EQ(5, b.get_base());
    EXPECT_EQ(7, b.get_increment());
    EXPECT_EQ(9, b.get_batch_size());
}

TEST(FlakeIdBatchTest, testIterator)
{
    impl::id_batch b(1, 10, 2);
    std::vector<int64_t> values;
    for (auto it = b.iterator(); it != impl::id_batch::end(); ++it) {
        values.push_back(*it);
    }
    EXPECT_EQ((std::vector<int64_t>{ 1, 11 }), values);
}

TEST(FlakeIdBatchTest, testIterator_emptyIdBatch)
{
    impl::id_batch b(1, 10, 0);
    EXPECT_TRUE(b.iterator() == impl::id_batch::end());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientTxnMapTest : public ClientTest
{
public:
    ClientTxnMapTest();

    ~ClientTxnMapTest() override;

protected:
    HazelcastServer instance_;
    client_config client_config_;
    hazelcast_client client_;
};

ClientTxnMapTest::ClientTxnMapTest()
  : instance_(default_server_factory())
  , client_(get_new_client())
{
}

ClientTxnMapTest::~ClientTxnMapTest()
{
    client_.shutdown().get();
}

TEST_F(ClientTxnMapTest, testPutGet)
{
    std::string name = "testPutGet";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_FALSE(
      (map->put<std::string, std::string>("key1", "value1").get().has_value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    auto val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    context.commit_transaction().get();

    ASSERT_EQ("value1",
              (client_.get_map(name)
                 .get()
                 ->get<std::string, std::string>("key1")
                 .get()
                 .value()));
}

TEST_F(ClientTxnMapTest, testRemove)
{
    std::string name = "testRemove";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_FALSE(
      (map->put<std::string, std::string>("key1", "value1").get().has_value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    auto val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    ASSERT_FALSE(
      (map->remove<std::string, std::string>("key2").get().has_value()));
    val = map->remove<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("value1", val.value());

    context.commit_transaction().get();

    auto regularMap = client_.get_map(name).get();
    ASSERT_TRUE(regularMap->is_empty().get());
}

TEST_F(ClientTxnMapTest, testRemoveIfSame)
{
    std::string name = "testRemoveIfSame";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_FALSE(
      (map->put<std::string, std::string>("key1", "value1").get().has_value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    auto val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    ASSERT_FALSE(
      (map->remove<std::string, std::string>("key2").get().has_value()));
    ;
    ASSERT_TRUE(map->remove("key1", "value1").get());

    context.commit_transaction().get();

    auto regularMap = client_.get_map(name).get();
    ASSERT_TRUE(regularMap->is_empty().get());
}

TEST_F(ClientTxnMapTest, testDeleteEntry)
{
    std::string name = "testDeleteEntry";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_NO_THROW(map->delete_entry("key1").get());

    ASSERT_FALSE(
      (map->put<std::string, std::string>("key1", "value1").get().has_value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    auto val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    ASSERT_NO_THROW(map->delete_entry("key1").get());
    val = map->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    context.commit_transaction().get();

    auto regularMap = client_.get_map(name).get();
    ASSERT_TRUE(regularMap->is_empty().get());
}

TEST_F(ClientTxnMapTest, testReplace)
{
    std::string name = "testReplace";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_FALSE(
      (map->put<std::string, std::string>("key1", "value1").get().has_value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    auto val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    ASSERT_EQ("value1",
              (map->replace<std::string, std::string>("key1", "myNewValue")
                 .get()
                 .value()));

    context.commit_transaction().get();

    ASSERT_EQ("myNewValue",
              (client_.get_map(name)
                 .get()
                 ->get<std::string, std::string>("key1")
                 .get()
                 .value()));
}

TEST_F(ClientTxnMapTest, testSet)
{
    std::string name = "testSet";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_NO_THROW(map->set("key1", "value1").get());

    auto val = map->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("value1", val.value());

    val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    ASSERT_NO_THROW(map->set("key1", "myNewValue").get());

    val = map->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("myNewValue", val.value());

    context.commit_transaction().get();

    val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("myNewValue", val.value());
}

TEST_F(ClientTxnMapTest, testContains)
{
    std::string name = "testContains";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_FALSE(map->contains_key("key1").get());

    ASSERT_NO_THROW(map->set("key1", "value1").get());

    auto val = map->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("value1", val.value());

    ASSERT_TRUE(map->contains_key("key1").get());

    context.commit_transaction().get();

    auto regularMap = client_.get_map(name).get();
    ASSERT_TRUE(regularMap->contains_key("key1").get());
}

TEST_F(ClientTxnMapTest, testReplaceIfSame)
{
    std::string name = "testReplaceIfSame";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_FALSE(
      (map->put<std::string, std::string>("key1", "value1").get().has_value()));
    ASSERT_EQ("value1",
              (map->get<std::string, std::string>("key1").get().value()));
    auto val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    ASSERT_FALSE(map->replace("key1", "valueNonExistent", "myNewValue").get());
    ASSERT_TRUE(map->replace("key1", "value1", "myNewValue").get());

    context.commit_transaction().get();

    ASSERT_EQ("myNewValue",
              (client_.get_map(name)
                 .get()
                 ->get<std::string, std::string>("key1")
                 .get()
                 .value()));
}

TEST_F(ClientTxnMapTest, testPutIfSame)
{
    std::string name = "testPutIfSame";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    auto val =
      map->put_if_absent<std::string, std::string>("key1", "value1").get();
    ASSERT_FALSE(val.has_value());
    val = map->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("value1", val.value());
    val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_FALSE(val.has_value());

    val = map->put_if_absent<std::string, std::string>("key1", "value1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("value1", val.value());

    context.commit_transaction().get();

    val =
      client_.get_map(name).get()->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ("value1", val.value());
}

//            @Test MTODO
//            public void testGetForUpdate() throws transaction {
//            final auto map = hz.getMap("testTxnGetForUpdate");
//            final CountDownLatch latch1 = new CountDownLatch(1);
//            final CountDownLatch latch2 = new CountDownLatch(1);
//            map->put<std::string, std::string>("var", 0);
//            final AtomicBoolean pass = new AtomicBoolean(true);
//
//
//            Runnable incrementor = new Runnable() {
//                public void run() {
//                    try {
//                        latch1.await(100, TimeUnit.SECONDS);
//                        pass.set(map->try_put("var", 1, 0, TimeUnit.SECONDS)
//                        == false); latch2.count_down();
//                    } catch (Exception e) {
//                    }
//                }
//            }
//            new Thread(incrementor).start();
//            boolean b = hz.executeTransaction(new TransactionalTask<Boolean>()
//            {
//                public Boolean execute(TransactionalTaskContext context)
//                throws transaction {
//                    try {
//                        final TransactionalMap<String, Integer> txMap =
//                        context.getMap("testTxnGetForUpdate");
//                        txMap->getForUpdate("var");
//                        latch1.count_down();
//                        latch2.await(100, TimeUnit.SECONDS);
//                    } catch (Exception e) {
//                    }
//                    return true;
//                }
//            });
//            ASSERT_TRUE(b);
//            ASSERT_TRUE(pass.get());
//            ASSERT_TRUE(map->try_put("var", 1, 0, TimeUnit.SECONDS));
//        }

TEST_F(ClientTxnMapTest, testKeySetValues)
{
    std::string name = "testKeySetValues";
    auto map = client_.get_map(name).get();
    map->put<std::string, std::string>("key1", "value1").get();
    map->put<std::string, std::string>("key2", "value2").get();

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto txMap = context.get_map(name);
    ASSERT_FALSE((txMap->put<std::string, std::string>("key3", "value3")
                    .get()
                    .has_value()));

    ASSERT_EQ(3, (int)txMap->size().get());
    ASSERT_EQ(3, (int)txMap->key_set<std::string>().get().size());
    ASSERT_EQ(3, (int)txMap->values<std::string>().get().size());
    context.commit_transaction().get();

    ASSERT_EQ(3, (int)map->size().get());
    ASSERT_EQ(3, (int)map->key_set<std::string>().get().size());
    ASSERT_EQ(3, (int)map->values<std::string>().get().size());
}

TEST_F(ClientTxnMapTest, testKeySetAndValuesWithPredicates)
{
    std::string name = "testKeysetAndValuesWithPredicates";
    auto map = client_.get_map(name).get();

    employee emp1("abc-123-xvz", 34);
    employee emp2("abc-123-xvz", 20);

    map->put<employee, employee>(emp1, emp1).get();

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto txMap = context.get_map(name);
    ASSERT_FALSE(
      (txMap->put<employee, employee>(emp2, emp2).get().has_value()));

    ASSERT_EQ(2, (int)txMap->size().get());
    ASSERT_EQ(2, (int)txMap->key_set<employee>().get().size());
    query::sql_predicate predicate(client_, "a = 10");
    ASSERT_EQ(0, (int)txMap->key_set<employee>(predicate).get().size());
    ASSERT_EQ(0, (int)txMap->values<employee>(predicate).get().size());
    query::sql_predicate predicate2(client_, "a >= 10");
    ASSERT_EQ(2, (int)txMap->key_set<employee>(predicate2).get().size());
    ASSERT_EQ(2, (int)txMap->values<employee>(predicate2).get().size());

    context.commit_transaction().get();

    ASSERT_EQ(2, (int)map->size().get());
    ASSERT_EQ(2, (int)map->values<employee>().get().size());
}

TEST_F(ClientTxnMapTest, testIsEmpty)
{
    std::string name = "testIsEmpty";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(name);

    ASSERT_TRUE(map->is_empty().get());

    auto oldValue = map->put<std::string, std::string>("key1", "value1").get();
    ASSERT_FALSE(oldValue.has_value()) << "old value should not exist";

    ASSERT_FALSE(map->is_empty().get());

    context.commit_transaction().get();

    auto regularMap = client_.get_map(name).get();
    ASSERT_FALSE(regularMap->is_empty().get());
}

TEST_F(ClientTxnMapTest, testServiceNameAndDestroy)
{
    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto map = context.get_map(get_test_name());

    ASSERT_EQ(map->get_service_name(), "hz:impl:mapService");

    // added for test coverage
    ASSERT_NO_THROW(map->destroy().get());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientTxnSetTest : public ClientTest
{
public:
    ClientTxnSetTest();

    ~ClientTxnSetTest() override;

protected:
    HazelcastServer instance_;
    hazelcast_client client_;
};

ClientTxnSetTest::ClientTxnSetTest()
  : instance_(default_server_factory())
  , client_(get_new_client())
{
}

ClientTxnSetTest::~ClientTxnSetTest()
{
    client_.shutdown().get();
}

TEST_F(ClientTxnSetTest, testAddRemove)
{
    auto s = client_.get_set("testAddRemove").get();
    s->add<std::string>("item1").get();

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto set = context.get_set("testAddRemove");
    ASSERT_TRUE(set->add<std::string>("item2").get());
    ASSERT_EQ(2, set->size().get());
    ASSERT_EQ(1, s->size().get());
    ASSERT_FALSE(set->remove("item3").get());
    ASSERT_TRUE(set->remove("item1").get());

    context.commit_transaction().get();

    ASSERT_EQ(1, s->size().get());
}

TEST_F(ClientTxnSetTest, testServiceNameAndDestroy)
{
    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto set = context.get_set(get_test_name());

    ASSERT_EQ(set->get_service_name(), "hz:impl:setService");
    // added for test coverage
    ASSERT_NO_THROW(set->destroy().get());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientTxnTest : public ClientTest
{
public:
    ClientTxnTest();

    ~ClientTxnTest() override;

protected:
    HazelcastServerFactory& hazelcast_instance_factory_;
    std::unique_ptr<HazelcastServer> server_;
    std::unique_ptr<HazelcastServer> second_;
    std::unique_ptr<hazelcast_client> client_;
    std::unique_ptr<load_balancer> load_balancer_;
};

membership_listener
make_member_removed_listener(boost::latch& l)
{
    return membership_listener().on_left(
      [&l](const membership_event&) { l.count_down(); });
}

ClientTxnTest::ClientTxnTest()
  : hazelcast_instance_factory_(default_server_factory())
{
    server_.reset(new HazelcastServer(hazelcast_instance_factory_));
    client_config clientConfig = get_config();
    // always start the txn on first member
    clientConfig.set_load_balancer(load_balancer().next([](cluster& c) {
        std::vector<member> members = c.get_members();
        size_t len = members.size();
        if (len == 0) {
            return boost::optional<member>();
        }
        for (size_t i = 0; i < len; i++) {
            if (members[i].get_address().get_port() == 5701) {
                return boost::make_optional<member>(std::move(members[i]));
            }
        }
        return boost::make_optional<member>(std::move(members[0]));
    }));
    client_.reset(
      new hazelcast_client{ new_client(std::move(clientConfig)).get() });
    second_.reset(new HazelcastServer(hazelcast_instance_factory_));
}

ClientTxnTest::~ClientTxnTest()
{
    client_->shutdown().get();
    server_->shutdown();
    second_->shutdown();
}

TEST_F(ClientTxnTest, testTxnConnectAfterClientShutdown)
{
    client_->shutdown().get();
    ASSERT_THROW(client_->new_transaction_context(),
                 exception::hazelcast_client_not_active);
}

TEST_F(ClientTxnTest, testTxnCommitAfterClusterShutdown)
{
    transaction_context context = client_->new_transaction_context();
    context.begin_transaction().get();

    server_->shutdown();
    second_->shutdown();

    ASSERT_THROW(context.commit_transaction().get(), exception::transaction);
}

TEST_F(ClientTxnTest, testTxnCommit)
{
    std::string queueName = random_string();
    transaction_context context = client_->new_transaction_context();
    context.begin_transaction().get();
    ASSERT_FALSE(context.get_txn_id().is_nil());
    auto queue = context.get_queue(queueName);
    std::string value = random_string();
    queue->offer(value).get();

    context.commit_transaction().get();

    auto q = client_->get_queue(queueName).get();
    auto retrievedElement = q->poll<std::string>().get();
    ASSERT_TRUE(retrievedElement.has_value());
    ASSERT_EQ(value, retrievedElement.value());
}

// Without the fix it is AddressSanitizer that fails this test.
TEST_F(ClientTxnTest, calls_in_flight_can_outlive_the_context)
{
    auto name = random_string();
    auto map = client_->get_map(name).get();
    map->put<int, std::string>(1, "value").get();
    auto config = get_config();
    // One thread receives all responses and also handles them
    config.set_property(client_properties::IO_THREAD_COUNT, "1");
    config.set_property(client_properties::RESPONSE_THREAD_COUNT, "0");
    // One connection, so that every request goes to the member that knows the
    // transaction
    config.get_network_config().set_smart_routing(false);
    auto client = new_client(std::move(config)).get();
    spi::ClientContext client_context(client);
    // Runs the function on the thread that handles the responses
    auto on_the_response_thread = [&](std::function<void()> run) {
        auto request = protocol::codec::client_ping_encode();
        spi::impl::ClientInvocation::invoke(
          spi::impl::ClientInvocation::create(client_context, request, ""),
          spi::impl::make_handled_result<void>(
            [run](protocol::ClientMessage&) { run(); },
            [](const boost::exception_ptr&) {}));
    };

    // The responses of the calls are handled when the context is gone
    auto after_the_context =
      [&](std::function<void(transaction_context&)> prepare,
          std::function<void(transaction_context&)> call) {
          auto dropped = std::make_shared<boost::latch>(1);
          // Also if a call throws
          std::shared_ptr<void> release(
            nullptr, [dropped](void*) { dropped->try_count_down(); });
          {
              auto context = client.new_transaction_context();
              prepare(context);
              auto held = std::make_shared<boost::latch>(1);
              on_the_response_thread([held, dropped]() {
                  held->count_down();
                  dropped->wait();
              });
              held->wait();
              call(context);
          }
          release.reset();
      };
    auto begin = [](transaction_context& c) { c.begin_transaction().get(); };

    boost::future<void> begun, committed, rolled_back;
    boost::future<boost::optional<std::string>> value;
    boost::future<std::vector<std::string>> values;
    after_the_context(
      [](transaction_context&) {},
      [&](transaction_context& c) { begun = c.begin_transaction(); });
    after_the_context(begin, [&](transaction_context& c) {
        committed = c.commit_transaction();
    });
    after_the_context(begin, [&](transaction_context& c) {
        rolled_back = c.rollback_transaction();
    });
    after_the_context(begin, [&](transaction_context& c) {
        value = c.get_map(name)->get<int, std::string>(1);
        values = c.get_map(name)->values<std::string>();
    });

    ASSERT_NO_THROW(begun.get());
    ASSERT_NO_THROW(committed.get());
    ASSERT_NO_THROW(rolled_back.get());
    ASSERT_EQ("value", value.get().value());
    ASSERT_EQ(std::vector<std::string>{ "value" }, values.get());
    client.shutdown().get();
}

// A copy must not refer to the options of the context it was made from. Without
// the fix it is AddressSanitizer that fails this test.
TEST_F(ClientTxnTest, a_copied_context_can_outlive_the_original)
{
    transaction_options options;
    options.set_timeout(std::chrono::seconds(77));
    std::unique_ptr<transaction_context> copy;
    {
        std::unique_ptr<transaction_context> original(
          new transaction_context(client_->new_transaction_context(options)));
        copy.reset(new transaction_context(*original));
    }

    copy->begin_transaction().get();
    copy->get_map("copied")->put<int, int>(1, 2).get();
    copy->commit_transaction().get();
    ASSERT_EQ(
      2, (client_->get_map("copied").get()->get<int, int>(1).get().value()));
}

TEST_F(ClientTxnTest, testTxnCommitUniSocket)
{
    client_config clientConfig;
    clientConfig.get_network_config().set_smart_routing(false);
    hazelcast_client uniSocketClient(new_client(std::move(clientConfig)).get());

    std::string queueName = random_string();
    transaction_context context = uniSocketClient.new_transaction_context();
    context.begin_transaction().get();
    ASSERT_FALSE(context.get_txn_id().is_nil());
    auto queue = context.get_queue(queueName);
    std::string value = random_string();
    queue->offer(value).get();

    context.commit_transaction().get();

    auto q = uniSocketClient.get_queue(queueName).get();
    auto retrievedElement = q->poll<std::string>().get();
    ASSERT_TRUE(retrievedElement.has_value());
    ASSERT_EQ(value, retrievedElement.value());

    uniSocketClient.shutdown().get();
}

TEST_F(ClientTxnTest, testTxnCommitWithOptions)
{
    std::string queueName = random_string();
    transaction_options transactionOptions;
    transactionOptions.set_transaction_type(
      transaction_options::transaction_type::TWO_PHASE);
    transactionOptions.set_timeout(std::chrono::seconds(60));
    transactionOptions.set_durability(2);
    transaction_context context =
      client_->new_transaction_context(transactionOptions);

    context.begin_transaction().get();
    ASSERT_FALSE(context.get_txn_id().is_nil());
    auto queue = context.get_queue(queueName);
    std::string value = random_string();
    queue->offer(value).get();

    context.commit_transaction().get();

    auto q = client_->get_queue(queueName).get();
    auto retrievedElement = q->poll<std::string>().get();
    ASSERT_TRUE(retrievedElement.has_value());
    ASSERT_EQ(value, retrievedElement.value());
}

TEST_F(ClientTxnTest, testTxnCommitAfterClientShutdown)
{
    std::string queueName = random_string();
    transaction_context context = client_->new_transaction_context();
    context.begin_transaction().get();
    auto queue = context.get_queue(queueName);
    std::string value = random_string();
    queue->offer(value).get();

    client_->shutdown().get();

    ASSERT_THROW(context.commit_transaction().get(), exception::transaction);
}

TEST_F(ClientTxnTest, testTxnRollback)
{
    std::string queueName = random_string();
    transaction_context context = client_->new_transaction_context();
    boost::latch txnRollbackLatch(1);
    boost::latch memberRemovedLatch(1);
    auto listener = make_member_removed_listener(memberRemovedLatch);
    client_->get_cluster().add_membership_listener(std::move(listener));

    try {
        context.begin_transaction().get();
        ASSERT_FALSE(context.get_txn_id().is_nil());
        auto queue = context.get_queue(queueName);
        queue->offer(random_string()).get();

        server_->shutdown();

        context.commit_transaction().get();
        FAIL();
    } catch (exception::transaction&) {
        context.rollback_transaction().get();
        txnRollbackLatch.count_down();
    }

    ASSERT_OPEN_EVENTUALLY(txnRollbackLatch);
    ASSERT_OPEN_EVENTUALLY(memberRemovedLatch);

    auto q = client_->get_queue(queueName).get();
    ASSERT_FALSE(q->poll<std::string>().get().has_value())
      << "Poll result should be null since it is rolled back";
    ASSERT_EQ(0, q->size().get());
}

TEST_F(ClientTxnTest, testTxnRollbackOnServerCrash)
{
    std::string queueName = random_string();
    transaction_context context = client_->new_transaction_context();
    boost::latch txnRollbackLatch(1);
    boost::latch memberRemovedLatch(1);

    context.begin_transaction().get();

    auto queue = context.get_queue(queueName);
    queue->offer("str").get();

    auto listener = make_member_removed_listener(memberRemovedLatch);
    client_->get_cluster().add_membership_listener(std::move(listener));

    server_->shutdown();

    ASSERT_THROW(context.commit_transaction().get(), exception::transaction);

    context.rollback_transaction().get();
    txnRollbackLatch.count_down();

    ASSERT_OPEN_EVENTUALLY(txnRollbackLatch);
    ASSERT_OPEN_EVENTUALLY(memberRemovedLatch);

    auto q = client_->get_queue(queueName).get();
    ASSERT_FALSE(q->poll<std::string>().get().has_value())
      << "queue poll should return null";
    ASSERT_EQ(0, q->size().get());
}

TEST_F(ClientTxnTest, an_operation_fails_when_the_connection_is_lost)
{
    auto connections = [this]() {
        return spi::ClientContext(*client_)
          .get_connection_manager()
          .get_active_connections()
          .size();
    };
    ASSERT_EQ_EVENTUALLY(2U, connections());
    auto context = client_->new_transaction_context();
    context.begin_transaction().get();
    auto queue = context.get_queue(random_string());

    server_->shutdown();
    ASSERT_EQ_EVENTUALLY(1U, connections());

    // Not sent to the other member, which would not know the transaction
    ASSERT_THROW(queue->offer(1).get(), exception::io);
    ASSERT_THROW(queue->destroy().get(), exception::io);
}

TEST_F(ClientTxnTest, testTxnInitAndNextMethod)
{
    client_config clientConfig = get_config();
    boost::latch init_latch(1);

    load_balancer tmp_load_balancer;
    tmp_load_balancer
      .init([&init_latch](cluster& c) { init_latch.count_down(); })
      .next([](cluster& c) {
          std::vector<member> members = c.get_members();
          size_t len = members.size();
          if (len == 0) {
              return boost::optional<member>();
          }
          for (size_t i = 0; i < len; i++) {
              if (members[i].get_address().get_port() == 5701) {
                  return boost::make_optional<member>(std::move(members[i]));
              }
          }
          return boost::make_optional<member>(std::move(members[0]));
      });

    clientConfig.set_load_balancer(std::move(tmp_load_balancer));
    client_->shutdown().get();
    client_.reset(
      new hazelcast_client{ new_client(std::move(clientConfig)).get() });

    ASSERT_OPEN_EVENTUALLY(init_latch);
}

TEST_F(ClientTxnTest, a_function_replaces_the_default_load_balancer)
{
    client_config clientConfig = get_config();
    auto calls = std::make_shared<std::atomic<int>>(0);
    clientConfig.get_load_balancer().next([calls](cluster& c) {
        ++*calls;
        return boost::make_optional(c.get_members().at(0));
    });
    auto client = new_client(std::move(clientConfig)).get();
    auto map = client.get_map(get_test_name()).get();

    auto before = calls->load();
    // A request which any member may answer
    ASSERT_EQ(0, map->size().get());

    ASSERT_LT(before, calls->load());
    client.shutdown().get();
}

TEST_F(ClientTxnTest, testTxnInitAndNextMethodRValue)
{
    client_config clientConfig = get_config();
    boost::latch init_latch(1);

    clientConfig.set_load_balancer(
      load_balancer()
        .init([&init_latch](cluster& c) { init_latch.count_down(); })
        .next([](cluster& c) {
            std::vector<member> members = c.get_members();
            size_t len = members.size();
            if (len == 0) {
                return boost::optional<member>();
            }
            for (size_t i = 0; i < len; i++) {
                if (members[i].get_address().get_port() == 5701) {
                    return boost::make_optional<member>(std::move(members[i]));
                }
            }
            return boost::make_optional<member>(std::move(members[0]));
        }));

    client_->shutdown().get();
    client_.reset(
      new hazelcast_client{ new_client(std::move(clientConfig)).get() });

    ASSERT_OPEN_EVENTUALLY(init_latch);
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
class hazelcast_client;

namespace test {
/**
 * With more than one member, only the one on which a transaction was started
 * knows it.
 */
class ClientTxnOnTwoMembersTest : public ClientTest
{
protected:
    ClientTxnOnTwoMembersTest()
      : first_(default_server_factory())
      , second_(default_server_factory())
      , client_(get_new_client())
    {
    }

    void SetUp() override
    {
        ASSERT_EQ_EVENTUALLY(2U,
                             spi::ClientContext(client_)
                               .get_connection_manager()
                               .get_active_connections()
                               .size());
    }

    ~ClientTxnOnTwoMembersTest() override { client_.shutdown().get(); }

    HazelcastServer first_;
    HazelcastServer second_;
    hazelcast_client client_;
};

TEST_F(ClientTxnOnTwoMembersTest, every_structure_takes_part_in_a_transaction)
{
    const int transactions = 4;
    for (int i = 0; i < transactions; ++i) {
        auto context = client_.new_transaction_context();
        context.begin_transaction().get();

        auto map = context.get_map("txn-map");
        ASSERT_FALSE((map->get<int, int>(i).get().has_value()));
        ASSERT_FALSE((map->put<int, int>(i, i).get().has_value()));
        ASSERT_EQ(i, (map->get<int, int>(i).get().value()));
        ASSERT_EQ(static_cast<size_t>(i + 1), map->key_set<int>().get().size());

        auto multi_map = context.get_multi_map("txn-multi-map");
        ASSERT_TRUE((multi_map->put<int, int>(i, i).get()));
        ASSERT_EQ((std::vector<int>{ i }), (multi_map->get<int, int>(i).get()));

        ASSERT_TRUE(context.get_set("txn-set")->add(i).get());
        ASSERT_TRUE(context.get_list("txn-list")->add(i).get());

        ASSERT_TRUE(context.get_queue("txn-queue")->offer(i).get());
        auto polled_queue = context.get_queue("txn-polled-queue");
        ASSERT_TRUE(polled_queue->offer(i).get());
        ASSERT_EQ(i, polled_queue->poll<int>().get().value());

        context.commit_transaction().get();
    }

    auto map = client_.get_map("txn-map").get();
    auto multi_map = client_.get_multi_map("txn-multi-map").get();
    auto set = client_.get_set("txn-set").get();
    auto list = client_.get_list("txn-list").get();
    auto queue = client_.get_queue("txn-queue").get();
    for (int i = 0; i < transactions; ++i) {
        ASSERT_EQ(i, (map->get<int, int>(i).get().value()));
        ASSERT_EQ((std::vector<int>{ i }), (multi_map->get<int, int>(i).get()));
        ASSERT_TRUE(set->contains(i).get());
        ASSERT_EQ(i, list->get<int>(i).get().value());
        ASSERT_EQ(i, queue->poll<int>().get().value());
    }
    ASSERT_TRUE(queue->is_empty().get());
}

// These two do not decode a response, so they have a way of their own
TEST_F(ClientTxnOnTwoMembersTest, map_set_and_delete_entry_take_part)
{
    auto map = client_.get_map("txn-map").get();
    map->put<int, int>(0, 0).get();
    map->put<int, int>(1, 1).get();

    for (int i = 0; i < 2; ++i) {
        auto context = client_.new_transaction_context();
        context.begin_transaction().get();
        auto txn_map = context.get_map("txn-map");
        txn_map->set<int, int>(i + 10, i).get();
        txn_map->delete_entry<int>(i).get();
        context.commit_transaction().get();

        ASSERT_EQ(i, (map->get<int, int>(i + 10).get().value()));
        ASSERT_FALSE((map->contains_key<int>(i).get()));
    }
}

TEST_F(ClientTxnOnTwoMembersTest, a_rollback_undoes_the_changes)
{
    auto context = client_.new_transaction_context();
    context.begin_transaction().get();
    context.get_map("txn-map")->put<int, int>(1, 1).get();

    context.rollback_transaction().get();

    ASSERT_EQ(0, client_.get_map("txn-map").get()->size().get());
}

class ClientTxnListTest : public ClientTest
{
public:
    ClientTxnListTest();
    ~ClientTxnListTest() override;

protected:
    HazelcastServer instance_;
    client_config client_config_;
    hazelcast_client client_;
};

ClientTxnListTest::ClientTxnListTest()
  : instance_(default_server_factory())
  , client_(get_new_client())
{
}

ClientTxnListTest::~ClientTxnListTest()
{
    client_.shutdown().get();
}

TEST_F(ClientTxnListTest, testAddRemove)
{
    auto l = client_.get_list("testAddRemove").get();
    l->add<std::string>("item1").get();

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto list = context.get_list("testAddRemove");
    ASSERT_TRUE(list->add<std::string>("item2").get());
    ASSERT_EQ(2, list->size().get());
    ASSERT_EQ(1, l->size().get());
    ASSERT_FALSE(list->remove("item3").get());
    ASSERT_TRUE(list->remove("item1").get());

    context.commit_transaction().get();

    ASSERT_EQ(1, l->size().get());
}

TEST_F(ClientTxnListTest, testServiceNameAndDestroy)
{
    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto list = context.get_list(get_test_name());

    ASSERT_EQ(list->get_service_name(), "hz:impl:listService");
    // added for test coverage
    ASSERT_NO_THROW(list->destroy().get());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientTxnMultiMapTest : public ClientTest
{
public:
    ClientTxnMultiMapTest();
    ~ClientTxnMultiMapTest() override;

protected:
    HazelcastServer instance_;
    hazelcast_client client_;
};

ClientTxnMultiMapTest::ClientTxnMultiMapTest()
  : instance_(default_server_factory())
  , client_(get_new_client())
{
}

ClientTxnMultiMapTest::~ClientTxnMultiMapTest()
{
    client_.shutdown().get();
};

TEST_F(ClientTxnMultiMapTest, testRemoveIfExists)
{
    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto multiMap = context.get_multi_map("testRemoveIfExists");
    std::string key("MyKey");
    ASSERT_TRUE(multiMap->put(key, "value").get());
    ASSERT_TRUE(multiMap->put(key, "value1").get());
    ASSERT_TRUE(multiMap->put(key, "value2").get());
    ASSERT_EQ(3,
              (int)(multiMap->get<std::string, std::string>(key).get().size()));

    ASSERT_FALSE(multiMap->remove(key, "NonExistentValue").get());
    ASSERT_TRUE(multiMap->remove(key, "value1").get());

    ASSERT_EQ(2, multiMap->size().get());
    ASSERT_EQ(2, (int)(multiMap->value_count<std::string>(key).get()));

    context.commit_transaction().get();

    auto mm = client_.get_multi_map("testRemoveIfExists").get();
    ASSERT_EQ(2, (int)(mm->get<std::string, std::string>(key).get().size()));
}

TEST_F(ClientTxnMultiMapTest, testPutGetRemove)
{
    auto mm = client_.get_multi_map("testPutGetRemove").get();
    constexpr int n = 10;

    std::array<boost::future<void>, n> futures;
    for (int i = 0; i < n; i++) {
        futures[i] = boost::async([&mm, this, i]() {
            std::string key = std::to_string(i);
            std::string key2 = key + "-2";
            client_.get_multi_map("testPutGetRemove")
              .get()
              ->put(key, "value")
              .get();
            transaction_context context = client_.new_transaction_context();
            context.begin_transaction().get();
            auto multiMap = context.get_multi_map("testPutGetRemove").get();
            ASSERT_FALSE(multiMap->put(key, "value").get());
            ASSERT_TRUE(multiMap->put(key, "value1").get());
            ASSERT_TRUE(multiMap->put(key, "value2").get());
            ASSERT_TRUE(multiMap->put(key2, "value21").get());
            ASSERT_TRUE(multiMap->put(key2, "value22").get());
            ASSERT_EQ(
              3,
              (int)(multiMap->get<std::string, std::string>(key).get().size()));
            ASSERT_EQ(3, (int)(multiMap->value_count<std::string>(key).get()));
            auto removedValues =
              multiMap->remove<std::string, std::string>(key2).get();
            ASSERT_EQ(2U, removedValues.size());
            ASSERT_TRUE(
              (removedValues[0] == "value21" &&
               removedValues[1] == "value22") ||
              (removedValues[1] == "value21" && removedValues[0] == "value22"));
            context.commit_transaction().get();

            ASSERT_EQ(
              3, (int)(mm->get<std::string, std::string>(key).get().size()));
        });
    }

    boost::wait_for_all(futures.begin(), futures.end());
}

TEST_F(ClientTxnMultiMapTest, testServiceNameAndDestroy)
{
    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();

    auto multi_map = context.get_multi_map(get_test_name());

    ASSERT_EQ(multi_map->get_service_name(), "hz:impl:multiMapService");
    // added for test coverage
    ASSERT_NO_THROW(multi_map->destroy().get());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientTxnQueueTest : public ClientTest
{
public:
    ClientTxnQueueTest();
    ~ClientTxnQueueTest() override;

protected:
    HazelcastServer instance_;
    hazelcast_client client_;
};

ClientTxnQueueTest::ClientTxnQueueTest()
  : instance_(default_server_factory())
  , client_(get_new_client())
{
}

ClientTxnQueueTest::~ClientTxnQueueTest()
{
    client_.shutdown().get();
};

TEST_F(ClientTxnQueueTest, testTransactionalOfferPoll1)
{
    std::string name = "defQueue";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto q = context.get_queue(name);
    ASSERT_TRUE(q->offer("ali").get());
    ASSERT_EQ(1, q->size().get());
    ASSERT_EQ("ali", q->poll<std::string>().get().value());
    ASSERT_EQ(0, q->size().get());
    context.commit_transaction().get();
    ASSERT_EQ(0, client_.get_queue(name).get()->size().get());
}

TEST_F(ClientTxnQueueTest, testTransactionalOfferPollByteVector)
{
    std::string name = "defQueue";

    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto q = context.get_queue(name);
    std::vector<byte> value(3);
    ASSERT_TRUE(q->offer(value).get());
    ASSERT_EQ(1, q->size().get());
    ASSERT_EQ(value, q->poll<std::vector<byte>>().get().value());
    ASSERT_EQ(0, q->size().get());
    context.commit_transaction().get();
    ASSERT_EQ(0, client_.get_queue(name).get()->size().get());
}

TEST_F(ClientTxnQueueTest, testTransactionalOfferPoll2)
{
    boost::latch latch1(1);
    std::thread t([this, &latch1]() {
        latch1.wait();
        client_.get_queue("defQueue0").get()->offer("item0").get();
    });
    transaction_context context = client_.new_transaction_context();
    context.begin_transaction().get();
    auto q0 = context.get_queue("defQueue0");
    auto q1 = context.get_queue("defQueue1");
    boost::optional<std::string> s;
    latch1.count_down();
    s = q0->poll<std::string>(std::chrono::seconds(10)).get();
    ASSERT_EQ("item0", s.value());
    ASSERT_TRUE(q1->offer(s.value()).get());

    ASSERT_NO_THROW(context.commit_transaction().get());

    ASSERT_EQ(0, client_.get_queue("defQueue0").get()->size().get());
    ASSERT_EQ(
      "item0",
      client_.get_queue("defQueue1").get()->poll<std::string>().get().value());

    t.join();
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace util {
class DataInputTest : public ::testing::Test
{};

TEST_F(DataInputTest, testReadByte)
{
    std::vector<byte> bytes{ 0x01, 0x12 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ(0x01, dataInput.read<byte>());
    ASSERT_EQ(0x12, dataInput.read<byte>());
}

TEST_F(DataInputTest, testReadBoolean)
{
    std::vector<byte> bytes{ 0x00, 0x10 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_FALSE(dataInput.read<bool>());
    ASSERT_TRUE(dataInput.read<bool>());
}

TEST_F(DataInputTest, testReadChar)
{
    std::vector<byte> bytes{ 'a', 'b' };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ('b', dataInput.read<char>());
}

TEST_F(DataInputTest, testReadCharLittleEndian)
{
    std::vector<byte> bytes{ 'a', 'b' };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::little, bytes);
    ASSERT_EQ('a', dataInput.read<char>());
}

TEST_F(DataInputTest, testReadChar16)
{
    std::vector<byte> bytes{ 0x20, 0xAC };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ(0x20AC, dataInput.read<char16_t>());
}

TEST_F(DataInputTest, testReadChar16_LittleEndian)
{
    std::vector<byte> bytes{ 0xAC, 0x20 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::little, bytes);
    ASSERT_EQ(0x20AC, dataInput.read<char16_t>());
}

TEST_F(DataInputTest, testReadShort)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ(0x1234, dataInput.read<int16_t>());
}

TEST_F(DataInputTest, testReadShortLittleEndian)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::little, bytes);
    ASSERT_EQ(0x3412, dataInput.read<int16_t>());
}

TEST_F(DataInputTest, testReadInteger)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56, 0x78, 0x90 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ(INT32_C(0x12345678), dataInput.read<int32_t>());
}

TEST_F(DataInputTest, testReadIntegerLittleEndian)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56, 0x78, 0x90 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::little, bytes);
    ASSERT_EQ(INT32_C(0x78563412), dataInput.read<int32_t>());
}

TEST_F(DataInputTest, testReadLong)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56, 0x78, 0x90, 0x9A, 0x9B, 0x9C };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ(INT64_C(0x12345678909A9B9C), dataInput.read<int64_t>());
}

TEST_F(DataInputTest, testReadLongLittleEndian)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56, 0x78, 0x90, 0x9A, 0x9B, 0x9C };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::little, bytes);
    ASSERT_EQ(INT64_C(0x9C9B9A9078563412), dataInput.read<int64_t>());
}

TEST_F(DataInputTest, testReadString)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x04, 'b', 'd', 'f', 'h' };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    ASSERT_EQ("bdfh", dataInput.read<std::string>());
}

TEST_F(DataInputTest, testReadByteArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02 };
    std::vector<byte> actualDataBytes{ 0x12, 0x34 };
    bytes.insert(bytes.end(), actualDataBytes.begin(), actualDataBytes.end());
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    auto readBytes = dataInput.read<std::vector<byte>>();
    ASSERT_TRUE(readBytes.has_value());
    ASSERT_EQ(actualDataBytes, *readBytes);
}

TEST_F(DataInputTest, read_byte_array_advances_the_position)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x12, 0x34, 0x56 };
    serialization::pimpl::data_input<std::vector<byte>> input(
      boost::endian::order::big, bytes);
    ASSERT_EQ((std::vector<byte>{ 0x12, 0x34 }),
              input.read<std::vector<byte>>().value());
    ASSERT_EQ(0x56, input.read<byte>());
}

TEST_F(DataInputTest, read_signed_byte_array)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x7F, 0xFF };
    serialization::pimpl::data_input<std::vector<byte>> input(
      boost::endian::order::big, bytes);
    ASSERT_EQ((std::vector<int8_t>{ 127, -1 }),
              input.read<std::vector<int8_t>>().value());
}

TEST_F(DataInputTest, read_byte_array_longer_than_the_buffer_fails)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x03, 0x12, 0x34 };
    serialization::pimpl::data_input<std::vector<byte>> input(
      boost::endian::order::big, bytes);
    ASSERT_THROW(input.read<std::vector<byte>>(), exception::io);
}

TEST(concurrency_detection_test, is_not_detected_before_any_detection)
{
    hazelcast::util::concurrency_detection detection(
      std::chrono::milliseconds(100));
    ASSERT_FALSE(detection.is_detected());
}

TEST(concurrency_detection_test, is_detected_within_the_window)
{
    hazelcast::util::concurrency_detection detection(std::chrono::seconds(60));
    detection.on_detected(hazelcast::util::concurrency_detection::now());
    ASSERT_TRUE(detection.is_detected());
}

TEST(concurrency_detection_test, is_not_detected_after_the_window)
{
    hazelcast::util::concurrency_detection detection(
      std::chrono::nanoseconds(200));
    const auto start = hazelcast::util::concurrency_detection::now();
    detection.on_detected(start);
    ASSERT_TRUE(detection.is_detected(start + 199));
    ASSERT_FALSE(detection.is_detected(start + 200));
}

TEST(concurrency_detection_test, a_new_detection_extends_the_window)
{
    hazelcast::util::concurrency_detection detection(
      std::chrono::nanoseconds(200));
    const auto start = hazelcast::util::concurrency_detection::now();
    detection.on_detected(start);
    // In the first half of the window it does not
    detection.on_detected(start + 90);
    ASSERT_FALSE(detection.is_detected(start + 200));

    detection.on_detected(start + 150);
    ASSERT_TRUE(detection.is_detected(start + 349));
    ASSERT_FALSE(detection.is_detected(start + 350));
}

TEST(concurrency_detection_test, a_window_of_zero_or_less_detects_nothing)
{
    for (int millis : { 0, -1, INT_MIN }) {
        hazelcast::util::concurrency_detection detection{
            std::chrono::milliseconds(millis)
        };
        const auto start = hazelcast::util::concurrency_detection::now();
        detection.on_detected(start);
        ASSERT_FALSE(detection.is_detected(start));
        // The time of a call may be read before the one of the detection
        detection.on_detected(start + 1000);
        ASSERT_FALSE(detection.is_detected(start + 1));
    }
}

TEST(concurrency_detection_test, concurrency_is_always_detected_if_disabled)
{
    const auto year =
      std::chrono::nanoseconds(std::chrono::hours(365 * 24)).count();
    for (int millis : { 100, 0, INT_MIN }) {
        hazelcast::util::concurrency_detection detection(
          std::chrono::milliseconds(millis), false);
        ASSERT_TRUE(detection.is_detected());
        const auto start = hazelcast::util::concurrency_detection::now();
        detection.on_detected(start);
        ASSERT_TRUE(detection.is_detected(start + year));
    }
}

TEST(HashUtilTest, hash_to_index_is_the_absolute_hash_modulo_the_length)
{
    ASSERT_EQ(3, hazelcast::util::HashUtil::hash_to_index(13, 5));
    ASSERT_EQ(3, hazelcast::util::HashUtil::hash_to_index(-13, 5));
    ASSERT_EQ(0, hazelcast::util::HashUtil::hash_to_index(INT_MIN, 5));
}

TEST(HashUtilTest, hash_to_index_rejects_a_length_which_is_not_positive)
{
    ASSERT_THROW(hazelcast::util::HashUtil::hash_to_index(13, 0),
                 exception::illegal_argument);
    ASSERT_THROW(hazelcast::util::HashUtil::hash_to_index(13, -1),
                 exception::illegal_argument);
}

TEST_F(DataInputTest, testReadBooleanArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x00, 0x01 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    auto booleanArray = dataInput.read<std::vector<bool>>();
    ASSERT_TRUE(booleanArray);
    ASSERT_EQ(2U, booleanArray->size());
    ASSERT_FALSE((*booleanArray)[0]);
    ASSERT_TRUE((*booleanArray)[1]);
}

TEST_F(DataInputTest, testReadCharArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x00, 'f', 0x00, 'h' };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    auto charArray = dataInput.read<std::vector<char>>();
    ASSERT_TRUE(charArray);
    ASSERT_EQ(2U, charArray->size());
    ASSERT_EQ('f', (*charArray)[0]);
    ASSERT_EQ('h', (*charArray)[1]);
}

TEST_F(DataInputTest, testReadShortArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x12, 0x34, 0x56, 0x78 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    auto array = dataInput.read<std::vector<int16_t>>();
    ASSERT_TRUE(array);
    ASSERT_EQ(2U, array->size());
    ASSERT_EQ(0x1234, (*array)[0]);
    ASSERT_EQ(0x5678, (*array)[1]);
}

TEST_F(DataInputTest, testReadIntegerArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x12, 0x34,
                             0x56, 0x78, 0x1A, 0xBC, 0xDE, 0xEF };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    auto array = dataInput.read<std::vector<int32_t>>();
    ASSERT_TRUE(array.has_value());
    ASSERT_EQ(2U, array->size());
    ASSERT_EQ(INT32_C(0x12345678), (*array)[0]);
    ASSERT_EQ(INT32_C(0x1ABCDEEF), (*array)[1]);
}

TEST_F(DataInputTest, testReadLongArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x12, 0x34, 0x56,
                             0x78, 0x9A, 0xBC, 0xDE, 0xEF, 0x11, 0xA2,
                             0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8 };
    serialization::pimpl::data_input<std::vector<byte>> dataInput(
      boost::endian::order::big, bytes);
    auto array = dataInput.read<std::vector<int64_t>>();
    ASSERT_TRUE(array.has_value());
    ASSERT_EQ(2U, array->size());
    ASSERT_EQ(INT64_C(0x123456789ABCDEEF), (*array)[0]);
    ASSERT_EQ(INT64_C(0x11A2A3A4A5A6A7A8), (*array)[1]);
}
} // namespace util
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class AddressUtilTest : public ::testing::Test
{};

TEST_F(AddressUtilTest, testParsingHostAndPort)
{
    hazelcast::util::AddressHolder addressHolder =
      hazelcast::util::AddressUtil::get_address_holder(
        "[fe80::62c5:*:fe05:480a%en0]:8080");
    ASSERT_EQ("fe80::62c5:*:fe05:480a", addressHolder.get_address());
    ASSERT_EQ(8080, addressHolder.get_port());
    ASSERT_EQ("en0", addressHolder.get_scope_id());

    addressHolder = hazelcast::util::AddressUtil::get_address_holder(
      "[::ffff:192.0.2.128]:5700");
    ASSERT_EQ("::ffff:192.0.2.128", addressHolder.get_address());
    ASSERT_EQ(5700, addressHolder.get_port());

    addressHolder =
      hazelcast::util::AddressUtil::get_address_holder("192.168.1.1:5700");
    ASSERT_EQ("192.168.1.1", addressHolder.get_address());
    ASSERT_EQ(5700, addressHolder.get_port());

    addressHolder =
      hazelcast::util::AddressUtil::get_address_holder("hazelcast.com:80");
    ASSERT_EQ("hazelcast.com", addressHolder.get_address());
    ASSERT_EQ(80, addressHolder.get_port());
}

TEST_F(AddressUtilTest, testGetByNameIpV4)
{
    std::string addrString("127.0.0.1");
    boost::asio::ip::address address =
      hazelcast::util::AddressUtil::get_by_name(addrString);
    ASSERT_TRUE(address.is_v4());
    ASSERT_FALSE(address.is_v6());
    ASSERT_EQ(addrString, address.to_string());
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
namespace util {
class DataOutputTest : public ::testing::Test
{};

TEST_F(DataOutputTest, testWriteByte)
{
    std::vector<byte> bytes{ 0x01, 0x12 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<byte>((byte)0x01);
    dataOutput.write<byte>(0x12);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteBoolean)
{
    std::vector<byte> bytes{ 0x00, 0x01 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<bool>(false);
    dataOutput.write<bool>(true);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteChar)
{
    std::vector<byte> bytes{ 0, 'b' };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<char>('b');
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteCharLittleEndian)
{
    std::vector<byte> bytes{ 'a', 0 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::little);
    dataOutput.write<char>('a');
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteChar_16)
{
    char16_t value = (char16_t)0x20AC;
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write(value);
    ASSERT_EQ(std::vector<byte>({ 0x20, 0xAC }), dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteChar_16_LittleEndian)
{
    char16_t value = (char16_t)0x20AC;
    serialization::pimpl::data_output dataOutput(boost::endian::order::little);
    dataOutput.write(value);
    ASSERT_EQ(std::vector<byte>({ 0xAC, 0x20 }), dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteInt8)
{
    std::vector<byte> bytes{ 0x34, 0x12 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<int8_t>(0x34);
    dataOutput.write<int8_t>(0x12);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteInt8_LittleEndian)
{
    std::vector<byte> bytes{ 0x1A, 0x5F };
    serialization::pimpl::data_output dataOutput(boost::endian::order::little);
    dataOutput.write<int8_t>(0x1A);
    dataOutput.write<int8_t>(0x5F);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteShort)
{
    std::vector<byte> bytes{ 0x12, 0x34 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<int16_t>(0x1234);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteShortLittleEndian)
{
    std::vector<byte> bytes{ 0x34, 0x12 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::little);
    dataOutput.write<int16_t>(0x1234);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteInteger)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56, 0x78 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<int32_t>(INT32_C(0x12345678));
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteIntegerLittleEndian)
{
    std::vector<byte> bytes{ 0x78, 0x56, 0x34, 0x12 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::little);
    dataOutput.write<int32_t>(INT32_C(0x12345678));
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteLong)
{
    std::vector<byte> bytes{ 0x12, 0x34, 0x56, 0x78, 0x90, 0x9A, 0x9B, 0x9C };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<int64_t>(INT64_C(0x12345678909A9B9C));
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteLongLittleEndian)
{
    std::vector<byte> bytes{ 0x9C, 0x9B, 0x9A, 0x90, 0x78, 0x56, 0x34, 0x12 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::little);
    dataOutput.write<int64_t>(INT64_C(0x12345678909A9B9C));
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteString)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x04, 'b', 'd', 'f', 'h' };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    std::string value("bdfh");
    dataOutput.write<std::string>(&value);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteByteArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02 };
    std::vector<byte> actualDataBytes{ 0x12, 0x34 };
    bytes.insert(bytes.end(), actualDataBytes.begin(), actualDataBytes.end());
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write(&actualDataBytes);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteBooleanArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x00, 0x01 };
    std::vector<bool> actualValues;
    actualValues.push_back(false);
    actualValues.push_back(true);
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<std::vector<bool>>(&actualValues);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteCharArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0, 'f', 0, 'h' };
    std::vector<char> actualChars{ 'f', 'h' };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<std::vector<char>>(actualChars);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteShortArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x12, 0x34, 0x56, 0x78 };
    std::vector<int16_t> actualValues{ 0x1234, 0x5678 };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<std::vector<int16_t>>(&actualValues);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteIntegerArray)
{
    std::vector<byte> bytes{ 0x00, 0x00, 0x00, 0x02, 0x12, 0x34,
                             0x56, 0x78, 0x1A, 0xBC, 0xDE, 0xEF };
    std::vector<int32_t> actualValues{ INT32_C(0x12345678),
                                       INT32_C(0x1ABCDEEF) };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<std::vector<int32_t>>(&actualValues);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}

TEST_F(DataOutputTest, testWriteLongArray)
{
    std::vector<byte> bytes = { 0x00, 0x00, 0x00, 0x02, 0x12, 0x34, 0x56,
                                0x78, 0x9A, 0xBC, 0xDE, 0xEF, 0x01, 0xA2,
                                0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8 };
    std::vector<int64_t> actualValues{ INT64_C(0x123456789ABCDEEF),
                                       INT64_C(0x01A2A3A4A5A6A7A8) };
    serialization::pimpl::data_output dataOutput(boost::endian::order::big);
    dataOutput.write<std::vector<int64_t>>(&actualValues);
    ASSERT_EQ(bytes, dataOutput.to_byte_array());
}
} // namespace util
} // namespace test
} // namespace client
} // namespace hazelcast

#ifdef HZ_BUILD_WITH_SSL

namespace hazelcast {
namespace client {
namespace test {
class HttpsClientTest : public ::testing::Test
{};

TEST_F(HttpsClientTest, testConnect)
{
    hazelcast::util::SyncHttpsClient httpsClient(
      "localhost", "non_existentURL/no_page", std::chrono::seconds(5));
    ASSERT_THROW(httpsClient.connect_and_get_response(), client::exception::io);
}

TEST_F(HttpsClientTest, testConnectToGithub)
{
    hazelcast::util::SyncHttpsClient httpsClient(
      "ec2.us-east-1.amazonaws.com",
      "/?Action=DescribeInstances&Version=2014-06-15&X-Amz-Algorithm=AWS4-HMAC-"
      "SHA256&X-Amz-Credential=AKIAIU5IAVNR6X75ARYQ%2F20170413%2Fus-east-1%"
      "2Fec2%2Faws4_request&X-Amz-Date=20170413T083821Z&X-Amz-Expires=30&X-Amz-"
      "Signature=dff261333170c81ecb21f3a0d5820147233197a32c&X-Amz-"
      "SignedHeaders=host",
      std::chrono::seconds(5));
    try {
        httpsClient.connect_and_get_response();
    } catch (exception::iexception& e) {
        const std::string& msg = e.get_message();
        ASSERT_NE(std::string::npos, msg.find("status: 401"));
    }
    ASSERT_THROW(httpsClient.connect_and_get_response(), exception::io);
}
} // namespace test
} // namespace client
} // namespace hazelcast

#endif // HZ_BUILD_WITH_SSL

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(pop)
#endif