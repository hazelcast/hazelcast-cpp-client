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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <numeric>
#include <ostream>
#include <regex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/thread/barrier.hpp>
#include <boost/asio.hpp>
#include <boost/smart_ptr/make_shared.hpp>

#include <gtest/gtest.h>

#ifdef HZ_BUILD_WITH_SSL
#include <openssl/crypto.h>
#endif

#include <hazelcast/client/client_config.h>
#include <hazelcast/client/connection/write_group.h>
#include <hazelcast/client/client_properties.h>
#include <hazelcast/client/connection/ClientConnectionManagerImpl.h>
#include <hazelcast/client/entry_event.h>
#include <hazelcast/client/entry_listener.h>
#include <hazelcast/client/exception/protocol_exceptions.h>
#include <hazelcast/client/hazelcast_client.h>
#include <hazelcast/client/hazelcast_json_value.h>
#include <hazelcast/client/imap.h>
#include <hazelcast/client/impl/Partition.h>
#include <hazelcast/client/initial_membership_event.h>
#include <hazelcast/client/internal/nearcache/impl/DefaultNearCache.h>
#include <hazelcast/client/internal/nearcache/impl/store/NearCacheDataRecordStore.h>
#include <hazelcast/client/internal/nearcache/impl/store/NearCacheObjectRecordStore.h>
#include <hazelcast/client/internal/socket/SSLSocket.h>
#include <hazelcast/client/internal/socket/TcpSocket.h>
#include <hazelcast/client/multi_map.h>
#include <hazelcast/client/pipelining.h>
#include <hazelcast/client/proxy/PNCounterImpl.h>
#include <hazelcast/client/proxy/SerializingProxy.h>
#include <hazelcast/client/query/predicates.h>
#include <hazelcast/client/protocol/ClientMessage.h>
#include <hazelcast/client/protocol/codec/codecs.h>
#include <hazelcast/client/serialization/serialization.h>
#include <hazelcast/client/spi/ClientContext.h>
#include <hazelcast/client/spi/impl/ClientInvocation.h>
#include <hazelcast/client/spi/impl/invocation_result.h>
#include <hazelcast/client/spi/impl/ClientInvocationServiceImpl.h>
#include <hazelcast/client/spi/impl/ClientPartitionServiceImpl.h>
#include <hazelcast/client/spi/impl/sequence/CallIdSequenceWithBackpressure.h>
#include <hazelcast/client/spi/impl/sequence/CallIdSequenceWithoutBackpressure.h>
#include <hazelcast/client/spi/impl/sequence/FailFastCallIdSequence.h>
#include "hazelcast/util/SampleableConcurrentHashMap.h"
#include "hazelcast/util/read_section.h"
#include "hazelcast/util/sharded_map.h"
#include "hazelcast/util/striped_counter.h"
#include "hazelcast/util/thread_blocks.h"
#include <hazelcast/util/AddressHelper.h>
#include <hazelcast/util/MurmurHash3.h>
#include <hazelcast/util/Util.h>
#include <hazelcast/util/lifetime_guard.h>

#include "ClientTest.h"
#include "HazelcastServer.h"
#include "HazelcastServerFactory.h"
#include "TestHelperFunctions.h"
#include "serialization/Serializables.h"
#include "CountDownLatchWaiter.h"
#include "remote_controller_client.h"

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(push)
#pragma warning(disable : 4996) // for unsafe getenv
#endif

namespace hazelcast {
namespace client {

namespace test {
class CallIdSequenceWithoutBackpressureTest : public ::testing::Test
{
protected:
    spi::impl::sequence::CallIdSequenceWithoutBackpressure sequence_;

    void next(bool is_urgent)
    {
        int64_t oldSequence = sequence_.get_last_call_id();
        int64_t result = next_call_id(sequence_, is_urgent);
        ASSERT_EQ(oldSequence + 1, result);
        ASSERT_EQ(oldSequence + 1, sequence_.get_last_call_id());
    }

    int64_t next_call_id(spi::impl::sequence::CallIdSequence& seq,
                         bool is_urgent)
    {
        return is_urgent ? seq.force_next() : seq.next();
    }
};

TEST_F(CallIdSequenceWithoutBackpressureTest, testInit)
{
    ASSERT_EQ(0, sequence_.get_last_call_id());
    ASSERT_EQ(INT32_MAX, sequence_.get_max_concurrent_invocations());
}

TEST_F(CallIdSequenceWithoutBackpressureTest, testNext)
{
    // regular operation
    next(false);
    next(true);
}

TEST_F(CallIdSequenceWithoutBackpressureTest,
       whenNextRepeated_thenKeepSucceeding)
{
    for (int64_t k = 1; k < 10000; k++) {
        ASSERT_EQ(k, next_call_id(sequence_, false));
    }
}

TEST_F(CallIdSequenceWithoutBackpressureTest, complete)
{
    next_call_id(sequence_, false);
    int64_t oldSequence = sequence_.get_last_call_id();
    sequence_.complete();
    ASSERT_EQ(oldSequence, sequence_.get_last_call_id());
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {

namespace test {
class CallIdSequenceWithBackpressureTest : public ::testing::Test
{
public:
    CallIdSequenceWithBackpressureTest() = default;

protected:
    class ThreeSecondDelayCompleteOperation
    {
    public:
        ThreeSecondDelayCompleteOperation(
          spi::impl::sequence::CallIdSequenceWithBackpressure& sequence,
          boost::latch& next_called_latch)
          : sequence_(sequence)
          , next_called_latch_(next_called_latch)
        {
        }

        virtual const std::string get_name() const
        {
            return "ThreeSecondDelayCompleteOperation";
        }

        virtual void run()
        {
            sequence_.next();
            next_called_latch_.count_down();
            std::this_thread::sleep_for(std::chrono::seconds(3));
            ;
            sequence_.complete();
        }

    private:
        spi::impl::sequence::CallIdSequenceWithBackpressure& sequence_;
        boost::latch& next_called_latch_;
    };

    int64_t next_call_id(spi::impl::sequence::CallIdSequence& seq,
                         bool is_urgent)
    {
        return is_urgent ? seq.force_next() : seq.next();
    }
};

TEST_F(CallIdSequenceWithBackpressureTest, testInit)
{
    spi::impl::sequence::CallIdSequenceWithBackpressure sequence(100, 60000);
    ASSERT_EQ(0, sequence.get_last_call_id());
    ASSERT_EQ(100, sequence.get_max_concurrent_invocations());
}

TEST_F(CallIdSequenceWithBackpressureTest, whenNext_thenSequenceIncrements)
{
    spi::impl::sequence::CallIdSequenceWithBackpressure sequence(100, 60000);
    int64_t oldSequence = sequence.get_last_call_id();
    int64_t result = sequence.next();
    ASSERT_EQ(oldSequence + 1, result);
    ASSERT_EQ(oldSequence + 1, sequence.get_last_call_id());

    oldSequence = sequence.get_last_call_id();
    result = sequence.force_next();
    ASSERT_EQ(oldSequence + 1, result);
    ASSERT_EQ(oldSequence + 1, sequence.get_last_call_id());
}

TEST_F(CallIdSequenceWithBackpressureTest,
       next_whenNoCapacity_thenBlockTillCapacity)
{
    spi::impl::sequence::CallIdSequenceWithBackpressure sequence(1, 60000);
    int64_t oldLastCallId = sequence.get_last_call_id();

    boost::latch nextCalledLatch(1);

    auto f = std::async(std::packaged_task<void()>([&]() {
        ThreeSecondDelayCompleteOperation(sequence, nextCalledLatch).run();
    }));

    ASSERT_OPEN_EVENTUALLY(nextCalledLatch);

    int64_t result = sequence.next();
    ASSERT_EQ(oldLastCallId + 2, result);
    ASSERT_EQ(oldLastCallId + 2, sequence.get_last_call_id());
    f.get();
}

TEST_F(CallIdSequenceWithBackpressureTest,
       next_whenNoCapacity_thenBlockTillTimeout)
{
    spi::impl::sequence::CallIdSequenceWithBackpressure sequence(1, 2000);
    // first invocation consumes the available call ID
    next_call_id(sequence, false);

    int64_t oldLastCallId = sequence.get_last_call_id();
    ASSERT_THROW(sequence.next(), exception::hazelcast_overload);

    ASSERT_EQ(oldLastCallId, sequence.get_last_call_id());
}

TEST_F(CallIdSequenceWithBackpressureTest,
       when_overCapacityButPriorityItem_then_noBackpressure)
{
    spi::impl::sequence::CallIdSequenceWithBackpressure sequence(1, 60000);

    // occupy the single call ID slot
    next_call_id(sequence, true);

    int64_t oldLastCallId = sequence.get_last_call_id();

    int64_t result = next_call_id(sequence, true);
    ASSERT_EQ(oldLastCallId + 1, result);
    ASSERT_EQ(oldLastCallId + 1, sequence.get_last_call_id());
}

TEST_F(CallIdSequenceWithBackpressureTest, whenComplete_thenTailIncrements)
{
    spi::impl::sequence::CallIdSequenceWithBackpressure sequence(1, 60000);

    next_call_id(sequence, false);

    int64_t oldSequence = sequence.get_last_call_id();
    int64_t oldTail = sequence.get_tail();
    sequence.complete();

    ASSERT_EQ(oldSequence, sequence.get_last_call_id());
    ASSERT_EQ(oldTail + 1, sequence.get_tail());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {

namespace {
struct serializing_proxy : public proxy::SerializingProxy
{
    using proxy::SerializingProxy::then_optional;
};

boost::future<boost::optional<std::string>>
to_optional_string(boost::future<int> f)
{
    return serializing_proxy::then_optional(
      std::move(f), [](boost::future<int> f) {
          auto i = f.get();
          return boost::make_optional(i != 0, std::to_string(i));
      });
}
} // namespace

// If the futures are made by then(), this aborts with Boost 1.91 and later in a
// build with assertions.
TEST(OptionalFutureTest, an_empty_optional_is_a_value)
{
    for (int i : { 0, 1 }) {
        auto expected = boost::make_optional(i != 0, std::to_string(i));
        auto ready = to_optional_string(boost::make_ready_future(i));
        ASSERT_EQ(expected, ready.get());

        boost::promise<int> promise;
        auto shared = to_optional_string(promise.get_future()).share();
        ASSERT_FALSE(shared.is_ready());
        promise.set_value(i);
        ASSERT_TRUE(shared.is_ready());
        ASSERT_EQ(expected, shared.get());
    }
}

TEST(OptionalFutureTest, an_exception_is_passed_on)
{
    auto f = to_optional_string(boost::make_exceptional_future<int>(
      exception::illegal_state("OptionalFutureTest", "expected")));
    ASSERT_THROW(f.get(), exception::illegal_state);
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {

namespace test {

TEST(FailFastCallIdSequenceTest, testGettersAndDefaults)
{
    spi::impl::sequence::FailFastCallIdSequence sequence(100);
    ASSERT_EQ(0, sequence.get_last_call_id());
    ASSERT_EQ(100, sequence.get_max_concurrent_invocations());
}

TEST(FailFastCallIdSequenceTest, whenNext_thenSequenceIncrements)
{
    spi::impl::sequence::FailFastCallIdSequence sequence(100);
    int64_t oldSequence = sequence.get_last_call_id();
    int64_t result = sequence.next();
    ASSERT_EQ(oldSequence + 1, result);
    ASSERT_EQ(oldSequence + 1, sequence.get_last_call_id());
}

TEST(FailFastCallIdSequenceTest, next_whenNoCapacity_thenThrowException)
{
    spi::impl::sequence::FailFastCallIdSequence sequence(1);

    // take the only slot available
    sequence.next();

    // this next is going to fail with an exception
    ASSERT_THROW(sequence.next(), exception::hazelcast_overload);
}

TEST(FailFastCallIdSequenceTest,
     when_overCapacityButPriorityItem_then_noException)
{
    spi::impl::sequence::FailFastCallIdSequence sequence(1);

    // take the only slot available
    ASSERT_EQ(1, sequence.next());

    ASSERT_EQ(2, sequence.force_next());
}

TEST(FailFastCallIdSequenceTest, whenComplete_thenTailIncrements)
{
    spi::impl::sequence::FailFastCallIdSequence sequence(100);
    sequence.next();

    int64_t oldSequence = sequence.get_last_call_id();
    int64_t oldTail = sequence.get_tail();
    sequence.complete();

    ASSERT_EQ(oldSequence, sequence.get_last_call_id());
    ASSERT_EQ(oldTail + 1, sequence.get_tail());
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
HazelcastServerFactory::HazelcastServerFactory(
  const std::string& server_xml_config_file_path)
  : logger_(std::make_shared<logger>("HazelcastServerFactory",
                                     "HazelcastServerFactory",
                                     logger::level::info,
                                     logger::default_handler))
{
    std::string xmlConfig = read_from_xml_file(server_xml_config_file_path);

    remote::Cluster cluster;
    remote_controller_client().createClusterKeepClusterName(
      cluster, HAZELCAST_VERSION, xmlConfig);

    this->cluster_id_ = cluster.id;
}

HazelcastServerFactory::~HazelcastServerFactory()
{
    remote_controller_client().shutdownCluster(cluster_id_);
}

remote::Member
HazelcastServerFactory::start_server()
{
    remote::Member member;
    remote_controller_client().startMember(member, cluster_id_);
    return member;
}

bool
HazelcastServerFactory::shutdown_server(const remote::Member& member)
{
    return remote_controller_client().shutdownMember(cluster_id_, member.uuid);
}

bool
HazelcastServerFactory::terminate_server(const remote::Member& member)
{
    return remote_controller_client().terminateMember(cluster_id_, member.uuid);
}

std::string
HazelcastServerFactory::read_from_xml_file(const std::string& xml_file_path)
{
    std::ifstream xmlFile(xml_file_path.c_str());
    if (!xmlFile) {
        std::ostringstream out;
        out << "Failed to read from xml file to at " << xml_file_path;
        BOOST_THROW_EXCEPTION(exception::illegal_state(
          "HazelcastServerFactory::readFromXmlFile", out.str()));
    }

    std::ostringstream buffer;

    buffer << xmlFile.rdbuf();

    xmlFile.close();

    return buffer.str();
}

const std::string&
HazelcastServerFactory::get_cluster_id() const
{
    return cluster_id_;
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class MapGlobalSerializerTest : public ClientTest
{
public:
    class UnknownObject
    {
    public:
        UnknownObject(int value)
          : value_(value)
        {
        }

        int get_value() const { return value_; }

    private:
        int value_;
    };

    class WriteReadIntGlobalSerializer : public serialization::global_serializer
    {
    public:
        void write(const boost::any& object,
                   serialization::object_data_output& out) override
        {
            auto const& obj = boost::any_cast<UnknownObject>(object);
            out.write<int32_t>(obj.get_value());
        }

        boost::any read(serialization::object_data_input& in) override
        {
            return boost::any(UnknownObject(in.read<int32_t>()));
        }
    };

protected:
    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        client_config clientConfig = get_config();
        clientConfig.get_serialization_config().set_global_serializer(
          std::make_shared<WriteReadIntGlobalSerializer>());
        client =
          new hazelcast_client{ new_client(std::move(clientConfig)).get() };
        unknown_object_map = client->get_map("UnknownObject").get();
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
            client = nullptr;
        }

        delete instance;

        unknown_object_map = nullptr;
        instance = nullptr;
    }

    static HazelcastServer* instance;
    static hazelcast_client* client;
    static std::shared_ptr<imap> unknown_object_map;
};

HazelcastServer* MapGlobalSerializerTest::instance = nullptr;
hazelcast_client* MapGlobalSerializerTest::client = nullptr;
std::shared_ptr<imap> MapGlobalSerializerTest::unknown_object_map;

TEST_F(MapGlobalSerializerTest, testPutGetUnserializableObject)
{
    MapGlobalSerializerTest::UnknownObject myObject(8);
    unknown_object_map
      ->put<int, MapGlobalSerializerTest::UnknownObject>(2, myObject)
      .get();

    boost::optional<MapGlobalSerializerTest::UnknownObject> data =
      unknown_object_map->get<int, MapGlobalSerializerTest::UnknownObject>(2)
        .get();
    ASSERT_TRUE(data.has_value());
    ASSERT_EQ(8, data.value().get_value());
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientExpirationListenerTest : public ClientTest
{
protected:
    void TearDown() override
    {
        // clear maps
        int_map->clear().get();
    }

    static void SetUpTestCase()
    {
        instance = new HazelcastServer(default_server_factory());
        instance2 = new HazelcastServer(default_server_factory());
        client = new hazelcast_client{ new_client(get_config()).get() };
        int_map = client->get_map("IntMap").get();
    }

    static void TearDownTestCase()
    {
        if (client) {
            client->shutdown().get();
            delete client;
            client = nullptr;
        }
        delete instance2;
        delete instance;

        int_map = nullptr;
        instance2 = nullptr;
        instance = nullptr;
    }

    static HazelcastServer* instance;
    static HazelcastServer* instance2;
    static hazelcast_client* client;
    static std::shared_ptr<imap> int_map;
};

HazelcastServer* ClientExpirationListenerTest::instance = nullptr;
HazelcastServer* ClientExpirationListenerTest::instance2 = nullptr;
hazelcast_client* ClientExpirationListenerTest::client = nullptr;
std::shared_ptr<imap> ClientExpirationListenerTest::int_map = nullptr;

TEST_F(ClientExpirationListenerTest, notified_afterExpirationOfEntries)
{
    int numberOfPutOperations = 10000;
    boost::latch expirationEventArrivalCount(numberOfPutOperations);

    entry_listener expirationListener;

    expirationListener.on_expired(
      [&expirationEventArrivalCount](entry_event&&) {
          expirationEventArrivalCount.count_down();
      });

    auto registrationId =
      int_map->add_entry_listener(std::move(expirationListener), true).get();

    for (int i = 0; i < numberOfPutOperations; i++) {
        int_map->put<int, int>(i, i, std::chrono::milliseconds(100)).get();
    }

    // wait expiration of entries.
    std::this_thread::sleep_for(std::chrono::seconds(1));

    // trigger immediate fire of expiration events by touching them.
    for (int i = 0; i < numberOfPutOperations; ++i) {
        int_map->get<int, int>(i).get();
    }

    ASSERT_OPEN_EVENTUALLY(expirationEventArrivalCount);
    ASSERT_TRUE(int_map->remove_entry_listener(registrationId).get());
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class ClientListenerFunctionObjectsTest : public ClientTest
{
public:
    static void SetUpTestSuite()
    {
        instance = new HazelcastServer(default_server_factory());
        client_config clientConfig(get_config());
        clientConfig.set_property(client_properties::PROP_HEARTBEAT_TIMEOUT,
                                  "20");
        client =
          new hazelcast_client{ new_client(std::move(clientConfig)).get() };
        map = client->get_map("map").get();
    }

    static void TearDownTestSuite()
    {
        if (client) {
            client->shutdown().get();
            delete client;
            client = nullptr;
        }

        delete instance;

        map.reset();
        instance = nullptr;
    }

    void TearDown() override { map->clear().get(); }

    static HazelcastServer* instance;
    static hazelcast_client* client;
    static std::shared_ptr<imap> map;
};

HazelcastServer* ClientListenerFunctionObjectsTest::instance = nullptr;
hazelcast_client* ClientListenerFunctionObjectsTest::client = nullptr;
std::shared_ptr<imap> ClientListenerFunctionObjectsTest::map = nullptr;

TEST_F(ClientListenerFunctionObjectsTest, lambda)
{
    boost::latch called{ 1 };

    auto id = map
                ->add_entry_listener(
                  entry_listener().on_added([&called](entry_event&& e) {
                      ASSERT_EQ(1, e.get_key().get<int>().get());
                      ASSERT_EQ(2, e.get_value().get<int>().get());
                      called.count_down();
                  }),
                  true)
                .get();

    map->put(1, 2).get();

    ASSERT_OPEN_EVENTUALLY(called);

    map->remove_entry_listener(id).get();
}

TEST_F(ClientListenerFunctionObjectsTest, functor)
{
    struct OnEntryAdded
    {
        boost::latch& latch;

        void operator()(entry_event&& e)
        {
            ASSERT_EQ(1, e.get_key().get<int>().get());
            ASSERT_EQ(2, e.get_value().get<int>().get());
            latch.count_down();
        }
    };

    boost::latch called{ 1 };
    OnEntryAdded handler{ called };

    auto id = map
                ->add_entry_listener(
                  entry_listener().on_added(std::move(handler)), true)
                .get();

    map->put(1, 2).get();

    ASSERT_OPEN_EVENTUALLY(called);

    map->remove_entry_listener(id).get();
}

TEST_F(ClientListenerFunctionObjectsTest, staticFunction)
{
    static boost::latch called{ 1 };

    struct OnEntryAdded
    {
        static void handler(entry_event&& e)
        {
            ASSERT_EQ(1, e.get_key().get<int>().get());
            ASSERT_EQ(2, e.get_value().get<int>().get());
            called.count_down();
        }
    };

    auto id = map
                ->add_entry_listener(
                  entry_listener().on_added(&OnEntryAdded::handler), true)
                .get();

    map->put(1, 2).get();

    ASSERT_OPEN_EVENTUALLY(called);

    map->remove_entry_listener(id).get();
}

TEST_F(ClientListenerFunctionObjectsTest, bind)
{
    boost::latch called{ 1 };

    struct MyListener
    {
        boost::latch& latch;

        void added(entry_event&& e)
        {
            ASSERT_EQ(1, e.get_key().get<int>().get());
            ASSERT_EQ(2, e.get_value().get<int>().get());
            latch.count_down();
        }
    };

    MyListener listener{ called };
    auto handler =
      std::bind(&MyListener::added, &listener, std::placeholders::_1);

    auto id = map
                ->add_entry_listener(
                  entry_listener().on_added(std::move(handler)), true)
                .get();

    map->put(1, 2).get();

    ASSERT_OPEN_EVENTUALLY(called);

    map->remove_entry_listener(id).get();
}
} // namespace test
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {
class PartitionAwareInt : public partition_aware<int>
{
public:
    PartitionAwareInt()
      : partition_key_(0)
      , actual_key_(0)
    {
    }

    PartitionAwareInt(int partition_key, int actual_key)
      : partition_key_(partition_key)
      , actual_key_(actual_key)
    {
    }

    const int* get_partition_key() const override { return &partition_key_; }

    int get_actual_key() const { return actual_key_; }

private:
    int partition_key_;
    int actual_key_;
};

struct client_config_param
{
    std::string name;
    std::function<client_config()> factory;
};

class ClientMapTest
  : public ClientTest
  , public ::testing::WithParamInterface<client_config_param>
{
public:
    static constexpr const char* intMapName = "IntMap";
    static constexpr const char* employeesMapName = "EmployeesMap";
    static constexpr const char* imapName = "clientMapTest";
    static constexpr const char* ONE_SECOND_MAP_NAME = "OneSecondTtlMap";

    static client_config create_map_client_config()
    {
        client_config config;
        config.get_network_config().add_address(
          address(remote_controller_address(), 5701));
        return config;
    }

    static client_config create_near_cached_map_client_config()
    {
        client_config config = create_map_client_config();

        config.add_near_cache_config(config::near_cache_config(intMapName));
        config.add_near_cache_config(
          config::near_cache_config(employeesMapName));
        config.add_near_cache_config(config::near_cache_config(imapName));
        config.add_near_cache_config(
          config::near_cache_config(ONE_SECOND_MAP_NAME));

        return config;
    }

    static client_config create_near_cached_object_map_client_config()
    {
        client_config config = create_map_client_config();

        config.add_near_cache_config(
          config::near_cache_config(intMapName, config::OBJECT));
        config.add_near_cache_config(
          config::near_cache_config(employeesMapName, config::OBJECT));
        config.add_near_cache_config(
          config::near_cache_config(imapName, config::OBJECT));
        config.add_near_cache_config(
          config::near_cache_config(ONE_SECOND_MAP_NAME, config::OBJECT));

        return config;
    }

    ClientMapTest()
      : client_(new_client(GetParam().factory()).get())
      , imap_(client_.get_map(imapName).get())
      , int_map_(client_.get_map(intMapName).get())
      , employees_(client_.get_map(employeesMapName).get())
    {
    }

    ~ClientMapTest() { client_.shutdown().get(); }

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

    class MapGetInterceptor
    {
        friend struct serialization::hz_serializer<MapGetInterceptor>;

    public:
        MapGetInterceptor(const std::string& prefix)
          : prefix_(prefix)
        {
        }

    private:
        std::string prefix_;
    };

    class EntryMultiplier
    {
    public:
        EntryMultiplier(int multiplier)
          : multiplier_(multiplier)
        {
        }

        int get_multiplier() const { return multiplier_; }

    private:
        int multiplier_;
    };

protected:
    void SetUp() override
    {
        spi::ClientContext context(client_);
        ASSERT_EQ_EVENTUALLY(
          2, context.get_connection_manager().get_active_connections().size());
    }

    void TearDown() override
    {
        // clear maps
        employees_->destroy().get();
        int_map_->destroy().get();
        imap_->destroy().get();
        client_.get_map(ONE_SECOND_MAP_NAME).get()->destroy().get();
        client_.get_map("tradeMap").get()->destroy().get();
    }

    std::unordered_map<std::string, std::string> fill_map()
    {
        struct string_generator
        {
            std::string prefix;
            key_int_generator gen;

            std::string operator()() { return prefix + std::to_string(gen()); }
        };

        return populate_map<std::string, std::string>(
          imap_, 10, string_generator{ "value" }, string_generator{ "key" });
    }

    entry_listener make_countdown_listener(boost::latch& add_latch,
                                           boost::latch& remove_latch,
                                           boost::latch& update_latch,
                                           boost::latch& expiry_latch,
                                           boost::latch* evict_latch = nullptr)
    {
        return entry_listener()
          .on_added([&add_latch](entry_event&&) { add_latch.count_down(); })
          .on_removed(
            [&remove_latch](entry_event&&) { remove_latch.count_down(); })
          .on_updated(
            [&update_latch](entry_event&&) { update_latch.count_down(); })
          .on_expired(
            [&expiry_latch](entry_event&&) { expiry_latch.count_down(); })
          .on_evicted([evict_latch](entry_event&&) {
              if (!evict_latch) {
                  return;
              }
              evict_latch->count_down();
          });
    }

    void validate_expiry_invalidations(std::shared_ptr<imap> map,
                                       std::function<void()> f)
    {
        boost::latch dummy(10), expiry(1);
        auto id =
          map
            ->add_entry_listener(
              make_countdown_listener(dummy, dummy, dummy, expiry), false)
            .get();

        auto nearCacheStatsImpl =
          std::static_pointer_cast<monitor::impl::NearCacheStatsImpl>(
            map->get_local_map_stats().get_near_cache_stats());

        int64_t initialInvalidationRequests = 0;
        if (nearCacheStatsImpl) {
            initialInvalidationRequests =
              nearCacheStatsImpl->get_invalidation_requests();
        }

        f();

        // if near cache is disabled
        if (!nearCacheStatsImpl) {
            // trigger eviction
            ASSERT_TRUE_EVENTUALLY(
              (!map->get<std::string, std::string>("key1").get().has_value()));
        }

        ASSERT_OPEN_EVENTUALLY(expiry);
        if (nearCacheStatsImpl) {
            // Two from the client, one from the server for the write and one
            // for the expiry
            ASSERT_EQ_EVENTUALLY(
              initialInvalidationRequests + 4,
              nearCacheStatsImpl->get_invalidation_requests());
        }
        ASSERT_TRUE(map->remove_entry_listener(id).get());
    }

    hazelcast_client client_;
    std::shared_ptr<imap> imap_;
    std::shared_ptr<imap> int_map_;
    std::shared_ptr<imap> employees_;

    static HazelcastServer* instance;
    static HazelcastServer* instance2;
};

HazelcastServer* ClientMapTest::instance = nullptr;
HazelcastServer* ClientMapTest::instance2 = nullptr;

INSTANTIATE_TEST_SUITE_P(
  ClientMapTestWithDifferentConfigs,
  ClientMapTest,
  ::testing::Values(
    client_config_param{ "Default", &ClientMapTest::create_map_client_config },
    client_config_param{ "NearCachedBinary",
                         &ClientMapTest::create_near_cached_map_client_config },
    client_config_param{
      "NearCachedObject",
      &ClientMapTest::create_near_cached_object_map_client_config }),
  [](const ::testing::TestParamInfo<client_config_param>& info) {
      return info.param.name;
  });

TEST_P(ClientMapTest, testIssue537)
{
    boost::latch latch1(2);
    boost::latch nullLatch(1);

    entry_listener listener;

    listener.on_added([&latch1](entry_event&&) { latch1.count_down(); })
      .on_expired([&latch1, &nullLatch](entry_event&& event) {
          auto oldValue = event.get_old_value().get<std::string>();
          if (!oldValue.has_value() || oldValue.value().compare("")) {
              nullLatch.count_down();
          }
          latch1.count_down();
      });

    auto id = imap_->add_entry_listener(std::move(listener), true).get();

    imap_
      ->put<std::string, std::string>("key1", "value1", std::chrono::seconds(2))
      .get();

    ASSERT_OPEN_EVENTUALLY(latch1);
    ASSERT_OPEN_EVENTUALLY(nullLatch);

    ASSERT_TRUE(imap_->remove_entry_listener(id).get());

    imap_->put<std::string, std::string>("key2", "value2").get();
    ASSERT_EQ(1, imap_->size().get());
}

TEST_P(ClientMapTest, testContains)
{
    (void)fill_map();

    ASSERT_FALSE(imap_->contains_key("key10").get());
    ASSERT_TRUE(imap_->contains_key("key1").get());

    ASSERT_FALSE(imap_->contains_value("value10").get());
    ASSERT_TRUE(imap_->contains_value("value1").get());
}

TEST_P(ClientMapTest, testGet)
{
    auto entries = fill_map();
    for (const std::pair<const std::string, std::string>& e : entries) {
        std::string key = e.first;
        std::string value = e.second;

        boost::optional<std::string> temp =
          imap_->get<std::string, std::string>(key).get();

        ASSERT_TRUE(temp.has_value());
        ASSERT_EQ(temp.value(), value);
    }
}

TEST_P(ClientMapTest, testPartitionAwareKey)
{
    int partitionKey = 5;
    int value = 25;
    std::shared_ptr<imap> map = client_.get_map(intMapName).get();
    PartitionAwareInt partitionAwareInt(partitionKey, 7);
    map->put(partitionAwareInt, value).get();
    boost::optional<int> val =
      map->get<PartitionAwareInt, int>(partitionAwareInt).get();
    ASSERT_TRUE(val.has_value());
    ASSERT_EQ(*val, value);
}

TEST_P(ClientMapTest, testRemoveAndDelete)
{
    auto entries = fill_map();
    boost::optional<std::string> temp =
      imap_->remove<std::string, std::string>("key10").get();
    ASSERT_FALSE(temp.has_value());
    imap_->delete_entry("key9").get();
    ASSERT_EQ(imap_->size().get(), 9);
    for (int i = 0; i < 9; i++) {
        std::string key = "key";
        key += std::to_string(i);
        boost::optional<std::string> temp2 =
          imap_->remove<std::string, std::string>(key).get();
        std::string value = "value";
        value += std::to_string(i);
        ASSERT_EQ(*temp2, value);
    }
    ASSERT_EQ(imap_->size().get(), 0);
}

TEST_P(ClientMapTest, testRemoveIfSame)
{
    (void)fill_map();

    ASSERT_FALSE(imap_->remove("key2", "value").get());
    ASSERT_EQ(10, imap_->size().get());

    ASSERT_TRUE((imap_->remove("key2", "value2").get()));
    ASSERT_EQ(9, imap_->size().get());
}

TEST_P(ClientMapTest, testRemoveAll)
{
    (void)fill_map();

    imap_
      ->remove_all(query::equal_predicate(
        client_, query::query_constants::KEY_ATTRIBUTE_NAME, "key5"))
      .get();

    boost::optional<std::string> value =
      imap_->get<std::string, std::string>("key5").get();

    ASSERT_FALSE(value.has_value()) << "key5 should not exist";

    imap_
      ->remove_all(query::like_predicate(
        client_, query::query_constants::THIS_ATTRIBUTE_NAME, "value%"))
      .get();

    ASSERT_TRUE(imap_->is_empty().get());
}

TEST_P(ClientMapTest, testGetAllPutAll)
{
    std::unordered_map<std::string, std::string> mapTemp;

    for (int i = 0; i < 100; i++) {
        mapTemp[std::to_string(i)] = std::to_string(i);
    }
    ASSERT_EQ(imap_->size().get(), 0);
    imap_->put_all(mapTemp).get();
    ASSERT_EQ(imap_->size().get(), 100);

    for (int i = 0; i < 100; i++) {
        std::string expected = std::to_string(i);
        boost::optional<std::string> actual =
          imap_->get<std::string, std::string>(std::to_string(i)).get();
        ASSERT_EQ(expected, *actual);
    }

    std::unordered_set<std::string> tempSet;
    tempSet.insert(std::to_string(1));
    tempSet.insert(std::to_string(3));
    std::unordered_map<std::string, std::string> m2 =
      imap_->get_all<std::string, std::string>(tempSet).get();

    ASSERT_EQ(2U, m2.size());
    ASSERT_EQ(m2[std::to_string(1)], "1");
    ASSERT_EQ(m2[std::to_string(3)], "3");
}

TEST_P(ClientMapTest, testPutAllGetAllWithJson)
{
    std::unordered_map<std::string, hazelcast_json_value> mapTemp;

    for (int i = 0; i < 100; i++) {
        mapTemp.emplace(std::to_string(i),
                        hazelcast_json_value("{\"value\":\"value_" +
                                             std::to_string(i) + "\"}"));
    }
    ASSERT_EQ(imap_->size().get(), 0);
    imap_->put_all(mapTemp).get();
    ASSERT_EQ(imap_->size().get(), 100);

    std::unordered_set<std::string> tempSet;
    tempSet.insert(std::to_string(1));
    tempSet.insert(std::to_string(3));
    std::unordered_map<std::string, hazelcast_json_value> m2 =
      imap_->get_all<std::string, hazelcast_json_value>(tempSet).get();

    ASSERT_EQ(2U, m2.size());
    ASSERT_EQ(m2.at(std::to_string(1)),
              hazelcast_json_value("{\"value\":\"value_1\"}"));
    ASSERT_EQ(m2.at(std::to_string(3)),
              hazelcast_json_value("{\"value\":\"value_3\"}"));
}

TEST_P(ClientMapTest, testTryPutRemove)
{
    ASSERT_TRUE(
      imap_->try_put("key1", "value1", std::chrono::seconds(1)).get());
    ASSERT_TRUE(
      imap_->try_put("key2", "value2", std::chrono::seconds(1)).get());
    imap_->lock("key1").get();
    imap_->lock("key2").get();

    boost::latch latch1(2);

    std::thread t1([this, &latch1]() {
        bool result =
          imap_->try_put("key1", "value3", std::chrono::seconds(1)).get();
        if (!result) {
            latch1.count_down();
        }
    });
    std::thread t2([this, &latch1]() {
        bool result = imap_->try_remove("key2", std::chrono::seconds(1)).get();
        if (!result) {
            latch1.count_down();
        }
    });

    ASSERT_OPEN_EVENTUALLY(latch1);
    t1.join();
    t2.join();

    ASSERT_EQ("value1",
              (imap_->get<std::string, std::string>("key1").get().value()));
    ASSERT_EQ("value2",
              (imap_->get<std::string, std::string>("key2").get().value()));
    imap_->force_unlock("key1").get();
    imap_->force_unlock("key2").get();
}

TEST_P(ClientMapTest, testPutTtl)
{
    validate_expiry_invalidations(imap_, [=]() {
        imap_
          ->put<std::string, std::string>(
            "key1", "value1", std::chrono::seconds(1))
          .get();
    });
}

TEST_P(ClientMapTest, testPutConfigTtl)
{
    std::shared_ptr<imap> map = client_.get_map(ONE_SECOND_MAP_NAME).get();
    validate_expiry_invalidations(map, [=]() {
        map->put<std::string, std::string>("key1", "value1").get();
    });
}

TEST_P(ClientMapTest, testPutIfAbsent)
{
    boost::optional<std::string> o =
      imap_->put_if_absent<std::string, std::string>("key1", "value1").get();
    ASSERT_FALSE(o.has_value());
    ASSERT_EQ("value1",
              (imap_->put_if_absent<std::string, std::string>("key1", "value3")
                 .get()
                 .value()));
}

TEST_P(ClientMapTest, testPutIfAbsentTtl)
{
    ASSERT_FALSE((imap_
                    ->put_if_absent<std::string, std::string>(
                      "key1", "value1", std::chrono::seconds(10))
                    .get()
                    .has_value()));
    ASSERT_EQ("value1",
              (imap_
                 ->put_if_absent<std::string, std::string>(
                   "key1", "value3", std::chrono::seconds(1))
                 .get()
                 .value()));

    ASSERT_FALSE_EVENTUALLY(
      (imap_->get<std::string, std::string>("key1").get().has_value()));

    ASSERT_FALSE((imap_
                    ->put_if_absent<std::string, std::string>(
                      "key1", "value3", std::chrono::seconds(10))
                    .get()
                    .has_value()));

    ASSERT_EQ("value3",
              (imap_
                 ->put_if_absent<std::string, std::string>(
                   "key1", "value4", std::chrono::seconds(1))
                 .get()
                 .value()));
}

TEST_P(ClientMapTest, testSet)
{
    imap_->set("key1", "value1").get();
    ASSERT_EQ("value1",
              (imap_->get<std::string, std::string>("key1").get().value()));

    imap_->set("key1", "value2").get();
    ASSERT_EQ("value2",
              (imap_->get<std::string, std::string>("key1").get().value()));
}

TEST_P(ClientMapTest, testSetTtl)
{
    validate_expiry_invalidations(imap_, [=]() {
        imap_->set("key1", "value1", std::chrono::seconds(1)).get();
    });
}

TEST_P(ClientMapTest, testSetConfigTtl)
{
    std::shared_ptr<imap> map = client_.get_map(ONE_SECOND_MAP_NAME).get();
    validate_expiry_invalidations(map,
                                  [=]() { map->set("key1", "value1").get(); });
}

TEST_P(ClientMapTest, testLock)
{
    imap_->put<std::string, std::string>("key1", "value1").get();
    ASSERT_EQ("value1",
              (imap_->get<std::string, std::string>("key1").get().value()));
    imap_->lock("key1").get();
    boost::latch latch1(1);
    std::thread t([this, &latch1]() {
        imap_->try_put("key1", "value2", std::chrono::milliseconds(1)).get();
        latch1.count_down();
    });
    ASSERT_OPEN_EVENTUALLY(latch1);
    t.join();
    ASSERT_EQ("value1",
              (imap_->get<std::string, std::string>("key1").get().value()));
    imap_->force_unlock("key1").get();
}

TEST_P(ClientMapTest, testLockTtl)
{
    imap_->put<std::string, std::string>("key1", "value1").get();
    ASSERT_EQ("value1",
              (imap_->get<std::string, std::string>("key1").get().value()));
    imap_->lock("key1", std::chrono::seconds(2)).get();
    boost::latch latch1(1);
    std::thread t([this, &latch1]() {
        imap_->try_put("key1", "value2", std::chrono::seconds(5)).get();
        latch1.count_down();
    });
    ASSERT_OPEN_EVENTUALLY(latch1);
    t.join();
    ASSERT_FALSE(imap_->is_locked("key1").get());
    ASSERT_EQ("value2",
              (imap_->get<std::string, std::string>("key1").get().value()));
    imap_->force_unlock("key1").get();
}

TEST_P(ClientMapTest, testLockTtl2)
{
    imap_->lock("key1", std::chrono::seconds(3)).get();
    boost::latch latch1(2);
    std::thread t([this, &latch1]() {
        if (!imap_->try_lock("key1").get()) {
            latch1.count_down();
        }
        if (imap_->try_lock("key1", std::chrono::seconds(5)).get()) {
            latch1.count_down();
        }
    });
    ASSERT_OPEN_EVENTUALLY(latch1);
    t.join();
    imap_->force_unlock("key1").get();
}

TEST_P(ClientMapTest, testTryLock)
{
    ASSERT_TRUE(imap_->try_lock("key1", std::chrono::seconds(2)).get());
    boost::latch latch1(1);

    std::thread t1([this, &latch1]() {
        if (!imap_->try_lock("key1", std::chrono::milliseconds(2)).get()) {
            latch1.count_down();
        }
    });

    ASSERT_OPEN_EVENTUALLY(latch1);
    t1.join();

    ASSERT_TRUE(imap_->is_locked("key1").get());

    boost::latch latch2(1);
    std::thread t2([this, &latch2]() {
        if (imap_->try_lock("key1", std::chrono::seconds(20)).get()) {
            latch2.count_down();
        }
    });

    std::this_thread::sleep_for(std::chrono::seconds(1));
    imap_->unlock("key1").get();
    ASSERT_OPEN_EVENTUALLY(latch2);
    t2.join();
    ASSERT_TRUE(imap_->is_locked("key1").get());
    imap_->force_unlock("key1").get();
}

TEST_P(ClientMapTest, testTryLockTtl)
{
    ASSERT_TRUE(
      imap_->try_lock("key1", std::chrono::seconds(2), std::chrono::seconds(1))
        .get());
    boost::latch latch1(1);
    std::thread t1([this, &latch1]() {
        if (!imap_->try_lock("key1", std::chrono::milliseconds(2)).get()) {
            latch1.count_down();
        }
    });

    ASSERT_OPEN_EVENTUALLY(latch1);
    t1.join();

    ASSERT_TRUE(imap_->is_locked("key1").get());

    boost::latch latch2(1);
    std::thread t2([this, &latch2]() {
        if (imap_->try_lock("key1", std::chrono::seconds(20)).get()) {
            latch2.count_down();
        }
    });

    ASSERT_OPEN_EVENTUALLY(latch2);
    t2.join();
    ASSERT_TRUE(imap_->is_locked("key1").get());
    imap_->force_unlock("key1").get();
}

TEST_P(ClientMapTest, testTryLockTtlTimeout)
{
    ASSERT_TRUE(
      imap_
        ->try_lock("key1", std::chrono::seconds(2), std::chrono::seconds(200))
        .get());
    boost::latch latch1(1);
    std::thread t1([this, &latch1]() {
        if (!imap_->try_lock("key1", std::chrono::milliseconds(2)).get()) {
            latch1.count_down();
        }
    });

    ASSERT_OPEN_EVENTUALLY(latch1);
    t1.join();

    ASSERT_TRUE(imap_->is_locked("key1").get());
    imap_->force_unlock("key1").get();
}

TEST_P(ClientMapTest, testForceUnlock)
{
    imap_->lock("key1").get();
    boost::latch latch(1);
    std::thread unlocking([this, &latch] {
        imap_->force_unlock("key1").get();
        latch.count_down();
    });
    ASSERT_OPEN_EVENTUALLY(latch);
    unlocking.join();
    ASSERT_FALSE(imap_->is_locked("key1").get());
}

TEST_P(ClientMapTest, testJsonValues)
{
    const int numItems = 5;
    for (int i = 0; i < numItems; ++i) {
        imap_
          ->put("key_" + std::to_string(i),
                hazelcast_json_value("{ \"value\"=\"value_" +
                                     std::to_string(i) + "\"}"))
          .get();
    }
    auto values = imap_->values<hazelcast_json_value>().get();
    ASSERT_EQ(numItems, (int)values.size());
}

/**
 * Fails with `hazelcast_serialization {Not comparable { "value"="value_2"}`
 * The hazelcast_json_value should be comparable at Java server side to make it
 * work.
 */
TEST_P(ClientMapTest, DISABLED_testJsonValuesWithpaging_predicate)
{
    const int numItems = 5;
    const int predSize = 3;
    for (int i = 0; i < numItems; ++i) {
        imap_
          ->put<std::string, hazelcast_json_value>(
            "key_" + std::to_string(i),
            hazelcast_json_value("{ \"value\"=\"value_" + std::to_string(i) +
                                 "\"}"))
          .get();
    }
    auto predicate =
      imap_->new_paging_predicate<std::string, hazelcast_json_value>(
        (size_t)predSize);
    auto values =
      imap_->values<std::string, hazelcast_json_value>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
}

TEST_P(ClientMapTest, testValues)
{
    (void)fill_map();
    query::sql_predicate predicate(client_, "this == value1");
    std::vector<std::string> tempVector =
      imap_->values<std::string>(predicate).get();
    ASSERT_EQ(1U, tempVector.size());
    ASSERT_EQ("value1", tempVector[0]);
}

TEST_P(ClientMapTest, testValuesWithPredicate)
{
    const int numItems = 20;
    for (int i = 0; i < numItems; ++i) {
        int_map_->put(i, 2 * i).get();
    }

    auto values = int_map_->values<int>().get();
    ASSERT_EQ(numItems, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(2 * i, values[i]);
    }

    // equal_predicate
    // key == 5
    values = int_map_
               ->values<int>(query::equal_predicate(
                 client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5))
               .get();
    ASSERT_EQ(1, (int)values.size());
    ASSERT_EQ(2 * 5, values[0]);

    // value == 8
    values = int_map_
               ->values<int>(query::equal_predicate(
                 client_, query::query_constants::THIS_ATTRIBUTE_NAME, 8))
               .get();
    ASSERT_EQ(1, (int)values.size());
    ASSERT_EQ(8, values[0]);

    // key == numItems
    values = int_map_
               ->values<int>(query::equal_predicate(
                 client_, query::query_constants::KEY_ATTRIBUTE_NAME, numItems))
               .get();
    ASSERT_EQ(0, (int)values.size());

    // NotEqual Predicate
    // key != 5
    values = int_map_
               ->values<int>(query::not_equal_predicate(
                 client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5))
               .get();
    ASSERT_EQ(numItems - 1, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < numItems - 1; ++i) {
        if (i >= 5) {
            ASSERT_EQ(2 * (i + 1), values[i]);
        } else {
            ASSERT_EQ(2 * i, values[i]);
        }
    }

    // this(value) != 8
    values = int_map_
               ->values<int>(query::not_equal_predicate(
                 client_, query::query_constants::THIS_ATTRIBUTE_NAME, 8))
               .get();
    ASSERT_EQ(numItems - 1, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < numItems - 1; ++i) {
        if (i >= 4) {
            ASSERT_EQ(2 * (i + 1), values[i]);
        } else {
            ASSERT_EQ(2 * i, values[i]);
        }
    }

    // true_predicate
    values = int_map_->values<int>(query::true_predicate(client_)).get();
    ASSERT_EQ(numItems, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(2 * i, values[i]);
    }

    // false_predicate
    values = int_map_->values<int>(query::false_predicate(client_)).get();
    ASSERT_EQ(0, (int)values.size());

    // between_predicate
    // 5 <= key <= 10
    values = int_map_
               ->values<int>(query::between_predicate(
                 client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10))
               .get();
    std::sort(values.begin(), values.end());
    ASSERT_EQ(6, (int)values.size());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ(2 * (i + 5), values[i]);
    }

    // 20 <= key <=30
    values = int_map_
               ->values<int>(query::between_predicate(
                 client_, query::query_constants::KEY_ATTRIBUTE_NAME, 20, 30))
               .get();
    ASSERT_EQ(0, (int)values.size());

    // greater_less_predicate
    // value <= 10
    values =
      int_map_
        ->values<int>(query::greater_less_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, 10, true, true))
        .get();
    ASSERT_EQ(6, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ(2 * i, values[i]);
    }

    // key < 7
    values =
      int_map_
        ->values<int>(query::greater_less_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 7, false, true))
        .get();
    ASSERT_EQ(7, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < 7; ++i) {
        ASSERT_EQ(2 * i, values[i]);
    }

    // value >= 15
    values = int_map_
               ->values<int>(query::greater_less_predicate(
                 client_,
                 query::query_constants::THIS_ATTRIBUTE_NAME,
                 15,
                 true,
                 false))
               .get();
    ASSERT_EQ(12, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < 12; ++i) {
        ASSERT_EQ(2 * (i + 8), values[i]);
    }

    // key > 5
    values =
      int_map_
        ->values<int>(query::greater_less_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, false, false))
        .get();
    ASSERT_EQ(14, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < 14; ++i) {
        ASSERT_EQ(2 * (i + 6), values[i]);
    }

    // in_predicate
    // key in {4, 10, 19}
    values =
      int_map_
        ->values<int>(query::in_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 4, 10, 19))
        .get();
    ASSERT_EQ(3, (int)values.size());
    std::sort(values.begin(), values.end());
    ASSERT_EQ(2 * 4, values[0]);
    ASSERT_EQ(2 * 10, values[1]);
    ASSERT_EQ(2 * 19, values[2]);

    // value in {4, 10, 19}
    values = int_map_
               ->values<int>(query::in_predicate(
                 client_,
                 query::query_constants::THIS_ATTRIBUTE_NAME,
                 std::vector<int>({ 4, 10, 19 })))
               .get();
    ASSERT_EQ(2, (int)values.size());
    std::sort(values.begin(), values.end());
    ASSERT_EQ(4, values[0]);
    ASSERT_EQ(10, values[1]);

    // instance_of_predicate
    // value instanceof Integer
    values = int_map_
               ->values<int>(
                 query::instance_of_predicate(client_, "java.lang.Integer"))
               .get();
    ASSERT_EQ(20, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(2 * i, values[i]);
    }

    values =
      int_map_
        ->values<int>(query::instance_of_predicate(client_, "java.lang.String"))
        .get();
    ASSERT_EQ(0, (int)values.size());

    // not_predicate
    // !(5 <= key <= 10)
    query::not_predicate notPredicate(
      client_,
      query::between_predicate(
        client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10));
    values = int_map_->values<int>(notPredicate).get();
    ASSERT_EQ(14, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < 14; ++i) {
        if (i >= 5) {
            ASSERT_EQ(2 * (i + 6), values[i]);
        } else {
            ASSERT_EQ(2 * i, values[i]);
        }
    }

    // and_predicate
    // 5 <= key <= 10 AND Values in {4, 10, 19} = values {4, 10}
    values =
      int_map_
        ->values<int>(query::and_predicate(
          client_,
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10),
          query::in_predicate(
            client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19)))
        .get();
    ASSERT_EQ(1, (int)values.size());
    std::sort(values.begin(), values.end());
    ASSERT_EQ(10, values[0]);

    // or_predicate
    // 5 <= key <= 10 OR Values in {4, 10, 19} = values {4, 10, 12, 14, 16, 18,
    // 20}
    values =
      int_map_
        ->values<int>(query::or_predicate(
          client_,
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10),
          query::in_predicate(
            client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19)))
        .get();
    ASSERT_EQ(7, (int)values.size());
    std::sort(values.begin(), values.end());
    ASSERT_EQ(4, values[0]);
    ASSERT_EQ(10, values[1]);
    ASSERT_EQ(12, values[2]);
    ASSERT_EQ(14, values[3]);
    ASSERT_EQ(16, values[4]);
    ASSERT_EQ(18, values[5]);
    ASSERT_EQ(20, values[6]);

    for (int i = 0; i < 12; i++) {
        std::string key = "key";
        key += std::to_string(i);
        std::string value = "value";
        value += std::to_string(i);
        imap_->put(key, value).get();
    }
    imap_->put<std::string, std::string>("key_111_test", "myvalue_111_test")
      .get();
    imap_->put<std::string, std::string>("key_22_test", "myvalue_22_test")
      .get();

    // like_predicate
    // value LIKE "value1" : {"value1"}
    std::vector<std::string> strValues =
      imap_
        ->values<std::string>(query::like_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "value1"))
        .get();
    ASSERT_EQ(1, (int)strValues.size());
    ASSERT_EQ("value1", strValues[0]);

    // ilike_predicate
    // value ILIKE "%VALue%1%" : {"myvalue_111_test", "value1", "value10",
    // "value11"}
    strValues =
      imap_
        ->values<std::string>(query::ilike_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "%VALue%1%"))
        .get();
    ASSERT_EQ(4, (int)strValues.size());
    std::sort(strValues.begin(), strValues.end());
    ASSERT_EQ("myvalue_111_test", strValues[0]);
    ASSERT_EQ("value1", strValues[1]);
    ASSERT_EQ("value10", strValues[2]);
    ASSERT_EQ("value11", strValues[3]);

    // value ILIKE "%VAL%2%" : {"myvalue_22_test", "value2"}
    strValues =
      imap_
        ->values<std::string>(query::ilike_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "%VAL%2%"))
        .get();
    ASSERT_EQ(2, (int)strValues.size());
    std::sort(strValues.begin(), strValues.end());
    ASSERT_EQ("myvalue_22_test", strValues[0]);
    ASSERT_EQ("value2", strValues[1]);

    // sql_predicate
    // __key BETWEEN 4 and 7 : {4, 5, 6, 7} -> {8, 10, 12, 14}
    char sql[100];
    hazelcast::util::hz_snprintf(sql,
                                 50,
                                 "%s BETWEEN 4 and 7",
                                 query::query_constants::KEY_ATTRIBUTE_NAME);
    values = int_map_->values<int>(query::sql_predicate(client_, sql)).get();
    ASSERT_EQ(4, (int)values.size());
    std::sort(values.begin(), values.end());
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(2 * (i + 4), values[i]);
    }

    // regex_predicate
    // value matches the regex ".*value.*2.*" : {myvalue_22_test, value2}
    strValues =
      imap_
        ->values<std::string>(query::regex_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, ".*value.*2.*"))
        .get();
    ASSERT_EQ(2, (int)strValues.size());
    std::sort(strValues.begin(), strValues.end());
    ASSERT_EQ("myvalue_22_test", strValues[0]);
    ASSERT_EQ("value2", strValues[1]);
}

TEST_P(ClientMapTest, testValuesWithpaging_predicate)
{
    int predSize = 5;
    const int totalEntries = 25;

    for (int i = 0; i < totalEntries; ++i) {
        int_map_->put(i, i).get();
    }

    auto predicate = int_map_->new_paging_predicate<int, int>((size_t)predSize);

    std::vector<int> values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    predicate.next_page();
    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());

    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(predSize + i, values[i]);
    }

    ASSERT_EQ(1, (int)predicate.get_page());

    predicate.set_page(4);

    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());

    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(predSize * 4 + i, values[i]);
    }

    predicate.next_page();
    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(0, (int)values.size());

    predicate.set_page(0);
    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    predicate.previous_page();
    ASSERT_EQ(0, (int)predicate.get_page());

    predicate.set_page(5);
    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(0, (int)values.size());

    predicate.set_page(3);
    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(3 * predSize + i, values[i]);
    }

    predicate.previous_page();
    values = int_map_->values<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(2 * predSize + i, values[i]);
    }

    // test paging_predicate with inner predicate (value < 10)
    query::greater_less_predicate lessThanTenPredicate(
      client_, query::query_constants::THIS_ATTRIBUTE_NAME, 9, false, true);
    auto predicate2 =
      int_map_->new_paging_predicate<int, int>(5, lessThanTenPredicate);
    values = int_map_->values<int>(predicate2).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    predicate2.next_page();
    // match values 5,6, 7, 8
    values = int_map_->values<int>(predicate2).get();
    ASSERT_EQ(predSize - 1, (int)values.size());
    for (int i = 0; i < predSize - 1; ++i) {
        ASSERT_EQ(predSize + i, values[i]);
    }

    predicate2.next_page();
    values = int_map_->values<int>(predicate2).get();
    ASSERT_EQ(0, (int)values.size());

    // test paging predicate with comparator
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);
    employee empl4("ali", 33);
    employee empl5("veli", 44);
    employee empl6("aylin", 5);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();
    employees_->put(6, empl4).get();
    employees_->put(7, empl5).get();
    employees_->put(8, empl6).get();

    predSize = 2;
    auto predicate3 = int_map_->new_paging_predicate<int, employee>(
      EmployeeEntryComparator(), (size_t)predSize);
    std::vector<employee> result =
      employees_->values<int, employee>(predicate3).get();
    ASSERT_EQ(2, (int)result.size());
    ASSERT_EQ(empl6, result[0]);
    ASSERT_EQ(empl2, result[1]);

    predicate3.next_page();
    result = employees_->values<int, employee>(predicate3).get();
    ASSERT_EQ(2, (int)result.size());
    ASSERT_EQ(empl3, result[0]);
    ASSERT_EQ(empl4, result[1]);

    query::greater_less_predicate keyLessThanSevenPredicate(
      client_, query::query_constants::KEY_ATTRIBUTE_NAME, 7, false, true);

    predSize = 2;
    auto predicate4 = int_map_->new_paging_predicate<int, employee>(
      keyLessThanSevenPredicate, EmployeeEntryComparator(), (size_t)predSize);
    std::vector<employee> result2 =
      employees_->values<int, employee>(predicate4).get();
    ASSERT_EQ(2, (int)result2.size());
    EXPECT_EQ(empl2, result2[0]);
    EXPECT_EQ(empl3, result2[1]);
}

TEST_P(ClientMapTest, testKeySetWithPredicate)
{
    const int numItems = 20;
    for (int i = 0; i < numItems; ++i) {
        int_map_->put(i, 2 * i).get();
    }

    std::vector<int> keys = int_map_->key_set<int>().get();
    ASSERT_EQ(numItems, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(i, keys[i]);
    }

    // equal_predicate
    // key == 5
    keys = int_map_
             ->key_set<int>(query::equal_predicate(
               client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5))
             .get();
    ASSERT_EQ(1, (int)keys.size());
    ASSERT_EQ(5, keys[0]);

    // value == 8
    keys = int_map_
             ->key_set<int>(query::equal_predicate(
               client_, query::query_constants::THIS_ATTRIBUTE_NAME, 8))
             .get();
    ASSERT_EQ(1, (int)keys.size());
    ASSERT_EQ(4, keys[0]);

    // key == numItems
    keys = int_map_
             ->key_set<int>(query::equal_predicate(
               client_, query::query_constants::KEY_ATTRIBUTE_NAME, numItems))
             .get();
    ASSERT_EQ(0, (int)keys.size());

    // NotEqual Predicate
    // key != 5
    keys = int_map_
             ->key_set<int>(query::not_equal_predicate(
               client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5))
             .get();
    ASSERT_EQ(numItems - 1, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < numItems - 1; ++i) {
        if (i >= 5) {
            ASSERT_EQ(i + 1, keys[i]);
        } else {
            ASSERT_EQ(i, keys[i]);
        }
    }

    // value != 8
    keys = int_map_
             ->key_set<int>(query::not_equal_predicate(
               client_, query::query_constants::THIS_ATTRIBUTE_NAME, 8))
             .get();
    ASSERT_EQ(numItems - 1, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < numItems - 1; ++i) {
        if (i >= 4) {
            ASSERT_EQ(i + 1, keys[i]);
        } else {
            ASSERT_EQ(i, keys[i]);
        }
    }

    // true_predicate
    keys = int_map_->key_set<int>(query::true_predicate(client_)).get();
    ASSERT_EQ(numItems, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(i, keys[i]);
    }

    // false_predicate
    keys = int_map_->key_set<int>(query::false_predicate(client_)).get();
    ASSERT_EQ(0, (int)keys.size());

    // between_predicate
    // 5 <= key <= 10
    keys = int_map_
             ->key_set<int>(query::between_predicate(
               client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10))
             .get();
    std::sort(keys.begin(), keys.end());
    ASSERT_EQ(6, (int)keys.size());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ((i + 5), keys[i]);
    }

    // 20 <= key <=30
    keys = int_map_
             ->key_set<int>(query::between_predicate(
               client_, query::query_constants::KEY_ATTRIBUTE_NAME, 20, 30))
             .get();
    ASSERT_EQ(0, (int)keys.size());

    // greater_less_predicate
    // value <= 10
    keys =
      int_map_
        ->key_set<int>(query::greater_less_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, 10, true, true))
        .get();
    ASSERT_EQ(6, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ(i, keys[i]);
    }

    // key < 7
    keys =
      int_map_
        ->key_set<int>(query::greater_less_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 7, false, true))
        .get();
    ASSERT_EQ(7, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < 7; ++i) {
        ASSERT_EQ(i, keys[i]);
    }

    // value >= 15
    keys = int_map_
             ->key_set<int>(query::greater_less_predicate(
               client_,
               query::query_constants::THIS_ATTRIBUTE_NAME,
               15,
               true,
               false))
             .get();
    ASSERT_EQ(12, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < 12; ++i) {
        ASSERT_EQ(i + 8, keys[i]);
    }

    // key > 5
    keys =
      int_map_
        ->key_set<int>(query::greater_less_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, false, false))
        .get();
    ASSERT_EQ(14, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < 14; ++i) {
        ASSERT_EQ(i + 6, keys[i]);
    }

    // in_predicate
    // key in {4, 10, 19}
    keys = int_map_
             ->key_set<int>(query::in_predicate(
               client_, query::query_constants::KEY_ATTRIBUTE_NAME, 4, 10, 19))
             .get();
    ASSERT_EQ(3, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    ASSERT_EQ(4, keys[0]);
    ASSERT_EQ(10, keys[1]);
    ASSERT_EQ(19, keys[2]);

    // value in {4, 10, 19}
    keys = int_map_
             ->key_set<int>(query::in_predicate(
               client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19))
             .get();
    ASSERT_EQ(2, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    ASSERT_EQ(2, keys[0]);
    ASSERT_EQ(5, keys[1]);

    // instance_of_predicate
    // value instanceof Integer
    keys = int_map_
             ->key_set<int>(
               query::instance_of_predicate(client_, "java.lang.Integer"))
             .get();
    ASSERT_EQ(20, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(i, keys[i]);
    }

    keys = int_map_
             ->key_set<int>(
               query::instance_of_predicate(client_, "java.lang.String"))
             .get();
    ASSERT_EQ(0, (int)keys.size());

    // not_predicate
    // !(5 <= key <= 10)
    query::not_predicate notPredicate(
      client_,
      query::between_predicate(
        client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10));
    keys = int_map_->key_set<int>(notPredicate).get();
    ASSERT_EQ(14, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < 14; ++i) {
        if (i >= 5) {
            ASSERT_EQ(i + 6, keys[i]);
        } else {
            ASSERT_EQ(i, keys[i]);
        }
    }

    // and_predicate
    // 5 <= key <= 10 AND Values in {4, 10, 19} = keys {4, 10}
    keys =
      int_map_
        ->key_set<int>(query::and_predicate(
          client_,
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10),
          query::in_predicate(
            client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19)))
        .get();
    ASSERT_EQ(1, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    ASSERT_EQ(5, keys[0]);

    // or_predicate
    // 5 <= key <= 10 OR Values in {4, 10, 19} = keys {2, 5, 6, 7, 8, 9, 10}
    keys =
      int_map_
        ->key_set<int>(query::or_predicate(
          client_,
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10),
          query::in_predicate(
            client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19)))
        .get();
    ASSERT_EQ(7, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    ASSERT_EQ(2, keys[0]);
    ASSERT_EQ(5, keys[1]);
    ASSERT_EQ(6, keys[2]);
    ASSERT_EQ(7, keys[3]);
    ASSERT_EQ(8, keys[4]);
    ASSERT_EQ(9, keys[5]);
    ASSERT_EQ(10, keys[6]);

    for (int i = 0; i < 12; i++) {
        std::string key = "key";
        key += std::to_string(i);
        std::string value = "value";
        value += std::to_string(i);
        imap_->put<std::string, std::string>(key, value).get();
    }
    imap_->put<std::string, std::string>("key_111_test", "myvalue_111_test")
      .get();
    imap_->put<std::string, std::string>("key_22_test", "myvalue_22_test")
      .get();

    // like_predicate
    // value LIKE "value1" : {"value1"}
    std::vector<std::string> strKeys =
      imap_
        ->key_set<std::string>(query::like_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "value1"))
        .get();
    ASSERT_EQ(1, (int)strKeys.size());
    ASSERT_EQ("key1", strKeys[0]);

    // ilike_predicate
    // value ILIKE "%VALue%1%" : {"key_111_test", "key1", "key10", "key11"}
    strKeys =
      imap_
        ->key_set<std::string>(query::ilike_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "%VALue%1%"))
        .get();
    ASSERT_EQ(4, (int)strKeys.size());
    std::sort(strKeys.begin(), strKeys.end());
    ASSERT_EQ("key1", strKeys[0]);
    ASSERT_EQ("key10", strKeys[1]);
    ASSERT_EQ("key11", strKeys[2]);
    ASSERT_EQ("key_111_test", strKeys[3]);

    // key ILIKE "%VAL%2%" : {"key_22_test", "key2"}
    strKeys =
      imap_
        ->key_set<std::string>(query::ilike_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "%VAL%2%"))
        .get();
    ASSERT_EQ(2, (int)strKeys.size());
    std::sort(strKeys.begin(), strKeys.end());
    ASSERT_EQ("key2", strKeys[0]);
    ASSERT_EQ("key_22_test", strKeys[1]);

    // sql_predicate
    // __key BETWEEN 4 and 7 : {4, 5, 6, 7} -> {8, 10, 12, 14}
    char sql[100];
    hazelcast::util::hz_snprintf(sql,
                                 50,
                                 "%s BETWEEN 4 and 7",
                                 query::query_constants::KEY_ATTRIBUTE_NAME);
    keys = int_map_->key_set<int>(query::sql_predicate(client_, sql)).get();
    ASSERT_EQ(4, (int)keys.size());
    std::sort(keys.begin(), keys.end());
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(i + 4, keys[i]);
    }

    // regex_predicate
    // value matches the regex ".*value.*2.*" : {key_22_test, value2}
    strKeys =
      imap_
        ->key_set<std::string>(query::regex_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, ".*value.*2.*"))
        .get();
    ASSERT_EQ(2, (int)strKeys.size());
    std::sort(strKeys.begin(), strKeys.end());
    ASSERT_EQ("key2", strKeys[0]);
    ASSERT_EQ("key_22_test", strKeys[1]);
}

TEST_P(ClientMapTest, testKeySetWithpaging_predicate)
{
    int predSize = 5;
    const int totalEntries = 25;

    for (int i = 0; i < totalEntries; ++i) {
        int_map_->put(i, i).get();
    }

    auto predicate = int_map_->new_paging_predicate<int, int>((size_t)predSize);

    std::vector<int> values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    predicate.next_page();
    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());

    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(predSize + i, values[i]);
    }

    ASSERT_EQ(1, (int)predicate.get_page());

    predicate.set_page(4);

    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());

    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(predSize * 4 + i, values[i]);
    }

    predicate.next_page();
    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(0, (int)values.size());

    predicate.set_page(0);
    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    predicate.previous_page();
    ASSERT_EQ(0, (int)predicate.get_page());

    predicate.set_page(5);
    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(0, (int)values.size());

    predicate.set_page(3);
    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(3 * predSize + i, values[i]);
    }

    predicate.previous_page();
    values = int_map_->key_set<int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(2 * predSize + i, values[i]);
    }

    // test paging_predicate with inner predicate (value < 10)
    query::greater_less_predicate lessThanTenPredicate(
      client_, query::query_constants::THIS_ATTRIBUTE_NAME, 9, false, true);
    auto predicate2 =
      int_map_->new_paging_predicate<int, int>(5, lessThanTenPredicate);
    values = int_map_->key_set<int>(predicate2).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        ASSERT_EQ(i, values[i]);
    }

    predicate2.next_page();
    // match values 5,6, 7, 8
    values = int_map_->key_set<int>(predicate2).get();
    ASSERT_EQ(predSize - 1, (int)values.size());
    for (int i = 0; i < predSize - 1; ++i) {
        ASSERT_EQ(predSize + i, values[i]);
    }

    predicate2.next_page();
    values = int_map_->key_set<int>(predicate2).get();
    ASSERT_EQ(0, (int)values.size());

    // test paging predicate with comparator
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);
    employee empl4("ali", 33);
    employee empl5("veli", 44);
    employee empl6("aylin", 5);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();
    employees_->put(6, empl4).get();
    employees_->put(7, empl5).get();
    employees_->put(8, empl6).get();

    predSize = 2;
    auto predicate3 = int_map_->new_paging_predicate<int, employee>(
      EmployeeEntryKeyComparator(), (size_t)predSize);
    std::vector<int> result = employees_->key_set<int>(predicate3).get();
    // since keyset result only returns keys from the server, no ordering based
    // on the value but ordered based on the keys
    ASSERT_EQ(2, (int)result.size());
    ASSERT_EQ(3, result[0]);
    ASSERT_EQ(4, result[1]);

    predicate3.next_page();
    result = employees_->key_set<int>(predicate3).get();
    ASSERT_EQ(2, (int)result.size());
    ASSERT_EQ(5, result[0]);
    ASSERT_EQ(6, result[1]);
}

TEST_P(ClientMapTest, testEntrySetWithPredicate)
{
    const int numItems = 20;
    std::vector<std::pair<int, int>> expected(numItems);
    for (int i = 0; i < numItems; ++i) {
        int_map_->put(i, 2 * i).get();
        expected[i] = std::pair<int, int>(i, 2 * i);
    }

    std::vector<std::pair<int, int>> entries =
      int_map_->entry_set<int, int>().get();
    ASSERT_EQ(numItems, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(expected[i], entries[i]);
    }

    // equal_predicate
    // key == 5
    entries = int_map_
                ->entry_set<int, int>(query::equal_predicate(
                  client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5))
                .get();
    ASSERT_EQ(1, (int)entries.size());
    ASSERT_EQ(expected[5], entries[0]);

    // value == 8
    entries = int_map_
                ->entry_set<int, int>(query::equal_predicate(
                  client_, query::query_constants::THIS_ATTRIBUTE_NAME, 8))
                .get();
    ASSERT_EQ(1, (int)entries.size());
    ASSERT_EQ(expected[4], entries[0]);

    // key == numItems
    entries =
      int_map_
        ->entry_set<int, int>(query::equal_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, numItems))
        .get();
    ASSERT_EQ(0, (int)entries.size());

    // NotEqual Predicate
    // key != 5
    entries = int_map_
                ->entry_set<int, int>(query::not_equal_predicate(
                  client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5))
                .get();
    ASSERT_EQ(numItems - 1, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < numItems - 1; ++i) {
        if (i >= 5) {
            ASSERT_EQ(expected[i + 1], entries[i]);
        } else {
            ASSERT_EQ(expected[i], entries[i]);
        }
    }

    // value != 8
    entries = int_map_
                ->entry_set<int, int>(query::not_equal_predicate(
                  client_, query::query_constants::THIS_ATTRIBUTE_NAME, 8))
                .get();
    ASSERT_EQ(numItems - 1, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < numItems - 1; ++i) {
        if (i >= 4) {
            ASSERT_EQ(expected[i + 1], entries[i]);
        } else {
            ASSERT_EQ(expected[i], entries[i]);
        }
    }

    // true_predicate
    entries =
      int_map_->entry_set<int, int>(query::true_predicate(client_)).get();
    ASSERT_EQ(numItems, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(expected[i], entries[i]);
    }

    // false_predicate
    entries =
      int_map_->entry_set<int, int>(query::false_predicate(client_)).get();
    ASSERT_EQ(0, (int)entries.size());

    // between_predicate
    // 5 <= key <= 10
    entries = int_map_
                ->entry_set<int, int>(query::between_predicate(
                  client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10))
                .get();
    std::sort(entries.begin(), entries.end());
    ASSERT_EQ(6, (int)entries.size());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ(expected[i + 5], entries[i]);
    }

    // 20 <= key <=30
    entries = int_map_
                ->entry_set<int, int>(query::between_predicate(
                  client_, query::query_constants::KEY_ATTRIBUTE_NAME, 20, 30))
                .get();
    ASSERT_EQ(0, (int)entries.size());

    // greater_less_predicate
    // value <= 10
    entries =
      int_map_
        ->entry_set<int, int>(query::greater_less_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, 10, true, true))
        .get();
    ASSERT_EQ(6, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < 6; ++i) {
        ASSERT_EQ(expected[i], entries[i]);
    }

    // key < 7
    entries =
      int_map_
        ->entry_set<int, int>(query::greater_less_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 7, false, true))
        .get();
    ASSERT_EQ(7, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < 7; ++i) {
        ASSERT_EQ(expected[i], entries[i]);
    }

    // value >= 15
    entries = int_map_
                ->entry_set<int, int>(query::greater_less_predicate(
                  client_,
                  query::query_constants::THIS_ATTRIBUTE_NAME,
                  15,
                  true,
                  false))
                .get();
    ASSERT_EQ(12, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < 12; ++i) {
        ASSERT_EQ(expected[i + 8], entries[i]);
    }

    // key > 5
    entries =
      int_map_
        ->entry_set<int, int>(query::greater_less_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, false, false))
        .get();
    ASSERT_EQ(14, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < 14; ++i) {
        ASSERT_EQ(expected[i + 6], entries[i]);
    }

    // in_predicate
    // key in {4, 10, 19}
    entries =
      int_map_
        ->entry_set<int, int>(query::in_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 4, 10, 19))
        .get();
    ASSERT_EQ(3, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    ASSERT_EQ(expected[4], entries[0]);
    ASSERT_EQ(expected[10], entries[1]);
    ASSERT_EQ(expected[19], entries[2]);

    // value in {4, 10, 19}
    entries =
      int_map_
        ->entry_set<int, int>(query::in_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19))
        .get();
    ASSERT_EQ(2, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    ASSERT_EQ(expected[2], entries[0]);
    ASSERT_EQ(expected[5], entries[1]);

    // instance_of_predicate
    // value instanceof Integer
    entries = int_map_
                ->entry_set<int, int>(
                  query::instance_of_predicate(client_, "java.lang.Integer"))
                .get();
    ASSERT_EQ(20, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < numItems; ++i) {
        ASSERT_EQ(expected[i], entries[i]);
    }

    entries = int_map_
                ->entry_set<int, int>(
                  query::instance_of_predicate(client_, "java.lang.String"))
                .get();
    ASSERT_EQ(0, (int)entries.size());

    // not_predicate
    // !(5 <= key <= 10)
    query::not_predicate notPredicate(
      client_,
      query::between_predicate(
        client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10));
    entries = int_map_->entry_set<int, int>(notPredicate).get();
    ASSERT_EQ(14, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < 14; ++i) {
        if (i >= 5) {
            ASSERT_EQ(expected[i + 6], entries[i]);
        } else {
            ASSERT_EQ(expected[i], entries[i]);
        }
    }

    // and_predicate
    // 5 <= key <= 10 AND Values in {4, 10, 19} = entries {4, 10}
    entries =
      int_map_
        ->entry_set<int, int>(query::and_predicate(
          client_,
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10),
          query::in_predicate(
            client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19)))
        .get();
    ASSERT_EQ(1, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    ASSERT_EQ(expected[5], entries[0]);

    // or_predicate
    // 5 <= key <= 10 OR Values in {4, 10, 19} = entries {2, 5, 6, 7, 8, 9, 10}
    entries =
      int_map_
        ->entry_set<int, int>(query::or_predicate(
          client_,
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 5, 10),
          query::in_predicate(
            client_, query::query_constants::THIS_ATTRIBUTE_NAME, 4, 10, 19)))
        .get();
    ASSERT_EQ(7, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    ASSERT_EQ(expected[2], entries[0]);
    ASSERT_EQ(expected[5], entries[1]);
    ASSERT_EQ(expected[6], entries[2]);
    ASSERT_EQ(expected[7], entries[3]);
    ASSERT_EQ(expected[8], entries[4]);
    ASSERT_EQ(expected[9], entries[5]);
    ASSERT_EQ(expected[10], entries[6]);

    std::vector<std::pair<std::string, std::string>> expectedStrEntries(14);
    for (int i = 0; i < 12; i++) {
        std::string key = "key";
        key += std::to_string(i);
        std::string value = "value";
        value += std::to_string(i);
        imap_->put<std::string, std::string>(key, value).get();
        expectedStrEntries[i] = std::pair<std::string, std::string>(key, value);
    }
    imap_->put<std::string, std::string>("key_111_test", "myvalue_111_test")
      .get();
    expectedStrEntries[12] =
      std::pair<std::string, std::string>("key_111_test", "myvalue_111_test");
    imap_->put<std::string, std::string>("key_22_test", "myvalue_22_test")
      .get();
    expectedStrEntries[13] =
      std::pair<std::string, std::string>("key_22_test", "myvalue_22_test");

    // like_predicate
    // value LIKE "value1" : {"value1"}
    std::vector<std::pair<std::string, std::string>> strEntries =
      imap_
        ->entry_set<std::string, std::string>(query::like_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "value1"))
        .get();
    ASSERT_EQ(1, (int)strEntries.size());
    ASSERT_EQ(expectedStrEntries[1], strEntries[0]);

    // ilike_predicate
    // value ILIKE "%VALue%1%" : {"key_111_test", "key1", "key10", "key11"}
    strEntries =
      imap_
        ->entry_set<std::string, std::string>(query::ilike_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "%VALue%1%"))
        .get();
    ASSERT_EQ(4, (int)strEntries.size());
    std::sort(strEntries.begin(), strEntries.end());
    ASSERT_EQ(expectedStrEntries[1], strEntries[0]);
    ASSERT_EQ(expectedStrEntries[10], strEntries[1]);
    ASSERT_EQ(expectedStrEntries[11], strEntries[2]);
    ASSERT_EQ(expectedStrEntries[12], strEntries[3]);

    // key ILIKE "%VAL%2%" : {"key_22_test", "key2"}
    strEntries =
      imap_
        ->entry_set<std::string, std::string>(query::ilike_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, "%VAL%2%"))
        .get();
    ASSERT_EQ(2, (int)strEntries.size());
    std::sort(strEntries.begin(), strEntries.end());
    ASSERT_EQ(expectedStrEntries[2], strEntries[0]);
    ASSERT_EQ(expectedStrEntries[13], strEntries[1]);

    // sql_predicate
    // __key BETWEEN 4 and 7 : {4, 5, 6, 7} -> {8, 10, 12, 14}
    char sql[100];
    hazelcast::util::hz_snprintf(sql,
                                 50,
                                 "%s BETWEEN 4 and 7",
                                 query::query_constants::KEY_ATTRIBUTE_NAME);
    entries =
      int_map_->entry_set<int, int>(query::sql_predicate(client_, sql)).get();
    ASSERT_EQ(4, (int)entries.size());
    std::sort(entries.begin(), entries.end());
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(expected[i + 4], entries[i]);
    }

    // regex_predicate
    // value matches the regex ".*value.*2.*" : {key_22_test, value2}
    strEntries =
      imap_
        ->entry_set<std::string, std::string>(query::regex_predicate(
          client_, query::query_constants::THIS_ATTRIBUTE_NAME, ".*value.*2.*"))
        .get();
    ASSERT_EQ(2, (int)strEntries.size());
    std::sort(strEntries.begin(), strEntries.end());
    ASSERT_EQ(expectedStrEntries[2], strEntries[0]);
    ASSERT_EQ(expectedStrEntries[13], strEntries[1]);
}

TEST_P(ClientMapTest, testEntrySetWithpaging_predicate)
{
    int predSize = 5;
    const int totalEntries = 25;

    for (int i = 0; i < totalEntries; ++i) {
        int_map_->put(i, i).get();
    }

    auto predicate = int_map_->new_paging_predicate<int, int>((size_t)predSize);

    std::vector<std::pair<int, int>> values =
      int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(i, i);
        ASSERT_EQ(value, values[i]);
    }

    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(i, i);
        ASSERT_EQ(value, values[i]);
    }

    predicate.next_page();
    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());

    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(predSize + i, predSize + i);
        ASSERT_EQ(value, values[i]);
    }

    ASSERT_EQ(1, (int)predicate.get_page());

    predicate.set_page(4);

    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(predSize * 4 + i, predSize * 4 + i);
        ASSERT_EQ(value, values[i]);
    }

    predicate.next_page();
    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(0, (int)values.size());

    predicate.set_page(0);
    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(i, i);
        ASSERT_EQ(value, values[i]);
    }

    predicate.previous_page();
    ASSERT_EQ(0, (int)predicate.get_page());

    predicate.set_page(5);
    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(0, (int)values.size());

    predicate.set_page(3);
    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(3 * predSize + i, 3 * predSize + i);
        ASSERT_EQ(value, values[i]);
    }

    predicate.previous_page();
    values = int_map_->entry_set<int, int>(predicate).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(2 * predSize + i, 2 * predSize + i);
        ASSERT_EQ(value, values[i]);
    }

    // test paging_predicate with inner predicate (value < 10)
    query::greater_less_predicate lessThanTenPredicate(
      client_, query::query_constants::THIS_ATTRIBUTE_NAME, 9, false, true);
    auto predicate2 =
      int_map_->new_paging_predicate<int, int>(5, lessThanTenPredicate);
    values = int_map_->entry_set<int, int>(predicate2).get();
    ASSERT_EQ(predSize, (int)values.size());
    for (int i = 0; i < predSize; ++i) {
        std::pair<int, int> value(i, i);
        ASSERT_EQ(value, values[i]);
    }

    predicate2.next_page();
    // match values 5,6, 7, 8
    values = int_map_->entry_set<int, int>(predicate2).get();
    ASSERT_EQ(predSize - 1, (int)values.size());
    for (int i = 0; i < predSize - 1; ++i) {
        std::pair<int, int> value(predSize + i, predSize + i);
        ASSERT_EQ(value, values[i]);
    }

    predicate2.next_page();
    values = int_map_->entry_set<int, int>(predicate2).get();
    ASSERT_EQ(0, (int)values.size());

    // test paging predicate with comparator
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);
    employee empl4("ali", 33);
    employee empl5("veli", 44);
    employee empl6("aylin", 5);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();
    employees_->put(6, empl4).get();
    employees_->put(7, empl5).get();
    employees_->put(8, empl6).get();

    predSize = 2;
    auto predicate3 = int_map_->new_paging_predicate<int, employee>(
      EmployeeEntryComparator(), (size_t)predSize);
    std::vector<std::pair<int, employee>> result =
      employees_->entry_set<int, employee>(predicate3).get();
    ASSERT_EQ(2, (int)result.size());
    std::pair<int, employee> value(8, empl6);
    ASSERT_EQ(value, result[0]);
    value = std::pair<int, employee>(4, empl2);
    ASSERT_EQ(value, result[1]);

    predicate3.next_page();
    result = employees_->entry_set<int, employee>(predicate3).get();
    ASSERT_EQ(2, (int)result.size());
    value = std::pair<int, employee>(5, empl3);
    ASSERT_EQ(value, result[0]);
    value = std::pair<int, employee>(6, empl4);
    ASSERT_EQ(value, result[1]);
}

TEST_P(ClientMapTest, testReplace)
{
    boost::optional<std::string> temp =
      imap_->replace<std::string, std::string>("key1", "value").get();
    ASSERT_FALSE(temp);

    std::string tempKey = "key1";
    std::string tempValue = "value1";
    imap_->put<std::string, std::string>(tempKey, tempValue).get();

    ASSERT_EQ("value1",
              (imap_->replace<std::string, std::string>("key1", "value2")
                 .get()
                 .value()));
    ASSERT_EQ("value2",
              (imap_->get<std::string, std::string>("key1").get().value()));

    ASSERT_FALSE(
      (imap_->replace<std::string, std::string>("key1", "value1", "value3")
         .get()));
    ASSERT_EQ("value2",
              (imap_->get<std::string, std::string>("key1").get().value()));

    ASSERT_TRUE(
      (imap_->replace<std::string, std::string>("key1", "value2", "value3")
         .get()));
    ASSERT_EQ("value3",
              (imap_->get<std::string, std::string>("key1").get().value()));
}

TEST_P(ClientMapTest, testListenerWithPortableKey)
{
    std::shared_ptr<imap> tradeMap = client_.get_map("tradeMap").get();
    boost::latch countDownLatch(1);
    std::atomic<int> atomicInteger(0);

    entry_listener listener;
    listener.on_added([&countDownLatch, &atomicInteger](entry_event&& event) {
        ++atomicInteger;
        countDownLatch.count_down();
    });

    employee key("a", 1);
    auto id =
      tradeMap->add_entry_listener(std::move(listener), true, key).get();
    employee key2("a", 2);
    tradeMap->put<employee, int>(key2, 1).get();
    tradeMap->put<employee, int>(key, 3).get();
    ASSERT_OPEN_EVENTUALLY(countDownLatch);
    ASSERT_EQ(1, (int)atomicInteger);

    ASSERT_TRUE(tradeMap->remove_entry_listener(id).get());
}

TEST_P(ClientMapTest, testListener)
{
    boost::latch latch1Add(5);
    boost::latch latch1Remove(2);
    boost::latch dummy(10);
    boost::latch latch2Add(1);
    boost::latch latch2Remove(1);

    auto listener1 =
      make_countdown_listener(latch1Add, latch1Remove, dummy, dummy);
    auto listener2 =
      make_countdown_listener(latch2Add, latch2Remove, dummy, dummy);

    auto listener1ID =
      imap_->add_entry_listener(std::move(listener1), false).get();
    auto listener2ID =
      imap_->add_entry_listener(std::move(listener2), true, "key3").get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    imap_->put<std::string, std::string>("key1", "value1").get();
    imap_->put<std::string, std::string>("key2", "value2").get();
    imap_->put<std::string, std::string>("key3", "value3").get();
    imap_->put<std::string, std::string>("key4", "value4").get();
    imap_->put<std::string, std::string>("key5", "value5").get();

    imap_->remove<std::string, std::string>("key1").get();
    imap_->remove<std::string, std::string>("key3").get();

    ASSERT_OPEN_EVENTUALLY(latch1Add);
    ASSERT_OPEN_EVENTUALLY(latch1Remove);
    ASSERT_OPEN_EVENTUALLY(latch2Add);
    ASSERT_OPEN_EVENTUALLY(latch2Remove);

    ASSERT_TRUE(imap_->remove_entry_listener(listener1ID).get());
    ASSERT_TRUE(imap_->remove_entry_listener(listener2ID).get());
}

TEST_P(ClientMapTest, testListenerWithtrue_predicate)
{
    boost::latch latchAdd(3), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    auto listenerId = int_map_
                        ->add_entry_listener(std::move(listener),
                                             query::true_predicate(client_),
                                             false)
                        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate).add(latchEvict);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithfalse_predicate)
{
    boost::latch latchAdd(3), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    auto listenerId = int_map_
                        ->add_entry_listener(std::move(listener),
                                             query::false_predicate(client_),
                                             false)
                        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate).add(latchEvict);
    ASSERT_EQ(boost::cv_status::timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithequal_predicate)
{
    boost::latch latchAdd(1), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    auto listenerId =
      int_map_
        ->add_entry_listener(
          std::move(listener),
          query::equal_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 3),
          true)
        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchEvict);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    latches.reset();
    latches.add(latchUpdate).add(latchRemove);
    ASSERT_EQ(boost::cv_status::timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithnot_equal_predicate)
{
    boost::latch latchAdd(2), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    auto listenerId =
      int_map_
        ->add_entry_listener(
          std::move(listener),
          query::not_equal_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 3),
          true)
        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    latches.reset();
    latches.add(latchEvict);
    ASSERT_EQ(boost::cv_status::timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithgreater_less_predicate)
{
    boost::latch latchAdd(2), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);
    // key <= 2
    auto listenerId =
      int_map_
        ->add_entry_listener(
          std::move(listener),
          query::greater_less_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 2, true, true),
          false)
        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_EQ(boost::cv_status::timeout,
              latchEvict.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithbetween_predicate)
{
    boost::latch latchAdd(2), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    // 1 <=key <= 2
    auto listenerId =
      int_map_
        ->add_entry_listener(
          std::move(listener),
          query::between_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, 1, 2),
          true)
        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_EQ(boost::cv_status::timeout,
              latchEvict.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithsql_predicate)
{
    boost::latch latchAdd(1), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    // 1 <=key <= 2
    auto listenerId =
      int_map_
        ->add_entry_listener(
          std::move(listener), query::sql_predicate(client_, "__key < 2"), true)
        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchUpdate);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    latches.reset();
    latches.add(latchRemove).add(latchEvict);
    ASSERT_EQ(boost::cv_status::timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithRegExPredicate)
{
    boost::latch latchAdd(2), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    // key matches any word containing ".*met.*"
    auto listenerId =
      imap_
        ->add_entry_listener(
          std::move(listener),
          query::regex_predicate(
            client_, query::query_constants::KEY_ATTRIBUTE_NAME, ".*met.*"),
          true)
        .get();

    imap_->put<std::string, std::string>("ilkay", "yasar").get();
    imap_->put<std::string, std::string>("mehmet", "demir").get();
    imap_
      ->put<std::string, std::string>("metin", "ozen", std::chrono::seconds(1))
      .get(); // evict after 1 second
    imap_->put<std::string, std::string>("hasan", "can").get();
    imap_->remove<std::string, std::string>("mehmet").get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE((imap_->get<std::string, std::string>("metin")
                    .get()
                    .has_value())); // trigger eviction

    // update an entry
    imap_->set("hasan", "suphi").get();
    boost::optional<std::string> value =
      imap_->get<std::string, std::string>("hasan").get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ("suphi", value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchEvict);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_EQ(boost::cv_status::timeout,
              latchUpdate.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(imap_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithinstance_of_predicate)
{
    boost::latch latchAdd(3), latchRemove(1), latchEvict(1), latchUpdate(1);
    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);
    // 1 <=key <= 2
    auto listenerId = int_map_
                        ->add_entry_listener(std::move(listener),
                                             query::instance_of_predicate(
                                               client_, "java.lang.Integer"),
                                             false)
                        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate).add(latchEvict);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithnot_predicate)
{
    boost::latch latchAdd(2), latchRemove(1), latchEvict(1), latchUpdate(1);
    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);
    // key >= 3
    query::not_predicate notPredicate(
      client_,
      query::greater_less_predicate(
        client_, query::query_constants::KEY_ATTRIBUTE_NAME, 3, true, false));
    auto listenerId =
      int_map_->add_entry_listener(std::move(listener), notPredicate, false)
        .get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchRemove).add(latchUpdate);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    latches.reset();
    latches.add(latchEvict);
    ASSERT_EQ(boost::cv_status::timeout,
              latches.wait_for(boost::chrono::seconds(1)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithand_predicate)
{
    boost::latch latchAdd(1), latchRemove(1), latchEvict(1), latchUpdate(1);
    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    // key < 3
    query::greater_less_predicate greaterLessPred(
      client_, query::query_constants::KEY_ATTRIBUTE_NAME, 3, false, true);
    // value == 1
    query::equal_predicate equalPred(
      client_, query::query_constants::KEY_ATTRIBUTE_NAME, 1);
    // key < 3 AND key == 1 --> (1, 1)
    query::and_predicate predicate(client_, greaterLessPred, equalPred);
    auto listenerId =
      int_map_->add_entry_listener(std::move(listener), predicate, false).get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchUpdate);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    latches.reset();
    latches.add(latchEvict).add(latchRemove);
    ASSERT_EQ(boost::cv_status::timeout,
              latches.wait_for(boost::chrono::seconds(1)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testListenerWithor_predicate)
{
    boost::latch latchAdd(2), latchRemove(1), latchEvict(1), latchUpdate(1);

    auto listener =
      make_countdown_listener(latchAdd, latchRemove, latchUpdate, latchEvict);

    // key < 3
    query::greater_less_predicate greaterLessPred(
      client_, query::query_constants::KEY_ATTRIBUTE_NAME, 3, true, false);
    // value == 1
    query::equal_predicate equalPred(
      client_, query::query_constants::THIS_ATTRIBUTE_NAME, 2);
    // key >= 3 OR value == 2 --> (1, 1), (2, 2)
    query::or_predicate predicate(client_, greaterLessPred, equalPred);
    auto listenerId =
      int_map_->add_entry_listener(std::move(listener), predicate, true).get();

    int_map_->put(1, 1).get();
    int_map_->put(2, 2).get();
    int_map_->put(3, 3, std::chrono::seconds(1)).get(); // evict after 1 second
    int_map_->remove<int, int>(2).get();

    std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_FALSE(
      (int_map_->get<int, int>(3).get().has_value())); // trigger eviction

    // update an entry
    int_map_->set(1, 5).get();
    boost::optional<int> value = int_map_->get<int, int>(1).get();
    ASSERT_TRUE(value.has_value());
    ASSERT_EQ(5, value.value());

    CountDownLatchWaiter latches;
    latches.add(latchAdd).add(latchEvict).add(latchRemove);
    ASSERT_EQ(boost::cv_status::no_timeout,
              latches.wait_for(boost::chrono::seconds(2)));

    ASSERT_EQ(boost::cv_status::timeout,
              latchUpdate.wait_for(boost::chrono::seconds(2)));

    ASSERT_TRUE(int_map_->remove_entry_listener(listenerId).get());
}

TEST_P(ClientMapTest, testClearEvent)
{
    boost::latch latch1(1);

    entry_listener clearListener;
    clearListener.on_map_cleared(
      [&latch1](map_event&&) { latch1.count_down(); });

    auto listenerId =
      imap_->add_entry_listener(std::move(clearListener), false).get();
    imap_->put<std::string, std::string>("key1", "value1").get();
    imap_->clear().get();
    ASSERT_OPEN_EVENTUALLY(latch1);
    imap_->remove_entry_listener(listenerId).get();
}

TEST_P(ClientMapTest, testEvictAllEvent)
{
    boost::latch latch1(1);
    entry_listener evictListener;

    evictListener.on_map_evicted(
      [&latch1](map_event&& event) { latch1.count_down(); });

    auto listenerId =
      imap_->add_entry_listener(std::move(evictListener), false).get();
    imap_->put<std::string, std::string>("key1", "value1").get();
    imap_->evict_all().get();
    ASSERT_OPEN_EVENTUALLY(latch1);
    imap_->remove_entry_listener(listenerId).get();
}

TEST_P(ClientMapTest, testMapWithPortable)
{
    boost::optional<employee> n1 = employees_->get<int, employee>(1).get();
    ASSERT_FALSE(n1);
    employee e("sancar", 24);
    boost::optional<employee> ptr = employees_->put(1, e).get();
    ASSERT_FALSE(ptr);
    ASSERT_FALSE(employees_->is_empty().get());
    entry_view<int, employee> view =
      employees_->get_entry_view<int, employee>(1).get().value();
    ASSERT_EQ(view.value, e);
    ASSERT_EQ(view.key, 1);

    employees_
      ->add_index(config::index_config::index_type::SORTED, std::string("a"))
      .get();
    employees_
      ->add_index(config::index_config::index_type::HASH, std::string("n"))
      .get();
}

TEST_P(ClientMapTest, testMapStoreRelatedRequests)
{
    imap_
      ->put_transient<std::string, std::string>(
        "ali", "veli", std::chrono::milliseconds(1100))
      .get();
    imap_->flush().get();
    ASSERT_EQ(1, imap_->size().get());
    ASSERT_FALSE(imap_->evict("deli").get());
    ASSERT_TRUE(imap_->evict("ali").get());
    ASSERT_FALSE(
      (imap_->get<std::string, std::string>("ali").get().has_value()));
}

TEST_P(ClientMapTest, testExecuteOnKey)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();

    EntryMultiplier processor(4);

    boost::optional<int> result =
      employees_->execute_on_key<int, int, EntryMultiplier>(4, processor).get();

    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(4 * processor.get_multiplier(), result.value());
}

TEST_P(ClientMapTest, testSubmitToKey)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();

    EntryMultiplier processor(4);

    auto result =
      employees_->submit_to_key<int, int, EntryMultiplier>(4, processor).get();
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(4 * processor.get_multiplier(), result.value());
}

TEST_P(ClientMapTest, testEntryProcessorsInvalidateNearCache)
{
    auto stats = employees_->get_local_map_stats().get_near_cache_stats();
    if (!stats) {
        return;
    }
    employees_->put(4, employee("mehmet", 21)).get();
    EntryMultiplier processor(4);
    // The invalidation of the put above can arrive late
    auto cached = [&]() {
        employees_->get<int, employee>(4).get();
        return stats->get_owned_entry_count() == 1;
    };

    ASSERT_TRUE_EVENTUALLY(cached());
    employees_->submit_to_key<int, int>(4, processor).get();
    ASSERT_EQ(0, stats->get_owned_entry_count());

    ASSERT_TRUE_EVENTUALLY(cached());
    employees_->execute_on_keys<int, int>({ 4 }, processor).get();
    ASSERT_EQ(0, stats->get_owned_entry_count());

    ASSERT_TRUE_EVENTUALLY(cached());
    employees_->execute_on_entries<int, int>(processor).get();
    ASSERT_EQ(0, stats->get_owned_entry_count());

    ASSERT_TRUE_EVENTUALLY(cached());
    employees_
      ->execute_on_entries<int, int>(
        processor,
        query::equal_predicate(
          client_, query::query_constants::KEY_ATTRIBUTE_NAME, 4))
      .get();
    ASSERT_EQ(0, stats->get_owned_entry_count());
}

TEST_P(ClientMapTest, testReadDuringEntryProcessorKeepsNoOldValue)
{
    auto stats = employees_->get_local_map_stats().get_near_cache_stats();
    if (!stats) {
        return;
    }
    auto other_client = new_client(get_config()).get();
    auto other_map = other_client.get_map(employees_->get_name()).get();
    EntryMultiplier processor(4);
    employees_->put(4, employee("mehmet", 21)).get();
    // The invalidation of the put above can arrive late
    auto cached = [&]() {
        employees_->get<int, employee>(4).get();
        return stats->get_owned_entry_count() == 1;
    };

    for (bool submit : { false, true }) {
        // The processor waits on the member for the lock, a read does not
        other_map->lock(4).get();
        auto done = submit ? employees_->submit_to_key<int, int>(4, processor)
                           : employees_->execute_on_key<int, int>(4, processor);
        ASSERT_TRUE_EVENTUALLY(cached());
        other_map->unlock(4).get();
        done.get();
        ASSERT_EQ(0, stats->get_owned_entry_count()) << "submit " << submit;
    }
    other_client.shutdown().get();
}

TEST_P(ClientMapTest, testReadDuringExecuteOnEntriesKeepsNoOldValue)
{
    auto config = GetParam().factory();
    auto name = random_map_name();
    config::near_cache_config near_cache(name);
    near_cache.set_invalidate_on_change(false);
    config.add_near_cache_config(near_cache);
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map(name).get();
    auto stats = map->get_local_map_stats().get_near_cache_stats();

    for (bool drop_future : { false, true }) {
        map->put(4, employee("mehmet", 21)).get();

        // The request is kept until another thread has read
        connection::write_group requests;
        auto done = map->execute_on_entries<int, int>(EntryMultiplier(4));
        auto has_value =
          std::async(std::launch::async, [&]() {
              return map->get<int, employee>(4).get().has_value();
          }).get();
        EXPECT_TRUE(has_value);
        EXPECT_EQ(1, stats->get_owned_entry_count());
        if (drop_future) {
            done = decltype(done)();
        }
        requests.write();

        if (drop_future) {
            ASSERT_EQ_EVENTUALLY(0, stats->get_owned_entry_count());
        } else {
            done.get();
            ASSERT_EQ(0, stats->get_owned_entry_count());
        }
    }
    map->destroy().get();
    client.shutdown().get();
}

TEST_P(ClientMapTest, testExecuteOnNonExistentKey)
{
    EntryMultiplier processor(4);

    boost::optional<int> result =
      employees_->execute_on_key<int, int, EntryMultiplier>(17, processor)
        .get();

    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(-1, result.value());
}

TEST_P(ClientMapTest, testExecuteOnKeys)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_set<int> keys;
    keys.insert(3);
    keys.insert(5);
    // put non existent key
    keys.insert(999);

    std::unordered_map<int, boost::optional<int>> result =
      employees_->execute_on_keys<int, int, EntryMultiplier>(keys, processor)
        .get();

    ASSERT_EQ(3, (int)result.size());
    ASSERT_NE(result.end(), result.find(3));
    ASSERT_NE(result.end(), result.find(5));
    ASSERT_NE(result.end(), result.find(999));
    ASSERT_EQ(3 * processor.get_multiplier(), result[3].value());
    ASSERT_EQ(5 * processor.get_multiplier(), result[5].value());
    ASSERT_EQ(-1, result[999].value());
}

TEST_P(ClientMapTest, testExecuteOnEntries)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_->execute_on_entries<int, int, EntryMultiplier>(processor)
        .get();

    ASSERT_EQ(3, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
    ASSERT_TRUE((result.end() != result.find(5)));
    ASSERT_EQ(3 * processor.get_multiplier(), result[3].value());
    ASSERT_EQ(4 * processor.get_multiplier(), result[4].value());
    ASSERT_EQ(5 * processor.get_multiplier(), result[5].value());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithtrue_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::true_predicate(client_))
        .get();

    ASSERT_EQ(3, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
    ASSERT_TRUE((result.end() != result.find(5)));
    ASSERT_EQ(3 * processor.get_multiplier(), result[3].value());
    ASSERT_EQ(4 * processor.get_multiplier(), result[4].value());
    ASSERT_EQ(5 * processor.get_multiplier(), result[5].value());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithfalse_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::false_predicate(client_))
        .get();

    ASSERT_EQ(0, (int)result.size());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithand_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    /* 25 <= age <= 35 AND age = 35 */
    query::and_predicate andPredicate(
      client_,
      query::between_predicate(client_, "a", 25, 35),
      query::not_predicate(client_, query::equal_predicate(client_, "a", 35)));

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(processor, andPredicate)
        .get();

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(5)));
    ASSERT_EQ(5 * processor.get_multiplier(), result[5].value());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithor_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    /* age == 21 OR age > 25 */
    query::or_predicate orPredicate(
      client_,
      query::equal_predicate(client_, "a", 21),
      query::greater_less_predicate(client_, "a", 25, false, false));

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(processor, orPredicate)
        .get();

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
    ASSERT_EQ(3 * processor.get_multiplier(), result[3].value());
    ASSERT_EQ(4 * processor.get_multiplier(), result[4].value());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithbetween_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::between_predicate(client_, "a", 25, 35))
        .get();

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(5)));
    ASSERT_EQ(3 * processor.get_multiplier(), result[3].value());
    ASSERT_EQ(5 * processor.get_multiplier(), result[5].value());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithequal_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::equal_predicate(client_, "a", 25))
        .get();

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(5)));

    result = employees_
               ->execute_on_entries<int, int, EntryMultiplier>(
                 processor, query::equal_predicate(client_, "a", 10))
               .get();

    ASSERT_EQ(0, (int)result.size());
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithnot_equal_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::not_equal_predicate(client_, "a", 25))
        .get();

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithgreater_less_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor,
          query::greater_less_predicate(client_, "a", 25, false, true))
        .get(); // <25 matching

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(4)));

    result = employees_
               ->execute_on_entries<int, int, EntryMultiplier>(
                 processor,
                 query::greater_less_predicate(client_, "a", 25, true, true))
               .get(); // <=25 matching

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(4)));
    ASSERT_TRUE((result.end() != result.find(5)));

    result = employees_
               ->execute_on_entries<int, int, EntryMultiplier>(
                 processor,
                 query::greater_less_predicate(client_, "a", 25, false, false))
               .get(); // >25 matching

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));

    result = employees_
               ->execute_on_entries<int, int, EntryMultiplier>(
                 processor,
                 query::greater_less_predicate(client_, "a", 25, true, false))
               .get(); // >=25 matching

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(5)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithlike_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::like_predicate(client_, "n", "deniz"))
        .get();

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(5)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithilike_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::ilike_predicate(client_, "n", "deniz"))
        .get();

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(5)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithin_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    query::in_predicate predicate(client_, "n", "ahmet", "mehmet");
    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(processor, predicate)
        .get();

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithinstance_of_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);
    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor,
          query::instance_of_predicate(client_,
                                       "com.hazelcast.client.test.Employee"))
        .get();

    ASSERT_EQ(3, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
    ASSERT_TRUE((result.end() != result.find(5)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithnot_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);
    query::equal_predicate eqPredicate(client_, "a", 25);
    query::not_predicate notPredicate(client_, eqPredicate);
    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(processor, notPredicate)
        .get();

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));

    query::not_predicate notfalse_predicate(client_,
                                            query::false_predicate(client_));
    result = employees_
               ->execute_on_entries<int, int, EntryMultiplier>(
                 processor, notfalse_predicate)
               .get();

    ASSERT_EQ(3, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
    ASSERT_TRUE((result.end() != result.find(5)));

    query::not_predicate notbetween_predicate(
      client_, query::between_predicate(client_, "a", 25, 35));
    result = employees_
               ->execute_on_entries<int, int, EntryMultiplier>(
                 processor, notbetween_predicate)
               .get();

    ASSERT_EQ(1, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(4)));
}

TEST_P(ClientMapTest, testExecuteOnEntriesWithregex_predicate)
{
    employee empl1("ahmet", 35);
    employee empl2("mehmet", 21);
    employee empl3("deniz", 25);

    employees_->put(3, empl1).get();
    employees_->put(4, empl2).get();
    employees_->put(5, empl3).get();

    EntryMultiplier processor(4);

    std::unordered_map<int, boost::optional<int>> result =
      employees_
        ->execute_on_entries<int, int, EntryMultiplier>(
          processor, query::regex_predicate(client_, "n", ".*met"))
        .get();

    ASSERT_EQ(2, (int)result.size());
    ASSERT_TRUE((result.end() != result.find(3)));
    ASSERT_TRUE((result.end() != result.find(4)));
}

TEST_P(ClientMapTest, testAddInterceptor)
{
    std::string prefix("My Prefix");
    MapGetInterceptor interceptor(prefix);
    std::string interceptorId =
      imap_->add_interceptor<MapGetInterceptor>(interceptor).get();

    boost::optional<std::string> val =
      imap_->get<std::string, std::string>("nonexistent").get();
    ASSERT_TRUE(val);
    ASSERT_EQ(prefix, *val);

    val = imap_->put<std::string, std::string>("key1", "value1").get();
    ASSERT_FALSE(val);

    val = imap_->get<std::string, std::string>("key1").get();
    ASSERT_TRUE(val);
    ASSERT_EQ(prefix + "value1", *val);

    imap_->remove_interceptor(interceptorId).get();
}

TEST_P(ClientMapTest, testJsonPutGet)
{
    std::shared_ptr<imap> map = client_.get_map(get_test_name()).get();
    hazelcast_json_value value("{ \"age\": 4 }");
    map->put("item1", value).get();
    boost::optional<hazelcast_json_value> retrieved =
      map->get<std::string, hazelcast_json_value>("item1").get();

    ASSERT_TRUE(retrieved.has_value());
    ASSERT_EQ(value, retrieved.value());
}

TEST_P(ClientMapTest, testQueryOverJsonObject)
{
    std::shared_ptr<imap> map = client_.get_map(get_test_name()).get();
    hazelcast_json_value young("{ \"age\": 4 }");
    hazelcast_json_value old("{ \"age\": 20 }");
    map->put("item1", young).get();
    map->put("item2", old).get();

    ASSERT_EQ(2, map->size().get());

    // Get the objects whose age is less than 6
    std::vector<hazelcast_json_value> result =
      map
        ->values<hazelcast_json_value>(
          query::greater_less_predicate(client_, "age", 6, false, true))
        .get();
    ASSERT_EQ(1U, result.size());
    ASSERT_EQ(young, result[0]);
}

TEST_P(ClientMapTest, testExtendedAsciiString)
{
    std::string key = "Num\xc3\xa9ro key";
    std::string value = "Num\xc3\xa9ro value";
    imap_->put<std::string, std::string>(key, value).get();

    boost::optional<std::string> actualValue =
      imap_->get<std::string, std::string>(key).get();
    ASSERT_TRUE(actualValue.has_value());
    ASSERT_EQ(value, actualValue.value());
}

TEST_P(ClientMapTest, gets_the_same_proxy_until_it_is_destroyed)
{
    auto name = get_test_name() + "_proxy";
    auto map = client_.get_map(name).get();
    ASSERT_EQ(map, client_.get_map(name).get());
    ASSERT_NE(map, client_.get_map(name + "2").get());
    // A structure of another kind may have the same name
    ASSERT_EQ(name, client_.get_queue(name).get()->get_name());
    map->put(1, 1).get();

    map->destroy().get();

    auto created_again = client_.get_map(name).get();
    ASSERT_NE(map, created_again);
    ASSERT_EQ(0, created_again->size().get());
}

TEST_P(ClientMapTest, testWithGetDistrubtedObject)
{
    auto tmp_imap = client_.get_distributed_object<imap>(get_test_name()).get();

    tmp_imap->put(1, 1).get();
    tmp_imap->put(2, 2).get();
    tmp_imap->put(3, 3).get();
    EXPECT_EQ(3, tmp_imap->size().get());
    EXPECT_FALSE(tmp_imap->contains_key(10).get());
    EXPECT_TRUE(tmp_imap->contains_key(1).get());

    tmp_imap->remove<int, int>(1).get();
    EXPECT_EQ(2, tmp_imap->size().get());
    EXPECT_FALSE(tmp_imap->contains_key(1).get());
    tmp_imap->destroy().get();
}

} // namespace test

namespace serialization {
template<>
struct hz_serializer<test::ClientMapTest::EntryMultiplier>
  : public identified_data_serializer
{
    static int get_factory_id() { return 666; }

    static int get_class_id() { return 3; }

    static void write_data(const test::ClientMapTest::EntryMultiplier& object,
                           object_data_output& writer)
    {
        writer.write<int32_t>(object.get_multiplier());
    }

    static test::ClientMapTest::EntryMultiplier read_data(
      object_data_input& reader)
    {
        return test::ClientMapTest::EntryMultiplier(reader.read<int32_t>());
    }
};

template<>
struct hz_serializer<test::PartitionAwareInt>
  : public identified_data_serializer
{
public:
    static int32_t get_factory_id() { return 666; }

    static int32_t get_class_id() { return 9; }

    static void write_data(const test::PartitionAwareInt& object,
                           object_data_output& out)
    {
        out.write<int32_t>(object.get_actual_key());
    }

    static test::PartitionAwareInt read_data(object_data_input& in)
    {
        int value = in.read<int32_t>();
        return test::PartitionAwareInt(value, value);
    }
};

template<>
struct hz_serializer<test::ClientMapTest::MapGetInterceptor>
  : public identified_data_serializer
{
    static int get_factory_id() { return 666; }

    static int get_class_id() { return 6; }

    static void write_data(const test::ClientMapTest::MapGetInterceptor& object,
                           object_data_output& writer)
    {
        writer.write(object.prefix_);
    }

    static test::ClientMapTest::MapGetInterceptor read_data(
      object_data_input& reader)
    {
        return test::ClientMapTest::MapGetInterceptor(
          reader.read<std::string>());
    }
};
} // namespace serialization
} // namespace client
} // namespace hazelcast

namespace hazelcast {
namespace client {
namespace test {

/**
 * Regression tests for the completion of a backup-aware invocation.
 *
 * For a backup-aware operation both notify_response() (primary response) and
 * notify_backup() (last backup ack) can race to call ClientInvocation::complete
 * with the very same pending response. The promise can only be satisfied once,
 * so the loser of the race hits boost::promise_already_satisfied. This is a
 * benign duplicate and must not be reported as a WARNING (it used to flood the
 * logs of healthy clients). A double completion carrying a *different* value is
 * genuinely suspicious and must still be logged at WARNING.
 *
 * The double completion only arises from a concurrent interleaving that cannot
 * be forced through the public notify()/notify_backup() API, so these tests
 * drive the private completion path directly via friend access, after staging
 * pending_response_ exactly as notify_response() would.
 */
class client_invocation_test : public ClientTest
{
protected:
    using message_ptr = std::shared_ptr<protocol::ClientMessage>;
    using invocation_ptr = std::shared_ptr<spi::impl::ClientInvocation>;
    using captured_log = std::pair<logger::level, std::string>;

    // A single member is enough and is shared by all cases in this suite; the
    // completion logic under test does not depend on cluster state.
    static void SetUpTestSuite()
    {
        member_ = new HazelcastServer{ default_server_factory() };
    }

    static void TearDownTestSuite()
    {
        delete member_;
        member_ = nullptr;
    }

    // Stages the canonical pending response, mirroring notify_response().
    static void set_pending_response(const invocation_ptr& invocation,
                                     const message_ptr& msg)
    {
        invocation->pending_response_.store(
          boost::make_shared<std::shared_ptr<protocol::ClientMessage>>(msg));
    }

    /// Gives the invocation a result, as invoke() does, but sends nothing
    static void set_result(
      const invocation_ptr& invocation,
      const boost::shared_ptr<spi::impl::invocation_result>& result)
    {
        spi::impl::ClientInvocation::set_result(invocation, result);
        // It is given back when the outcome is delivered
        invocation->anchor_->call_id_sequence->force_next();
    }

    static boost::future<protocol::ClientMessage> future_of(
      const invocation_ptr& invocation)
    {
        auto result = spi::impl::make_message_result();
        set_result(invocation, result);
        return spi::impl::future_of(std::move(result));
    }

    /// Runs a function on the thread that delivers the outcome
    class observing_result : public spi::impl::invocation_result
    {
    public:
        explicit observing_result(std::function<void(bool)> f)
          : f_(std::move(f))
        {
        }

        void set_owner(std::shared_ptr<spi::impl::result_owner>) override {}

        bool set_value(const message_ptr&, bool) override
        {
            f_(false);
            return true;
        }

        bool set_exception(const boost::exception_ptr&, bool) override
        {
            f_(true);
            return true;
        }

        void abandon() override {}

    private:
        std::function<void(bool)> f_;
    };

    // Invokes the private complete(); erase=false so we do not touch the
    // invocation registry for this manually created invocation.
    static void complete(const invocation_ptr& invocation,
                         const message_ptr& msg)
    {
        invocation->complete(msg, false);
    }

    // Builds a client whose logger forwards every message (finest and above)
    // into the supplied sink.
    static hazelcast_client make_capturing_client(
      std::mutex& mtx,
      std::vector<captured_log>& sink)
    {
        client_config cfg = get_config();
        cfg.get_logger_config()
          .level(logger::level::finest)
          .handler([&mtx, &sink](const std::string&,
                                 const std::string&,
                                 logger::level lvl,
                                 const std::string& msg) {
              std::lock_guard<std::mutex> g{ mtx };
              sink.emplace_back(lvl, msg);
          });
        return new_client(std::move(cfg)).get();
    }

    static int count_drop_logs(std::mutex& mtx,
                               const std::vector<captured_log>& sink,
                               logger::level lvl)
    {
        std::lock_guard<std::mutex> g{ mtx };
        return static_cast<int>(
          std::count_if(sink.begin(), sink.end(), [lvl](const captured_log& e) {
              return e.first == lvl &&
                     e.second.find("Failed to set the response") !=
                       std::string::npos;
          }));
    }

    // What sending the request does: a response with another id is taken for
    // the one of an earlier attempt
    static void set_correlation_id(const invocation_ptr& invocation, int64_t id)
    {
        invocation->correlation_id_.store(id);
    }

    static void check_response_while_connection_closes(
      hazelcast_client& client,
      const std::function<void(spi::impl::ClientInvocationServiceImpl&,
                               spi::impl::ClientInvocation&)>& end_call);

    static HazelcastServer* member_;
};

HazelcastServer* client_invocation_test::member_ = nullptr;

// A call whose backup never acknowledges ends after the backup timeout, and the
// task that ends it goes on with the next one.
TEST_F(client_invocation_test, backup_timeout_ends_one_call_after_the_other)
{
    for (const bool fail : { false, true }) {
        client_config cfg = get_config();
        cfg.set_property(client_properties::OPERATION_BACKUP_TIMEOUT_MILLIS,
                         "100");
        cfg.set_property(
          client_properties::FAIL_ON_INDETERMINATE_OPERATION_STATE,
          fail ? "true" : "false");
        // Deleted only if the calls end: a shutdown would wait for a task that
        // is blocked.
        auto client = new hazelcast_client(new_client(std::move(cfg)).get());
        spi::ClientContext context{ *client };
        auto& service = context.get_invocation_service();
        auto connection =
          context.get_connection_manager().get_random_connection();
        ASSERT_TRUE(connection);

        // The client itself does not use negative ids
        for (const int64_t id : { -1, -2 }) {
            auto request = protocol::codec::client_ping_encode();
            request.set_correlation_id(id);
            auto invocation = spi::impl::ClientInvocation::create(
              context, request, "ping", connection);
            set_correlation_id(invocation, id);
            auto result = future_of(invocation);
            service.register_invocation(id, invocation);
            invocation->set_send_connection(connection);

            // The response of the primary. A response has its number of backups
            // where a request has the partition id.
            auto response = std::make_shared<protocol::ClientMessage>(
              protocol::codec::client_ping_encode());
            response->set_correlation_id(id);
            response->set_partition_id(1);
            const auto answered = std::chrono::steady_clock::now();
            invocation->notify(response);

            ASSERT_EQ(boost::future_status::ready,
                      result.wait_for(boost::chrono::seconds(30)))
              << "fail " << fail << ", call " << id;
            ASSERT_GE(std::chrono::steady_clock::now() - answered,
                      std::chrono::milliseconds(100));
            if (fail) {
                ASSERT_THROW(result.get(),
                             exception::indeterminate_operation_state);
            } else {
                ASSERT_NO_THROW(result.get());
            }
        }

        // The task has ended after this
        client->shutdown().get();
        ASSERT_FALSE(service.get_invocation(-1));
        ASSERT_FALSE(service.get_invocation(-2));

        // A connection must not outlive its client
        connection.reset();
        delete client;
    }
}

TEST_F(client_invocation_test,
       benign_double_completion_with_same_response_is_logged_at_finest)
{
    std::mutex mtx;
    std::vector<captured_log> logs;
    auto client = make_capturing_client(mtx, logs);

    spi::ClientContext context{ client };
    auto request = protocol::codec::client_ping_encode();
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "ping");
    auto future = future_of(invocation);

    auto response = std::make_shared<protocol::ClientMessage>(
      protocol::codec::client_ping_encode());

    // Reproduce the post-race state: pending_response_ holds the response that
    // both the primary-response and the last-backup-ack paths would complete
    // with, then let both paths complete with that very same message.
    set_pending_response(invocation, response);
    complete(invocation, response); // first completion wins
    complete(invocation, response); // benign duplicate, must not warn

    // The promise was satisfied exactly once with the response.
    ASSERT_EQ(boost::future_status::ready,
              future.wait_for(boost::chrono::seconds(0)));
    ASSERT_NO_THROW(future.get());

    ASSERT_EQ(0, count_drop_logs(mtx, logs, logger::level::warning));
    ASSERT_EQ(1, count_drop_logs(mtx, logs, logger::level::finest));

    client.shutdown().get();
}

TEST_F(client_invocation_test, keeps_a_request_given_by_reference_inside)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };

    auto request = protocol::codec::client_ping_encode();
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "ping");
    auto message = invocation->get_client_message();
    ASSERT_EQ("client.ping", message->get_operation_name());
    ASSERT_EQ(message.get(),
              spi::impl::ClientInvocation::client_message_of(invocation).get());

    // The message is a part of the invocation
    const auto* first_byte = reinterpret_cast<const char*>(invocation.get());
    const auto* message_at = reinterpret_cast<const char*>(message.get());
    ASSERT_GE(message_at, first_byte);
    ASSERT_LT(message_at, first_byte + sizeof(spi::impl::ClientInvocation));

    // so a pointer to the message, such as the one a connection holds while
    // it writes the request, keeps the invocation
    std::weak_ptr<spi::impl::ClientInvocation> watch = invocation;
    invocation.reset();
    ASSERT_FALSE(watch.expired());
    ASSERT_EQ("client.ping", message->get_operation_name());
    message.reset();
    ASSERT_TRUE(watch.expired());

    // A message given as a shared pointer stays where it is
    auto shared = std::make_shared<protocol::ClientMessage>(
      protocol::codec::client_ping_encode());
    const auto* shared_at = shared.get();
    auto second =
      spi::impl::ClientInvocation::create(context, std::move(shared), "ping");
    ASSERT_EQ(shared_at, second->get_client_message().get());
    ASSERT_EQ(shared_at,
              spi::impl::ClientInvocation::client_message_of(second).get());

    client.shutdown().get();
}

// The thread which runs a continuation frees what the calling thread
// allocated, so a call without a value takes one block for both
TEST_F(client_invocation_test, keeps_the_bytes_of_a_short_request_inside)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };

    auto request = protocol::codec::client_ping_encode();
    const auto length = request.get_buffer()[0].size();
    ASSERT_LE(length, protocol::ClientMessage::INLINE_DATA_SIZE);
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "ping");
    auto message = invocation->get_client_message();

    ASSERT_EQ(1U, message->get_buffer().size());
    ASSERT_EQ(length, message->get_buffer()[0].size());
    const auto first_byte = reinterpret_cast<std::uintptr_t>(invocation.get());
    const auto bytes_at =
      reinterpret_cast<std::uintptr_t>(message->get_buffer()[0].data());
    ASSERT_GE(bytes_at, first_byte);
    ASSERT_LT(bytes_at, first_byte + sizeof(spi::impl::ClientInvocation));

    client.shutdown().get();
}

// A retry can come while the request of the attempt before is still in the
// queue of a connection
TEST_F(client_invocation_test, a_call_lends_its_queue_entry_once_at_a_time)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };
    auto request = protocol::codec::client_ping_encode();
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "ping");

    auto* entry = invocation->acquire_write_entry();
    ASSERT_NE(nullptr, entry);
    ASSERT_EQ(nullptr, invocation->acquire_write_entry());
    entry->embedded = true;
    entry->invocation = invocation;
    internal::socket::OutboundEntry::release(entry);
    ASSERT_EQ(entry, invocation->acquire_write_entry());

    // The entry keeps its call
    entry->invocation = invocation;
    std::weak_ptr<spi::impl::ClientInvocation> watch = invocation;
    invocation.reset();
    ASSERT_FALSE(watch.expired());
    internal::socket::OutboundEntry::release(entry);
    ASSERT_TRUE(watch.expired());

    client.shutdown().get();
}

// Requests are written by whichever thread becomes the writer of the
// connection: the caller, or the output thread. The member applies the puts to
// a key in the order they arrive, so each put returns the value of the one
// before it.
TEST_F(client_invocation_test, concurrent_async_puts_keep_their_order)
{
    auto client = new_client(get_config()).get();
    auto map = client.get_map(random_map_name()).get();
    constexpr int threads = 8;
    constexpr int puts = 2000;
    // A member that has just started assigns its partitions at the first call,
    // and refuses the ones which come meanwhile. Retried, they lose their turn.
    for (int t = 0; t < threads; ++t) {
        map->put<int, int>(t, -1).get();
    }
    std::atomic<int> out_of_order{ 0 };
    std::atomic<int> not_ended{ 0 };
    std::vector<std::thread> writers;
    for (int t = 0; t < threads; ++t) {
        writers.emplace_back([&, t]() {
            std::vector<boost::future<boost::optional<int>>> results;
            results.reserve(puts);
            for (int i = 0; i < puts; ++i) {
                results.push_back(map->put<int, int>(t, i));
            }
            for (int i = 0; i < puts; ++i) {
                if (results[i].wait_for(boost::chrono::seconds(60)) !=
                    boost::future_status::ready) {
                    ++not_ended;
                    return;
                }
                if (results[i].get() != boost::make_optional(i - 1)) {
                    ++out_of_order;
                }
            }
        });
    }
    for (auto& w : writers) {
        w.join();
    }
    ASSERT_EQ(0, not_ended);
    ASSERT_EQ(0, out_of_order);
    for (int t = 0; t < threads; ++t) {
        auto value = map->get<int, int>(t).get();
        ASSERT_TRUE(value.has_value());
        ASSERT_EQ(puts - 1, *value) << "key " << t;
    }
    client.shutdown().get();
}

// The response of a call can arrive while notify_connection_closed() fails the
// calls of its connection one by one. If the call still waits for its backup,
// it has to stay registered: the ack is looked up in the registry, and the
// backup timeout goes through it. end_call gets the call that waits, and has
// to complete it.
void
client_invocation_test::check_response_while_connection_closes(
  hazelcast_client& client,
  const std::function<void(spi::impl::ClientInvocationServiceImpl&,
                           spi::impl::ClientInvocation&)>& end_call)
{
    spi::ClientContext context{ client };
    auto& service = context.get_invocation_service();
    auto connection = context.get_connection_manager().get_random_connection();
    ASSERT_TRUE(connection);

    // Two calls in flight on the connection. Negative ids are not used by the
    // client itself.
    const int64_t ids[] = { -1, -2 };
    std::shared_ptr<spi::impl::ClientInvocation> calls[2];
    boost::shared_ptr<observing_result> results[2];
    std::atomic<int> ended[2];
    std::atomic<bool> failed[2];
    for (int i = 0; i < 2; ++i) {
        auto request = protocol::codec::client_ping_encode();
        request.set_correlation_id(ids[i]);
        calls[i] = spi::impl::ClientInvocation::create(
          context, request, "ping", connection);
        calls[i]->correlation_id_.store(ids[i]);
        service.register_invocation(ids[i], calls[i]);
        calls[i]->set_send_connection(connection);
    }
    for (int i = 0; i < 2; ++i) {
        ended[i] = 0;
        failed[i] = false;
        // Runs inside notify_connection_closed(), as soon as this call has
        // failed: the primary of the other call answers, with one backup. It
        // runs at the end of the test for a call that never completed, when
        // the other one may be gone.
        std::weak_ptr<spi::impl::ClientInvocation> other = calls[1 - i];
        const int64_t other_id = ids[1 - i];
        results[i] = boost::make_shared<observing_result>(
          [&ended, &failed, i, other, other_id](bool is_exception) {
              auto response = std::make_shared<protocol::ClientMessage>(
                protocol::codec::client_ping_encode());
              response->set_correlation_id(other_id);
              // a response has its number of backups at this place
              response->set_partition_id(1);
              if (auto call = other.lock()) {
                  call->notify(response);
              }
              failed[i] = is_exception;
              ++ended[i];
          });
        set_result(calls[i], results[i]);
    }

    service.notify_connection_closed(connection, "test");

    // The order of the two calls is not defined
    const int first = ended[0] == 1 ? 0 : 1;
    const int second = 1 - first;
    ASSERT_EQ(1, ended[first]);
    ASSERT_TRUE(failed[first]);
    ASSERT_FALSE(service.get_invocation(ids[first]));

    ASSERT_EQ(0, ended[second]);
    auto waiting = service.get_invocation(ids[second]);
    ASSERT_TRUE(waiting) << "nothing can complete the call any more";

    end_call(service, *waiting);
    ASSERT_EQ(1, ended[second]);
    ASSERT_FALSE(failed[second]);
    ASSERT_FALSE(service.get_invocation(ids[second]));
}

TEST_F(client_invocation_test, a_thread_finds_the_new_connection_of_a_member)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };
    auto& manager = context.get_connection_manager();
    auto member = client.get_cluster().get_members().at(0).get_uuid();
    // This thread has a copy of it from now on
    auto first = manager.get_connection(member);
    ASSERT_TRUE(first);

    first->close("test");
    ASSERT_NE(first, manager.get_connection(member));

    // The client connects again
    auto has_new_one = [&]() {
        auto found = manager.get_connection(member);
        return found && found != first && found->is_alive();
    };
    ASSERT_TRUE_EVENTUALLY(has_new_one());
    first.reset();
    client.shutdown().get();
}

// The lookup gives a thread a handle of its own, which goes away with the next
// change of the connections. A call has to refer to the connection itself.
TEST_F(client_invocation_test,
       a_call_for_one_connection_survives_a_change_of_the_others)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };
    auto& manager = context.get_connection_manager();
    auto request = protocol::codec::client_ping_encode();
    auto invocation = spi::impl::ClientInvocation::create(
      context, request, "ping", manager.get_random_connection());

    HazelcastServer second_member{ default_server_factory() };
    ASSERT_EQ_EVENTUALLY(2U, manager.get_active_connections().size());

    auto result = invocation->invoke();
    ASSERT_EQ(boost::future_status::ready,
              result.wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(result.get());
    client.shutdown().get();
}

TEST_F(client_invocation_test,
       call_answered_while_the_connection_closes_ends_with_the_backup_ack)
{
    auto client = new_client(get_config()).get();
    check_response_while_connection_closes(
      client,
      [](spi::impl::ClientInvocationServiceImpl&,
         spi::impl::ClientInvocation& call) { call.notify_backup(); });
    client.shutdown().get();
}

TEST_F(client_invocation_test,
       call_answered_while_the_connection_closes_ends_with_the_backup_timeout)
{
    auto client = new_client(get_config()).get();
    check_response_while_connection_closes(
      client,
      [](spi::impl::ClientInvocationServiceImpl& service,
         spi::impl::ClientInvocation&) {
          // Every call that waits for a backup is over this timeout
          service.check_backup_timeouts(std::chrono::milliseconds(-1));
      });
    client.shutdown().get();
}

TEST_F(
  client_invocation_test,
  suspicious_double_completion_with_different_response_is_logged_at_warning)
{
    std::mutex mtx;
    std::vector<captured_log> logs;
    auto client = make_capturing_client(mtx, logs);

    spi::ClientContext context{ client };
    auto request = protocol::codec::client_ping_encode();
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "ping");
    auto future = future_of(invocation);

    auto first_response = std::make_shared<protocol::ClientMessage>(
      protocol::codec::client_ping_encode());
    auto different_response = std::make_shared<protocol::ClientMessage>(
      protocol::codec::client_ping_encode());

    set_pending_response(invocation, first_response);
    complete(invocation, first_response); // first completion wins
    complete(invocation,
             different_response); // genuinely conflicting, must warn

    ASSERT_EQ(boost::future_status::ready,
              future.wait_for(boost::chrono::seconds(0)));
    ASSERT_NO_THROW(future.get());

    ASSERT_EQ(1, count_drop_logs(mtx, logs, logger::level::warning));
    ASSERT_EQ(0, count_drop_logs(mtx, logs, logger::level::finest));

    client.shutdown().get();
}

// The writer of a closed connection can still have the request in its queue
// while the call is retried, or be sending it
TEST_F(client_invocation_test,
       a_retry_leaves_the_request_it_sent_before_as_it_is)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };
    // The member does not answer, since nothing is offered to the queue
    auto request = protocol::codec::queue_take_encode("never-offered-to");
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "queue", 0);
    auto result = invocation->invoke();
    auto sent = invocation->get_client_message();
    const auto id = sent->get_correlation_id();

    invocation->notify_exception(
      id, std::make_exception_ptr(exception::io("test", "retry the call")));

    ASSERT_EQ(id, sent->get_correlation_id());
    auto id_of_retry = [&]() {
        return invocation->get_client_message()->get_correlation_id();
    };
    ASSERT_TRUE_EVENTUALLY(id_of_retry() != id);
    ASSERT_EQ(id, sent->get_correlation_id());
    client.shutdown().get();
    ASSERT_THROW(result.get(), exception::hazelcast_client_not_active);
}

// An application may keep the futures it has read
TEST_F(client_invocation_test, get_of_a_future_releases_its_call)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };
    auto request = protocol::codec::client_ping_encode();
    auto invocation = spi::impl::ClientInvocation::create(context, request, "");
    std::weak_ptr<spi::impl::ClientInvocation> watch = invocation;
    auto future = invocation->invoke();
    invocation.reset();
    future.wait();
    ASSERT_FALSE(watch.expired());

    ASSERT_NO_THROW(future.get());

    // The threads of the client may still hold it for a moment
    ASSERT_TRUE_EVENTUALLY(watch.expired());
    client.shutdown().get();
}

TEST_F(client_invocation_test, shutdown_fails_a_call_that_waits_for_a_backup)
{
    auto client = new_client(get_config()).get();
    spi::ClientContext context{ client };
    // The member does not answer, since nothing is offered to the queue
    auto request = protocol::codec::queue_take_encode("never-offered-to");
    auto invocation =
      spi::impl::ClientInvocation::create(context, request, "queue", 0);
    auto result = invocation->invoke();

    // The response of the primary. A response has its number of backups where a
    // request has the partition id. The ack of the backup never arrives.
    auto response = std::make_shared<protocol::ClientMessage>(
      protocol::codec::client_ping_encode());
    response->set_correlation_id(
      invocation->get_client_message()->get_correlation_id());
    response->set_partition_id(1);
    ASSERT_EQ(1, response->get_number_of_backups());
    invocation->notify(response);
    ASSERT_FALSE(result.is_ready());

    client.shutdown().get();

    ASSERT_TRUE(result.is_ready());
    ASSERT_THROW(result.get(), exception::hazelcast_client_not_active);
}

TEST(invocation_registry_test, finds_and_removes_what_was_registered)
{
    spi::impl::invocation_registry<int> registry;
    auto one = std::make_shared<int>(1);
    auto two = std::make_shared<int>(2);

    registry.insert_or_assign(1, one);
    registry.insert_or_assign(2, two);

    ASSERT_EQ(one, registry.get(1));
    ASSERT_EQ(two, registry.get(2));
    ASSERT_EQ(nullptr, registry.get(3));
    ASSERT_EQ(2U, registry.snapshot().size());

    ASSERT_TRUE(registry.erase(1));
    ASSERT_FALSE(registry.erase(1));
    ASSERT_EQ(nullptr, registry.get(1));
    ASSERT_EQ(two, registry.get(2));
    // The registry holds no reference to what was removed
    ASSERT_EQ(1, one.use_count());
}

TEST(invocation_registry_test, keeps_invocations_whose_ids_lead_to_one_slot)
{
    spi::impl::invocation_registry<int> registry;
    // More ids than the registry can have slots, so many share a slot
    constexpr int64_t count = 100000;
    std::vector<std::shared_ptr<int>> values;
    for (int64_t id = 1; id <= count; ++id) {
        values.push_back(std::make_shared<int>(static_cast<int>(id)));
        registry.insert_or_assign(id, values.back());
    }

    ASSERT_EQ(static_cast<std::size_t>(count), registry.snapshot().size());
    for (int64_t id = 1; id <= count; ++id) {
        ASSERT_EQ(values[id - 1], registry.get(id));
    }
    for (int64_t id = 1; id <= count; id += 2) {
        ASSERT_TRUE(registry.erase(id));
    }
    for (int64_t id = 1; id <= count; ++id) {
        ASSERT_EQ(id % 2 == 0 ? values[id - 1] : nullptr, registry.get(id));
    }
    ASSERT_EQ(static_cast<std::size_t>(count / 2), registry.snapshot().size());
    for (int64_t id = 2; id <= count; id += 2) {
        ASSERT_TRUE(registry.erase(id));
    }
    ASSERT_TRUE(registry.snapshot().empty());
    // It goes on after so many
    registry.insert_or_assign(count + 1, values[0]);
    ASSERT_EQ(values[0], registry.get(count + 1));
}

TEST(invocation_registry_test, assigns_an_id_again_where_it_is)
{
    spi::impl::invocation_registry<int> registry;
    auto one = std::make_shared<int>(1);
    auto two = std::make_shared<int>(2);
    auto three = std::make_shared<int>(3);

    // In its slot
    registry.insert_or_assign(1, one);
    registry.insert_or_assign(1, two);
    ASSERT_EQ(two, registry.get(1));
    ASSERT_EQ(1, one.use_count());

    // Next to it, since it leads to the same slot. It stays there when the
    // slot is free, or it would be there twice.
    const int64_t same_slot = 1 + (int64_t(1) << 20);
    registry.insert_or_assign(same_slot, one);
    ASSERT_TRUE(registry.erase(1));
    registry.insert_or_assign(same_slot, three);

    ASSERT_EQ(three, registry.get(same_slot));
    ASSERT_EQ(1, one.use_count());
    ASSERT_EQ(1U, registry.snapshot().size());
    ASSERT_TRUE(registry.erase(same_slot));
    ASSERT_EQ(nullptr, registry.get(same_slot));
    ASSERT_EQ(1, three.use_count());
}

TEST(invocation_registry_test, serves_threads_which_meet_in_one_slot)
{
    spi::impl::invocation_registry<int> registry;
    constexpr int threads = 8;
    constexpr int64_t ids_per_thread = 20000;
    std::atomic<int> failures{ 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            auto value = std::make_shared<int>(t);
            for (int64_t i = 0; i < ids_per_thread; ++i) {
                // More than the registry has slots apart
                auto id = 7 + ((i * threads + t) << 20);
                registry.insert_or_assign(id, value);
                if (registry.get(id) != value || !registry.erase(id) ||
                    registry.get(id)) {
                    ++failures;
                }
            }
            if (value.use_count() != 1) {
                ++failures;
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    ASSERT_EQ(0, failures);
    ASSERT_TRUE(registry.snapshot().empty());
}

TEST(invocation_registry_test, serves_threads_which_register_and_remove)
{
    spi::impl::invocation_registry<int> registry;
    constexpr int threads = 8;
    constexpr int64_t ids_per_thread = 50000;
    std::atomic<int64_t> next_id{ 0 };
    std::atomic<bool> failed{ false };
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&] {
            auto value = std::make_shared<int>(0);
            for (int64_t i = 0; i < ids_per_thread; ++i) {
                auto id = ++next_id;
                registry.insert_or_assign(id, value);
                if (registry.get(id) != value || !registry.erase(id) ||
                    registry.get(id)) {
                    failed = true;
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    ASSERT_FALSE(failed);
    ASSERT_TRUE(registry.snapshot().empty());
}

TEST(outbound_queue_test, hands_the_entries_over_in_the_order_they_were_pushed)
{
    internal::socket::outbound_queue queue;
    internal::socket::OutboundEntry entries[3];

    ASSERT_TRUE(queue.push(&entries[0], &entries[0]));
    ASSERT_FALSE(queue.push(&entries[1], &entries[1]));
    ASSERT_FALSE(queue.push(&entries[2], &entries[2]));

    auto* entry = queue.take_all();
    ASSERT_EQ(&entries[0], entry);
    ASSERT_EQ(&entries[1], entry->next);
    ASSERT_EQ(&entries[2], entry->next->next);
    ASSERT_EQ(nullptr, entry->next->next->next);
    ASSERT_EQ(nullptr, queue.take_all());
}

TEST(outbound_queue_test, takes_several_entries_at_once_in_their_order)
{
    internal::socket::outbound_queue queue;
    internal::socket::OutboundEntry entries[4];
    ASSERT_TRUE(queue.push(&entries[0], &entries[0]));

    entries[2].next = &entries[1];
    ASSERT_FALSE(queue.push(&entries[2], &entries[1]));
    ASSERT_FALSE(queue.push(&entries[3], &entries[3]));

    auto* entry = queue.take_all();
    for (auto& expected : entries) {
        ASSERT_EQ(&expected, entry);
        entry = entry->next;
    }
    ASSERT_EQ(nullptr, entry);
    ASSERT_TRUE(queue.stop_writer());

    entries[1].next = &entries[0];
    ASSERT_TRUE(queue.push(&entries[1], &entries[0]));
    entry = queue.take_all();
    ASSERT_EQ(&entries[0], entry);
    ASSERT_EQ(&entries[1], entry->next);
    ASSERT_EQ(nullptr, entry->next->next);
}

TEST(outbound_queue_test, keeps_the_writer_while_entries_arrive)
{
    internal::socket::outbound_queue queue;
    internal::socket::OutboundEntry entries[3];

    ASSERT_TRUE(queue.push(&entries[0], &entries[0]));
    ASSERT_EQ(&entries[0], queue.take_all());
    // An entry which arrives before the writer stops is the writer's
    ASSERT_FALSE(queue.push(&entries[1], &entries[1]));
    ASSERT_FALSE(queue.stop_writer());
    ASSERT_EQ(&entries[1], queue.take_all());
    ASSERT_TRUE(queue.stop_writer());

    ASSERT_TRUE(queue.push(&entries[2], &entries[2]));
}

TEST(outbound_queue_test, leaves_a_queue_without_writer_as_it_is_when_emptied)
{
    internal::socket::outbound_queue queue;
    internal::socket::OutboundEntry entry;

    // What a thread does which discards the entries of a closed socket
    ASSERT_EQ(nullptr, queue.take_all());

    ASSERT_TRUE(queue.push(&entry, &entry));
}

TEST(outbound_queue_test, loses_no_entry_and_has_one_writer_at_a_time)
{
    constexpr int threads = 8;
    constexpr int entries_per_thread = 20000;
    internal::socket::outbound_queue queue;
    std::vector<std::vector<internal::socket::OutboundEntry>> entries(threads);
    for (auto& of_thread : entries) {
        of_thread =
          std::vector<internal::socket::OutboundEntry>(entries_per_thread);
    }
    std::atomic<int> writers{ 0 };
    std::atomic<bool> two_writers{ false };
    std::atomic<int> taken{ 0 };
    std::atomic<bool> out_of_order{ false };
    std::vector<std::thread> pushers;
    for (int t = 0; t < threads; ++t) {
        pushers.emplace_back([&, t] {
            for (int i = 0; i < entries_per_thread; ++i) {
                auto& entry = entries[t][i];
                if (!queue.push(&entry, &entry)) {
                    continue;
                }
                // This thread is the writer until it stops
                if (writers.fetch_add(1) != 0) {
                    two_writers = true;
                }
                std::vector<std::ptrdiff_t> last(threads, -1);
                do {
                    for (auto* e = queue.take_all(); e; e = e->next) {
                        auto owner = static_cast<int>(
                          std::find_if(
                            entries.begin(),
                            entries.end(),
                            [e](const std::vector<
                                internal::socket::OutboundEntry>& v) {
                                return e >= v.data() && e < v.data() + v.size();
                            }) -
                          entries.begin());
                        auto index = e - entries[owner].data();
                        if (index <= last[owner]) {
                            out_of_order = true;
                        }
                        last[owner] = index;
                        ++taken;
                    }
                    writers.fetch_sub(1);
                    if (queue.stop_writer()) {
                        break;
                    }
                    writers.fetch_add(1);
                } while (true);
            }
        });
    }
    for (auto& pusher : pushers) {
        pusher.join();
    }

    ASSERT_FALSE(two_writers);
    ASSERT_FALSE(out_of_order);
    ASSERT_EQ(threads * entries_per_thread, taken);
}

// A writer leaves plain memory to the next one, as a socket does with its
// batch. Only ThreadSanitizer reports it if push or stop_writer has too weak a
// memory order: the counters of this test must not order the threads either.
// So only a run with ThreadSanitizer can fail for that: the assertions hold
// with the race as well, and no job of the pull request workflow builds with
// -fsanitize=thread.
TEST(outbound_queue_test, a_writer_sees_what_the_one_before_it_left)
{
    constexpr int threads = 4;
    constexpr int entries_per_thread = 20000;
    internal::socket::outbound_queue queue;
    std::vector<std::vector<internal::socket::OutboundEntry>> entries(threads);
    for (auto& of_thread : entries) {
        of_thread =
          std::vector<internal::socket::OutboundEntry>(entries_per_thread);
    }
    // Of the writer
    int writers = 0;
    int taken = 0;
    std::vector<std::thread> pushers;
    for (int t = 0; t < threads; ++t) {
        pushers.emplace_back([&, t] {
            for (auto& entry : entries[t]) {
                if (!queue.push(&entry, &entry)) {
                    continue;
                }
                // Before it takes entries: that orders the threads as well
                ++writers;
                do {
                    for (auto* e = queue.take_all(); e; e = e->next) {
                        ++taken;
                    }
                } while (!queue.stop_writer());
            }
        });
    }
    for (auto& pusher : pushers) {
        pusher.join();
    }

    ASSERT_LE(1, writers);
    ASSERT_EQ(threads * entries_per_thread, taken);
}

/**
 * A socket whose threads never run, so that nobody writes what it is given.
 */
class unwritten_requests_test : public ::testing::Test
{
protected:
    void enqueue(int count)
    {
        for (int i = 0; i < count; ++i) {
            auto message = std::make_shared<protocol::ClientMessage>(
              protocol::codec::client_ping_encode());
            messages_.push_back(message);
            auto* entry = new internal::socket::OutboundEntry;
            entry->message = std::move(message);
            socket_->enqueue_write(nullptr, entry, entry, false);
        }
    }

    bool are_released() const
    {
        return std::all_of(messages_.begin(),
                           messages_.end(),
                           [](const std::weak_ptr<protocol::ClientMessage>& m) {
                               return m.expired();
                           });
    }

    boost::asio::io_context io_;
    boost::asio::ip::tcp::resolver resolver_{ io_ };
    internal::socket::write_threads writers_{ { &io_ } };
    config::socket_options options_;
    std::chrono::milliseconds timeout_{ 1000 };
    std::unique_ptr<internal::socket::TcpSocket> socket_{
        new internal::socket::TcpSocket(io_,
                                        writers_,
                                        address("127.0.0.1", 5701),
                                        options_,
                                        timeout_,
                                        resolver_)
    };
    std::vector<std::weak_ptr<protocol::ClientMessage>> messages_;
};

TEST_F(unwritten_requests_test, are_released_when_the_socket_is_closed)
{
    enqueue(3);
    ASSERT_FALSE(are_released());

    socket_->close();

    ASSERT_TRUE(are_released());
}

TEST_F(unwritten_requests_test, are_released_when_the_socket_ends)
{
    socket_->close();
    // A caller can come later than the close
    enqueue(3);
    ASSERT_FALSE(are_released());

    socket_.reset();

    ASSERT_TRUE(are_released());
}

/**
 * Reports pauses at a clock of its own.
 */
class pause_meter_test : public ::testing::Test
{
protected:
    using meter = internal::socket::pause_meter;
    using us = std::chrono::microseconds;

    /// @return how many of the pauses were allowed, one after the other
    int pause(int count, us length)
    {
        int allowed = 0;
        for (int i = 0; i < count; ++i) {
            if (meter_.allows_pause(now_)) {
                meter_.paused(now_, now_ + length);
                ++allowed;
            }
            now_ += length;
        }
        return allowed;
    }

    meter meter_;
    meter::clock::time_point now_ = meter::clock::now();
};

TEST_F(pause_meter_test, goes_on_while_the_pauses_are_short)
{
    ASSERT_EQ(1000, pause(1000, us(12)));
    ASSERT_EQ(1000, pause(1000, us(25)));
}

TEST_F(pause_meter_test, forgives_a_pause_that_is_long_once)
{
    for (int i = 0; i < 100; ++i) {
        ASSERT_EQ(1, pause(1, std::chrono::milliseconds(5)));
        ASSERT_EQ(50, pause(50, us(12)));
    }
}

TEST_F(pause_meter_test, stops_soon_when_the_timers_of_the_machine_are_late)
{
    auto allowed = pause(100, us(70));
    ASSERT_LT(0, allowed);
    ASSERT_GT(20, allowed);
    ASSERT_FALSE(meter_.allows_pause(now_));

    // It tries again more and more rarely: these are ten minutes
    allowed = 0;
    for (int second = 0; second < 600; ++second) {
        now_ += std::chrono::seconds(1);
        allowed += pause(100, us(70));
    }
    ASSERT_LT(20, allowed);
    ASSERT_GT(400, allowed);
}

TEST_F(pause_meter_test, starts_again_when_the_timers_are_good)
{
    pause(100, us(200));
    ASSERT_FALSE(meter_.allows_pause(now_));

    now_ += std::chrono::seconds(2);
    ASSERT_EQ(1000, pause(1000, us(12)));

    // After a long good time a bad moment stops it for a second only
    now_ += std::chrono::minutes(2);
    pause(100, us(200));
    ASSERT_FALSE(meter_.allows_pause(now_));
    now_ += std::chrono::seconds(1);
    ASSERT_TRUE(meter_.allows_pause(now_));
}

TEST(call_pattern_test, tells_calls_in_flight_from_awaited_ones)
{
    using spi::impl::call_pattern;
    const int64_t second = 1000 * 1000 * 1000;
    // A thread of its own: the pattern is kept per thread
    std::thread([&]() {
        int64_t now = second;
        EXPECT_FALSE(call_pattern::is_one_of_many(now));
        call_pattern::awaited();
        EXPECT_FALSE(call_pattern::is_one_of_many(++now));
        EXPECT_TRUE(call_pattern::is_one_of_many(++now));
        // One of the two is still in flight
        call_pattern::awaited();
        EXPECT_TRUE(call_pattern::is_one_of_many(++now));
        call_pattern::awaited();
        call_pattern::awaited();
        EXPECT_FALSE(call_pattern::is_one_of_many(++now));
        // The outcome of the last call is never read
        EXPECT_FALSE(call_pattern::is_one_of_many(now + second));
    }).join();
}

TEST(sharded_map_test, keeps_one_value_per_key)
{
    util::sharded_map<int, int> map;

    ASSERT_EQ(nullptr, map.put(1, std::make_shared<int>(10)));
    ASSERT_EQ(10, *map.put(1, std::make_shared<int>(11)));

    ASSERT_EQ(11, *map.get(1));
    ASSERT_TRUE(map.contains_key(1));
    ASSERT_EQ(1U, map.size());

    ASSERT_EQ(11, *map.remove(1));
    ASSERT_EQ(nullptr, map.remove(1));
    ASSERT_EQ(nullptr, map.get(1));
    ASSERT_EQ(0U, map.size());
}

/// Removes entries until the value is freed: with many threads that read, not
/// every removal looks for values which nobody uses any more.
static bool
is_freed_by_removals(util::sharded_map<int, int>& map,
                     const std::weak_ptr<int>& value)
{
    for (int i = 0; i < 1000 && !value.expired(); ++i) {
        map.put(-1, std::make_shared<int>(i));
        map.remove(-1);
    }
    return value.expired();
}

TEST(sharded_map_test, keeps_a_removed_value_until_its_reader_is_done)
{
    util::sharded_map<int, int> map;
    map.put(1, std::make_shared<int>(10));
    map.put(2, std::make_shared<int>(20));
    std::weak_ptr<int> removed = map.get(1);
    std::weak_ptr<int> replaced = map.get(2);
    {
        util::read_section section;
        auto* one = map.find(1);
        auto* two = map.find(2);
        ASSERT_EQ(nullptr, map.find(3));

        map.remove(1);
        map.put(2, std::make_shared<int>(21));

        ASSERT_EQ(nullptr, map.find(1));
        ASSERT_EQ(21, **map.find(2));
        ASSERT_FALSE(is_freed_by_removals(map, removed));
        ASSERT_FALSE(is_freed_by_removals(map, replaced));
        ASSERT_EQ(10, **one);
        ASSERT_EQ(20, **two);
    }

    ASSERT_TRUE(is_freed_by_removals(map, removed));
    ASSERT_TRUE(is_freed_by_removals(map, replaced));
}

TEST(sharded_map_test, frees_what_nobody_reads)
{
    util::sharded_map<int, int> map;
    std::weak_ptr<int> values[3];
    for (int i = 0; i < 3; ++i) {
        map.put(i, std::make_shared<int>(i));
        values[i] = map.get(i);
    }

    map.remove(0);
    ASSERT_TRUE(is_freed_by_removals(map, values[0]));
    map.put(1, std::make_shared<int>(11));
    ASSERT_TRUE(is_freed_by_removals(map, values[1]));
    map.clear();
    ASSERT_TRUE(is_freed_by_removals(map, values[2]));
}

/**
 * Threads which have read and stay, as many as a large application has. The
 * more there are, the more rarely a removal looks at what they read.
 */
class idle_readers
{
public:
    explicit idle_readers(int count)
      : reading_(count)
    {
        for (int i = 0; i < count; ++i) {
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

    ~idle_readers()
    {
        stop_.count_down();
        for (auto& thread : threads_) {
            thread.join();
        }
    }

private:
    boost::latch reading_;
    boost::latch stop_{ 1 };
    std::vector<std::thread> threads_;
};

TEST(sharded_map_test, clear_frees_the_values_beside_many_readers)
{
    const int count = 2000;
    idle_readers readers(200);
    util::sharded_map<int, int> map;
    std::vector<std::weak_ptr<int>> values;
    for (int i = 0; i < count; ++i) {
        auto value = std::make_shared<int>(i);
        values.push_back(value);
        map.put(i, std::move(value));
    }

    map.clear();

    auto left =
      std::count_if(values.begin(),
                    values.end(),
                    [](const std::weak_ptr<int>& v) { return !v.expired(); });
    ASSERT_EQ(0, left);
}

TEST(sharded_map_test, removals_beside_many_readers_free_the_values_in_groups)
{
    const int count = 2000;
    idle_readers readers(200);
    util::sharded_map<int, int> map;
    std::vector<std::weak_ptr<int>> values;
    for (int i = 0; i < count; ++i) {
        auto value = std::make_shared<int>(i);
        values.push_back(value);
        map.put(i, std::move(value));
    }

    std::size_t most = 0;
    for (int i = 0; i < count; ++i) {
        map.remove(i);
        most = (std::max)(most,
                          static_cast<std::size_t>(
                            std::count_if(values.begin(),
                                          values.begin() + i + 1,
                                          [](const std::weak_ptr<int>& v) {
                                              return !v.expired();
                                          })));
    }

    // Not each removal looks at 200 threads, and there is no pile
    ASSERT_LT(10U, most);
    ASSERT_GT(500U, most);
}

TEST(sharded_map_test, a_removal_which_frees_now_does_not_wait_for_others)
{
    const int count = 12;
    idle_readers readers(200);
    util::sharded_map<int, int> map;
    std::vector<std::weak_ptr<int>> values;
    for (int i = 0; i < count; ++i) {
        auto value = std::make_shared<int>(i);
        values.push_back(value);
        map.put(i, std::move(value));
    }

    for (int i = 0; i < count - 2; ++i) {
        map.remove(i, true);
        ASSERT_TRUE(values[i].expired());
    }

    // Beside a thread which reads, the value stays for the next removal
    {
        util::read_section section;
        map.remove(count - 2, true);
        ASSERT_FALSE(values[count - 2].expired());
    }
    map.remove(count - 1, true);
    ASSERT_TRUE(values[count - 2].expired());
    ASSERT_TRUE(values[count - 1].expired());
}

TEST(sharded_map_test, is_read_while_other_threads_write)
{
    const int keys = 500;
    util::sharded_map<int, std::vector<int>> map;
    std::atomic<bool> stop{ false };
    std::atomic<int> wrong{ 0 };
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            while (!stop) {
                for (int key = 0; key < keys; ++key) {
                    util::read_section section;
                    auto* found = map.find(key);
                    if (found && (*found)->at(99) != key) {
                        ++wrong;
                    }
                }
            }
        });
    }
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 40 * keys; ++i) {
                int key = (i * 7 + t) % keys;
                if (i % 3) {
                    map.put(key, std::make_shared<std::vector<int>>(100, key));
                } else {
                    map.remove(key);
                }
                if (i % (10 * keys) == 0) {
                    map.clear();
                }
            }
        });
    }
    threads[4].join();
    threads[5].join();
    stop = true;
    for (int t = 0; t < 4; ++t) {
        threads[t].join();
    }

    ASSERT_EQ(0, wrong);
    ASSERT_EQ(map.size(), map.entry_set().size());
}

TEST(removed_objects_test, waits_for_the_sections_which_were_open)
{
    struct counted : public util::removed_objects::object
    {
        explicit counted(int& count)
          : count_(count)
        {
        }
        ~counted() override { ++count_; }
        int& count_;
    };
    boost::promise<void> in_section;
    boost::promise<void> end_section;
    boost::promise<void> in_next_section;
    boost::promise<void> end_thread;
    std::thread reader([&]() {
        {
            util::read_section section;
            {
                util::read_section nested;
            }
            in_section.set_value();
            end_section.get_future().get();
        }
        util::read_section section;
        in_next_section.set_value();
        end_thread.get_future().get();
    });
    int first = 0;
    int others = 0;
    int added = 0;
    {
        util::removed_objects removed;
        auto add = [&](int& count) {
            removed.add(std::unique_ptr<util::removed_objects::object>(
              new counted(count)));
        };
        // Not every call looks at the sections when there are many threads
        auto add_until = [&](const std::function<bool()>& condition) {
            for (int i = 0; i < 1000 && !condition(); ++i) {
                add(others);
                ++added;
            }
            return condition();
        };
        in_section.get_future().get();

        add(first);
        EXPECT_FALSE(add_until([&]() { return first + others > 0; }));

        end_section.set_value();
        in_next_section.get_future().get();
        // The section which is open now began after the first removal
        EXPECT_TRUE(add_until([&]() { return first == 1; }));
        // and before the last ones
        EXPECT_FALSE(add_until([&]() { return others == added; }));

        end_thread.set_value();
        reader.join();
        auto added_before = added;
        EXPECT_TRUE(add_until([&]() { return others >= added_before; }));
    }
    ASSERT_EQ(1, first);
    ASSERT_EQ(added, others);
}

TEST(removed_objects_test, are_freed_by_many_calls_after_a_long_section)
{
    struct counted : public util::removed_objects::object
    {
        explicit counted(int& count)
          : count_(count)
        {
        }
        ~counted() override { ++count_; }
        int& count_;
    };
    const int count = 1000;
    int freed = 0;
    util::removed_objects removed;
    auto add = [&]() {
        removed.add(
          std::unique_ptr<util::removed_objects::object>(new counted(freed)));
    };
    {
        util::read_section section;
        for (int i = 0; i < count; ++i) {
            add();
        }
        ASSERT_EQ(0, freed);
    }

    for (int i = 0; i < count && freed < count; ++i) {
        auto before = freed;
        add();
        ASSERT_GE(before + 10, freed);
    }
    ASSERT_LE(count, freed);

    // Unless there is something large among them
    {
        util::read_section section;
        for (int i = 0; i < count; ++i) {
            add();
        }
    }
    removed.add(
      std::unique_ptr<util::removed_objects::object>(new counted(freed)), true);
    ASSERT_LE(2 * count, freed);
}

TEST(removed_objects_test, takes_the_objects_of_many_threads_at_once)
{
    struct slot : public util::removed_objects::object
    {
        explicit slot(std::atomic<int>& freed)
          : freed_(freed)
        {
        }
        ~slot() override
        {
            is_alive_ = false;
            ++freed_;
        }
        std::atomic<bool> is_alive_{ true };
        std::atomic<int>& freed_;
    };
    const int threads = 8;
    const int count = 20000;
    std::atomic<int> freed{ 0 };
    std::atomic<int> dead_read{ 0 };
    std::atomic<bool> stop{ false };
    // Each call frees several, so these are enough for all that came before
    const int later = threads * count / 4;
    int freed_later = 0;
    {
        // Each thread replaces its slot; the reader goes over them all
        std::array<std::atomic<slot*>, threads> slots;
        for (auto& each : slots) {
            each = new slot(freed);
        }
        util::removed_objects removed;
        std::thread reader([&]() {
            while (!stop) {
                util::read_section section;
                for (auto& each : slots) {
                    if (!each.load()->is_alive_) {
                        ++dead_read;
                    }
                }
            }
        });
        std::vector<std::thread> removers;
        for (int t = 0; t < threads; ++t) {
            removers.emplace_back([&, t]() {
                for (int i = 0; i < count; ++i) {
                    auto* next = new slot(freed);
                    removed.add(std::unique_ptr<util::removed_objects::object>(
                      slots[t].exchange(next)));
                }
            });
        }
        for (auto& remover : removers) {
            remover.join();
        }
        stop = true;
        reader.join();
        // Before this the reader may have kept everything: on a machine with
        // few cores it can lose its core within a section
        for (int i = 0; i < later; ++i) {
            removed.add(
              std::unique_ptr<util::removed_objects::object>(new slot(freed)));
        }
        freed_later = freed;
        for (auto& each : slots) {
            delete each.load();
        }
    }

    ASSERT_EQ(0, dead_read);
    // The calls which found another one at work left their objects to it
    ASSERT_LE(threads * count, freed_later);
    ASSERT_EQ(threads * (count + 1) + later, freed);
}

/**
 * A serialization service, which needs a client. That one never connects.
 */
class offline_serialization : public ::testing::Test
{
protected:
    explicit offline_serialization(
      boost::endian::order order = boost::endian::order::big)
      : client_(new_client(offline_config()).get())
      , config_(serialization_config().set_byte_order(order))
      , service_(config_, spi::ClientContext{ client_ }.get_schema_service())
    {
    }

    ~offline_serialization() override { client_.shutdown().get(); }

private:
    static client_config offline_config()
    {
        client_config config;
        config.get_connection_strategy_config().set_async_start(true);
        config.get_network_config().add_address(address("127.0.0.1", 1));
        return config;
    }

    hazelcast_client client_;
    serialization_config config_;

protected:
    serialization::pimpl::SerializationService service_;
};

class lookup_key_test
  : public offline_serialization
  , public ::testing::WithParamInterface<boost::endian::order>
{
protected:
    lookup_key_test()
      : offline_serialization(GetParam())
    {
    }

    template<typename T>
    void expect_same_as_data(T number)
    {
        auto data = service_.to_data(number);
        serialization::pimpl::lookup_key of_data(data);
        auto of_number = service_.to_lookup_key(number);

        EXPECT_EQ(of_data.hash(), of_number.hash());
        EXPECT_TRUE(of_data.bytes() == of_number.bytes());
        EXPECT_EQ(data, *of_number.to_data());
    }

    static serialization::pimpl::lookup_key key_of(
      const serialization::pimpl::data& data)
    {
        return serialization::pimpl::lookup_key(data);
    }
};

INSTANTIATE_TEST_SUITE_P(byte_orders,
                         lookup_key_test,
                         ::testing::Values(boost::endian::order::big,
                                           boost::endian::order::little));

TEST_P(lookup_key_test, of_a_number_equals_the_one_of_its_data)
{
    for (int64_t number :
         { INT64_C(0), INT64_C(1), INT64_C(-1), INT64_C(0x123456789ABCDEF) }) {
        expect_same_as_data(static_cast<int16_t>(number));
        expect_same_as_data(static_cast<int32_t>(number));
        expect_same_as_data(number);
    }
}

TEST_P(lookup_key_test, compares_every_byte)
{
    // Around the length of the bytes which are compared first
    for (size_t length : { 1, 11, 12, 13, 100 }) {
        const std::string text(length, 'a');
        auto data = service_.to_data(text);
        auto same = service_.to_data(text);
        auto longer = service_.to_data(text + std::string(1, '\0'));
        EXPECT_TRUE(key_of(data).bytes() == key_of(same).bytes());
        EXPECT_FALSE(key_of(data).bytes() == key_of(longer).bytes());
        for (size_t i = 0; i < length; ++i) {
            auto changed = text;
            changed[i] = 'b';
            auto other = service_.to_data(changed);
            EXPECT_FALSE(key_of(data).bytes() == key_of(other).bytes());
        }
    }
}

TEST_P(lookup_key_test, a_stored_key_has_bytes_of_its_own)
{
    using serialization::pimpl::data;
    using serialization::pimpl::stored_key;
    // Around the length of the bytes which the key has in itself
    for (size_t length : { 1, 11, 12, 13, 100 }) {
        auto key =
          std::make_shared<data>(service_.to_data(std::string(length, 'a')));
        auto same = *key;
        auto other = service_.to_data(std::string(length, 'b'));

        std::unique_ptr<stored_key> stored(new stored_key(key));
        ASSERT_EQ(1, key.use_count());
        std::unique_ptr<stored_key> copy(new stored_key(*stored));
        key.reset();
        stored.reset();

        EXPECT_TRUE(copy->equals(key_of(same).bytes()));
        EXPECT_TRUE(copy->equals(std::make_shared<data>(same)));
        EXPECT_FALSE(copy->equals(key_of(other).bytes()));
        EXPECT_EQ(same, *copy->get());
        EXPECT_EQ(same.hash(), copy->get()->hash());
    }
}

class near_cache_store_test
  : public offline_serialization
  , public ::testing::WithParamInterface<config::in_memory_format>
{
protected:
    using data = serialization::pimpl::data;

    near_cache_store_test()
      : near_cache_config_("near-cache", GetParam())
    {
        near_cache_config_.set_eviction_config(
          config::eviction_config().set_size(200).set_eviction_policy(
            config::eviction_policy::LRU));
        using namespace internal::nearcache::impl::store;
        if (GetParam() == config::BINARY) {
            store_.reset(new NearCacheDataRecordStore<data, data, data>(
              "near-cache", near_cache_config_, service_));
        } else {
            store_.reset(new NearCacheObjectRecordStore<data, data, data>(
              "near-cache", near_cache_config_, service_));
        }
        store_->initialize();
    }

    std::shared_ptr<data> shared(int value)
    {
        return std::make_shared<data>(service_.to_data(value));
    }

    config::near_cache_config near_cache_config_;
    std::unique_ptr<internal::nearcache::impl::NearCacheRecordStore<data, data>>
      store_;
};

INSTANTIATE_TEST_SUITE_P(formats,
                         near_cache_store_test,
                         ::testing::Values(config::BINARY, config::OBJECT));

TEST_P(near_cache_store_test, finds_what_get_finds)
{
    store_->put(shared(1), shared(10));

    util::read_section section;
    auto* found = store_->find(service_.to_lookup_key(1));
    ASSERT_NE(nullptr, found);
    ASSERT_EQ(*found, store_->get(shared(1)));
    ASSERT_EQ(nullptr, store_->find(service_.to_lookup_key(2)));
    ASSERT_FALSE(store_->get(shared(2)));

    auto stats = store_->get_near_cache_stats();
    ASSERT_EQ(2, stats->get_hits());
    ASSERT_EQ(2, stats->get_misses());
}

TEST_F(offline_serialization, near_cache_counts_the_hits_of_a_record_for_lfu)
{
    using data = serialization::pimpl::data;
    auto shared = [&](int value) {
        return std::make_shared<data>(service_.to_data(value));
    };
    for (auto policy : { config::LRU, config::LFU }) {
        config::near_cache_config near_cache("near-cache", config::BINARY);
        near_cache.set_eviction_config(
          config::eviction_config().set_size(2).set_eviction_policy(policy));
        internal::nearcache::impl::store::
          NearCacheDataRecordStore<data, data, data>
            store("near-cache", near_cache, service_);
        store.initialize();
        store.put(shared(1), shared(10));
        store.put(shared(2), shared(20));
        for (int key : { 1, 1, 1, 2 }) {
            store.get(shared(key));
        }

        auto hits = store.get_record(shared(1))->get_access_hit();
        ASSERT_EQ(policy == config::LFU ? 3 : 0, hits);
        // An application sees the same with each policy
        ASSERT_EQ(4, store.get_near_cache_stats()->get_hits());

        if (policy == config::LFU) {
            store.do_eviction();
            ASSERT_TRUE(store.get(shared(1)));
            ASSERT_FALSE(store.get(shared(2)));
        }
    }
}

/**
 * A store keeps the bytes of a key, short and long ones in different ways. An
 * eviction and an expiration make a key of them again.
 */
class near_cache_stored_key_test : public offline_serialization
{
protected:
    using data = serialization::pimpl::data;
    using store_type = internal::nearcache::impl::store::
      NearCacheDataRecordStore<data, data, data>;

    std::shared_ptr<data> shared(int number)
    {
        return std::make_shared<data>(service_.to_data(
          std::string(number % 2 ? 40 : 1, 'k') + std::to_string(number)));
    }

    std::unique_ptr<store_type> store_with(int ttl_seconds)
    {
        near_cache_config_.set_time_to_live_seconds(ttl_seconds);
        near_cache_config_.set_eviction_config(
          config::eviction_config().set_size(SIZE).set_eviction_policy(
            config::eviction_policy::LRU));
        std::unique_ptr<store_type> store(
          new store_type("near-cache", near_cache_config_, service_));
        store->initialize();
        return store;
    }

    static constexpr int SIZE = 100;

    config::near_cache_config near_cache_config_{ "near-cache",
                                                  config::BINARY };
};

constexpr int near_cache_stored_key_test::SIZE;

TEST_F(near_cache_stored_key_test, evicts_the_entry_of_the_key)
{
    auto store = store_with(0);
    auto stats = store->get_near_cache_stats();

    for (int i = 0; i < 3 * SIZE; ++i) {
        store->do_eviction_if_required();
        store->put(shared(i), shared(-i));
    }

    ASSERT_EQ(+SIZE, store->size());
    ASSERT_EQ(2 * SIZE, stats->get_evictions());
    ASSERT_EQ(+SIZE, stats->get_owned_entry_count());
    int found = 0;
    for (int i = 0; i < 3 * SIZE; ++i) {
        auto value = store->get(shared(i));
        if (value) {
            ++found;
            ASSERT_EQ(*shared(-i), *value);
        }
    }
    ASSERT_EQ(+SIZE, found);

    // Nothing expires
    store->do_expiration();
    ASSERT_EQ(+SIZE, store->size());
    ASSERT_EQ(0, stats->get_expirations());

    for (int i = 0; i < 3 * SIZE; ++i) {
        store->invalidate(shared(i));
    }
    // What was added for each key and its record was taken off again
    ASSERT_EQ(0, stats->get_owned_entry_memory_cost());
}

TEST_F(near_cache_stored_key_test, expires_the_entry_of_the_key)
{
    auto store = store_with(1);
    auto stats = store->get_near_cache_stats();
    for (int i = 0; i < SIZE; ++i) {
        store->put(shared(i), shared(-i));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    store->do_expiration();

    ASSERT_EQ(0, store->size());
    ASSERT_EQ(+SIZE, stats->get_expirations());
    ASSERT_EQ(0, stats->get_owned_entry_count());
    ASSERT_EQ(0, stats->get_owned_entry_memory_cost());
}

TEST_P(near_cache_store_test, is_read_while_entries_come_and_go)
{
    const int keys = 400;
    std::atomic<bool> stop{ false };
    std::atomic<int> wrong{ 0 };
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            while (!stop) {
                for (int i = 0; i < keys; ++i) {
                    util::read_section section;
                    auto* found = store_->find(service_.to_lookup_key(i));
                    if (found && *service_.to_object<int>(**found) != 2 * i) {
                        ++wrong;
                    }
                }
            }
        });
    }
    std::vector<std::thread> writers;
    for (int t = 0; t < 2; ++t) {
        writers.emplace_back([&, t]() {
            for (int i = 0; i < 5 * keys; ++i) {
                int key = (i * 7 + t) % keys;
                store_->do_eviction_if_required();
                store_->put(shared(key), shared(2 * key));
                if (i % 5 == 0) {
                    store_->invalidate(shared(key));
                }
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    stop = true;
    for (auto& reader : readers) {
        reader.join();
    }

    ASSERT_EQ(0, wrong);
    auto stats = store_->get_near_cache_stats();
    ASSERT_EQ(store_->size(), stats->get_owned_entry_count());
    ASSERT_LT(0, stats->get_evictions());
    // Each writer can add one entry beside the other one
    ASSERT_GE(200 + 2, store_->size());
    store_->clear();
    ASSERT_EQ(0, store_->size());
}

/// For a client that is not known
template<typename T>
static boost::future<T>
ready_future_of_thread(T value)
{
    return spi::impl::ready_future_of_thread(
      std::move(value), std::shared_ptr<util::hz_thread_pool>(), nullptr);
}

TEST(ready_future_test, of_a_thread_do_not_share_their_values)
{
    auto first = ready_future_of_thread(std::string("first"));
    auto second = ready_future_of_thread(std::string("second"));
    ASSERT_TRUE(first.is_ready());
    ASSERT_TRUE(second.is_ready());
    ASSERT_EQ("second", second.get());
    ASSERT_EQ("first", first.get());
    ASSERT_FALSE(second.valid());

    // The state of the second one again
    second = boost::future<std::string>();
    auto third = ready_future_of_thread(std::string("third"));
    ASSERT_TRUE(third.valid());
    auto shared = third.share();
    ASSERT_EQ("third", shared.get());
    ASSERT_EQ("fourth", ready_future_of_thread(std::string("fourth")).get());
    ASSERT_EQ("third", shared.get());
}

TEST(ready_future_test, of_a_thread_takes_a_continuation_each_time)
{
    for (int i = 0; i < 3; ++i) {
        auto next = ready_future_of_thread(i).then(
          boost::launch::sync,
          [](boost::future<int> f) { return f.get() + 1; });
        ASSERT_EQ(i + 1, next.get());
    }
}

TEST(ready_future_test, of_a_thread_is_read_by_another_thread)
{
    for (int i = 0; i < 100; ++i) {
        auto future = ready_future_of_thread(std::to_string(i));
        std::string value;
        std::thread([&value](boost::future<std::string> f) { value = f.get(); },
                    std::move(future))
          .join();
        ASSERT_EQ(std::to_string(i), value);
    }
}

TEST(ready_future_test, has_its_value_and_takes_a_continuation)
{
    auto future = spi::impl::ready_future(7);
    ASSERT_TRUE(future.is_ready());
    ASSERT_EQ(7, future.get());

    auto next = spi::impl::ready_future(7).then(
      boost::launch::sync, [](boost::future<int> f) { return f.get() + 1; });
    ASSERT_EQ(8, next.get());

    auto shared = spi::impl::ready_future(std::string("value")).share();
    ASSERT_EQ("value", shared.get());
    ASSERT_EQ("value", shared.get());
}

TEST(sharded_map_test, iterates_over_every_shard)
{
    const int count = 1000;
    util::sharded_map<int, int> map;
    for (int i = 0; i < count; ++i) {
        map.put(i, std::make_shared<int>(i));
    }

    std::set<int> of_the_set;
    for (const auto& entry : map.entry_set()) {
        of_the_set.insert(entry.first);
    }

    ASSERT_EQ(count, static_cast<int>(map.size()));
    ASSERT_EQ(count, static_cast<int>(of_the_set.size()));

    map.clear();
    ASSERT_EQ(0U, map.size());
    ASSERT_TRUE(map.entry_set().empty());
}

TEST(sharded_map_test, returns_the_entries_with_a_value_that_is_looked_for)
{
    util::sharded_map<int, int> map;
    std::vector<std::shared_ptr<int>> values;
    for (int i = 0; i < 1000; ++i) {
        values.push_back(std::make_shared<int>(i % 10));
        map.put(i, values.back());
    }

    // A shard that has grown may still have its smaller table
    auto wanted_before = values[3].use_count();
    auto other_before = values[4].use_count();

    auto entries = map.entries_with(
      [](const std::shared_ptr<int>& value) { return *value == 3; });

    ASSERT_EQ(100U, entries.size());
    std::set<int> keys;
    for (const auto& entry : entries) {
        ASSERT_EQ(3, entry.first % 10);
        ASSERT_EQ(3, *entry.second);
        keys.insert(entry.first);
    }
    ASSERT_EQ(100U, keys.size());
    // The others were not copied
    ASSERT_EQ(wanted_before + 1, values[3].use_count());
    ASSERT_EQ(other_before, values[4].use_count());
    ASSERT_TRUE(
      map.entries_with([](const std::shared_ptr<int>&) { return false; })
        .empty());
}

TEST(sharded_map_test, counts_the_entries_which_threads_add_and_remove)
{
    const int threads = 8;
    const int keys_per_thread = 5000;
    util::sharded_map<int, int> map;
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < keys_per_thread; ++i) {
                int key = t * keys_per_thread + i;
                map.put(key, std::make_shared<int>(key));
                map.get((key * 7) % (threads * keys_per_thread));
                if (i % 2) {
                    map.remove(key);
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    ASSERT_EQ(static_cast<size_t>(threads * keys_per_thread / 2), map.size());
    ASSERT_EQ(map.size(), map.entry_set().size());
}

namespace {
/// Runs the body on a thread of its own: that has no block when it begins
template<typename Body>
void
on_new_thread(Body body)
{
    std::thread(std::move(body)).join();
}

/// Constructed before its thread has a block, it is destroyed after the thread
/// gave its blocks away
struct allocating_at_thread_end
{
    ~allocating_at_thread_end()
    {
        util::thread_blocks::release(early);
        void* late = util::thread_blocks::allocate(300);
        std::memset(late, 1, 300);
        util::thread_blocks::release(late);
        EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
    }

    void* early{ nullptr };
};

/// What a new thread finds of the blocks of the threads which ended before it
std::size_t
blocks_left_for_a_new_thread()
{
    std::size_t left = 0;
    on_new_thread([&left] {
        // Makes the thread take what the ended threads had
        void* block = util::thread_blocks::allocate(900);
        left = util::thread_blocks::kept_by_this_thread() +
               util::thread_blocks::returned_to_this_thread();
        util::thread_blocks::release(block);
    });
    return left;
}
} // namespace

TEST(thread_blocks_test, a_thread_gets_its_freed_block_again)
{
    on_new_thread([] {
        void* first = util::thread_blocks::allocate(100);
        EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
        util::thread_blocks::release(first);
        EXPECT_EQ(1U, util::thread_blocks::kept_by_this_thread());

        void* second = util::thread_blocks::allocate(100);

        EXPECT_EQ(first, second);
        EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
        util::thread_blocks::release(second);
    });
}

TEST(thread_blocks_test, a_block_is_not_given_to_a_larger_size)
{
    on_new_thread([] {
        void* small = util::thread_blocks::allocate(100);
        util::thread_blocks::release(small);

        void* large = util::thread_blocks::allocate(100 + 64);

        EXPECT_NE(small, large);
        EXPECT_EQ(1U, util::thread_blocks::kept_by_this_thread());
        util::thread_blocks::release(large);
    });
}

TEST(thread_blocks_test, a_block_has_room_for_its_size)
{
    on_new_thread([] {
        const std::size_t largest = util::thread_blocks::MAX_SIZE;
        for (std::size_t size = 1; size <= largest + 70; ++size) {
            // The address sanitizer finds a block which is too short; without
            // it, the bytes of a second block may show that
            auto* first =
              static_cast<unsigned char*>(util::thread_blocks::allocate(size));
            auto* second =
              static_cast<unsigned char*>(util::thread_blocks::allocate(size));
            std::memset(first, 0x5a, size);
            std::memset(second, 0xa5, size);
            EXPECT_EQ(0x5a, first[0]) << size;
            EXPECT_EQ(0x5a, first[size - 1]) << size;
            EXPECT_EQ(0U,
                      reinterpret_cast<std::uintptr_t>(first) %
                        alignof(std::max_align_t))
              << size;
            util::thread_blocks::release(first);
            util::thread_blocks::release(second);
        }
    });
}

TEST(thread_blocks_test, another_thread_hands_a_block_back)
{
    on_new_thread([] {
        void* block = util::thread_blocks::allocate(300);
        on_new_thread([block] {
            util::thread_blocks::release(block);
            EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
        });
        EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
        EXPECT_EQ(1U, util::thread_blocks::returned_to_this_thread());

        void* again = util::thread_blocks::allocate(300);

        EXPECT_EQ(block, again);
        EXPECT_EQ(0U, util::thread_blocks::returned_to_this_thread());
        util::thread_blocks::release(again);
    });
}

TEST(thread_blocks_test, blocks_of_several_sizes_come_back_together)
{
    on_new_thread([] {
        void* small = util::thread_blocks::allocate(100);
        void* medium = util::thread_blocks::allocate(300);
        void* large = util::thread_blocks::allocate(700);
        on_new_thread([=] {
            util::thread_blocks::release(small);
            util::thread_blocks::release(medium);
            util::thread_blocks::release(large);
        });
        EXPECT_EQ(3U, util::thread_blocks::returned_to_this_thread());

        EXPECT_EQ(medium, util::thread_blocks::allocate(300));

        EXPECT_EQ(0U, util::thread_blocks::returned_to_this_thread());
        EXPECT_EQ(2U, util::thread_blocks::kept_by_this_thread());
        EXPECT_EQ(large, util::thread_blocks::allocate(700));
        EXPECT_EQ(small, util::thread_blocks::allocate(100));
        util::thread_blocks::release(small);
        util::thread_blocks::release(medium);
        util::thread_blocks::release(large);
    });
}

TEST(thread_blocks_test, a_thread_keeps_a_bounded_number_of_blocks)
{
    on_new_thread([] {
        const std::size_t limit = util::thread_blocks::MAX_KEPT;
        std::vector<void*> blocks;
        for (std::size_t i = 0; i < limit + 10; ++i) {
            blocks.push_back(util::thread_blocks::allocate(200));
        }

        for (std::size_t i = 0; i < blocks.size(); ++i) {
            util::thread_blocks::release(blocks[i]);
            EXPECT_EQ((std::min)(i + 1, limit),
                      util::thread_blocks::kept_by_this_thread());
        }
    });
}

TEST(thread_blocks_test, other_threads_hand_a_bounded_number_of_blocks_back)
{
    on_new_thread([] {
        const std::size_t limit = util::thread_blocks::MAX_RETURNED;
        const std::size_t kept_limit = util::thread_blocks::MAX_KEPT;
        std::vector<void*> blocks;
        for (std::size_t i = 0; i < limit + 10; ++i) {
            blocks.push_back(util::thread_blocks::allocate(200));
        }
        on_new_thread([&blocks] {
            for (void* each : blocks) {
                util::thread_blocks::release(each);
            }
        });
        EXPECT_EQ(limit, util::thread_blocks::returned_to_this_thread());

        // With what it took, the thread makes room for as many again
        void* taken = util::thread_blocks::allocate(200);
        EXPECT_EQ(0U, util::thread_blocks::returned_to_this_thread());
        EXPECT_EQ((std::min)(limit, kept_limit) - 1,
                  util::thread_blocks::kept_by_this_thread());
        blocks.clear();
        blocks.push_back(taken);
        for (std::size_t i = 0; i < limit + 10; ++i) {
            // Of another size, so that the thread does not use what it keeps
            blocks.push_back(util::thread_blocks::allocate(500));
        }
        on_new_thread([&blocks] {
            for (void* each : blocks) {
                util::thread_blocks::release(each);
            }
        });
        EXPECT_EQ(limit, util::thread_blocks::returned_to_this_thread());
    });
}

TEST(thread_blocks_test, what_comes_back_does_not_add_to_what_a_thread_keeps)
{
    on_new_thread([] {
        const std::size_t limit = util::thread_blocks::MAX_KEPT;
        std::vector<void*> own;
        std::vector<void*> handed_back;
        for (std::size_t i = 0; i < limit; ++i) {
            own.push_back(util::thread_blocks::allocate(200));
        }
        for (int i = 0; i < 20; ++i) {
            handed_back.push_back(util::thread_blocks::allocate(500));
        }
        for (void* each : own) {
            util::thread_blocks::release(each);
        }
        on_new_thread([&handed_back] {
            for (void* each : handed_back) {
                util::thread_blocks::release(each);
            }
        });
        EXPECT_EQ(20U, util::thread_blocks::returned_to_this_thread());

        void* block = util::thread_blocks::allocate(500);

        // Each one took the place of a block of the other size
        EXPECT_EQ(0U, util::thread_blocks::returned_to_this_thread());
        EXPECT_EQ(limit - 1, util::thread_blocks::kept_by_this_thread());
        util::thread_blocks::release(block);
        EXPECT_EQ(limit, util::thread_blocks::kept_by_this_thread());
    });
}

TEST(thread_blocks_test, a_block_above_the_largest_size_is_not_kept)
{
    on_new_thread([] {
        const std::size_t largest = util::thread_blocks::MAX_SIZE;
        void* kept = util::thread_blocks::allocate(largest);
        void* too_large = util::thread_blocks::allocate(largest + 1);
        std::memset(too_large, 1, largest + 1);

        util::thread_blocks::release(too_large);
        EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
        util::thread_blocks::release(kept);
        EXPECT_EQ(1U, util::thread_blocks::kept_by_this_thread());

        void* from_another_thread = util::thread_blocks::allocate(largest + 1);
        on_new_thread([from_another_thread] {
            util::thread_blocks::release(from_another_thread);
        });
        EXPECT_EQ(0U, util::thread_blocks::returned_to_this_thread());
    });
}

TEST(thread_blocks_test, a_block_outlives_the_thread_which_allocated_it)
{
    unsigned char* block = nullptr;
    on_new_thread([&block] {
        block = static_cast<unsigned char*>(util::thread_blocks::allocate(300));
        std::memset(block, 7, 300);
    });
    ASSERT_EQ(7, block[0]);
    ASSERT_EQ(7, block[299]);

    // Nobody waits for it: it is freed and not handed back
    on_new_thread([block] { util::thread_blocks::release(block); });

    ASSERT_EQ(0U, blocks_left_for_a_new_thread());
}

TEST(thread_blocks_test, what_is_freed_late_takes_no_room_of_the_next_thread)
{
    std::vector<void*> blocks;
    on_new_thread([&blocks] {
        const std::size_t limit = util::thread_blocks::MAX_RETURNED;
        for (std::size_t i = 0; i < limit; ++i) {
            blocks.push_back(util::thread_blocks::allocate(300));
        }
    });
    on_new_thread([&blocks] {
        for (void* each : blocks) {
            util::thread_blocks::release(each);
        }
    });

    // The next thread has the lists of the one which ended
    on_new_thread([] {
        void* block = util::thread_blocks::allocate(300);
        EXPECT_EQ(0U, util::thread_blocks::kept_by_this_thread());
        on_new_thread([block] { util::thread_blocks::release(block); });
        EXPECT_EQ(1U, util::thread_blocks::returned_to_this_thread());
    });
}

TEST(thread_blocks_test,
     what_waits_for_an_ended_thread_takes_no_room_of_the_next)
{
    on_new_thread([] {
        const std::size_t limit = util::thread_blocks::MAX_RETURNED;
        std::vector<void*> blocks;
        for (std::size_t i = 0; i < limit; ++i) {
            blocks.push_back(util::thread_blocks::allocate(300));
        }
        on_new_thread([&blocks] {
            for (void* each : blocks) {
                util::thread_blocks::release(each);
            }
        });
        EXPECT_EQ(limit, util::thread_blocks::returned_to_this_thread());
    });

    // That the thread freed them when it ended shows only where leaks are
    // looked for; here, that it no longer counts them
    on_new_thread([] {
        void* block = util::thread_blocks::allocate(300);
        on_new_thread([block] { util::thread_blocks::release(block); });
        EXPECT_EQ(1U, util::thread_blocks::returned_to_this_thread());
    });
}

TEST(thread_blocks_test, blocks_of_an_unused_size_make_room_for_the_others)
{
    on_new_thread([] {
        const std::size_t limit = util::thread_blocks::MAX_KEPT;
        std::vector<void*> unused;
        for (std::size_t i = 0; i < limit; ++i) {
            unused.push_back(util::thread_blocks::allocate(200));
        }
        for (void* each : unused) {
            util::thread_blocks::release(each);
        }
        EXPECT_EQ(limit, util::thread_blocks::kept_by_this_thread());

        // Each block of the other size takes the place of one
        void* first = util::thread_blocks::allocate(500);
        void* second = util::thread_blocks::allocate(500);
        util::thread_blocks::release(first);
        util::thread_blocks::release(second);

        EXPECT_EQ(limit, util::thread_blocks::kept_by_this_thread());
        EXPECT_EQ(second, util::thread_blocks::allocate(500));
        EXPECT_EQ(first, util::thread_blocks::allocate(500));
        EXPECT_EQ(limit - 2, util::thread_blocks::kept_by_this_thread());
        util::thread_blocks::release(first);
        util::thread_blocks::release(second);
    });
}

TEST(thread_blocks_test, a_thread_which_ends_frees_the_blocks_it_has)
{
    on_new_thread([] {
        void* kept = util::thread_blocks::allocate(100);
        void* handed_back = util::thread_blocks::allocate(300);
        util::thread_blocks::release(kept);
        on_new_thread(
          [handed_back] { util::thread_blocks::release(handed_back); });
        EXPECT_EQ(1U, util::thread_blocks::kept_by_this_thread());
        EXPECT_EQ(1U, util::thread_blocks::returned_to_this_thread());
    });

    ASSERT_EQ(0U, blocks_left_for_a_new_thread());
}

TEST(thread_blocks_test, a_new_thread_takes_the_place_of_one_which_ended)
{
    auto have_a_block = [] {
        util::thread_blocks::release(util::thread_blocks::allocate(100));
    };
    on_new_thread(have_a_block);
    const auto before = util::thread_blocks::most_threads();

    for (int i = 0; i < 20; ++i) {
        on_new_thread(have_a_block);
    }
    ASSERT_EQ(before, util::thread_blocks::most_threads());
}

TEST(thread_blocks_test, an_object_of_an_ending_thread_allocates_and_frees)
{
    on_new_thread([] {
        static thread_local allocating_at_thread_end at_end;
        at_end.early = util::thread_blocks::allocate(300);
    });

    ASSERT_EQ(0U, blocks_left_for_a_new_thread());
}

TEST(thread_blocks_test, every_block_has_one_user_while_threads_exchange_them)
{
    struct in_use
    {
        unsigned char* block;
        std::size_t size;
        unsigned char mark;
    };
    const int owners = 4;
    // An owner is a sequence of short threads, so that the lists of a thread
    // which ended go to the next one while other threads still hand blocks
    // back to them. A wrong order there shows as a block with two users only
    // sometimes; the thread sanitizer reports it more often.
    const int threads_per_owner = 300;
    const int blocks_per_thread = 60;
    std::mutex mutex;
    std::vector<in_use> handed_over;
    std::atomic<int> owners_left{ owners };
    std::atomic<int> overwritten{ 0 };
    auto check_and_free = [&overwritten](const in_use& used) {
        for (std::size_t i = 0; i < used.size; ++i) {
            if (used.block[i] != used.mark) {
                ++overwritten;
                break;
            }
        }
        util::thread_blocks::release(used.block);
    };
    auto allocate_and_hand_over = [&](int owner) {
        std::vector<in_use> own;
        for (int i = 0; i < blocks_per_thread; ++i) {
            const std::size_t size = 40 + 64 * ((i + owner) % 5);
            in_use used{ static_cast<unsigned char*>(
                           util::thread_blocks::allocate(size)),
                         size,
                         static_cast<unsigned char>(owner * 50 + i % 50) };
            std::memset(used.block, used.mark, size);
            if (i % 3 == 0) {
                own.push_back(used);
            } else {
                std::lock_guard<std::mutex> lock(mutex);
                handed_over.push_back(used);
            }
            if (own.size() == 8) {
                for (const auto& each : own) {
                    check_and_free(each);
                }
                own.clear();
            }
        }
        for (const auto& each : own) {
            check_and_free(each);
        }
    };
    std::vector<std::thread> threads;
    for (int owner = 0; owner < owners; ++owner) {
        threads.emplace_back([&, owner] {
            for (int i = 0; i < threads_per_owner; ++i) {
                on_new_thread([&, owner] { allocate_and_hand_over(owner); });
            }
            --owners_left;
        });
    }
    for (int i = 0; i < owners; ++i) {
        threads.emplace_back([&] {
            for (;;) {
                std::vector<in_use> taken;
                bool was_last;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    was_last = owners_left == 0;
                    taken.swap(handed_over);
                }
                for (const auto& each : taken) {
                    check_and_free(each);
                }
                if (was_last && taken.empty()) {
                    return;
                }
            }
        });
    }
    for (auto& each : threads) {
        each.join();
    }

    ASSERT_EQ(0, overwritten.load());
    ASSERT_EQ(0U, blocks_left_for_a_new_thread());
    // The lists count again what other threads may hand back
    on_new_thread([] {
        for (int i = 0; i < 8; ++i) {
            void* block = util::thread_blocks::allocate(300);
            on_new_thread([block] { util::thread_blocks::release(block); });
            EXPECT_EQ(1U, util::thread_blocks::returned_to_this_thread());
            EXPECT_EQ(block, util::thread_blocks::allocate(300));
            util::thread_blocks::release(block);
            EXPECT_EQ(block, util::thread_blocks::allocate(300));
            on_new_thread([block] { util::thread_blocks::release(block); });
            EXPECT_EQ(block, util::thread_blocks::allocate(300));
            util::thread_blocks::release(block);
        }
    });
}

namespace {
using near_cache_record =
  internal::nearcache::impl::record::NearCacheDataRecord;

std::unique_ptr<near_cache_record>
create_near_cache_record(int64_t creation_time)
{
    return std::unique_ptr<near_cache_record>(
      new near_cache_record(std::make_shared<serialization::pimpl::data>(),
                            creation_time,
                            near_cache_record::TIME_NOT_SET));
}
} // namespace

TEST(near_cache_record_test, writes_the_access_time_once_a_second)
{
    auto record = create_near_cache_record(10000);
    record->set_access_time(10300);
    ASSERT_EQ(10300, record->get_last_access_time());
    record->set_access_time(11299);
    ASSERT_EQ(10300, record->get_last_access_time());
    record->set_access_time(11300);
    ASSERT_EQ(11300, record->get_last_access_time());

    // The clock was set back
    record->set_access_time(9000);
    ASSERT_EQ(9000, record->get_last_access_time());
}

TEST(near_cache_record_test, is_not_idle_before_its_time)
{
    const int64_t max_idle = 1000;
    auto record = create_near_cache_record(10000);
    // Not read yet
    ASSERT_FALSE(record->is_idle_at(max_idle, 11000));
    ASSERT_TRUE(record->is_idle_at(max_idle, 11001));

    // The second read is not written
    record->set_access_time(10000);
    record->set_access_time(10999);
    ASSERT_FALSE(record->is_idle_at(max_idle, 11999));
    ASSERT_TRUE(record->is_idle_at(max_idle, 12000));

    ASSERT_FALSE(record->is_idle_at(0, 100000));
}

/**
 * A near cache has a record for each of its entries, so a field of the record
 * is memory for every entry: the value, three times and the count of the hits
 * are all that it has beside the pointer of its interface.
 */
TEST(near_cache_record_test, has_no_field_that_nothing_reads)
{
    using data = serialization::pimpl::data;
    namespace record = internal::nearcache::impl::record;
    const auto fields = sizeof(void*) + sizeof(std::shared_ptr<data>) +
                        3 * sizeof(int64_t) + sizeof(int64_t);
    ASSERT_LE(sizeof(record::NearCacheDataRecord), fields);
    ASSERT_LE(sizeof(record::NearCacheObjectRecord<data>), fields);
}

/**
 * Lets the evaluator of a near cache choose among candidates in a given order.
 */
class eviction_evaluator_test : public ::testing::Test
{
protected:
    using data = serialization::pimpl::data;
    using record = internal::nearcache::impl::record::NearCacheDataRecord;
    using base =
      internal::eviction::EvictionCandidate<data, data, data, record>;

    class candidate : public base
    {
    public:
        candidate(int64_t access_time, int64_t expiry_time)
          : record_(std::make_shared<record>(std::make_shared<data>(),
                                             access_time,
                                             expiry_time))
        {
            record_->set_access_time(access_time);
        }

        void keep() override { is_kept_ = true; }

        bool is_kept_{ false };

        std::shared_ptr<data> get_accessor() const override { return nullptr; }
        const std::shared_ptr<record>& get_evictable() const override
        {
            return record_;
        }
        std::shared_ptr<data> get_key() const override { return nullptr; }
        std::shared_ptr<data> get_value() const override { return nullptr; }
        int64_t get_creation_time() const override
        {
            return record_->get_creation_time();
        }
        int64_t get_last_access_time() const override
        {
            return record_->get_last_access_time();
        }
        int64_t get_access_hit() const override
        {
            return record_->get_access_hit();
        }

    private:
        std::shared_ptr<record> record_;
    };

    class candidates
      : public util::Iterable<base>
      , public util::Iterator<base>
    {
    public:
        util::Iterator<base>* iterator() override { return this; }
        bool has_next() override { return next_ < all_.size(); }
        std::shared_ptr<base> next() override { return all_[next_++]; }
        void remove() override {}

        std::vector<std::shared_ptr<base>> all_;
        std::size_t next_{ 0 };
    };

    std::shared_ptr<base> add(int64_t access_time, int64_t expiry_time = NEVER)
    {
        candidates_.all_.push_back(
          std::make_shared<candidate>(access_time, expiry_time));
        return candidates_.all_.back();
    }

    std::shared_ptr<base> evaluate()
    {
        auto evaluator = internal::eviction::EvictionPolicyEvaluatorProvider::
          get_eviction_policy_evaluator<data, data, data, record>(
            config::eviction_config());
        auto chosen = evaluator->evaluate(candidates_);
        return chosen ? chosen->front() : nullptr;
    }

    static constexpr int64_t NEVER = -1;

    candidates candidates_;
};

constexpr int64_t eviction_evaluator_test::NEVER;

TEST_F(eviction_evaluator_test, chooses_the_entry_which_was_not_used_longest)
{
    add(1000);
    auto oldest = add(500);
    add(2000);

    ASSERT_EQ(oldest, evaluate());
}

TEST_F(eviction_evaluator_test, chooses_an_expired_entry_before_an_older_one)
{
    add(500);
    auto expired = add(2000, 1);
    add(1000);

    ASSERT_EQ(expired, evaluate());
}

TEST_F(eviction_evaluator_test, chooses_nothing_without_candidates)
{
    ASSERT_EQ(nullptr, evaluate());
}

TEST_F(eviction_evaluator_test, evicts_after_the_samples_have_ended)
{
    /// Offers the candidates of the test
    struct store
    {
        class samples : public candidates
        {
        public:
            samples(const candidates& from, bool& exist)
              : candidates(from)
              , exist_(exist)
            {
                exist_ = true;
            }
            ~samples() override { exist_ = false; }

        private:
            bool& exist_;
        };

        std::unique_ptr<util::Iterable<base>> sample(int32_t)
        {
            return std::unique_ptr<util::Iterable<base>>(
              new samples(from_, samples_exist_));
        }

        int evict(std::vector<std::shared_ptr<base>>* chosen,
                  internal::eviction::EvictionListener<data, record>*)
        {
            // The samples keep what is removed from being freed
            EXPECT_FALSE(samples_exist_);
            evicted_ = chosen->front();
            // Another thread was faster at first
            return --gone_ < 0 ? 1 : 0;
        }

        const candidates& from_;
        bool samples_exist_;
        std::shared_ptr<base> evicted_;
        int gone_;
    };
    add(1000);
    auto oldest = add(500);
    store from{ candidates_, false, nullptr, 1 };
    auto evaluator = internal::eviction::EvictionPolicyEvaluatorProvider::
      get_eviction_policy_evaluator<data, data, data, record>(
        config::eviction_config());
    internal::eviction::impl::strategy::sampling::
      SamplingBasedEvictionStrategy<data, data, data, record, store>
        strategy;

    ASSERT_EQ(1, strategy.evict(&from, evaluator.get(), nullptr, nullptr));
    ASSERT_EQ(oldest, from.evicted_);
    ASSERT_TRUE(std::static_pointer_cast<candidate>(from.evicted_)->is_kept_);
}

/**
 * Evicts from a store which is nothing but a number of entries.
 */
class eviction_strategy_test : public ::testing::Test
{
protected:
    struct store
    {
        int size;
    };

    class strategy
      : public internal::eviction::impl::strategy::
          AbstractEvictionStrategy<int, int, int, int, store>
    {
    protected:
        int evict_internal(
          store* from,
          internal::eviction::EvictionPolicyEvaluator<int, int, int, int>*,
          internal::eviction::EvictionListener<int, int>*) override
        {
            --from->size;
            return 1;
        }
    };

    class checker : public internal::eviction::EvictionChecker
    {
    public:
        checker(const store& checked, int limit)
          : store_(checked)
          , limit_(limit)
        {
        }

        bool is_eviction_required() const override
        {
            return store_.size >= limit_;
        }

    private:
        const store& store_;
        int limit_;
    };

    int evict()
    {
        return strategy_.evict(&store_, nullptr, &checker_, nullptr);
    }

    strategy strategy_;
    store store_{ 0 };
    checker checker_{ store_, 10 };
};

TEST_F(eviction_strategy_test, makes_room_for_one_entry)
{
    store_.size = 9;
    ASSERT_EQ(0, evict());

    store_.size = 10;
    ASSERT_EQ(1, evict());
    ASSERT_EQ(9, store_.size);
}

TEST_F(eviction_strategy_test, reduces_an_excess_with_each_addition)
{
    store_.size = 15;
    for (int additions = 0; additions < 6; ++additions) {
        evict();
        ++store_.size;
    }

    ASSERT_EQ(10, store_.size);
}

TEST_F(eviction_strategy_test, evicts_once_without_a_checker)
{
    store_.size = 15;

    ASSERT_EQ(1, strategy_.evict(&store_, nullptr, nullptr, nullptr));
    ASSERT_EQ(14, store_.size);
}

/**
 * Takes samples of a map whose values are the numbers of its keys.
 */
class sampleable_map_test : public ::testing::Test
{
protected:
    using data = serialization::pimpl::data;
    using map_type = util::SampleableConcurrentHashMap<data, data, data, int>;

    static std::shared_ptr<data> key_of(int number)
    {
        std::vector<byte> bytes(12);
        std::memcpy(&bytes[0], &number, sizeof(number));
        std::memcpy(&bytes[8], &number, sizeof(number));
        return std::make_shared<data>(std::move(bytes));
    }

    void put(int first, int last)
    {
        for (int i = first; i < last; ++i) {
            map_.put(key_of(i), std::make_shared<int>(i));
        }
    }

    /// @return the numbers of the sampled entries, each one once
    std::set<int> sample(int count) const
    {
        util::read_section section;
        std::set<int> numbers;
        for (const auto& each : map_.get_random_samples(count)) {
            EXPECT_EQ(*key_of(**each.second), *each.first->get());
            EXPECT_TRUE(numbers.insert(**each.second).second);
        }
        return numbers;
    }

    map_type map_{ 10 };
};

TEST_F(sampleable_map_test, takes_every_entry_at_some_time)
{
    const int count = 300;
    put(0, count);

    std::set<int> seen;
    for (int i = 0; i < 2000; ++i) {
        auto picked = sample(15);
        ASSERT_EQ(15U, picked.size());
        seen.insert(picked.begin(), picked.end());
    }
    ASSERT_EQ(count, static_cast<int>(seen.size()));
    ASSERT_EQ(count, static_cast<int>(sample(2 * count).size()));
}

TEST_F(sampleable_map_test, takes_any_entry_first)
{
    const int count = 300;
    const int rounds = 100;
    put(0, count);

    util::read_section section;
    std::map<int, int> first;
    for (int i = 0; i < rounds * count; ++i) {
        ++first[**map_.get_random_samples(15).front().second];
    }
    ASSERT_EQ(count, static_cast<int>(first.size()));
    for (const auto& each : first) {
        EXPECT_GT(3 * rounds, each.second) << "entry " << each.first;
    }
}

TEST_F(sampleable_map_test, new_threads_take_different_samples)
{
    put(0, 1000);

    std::set<int> seen;
    for (int i = 0; i < 50; ++i) {
        // Each one probably gets the id of the one before
        std::thread([&]() {
            auto picked = sample(1);
            seen.insert(picked.begin(), picked.end());
        }).join();
    }
    ASSERT_LT(25U, seen.size());
}

TEST_F(sampleable_map_test, keeps_the_bytes_of_a_key_and_not_its_data)
{
    // Longer than the bytes which an entry has in itself
    auto long_key_of = [](int number) {
        std::vector<byte> bytes(60, static_cast<byte>(number % 7));
        std::memcpy(&bytes[40], &number, sizeof(number));
        return std::make_shared<data>(std::move(bytes));
    };
    const int count = 500;
    for (int i = 0; i < count; ++i) {
        auto key = i % 2 ? key_of(i) : long_key_of(i);
        map_.put(key, std::make_shared<int>(i));
        ASSERT_EQ(1, key.use_count());
    }

    // The shards have grown meanwhile, which copies the entries
    for (int i = 0; i < count; ++i) {
        auto found = map_.get(i % 2 ? key_of(i) : long_key_of(i));
        ASSERT_TRUE(found);
        ASSERT_EQ(i, *found);
    }
    ASSERT_FALSE(map_.get(long_key_of(1)));
    auto entries = map_.entry_set();
    ASSERT_EQ(static_cast<size_t>(count), entries.size());
    for (const auto& entry : entries) {
        auto number = *entry.second;
        ASSERT_EQ(*(number % 2 ? key_of(number) : long_key_of(number)),
                  *entry.first);
    }
    for (int i = 0; i < count; i += 2) {
        ASSERT_EQ(i, *map_.remove(long_key_of(i)));
    }
    ASSERT_EQ(static_cast<size_t>(count / 2), map_.size());
}

TEST_F(sampleable_map_test, takes_only_what_is_left)
{
    ASSERT_TRUE(sample(15).empty());
    put(0, 1000);
    for (int i = 5; i < 1000; ++i) {
        map_.remove(key_of(i));
    }

    ASSERT_EQ((std::set<int>{ 0, 1, 2, 3, 4 }), sample(15));
    ASSERT_TRUE(sample(0).empty());
    ASSERT_THROW(map_.get_random_samples(-1), exception::illegal_argument);

    map_.clear();
    ASSERT_TRUE(sample(15).empty());
}

TEST_F(sampleable_map_test, is_sampled_while_entries_come_and_go)
{
    const int keys = 400;
    std::atomic<bool> stop{ false };
    std::atomic<int> wrong{ 0 };
    std::vector<std::thread> samplers;
    for (int t = 0; t < 4; ++t) {
        samplers.emplace_back([&]() {
            while (!stop) {
                util::read_section section;
                for (const auto& each : map_.get_random_samples(15)) {
                    if (!(*key_of(**each.second) == *each.first->get())) {
                        ++wrong;
                    }
                }
            }
        });
    }
    std::vector<std::thread> writers;
    for (int t = 0; t < 2; ++t) {
        writers.emplace_back([&, t]() {
            for (int i = 0; i < 40 * keys; ++i) {
                int key = (i * 7 + t) % keys;
                if (i % 3) {
                    map_.put(key_of(key), std::make_shared<int>(key));
                } else {
                    map_.remove(key_of(key));
                }
                if (i % (10 * keys) == 0) {
                    map_.clear();
                }
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    stop = true;
    for (auto& sampler : samplers) {
        sampler.join();
    }

    ASSERT_EQ(0, wrong);
}

TEST(striped_counter_test, sums_what_every_thread_added)
{
    const int threads = 40;
    const int increments = 20000;
    util::striped_counter counter;
    counter.set(5);
    boost::barrier start(threads);
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&]() {
            start.wait();
            for (int i = 0; i < increments; ++i) {
                counter.increment();
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    ASSERT_EQ(threads * increments + 5, counter.sum());

    counter.set(0);
    ASSERT_EQ(0, counter.sum());
}

/**
 * Delivers an outcome again and again, as long as it is refused.
 * @return whether it was accepted: a thread waits for it or took it
 */
template<typename F>
bool
is_accepted_in_time(F deliver)
{
    for (int i = 0; i < 30 * 1000; ++i) {
        if (deliver()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

/**
 * As is_accepted_in_time. An outcome that no thread took in that time is
 * delivered as the user executor does it, so that a thread which waits for it
 * ends: the test then fails, where it would wait for ever.
 * @param deliver called with may_block
 */
template<typename F>
bool
is_accepted_or_delivered(F deliver)
{
    if (is_accepted_in_time([&] { return deliver(false); })) {
        return true;
    }
    deliver(true);
    return false;
}

/**
 * Stands for the user executor that gets to an outcome late: it calls the
 * function if the test thread still waits after the limit. A test whose thread
 * should have taken the outcome itself then fails, where it would wait for
 * ever.
 */
class late_delivery
{
public:
    template<typename F>
    explicit late_delivery(F deliver)
      : thread_([this, deliver]() {
          std::unique_lock<std::mutex> lock(mutex_);
          if (!ended_.wait_for(lock, std::chrono::seconds(30), [this] {
                  return has_ended_;
              })) {
              was_needed_ = true;
              lock.unlock();
              deliver();
          }
      })
    {
    }

    ~late_delivery() { was_needed(); }

    /// Ends the wait.
    /// @return whether the function was called
    bool was_needed()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            has_ended_ = true;
        }
        ended_.notify_one();
        if (thread_.joinable()) {
            thread_.join();
        }
        return was_needed_;
    }

private:
    std::mutex mutex_;
    std::condition_variable ended_;
    bool has_ended_{ false };
    bool was_needed_{ false };
    // The last member: the thread uses the others
    std::thread thread_;
};

/// Leaves the continuation to a user thread: a get() alone would run it
template<typename T>
T
value_without_reader(boost::future<T> of_continuation)
{
    of_continuation.wait();
    return of_continuation.get();
}

/// Keeps the only thread of a pool busy as long as it lives
class busy_pool
{
public:
    explicit busy_pool(util::hz_thread_pool& pool)
    {
        auto is_busy = std::make_shared<boost::latch>(1);
        auto go = go_;
        pool.submit([is_busy, go]() {
            is_busy->count_down();
            go->wait();
        });
        is_busy->wait();
    }

    ~busy_pool() { release(); }

    void release()
    {
        if (!is_released_.exchange(true)) {
            go_->count_down();
        }
    }

private:
    std::shared_ptr<boost::latch> go_ = std::make_shared<boost::latch>(1);
    std::atomic<bool> is_released_{ false };
};

/**
 * Completes a result the way the client does, without a member.
 */
class decoded_invocation_result_test : public ::testing::Test
{
protected:
    using decoder_t = std::function<int(protocol::ClientMessage&)>;

    static boost::shared_ptr<
      spi::impl::decoded_invocation_result<int, decoder_t>>
    make_result(decoder_t decoder, std::shared_ptr<util::lifetime_guard> guard)
    {
        return spi::impl::make_decoded_result<int, decoder_t>(
          std::move(decoder), std::move(guard));
    }

    std::shared_ptr<util::lifetime_guard> guard_ =
      std::make_shared<util::lifetime_guard>();
    /// For a result beside others: its thread may still read the message
    static std::shared_ptr<protocol::ClientMessage> new_response()
    {
        return std::make_shared<protocol::ClientMessage>(
          protocol::codec::client_ping_encode());
    }

    std::shared_ptr<protocol::ClientMessage> response_ = new_response();
};

TEST_F(decoded_invocation_result_test,
       decodes_on_the_thread_which_reads_the_value)
{
    int calls = 0;
    auto result =
      make_result([&](protocol::ClientMessage&) { return ++calls; }, guard_);
    auto future = spi::impl::future_of(result);

    ASSERT_TRUE(result->set_value(response_, false));
    ASSERT_TRUE(future.is_ready());
    ASSERT_EQ(0, calls);

    ASSERT_EQ(1, future.get());
}

TEST_F(decoded_invocation_result_test, decodes_a_shared_future_once)
{
    int calls = 0;
    auto result =
      make_result([&](protocol::ClientMessage&) { return ++calls; }, guard_);
    auto future = spi::impl::future_of(result).share();

    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_EQ(1, future.get());
    ASSERT_EQ(1, future.get());
    ASSERT_EQ(1, calls);
}

TEST_F(decoded_invocation_result_test,
       does_not_decode_a_value_read_after_the_client_is_gone)
{
    int calls = 0;
    auto result =
      make_result([&](protocol::ClientMessage&) { return ++calls; }, guard_);
    auto future = spi::impl::future_of(result);
    ASSERT_TRUE(result->set_value(response_, false));

    guard_->close();

    ASSERT_THROW(future.get(), exception::hazelcast_client_not_active);
    ASSERT_EQ(0, calls);
}

TEST(lifetime_guard_test, close_waits_for_a_thread_that_is_inside)
{
    util::lifetime_guard guard;
    ASSERT_TRUE(guard.enter());
    std::atomic<bool> has_returned{ false };
    std::thread owner([&] {
        guard.close();
        has_returned = true;
    });
    // Nobody enters any more as soon as the owner has said that it closes
    ASSERT_TRUE_EVENTUALLY(guard.is_closed());
    ASSERT_FALSE(guard.enter());

    // Time for a close that does not wait to return
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const bool returned_too_early = has_returned;
    guard.leave();
    owner.join();

    ASSERT_FALSE(returned_too_early);
}

TEST_F(decoded_invocation_result_test, completes_a_future_without_continuation)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result);

    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_TRUE(future.is_ready());
    ASSERT_EQ(7, future.get());
}

TEST_F(decoded_invocation_result_test, does_not_run_a_continuation_unless_asked)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    std::atomic<int> calls{ 0 };
    auto future = spi::impl::future_of(result).then(boost::launch::sync,
                                                    [&](boost::future<int> f) {
                                                        ++calls;
                                                        return f.get() + 1;
                                                    });

    ASSERT_FALSE(result->set_value(response_, false));
    ASSERT_EQ(0, calls);
    ASSERT_FALSE(future.is_ready());

    ASSERT_TRUE(result->set_value(response_, true));
    ASSERT_EQ(1, calls);
    ASSERT_EQ(8, future.get());
}

TEST_F(decoded_invocation_result_test, wakes_a_thread_which_waits_for_the_value)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result);
    std::atomic<bool> reading{ false };
    int value = 0;
    std::thread reader([&] {
        reading = true;
        value = future.get();
    });
    while (!reading) {
        std::this_thread::yield();
    }
    // Lets the reader fall asleep in most runs
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    ASSERT_TRUE(result->set_value(response_, false));

    reader.join();
    ASSERT_EQ(7, value);
}

TEST_F(decoded_invocation_result_test,
       wakes_all_threads_which_wait_for_a_shared_value)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result).share();
    std::atomic<int> reading{ 0 };
    std::atomic<int> sum{ 0 };
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&, future] {
            ++reading;
            sum += future.get();
        });
    }
    while (reading != 4) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    ASSERT_TRUE(result->set_value(response_, false));

    for (auto& reader : readers) {
        reader.join();
    }
    ASSERT_EQ(28, sum);
}

TEST_F(decoded_invocation_result_test, wakes_a_waiting_thread_with_an_exception)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result);
    std::atomic<bool> reading{ false };
    std::atomic<bool> failed{ false };
    std::thread reader([&] {
        reading = true;
        try {
            future.get();
        } catch (std::runtime_error&) {
            failed = true;
        }
    });
    while (!reading) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    ASSERT_TRUE(result->set_exception(
      boost::copy_exception(std::runtime_error("failed")), false));

    reader.join();
    ASSERT_TRUE(failed);
}

TEST_F(decoded_invocation_result_test,
       wakes_a_waiting_thread_when_the_result_is_abandoned)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result);
    std::atomic<bool> reading{ false };
    std::atomic<bool> broken{ false };
    std::thread reader([&] {
        reading = true;
        try {
            future.get();
        } catch (boost::broken_promise&) {
            broken = true;
        }
    });
    while (!reading) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    result->abandon();

    reader.join();
    ASSERT_TRUE(broken);
}

TEST_F(decoded_invocation_result_test,
       wakes_a_boost_thread_which_waits_for_the_value)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result);
    std::atomic<bool> reading{ false };
    int value = 0;
    // A boost thread can be interrupted, so it waits on the condition variable
    boost::thread reader([&] {
        reading = true;
        value = future.get();
    });
    while (!reading) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    ASSERT_TRUE(result->set_value(response_, false));

    reader.join();
    ASSERT_EQ(7, value);
}

TEST_F(decoded_invocation_result_test, wakes_a_thread_in_wait_for_any)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    auto future = spi::impl::future_of(result);
    boost::promise<int> never;
    auto other = never.get_future();
    // The index of the future that it found ready
    std::atomic<int> found{ -1 };
    std::thread waiter(
      [&] { found = static_cast<int>(boost::wait_for_any(future, other)); });
    // Boost waits on a condition variable of its own, which it gives to each
    // of the futures
    bool is_waiting = false;
    for (int i = 0; i < 30 * 1000 && !is_waiting; ++i) {
        {
            boost::lock_guard<boost::mutex> lock(result->mutex);
            is_waiting = !result->external_waiters.empty();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    EXPECT_TRUE(result->set_value(response_, false));
    for (int i = 0; i < 30 * 1000 && found < 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const int found_by_itself = found;
    // Wakes it in any case
    never.set_value(0);
    waiter.join();

    ASSERT_TRUE(is_waiting);
    ASSERT_EQ(0, found_by_itself);
}

TEST_F(decoded_invocation_result_test,
       keeps_the_outcome_if_abandoned_while_a_thread_decodes)
{
    // The invocation goes away when it has delivered, and abandons the result
    boost::shared_ptr<spi::impl::invocation_result> result;
    auto decode = [&result](protocol::ClientMessage&) {
        result->abandon();
        return 7;
    };
    auto decoded = spi::impl::make_decoded_result<int>(
      spi::impl::caller_changer<decltype(decode)>{ decode }, guard_);
    result = decoded;
    auto future = spi::impl::future_of(std::move(decoded));

    ASSERT_TRUE(result->set_value(response_, true));

    ASSERT_EQ(7, future.get());
}

TEST_F(decoded_invocation_result_test,
       keeps_the_outcome_if_abandoned_before_the_reader_wakes_up)
{
    for (int round = 0; round < 100; ++round) {
        auto fill = [](protocol::ClientMessage&) { return 7; };
        auto decoded = spi::impl::make_decoded_result<int>(
          spi::impl::caller_changer<decltype(fill)>{ fill }, guard_);
        boost::shared_ptr<spi::impl::invocation_result> result = decoded;
        auto future = spi::impl::future_of(std::move(decoded));
        // 7, or 0 for a broken promise
        std::atomic<int> value{ -1 };
        std::thread reader([&] {
            try {
                value = future.get();
            } catch (boost::broken_promise&) {
                value = 0;
            }
        });

        // Lets the reader fall asleep in most rounds: then the outcome is
        // promised to it, and it has not woken up when the result is abandoned
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const bool accepted = is_accepted_or_delivered([&](bool may_block) {
            return result->set_value(response_, may_block);
        });
        result->abandon();
        reader.join();

        ASSERT_TRUE(accepted);
        ASSERT_EQ(7, value);
    }
}

TEST_F(decoded_invocation_result_test, passes_on_an_exception_of_the_decoder)
{
    auto result = make_result(
      [](protocol::ClientMessage&) -> int {
          BOOST_THROW_EXCEPTION(
            exception::hazelcast_serialization("decoder", "bad response"));
      },
      guard_);
    auto future = spi::impl::future_of(result);

    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_THROW(future.get(), exception::hazelcast_serialization);
}

TEST_F(decoded_invocation_result_test,
       does_not_run_a_continuation_for_an_exception_unless_asked)
{
    auto result =
      make_result([](protocol::ClientMessage&) { return 7; }, guard_);
    std::atomic<int> calls{ 0 };
    auto future = spi::impl::future_of(result).then(boost::launch::sync,
                                                    [&](boost::future<int> f) {
                                                        ++calls;
                                                        return f.get();
                                                    });
    auto exception = boost::copy_exception(std::runtime_error("failed"));

    ASSERT_FALSE(result->set_exception(exception, false));
    ASSERT_EQ(0, calls);

    ASSERT_TRUE(result->set_exception(exception, true));
    ASSERT_EQ(1, calls);
    ASSERT_THROW(future.get(), std::runtime_error);
}

/**
 * A thread reads the value of a continuation before the outcome is there.
 */
class continuation_reader_test : public decoded_invocation_result_test
{
protected:
    using result_ptr =
      boost::shared_ptr<spi::impl::decoded_invocation_result<int, decoder_t>>;

    continuation_reader_test()
      : result_(make_result([](protocol::ClientMessage&) { return 7; }, guard_))
    {
    }

    /**
     * A reader takes its continuation off the result right before it waits.
     * @return whether no more than the count are left within two minutes
     */
    static bool continuations_left(const result_ptr& result, std::size_t count)
    {
        auto deadline =
          std::chrono::steady_clock::now() + std::chrono::minutes(2);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                boost::lock_guard<boost::mutex> lock(result->mutex);
                if (result->continuations.size() <= count) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    /// A thread which ends even if the test failed before the delivery
    template<typename Thread>
    class joined
    {
    public:
        template<typename F>
        joined(result_ptr result, F f)
          : result_(std::move(result))
          , thread_(std::move(f))
        {
        }

        joined(joined&&) = default;

        ~joined() { join(); }

        void join()
        {
            if (thread_.joinable()) {
                // Does nothing if there is an outcome
                result_->abandon();
                thread_.join();
            }
        }

        Thread& get() { return thread_; }

    private:
        result_ptr result_;
        Thread thread_;
    };

    boost::future<int> attach(const result_ptr& result)
    {
        return spi::impl::future_of(result).then(
          boost::launch::sync, [this](boost::future<int> f) {
              ++calls_;
              ran_on_ = std::this_thread::get_id();
              return f.get() + 1;
          });
    }

    void read(boost::future<int>& future)
    {
        reader_ = std::this_thread::get_id();
        try {
            value_ = future.get();
        } catch (boost::thread_interrupted&) {
            interrupted_ = true;
        } catch (boost::broken_promise&) {
            broken_ = true;
        } catch (std::runtime_error&) {
            failed_ = true;
        }
    }

    /// Delivers the response as soon as the reader waits
    joined<std::thread> respond(const result_ptr& result)
    {
        return { result, [this, result]() {
                    EXPECT_TRUE(continuations_left(result, 0));
                    EXPECT_TRUE(result->set_value(response_, false));
                } };
    }

    result_ptr result_;
    std::atomic<int> calls_{ 0 };
    std::thread::id ran_on_;
    std::thread::id reader_;
    int value_{ 0 };
    bool interrupted_{ false };
    bool broken_{ false };
    bool failed_{ false };
};

TEST_F(continuation_reader_test, runs_the_continuation_itself)
{
    auto future = attach(result_);
    joined<std::thread> reader(result_, [&] { read(future); });
    ASSERT_TRUE(continuations_left(result_, 0));

    ASSERT_TRUE(result_->set_value(response_, false));

    reader.join();
    ASSERT_EQ(8, value_);
    ASSERT_EQ(1, calls_);
    ASSERT_EQ(reader_, ran_on_);
}

TEST_F(continuation_reader_test, runs_the_continuation_on_a_boost_thread)
{
    auto future = attach(result_);
    joined<boost::thread> reader(result_, [&] { read(future); });
    ASSERT_TRUE(continuations_left(result_, 0));

    ASSERT_TRUE(result_->set_value(response_, false));

    reader.join();
    ASSERT_EQ(8, value_);
    ASSERT_EQ(1, calls_);
    ASSERT_EQ(reader_, ran_on_);
}

TEST_F(continuation_reader_test, gets_the_exception_of_the_call)
{
    auto future = attach(result_);
    joined<std::thread> reader(result_, [&] { read(future); });
    ASSERT_TRUE(continuations_left(result_, 0));

    ASSERT_TRUE(result_->set_exception(
      boost::copy_exception(std::runtime_error("failed")), false));

    reader.join();
    ASSERT_TRUE(failed_);
    ASSERT_EQ(1, calls_);
}

TEST_F(continuation_reader_test, wakes_up_when_the_result_is_abandoned)
{
    auto future = attach(result_);
    joined<std::thread> reader(result_, [&] { read(future); });
    ASSERT_TRUE(continuations_left(result_, 0));

    result_->abandon();

    reader.join();
    ASSERT_TRUE(broken_);
    ASSERT_EQ(1, calls_);
}

TEST_F(continuation_reader_test, leaves_the_continuation_when_interrupted)
{
    auto future = attach(result_);
    joined<boost::thread> reader(result_, [&] { read(future); });
    ASSERT_TRUE(continuations_left(result_, 0));
    reader.get().interrupt();
    reader.get().join();
    ASSERT_TRUE(interrupted_);
    ASSERT_EQ(0, calls_);

    ASSERT_FALSE(result_->set_value(response_, false));
    ASSERT_TRUE(result_->set_value(response_, true));

    ASSERT_EQ(1, calls_);
    ASSERT_EQ(std::this_thread::get_id(), ran_on_);
}

TEST_F(continuation_reader_test, comes_between_the_two_calls_of_a_delivery)
{
    auto future = attach(result_);
    ASSERT_FALSE(result_->set_value(response_, false));
    joined<std::thread> reader(result_, [&] { read(future); });
    ASSERT_TRUE(continuations_left(result_, 0));

    ASSERT_TRUE(result_->set_value(response_, true));

    reader.join();
    ASSERT_EQ(8, value_);
    ASSERT_EQ(1, calls_);
    ASSERT_EQ(reader_, ran_on_);
}

TEST_F(continuation_reader_test, a_wait_with_a_limit_runs_no_continuation)
{
    auto future = attach(result_);

    ASSERT_EQ(boost::future_status::timeout,
              future.wait_for(boost::chrono::milliseconds(10)));
    ASSERT_FALSE(result_->set_value(response_, false));
    ASSERT_EQ(0, calls_);

    ASSERT_TRUE(result_->set_value(response_, true));
    ASSERT_EQ(boost::future_status::ready,
              future.wait_for(boost::chrono::milliseconds(10)));
    ASSERT_EQ(8, future.get());
}

TEST_F(continuation_reader_test, gets_what_the_continuation_throws)
{
    auto future = spi::impl::future_of(result_).then(
      boost::launch::sync, [](boost::future<int> f) -> int {
          f.get();
          throw std::runtime_error("continuation");
      });
    auto responder = respond(result_);

    ASSERT_THROW(future.get(), std::runtime_error);
}

TEST_F(continuation_reader_test, shows_the_continuation_a_failure_to_decode)
{
    auto fails = [](protocol::ClientMessage&) -> int {
        throw std::runtime_error("bad response");
    };
    auto attach_to = [](const result_ptr& result) {
        return spi::impl::future_of(result).then(
          boost::launch::sync,
          [](boost::future<int> f) { return f.has_exception(); });
    };
    // Run by the thread which delivers the response, and by the reader
    auto result = make_result(fails, guard_);
    auto without_reader = attach_to(result);
    ASSERT_TRUE(result->set_value(response_, true));
    ASSERT_TRUE(without_reader.get());

    result = make_result(fails, guard_);
    auto with_reader = attach_to(result);
    auto responder = respond(result);
    ASSERT_TRUE(with_reader.get());
}

TEST_F(continuation_reader_test, shows_a_late_continuation_a_failure_to_decode)
{
    auto result = make_result(
      [](protocol::ClientMessage&) -> int {
          throw std::runtime_error("bad response");
      },
      guard_);
    auto future = spi::impl::future_of(result);
    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_TRUE(future
                  .then(boost::launch::sync,
                        [](boost::future<int> f) { return f.has_exception(); })
                  .get());
}

TEST_F(continuation_reader_test, then_decodes_only_for_what_it_runs_itself)
{
    // The proxy of a CP semaphore waits for a request in its decoder
    std::atomic<int> decoded{ 0 };
    std::thread::id decoded_on;
    auto make_ready = [&] {
        auto result = make_result(
          [&](protocol::ClientMessage&) {
              ++decoded;
              decoded_on = std::this_thread::get_id();
              return 7;
          },
          guard_);
        EXPECT_TRUE(result->set_value(new_response(), false));
        return spi::impl::future_of(result);
    };
    auto me = std::this_thread::get_id();

    auto sync = make_ready().then(boost::launch::sync,
                                  [](boost::future<int> f) { return f.get(); });
    ASSERT_EQ(1, decoded);
    ASSERT_EQ(me, decoded_on);
    ASSERT_EQ(7, sync.get());

    auto async = make_ready().then(
      boost::launch::async, [](boost::future<int> f) { return f.get(); });
    ASSERT_EQ(7, async.get());
    ASSERT_NE(me, decoded_on);

    util::hz_thread_pool executor(1);
    decoded_on = me;
    auto own =
      make_ready().then(executor, [](boost::future<int> f) { return f.get(); });
    ASSERT_EQ(7, own.get());
    ASSERT_NE(me, decoded_on);

    decoded = 0;
    auto deferred = make_ready().then(
      boost::launch::deferred, [](boost::future<int> f) { return f.get(); });
    ASSERT_EQ(0, decoded);
    ASSERT_EQ(7, deferred.get());
    ASSERT_EQ(1, decoded);
}

TEST_F(continuation_reader_test, ends_an_unwrapped_future_that_fails_to_decode)
{
    // The second response is there before the first one
    auto second = make_result(
      [](protocol::ClientMessage&) -> int {
          throw std::runtime_error("bad response");
      },
      guard_);
    ASSERT_TRUE(second->set_value(response_, false));
    auto future = spi::impl::future_of(result_)
                    .then(boost::launch::sync,
                          [second](boost::future<int>) {
                              return spi::impl::future_of(second);
                          })
                    .unwrap();

    ASSERT_TRUE(result_->set_value(response_, true));

    ASSERT_EQ(boost::future_status::ready,
              future.wait_for(boost::chrono::seconds(120)));
    ASSERT_THROW(future.get(), std::runtime_error);
}

TEST_F(continuation_reader_test, counts_the_call_as_awaited_once)
{
    using spi::impl::call_pattern;
    auto future = attach(result_);
    bool one_of_many = false;
    // A new thread has no calls yet
    joined<std::thread> reader(result_, [&] {
        const int64_t now = 1000;
        for (int i = 0; i < 3; ++i) {
            call_pattern::is_one_of_many(now);
        }
        read(future);
        call_pattern::awaited();
        // One of the three is not read yet
        one_of_many = call_pattern::is_one_of_many(now);
    });
    ASSERT_TRUE(continuations_left(result_, 0));
    ASSERT_TRUE(result_->set_value(response_, false));

    reader.join();
    ASSERT_EQ(8, value_);
    ASSERT_TRUE(one_of_many);
}

TEST_F(continuation_reader_test, leaves_the_thread_to_launch_async)
{
    auto future = spi::impl::future_of(result_).then(
      boost::launch::async, [this](boost::future<int> f) {
          ran_on_ = std::this_thread::get_id();
          return f.get();
      });
    auto responder = respond(result_);

    ASSERT_EQ(7, future.get());

    ASSERT_NE(std::this_thread::get_id(), ran_on_);
}

TEST_F(continuation_reader_test, leaves_the_thread_to_launch_deferred)
{
    auto future = spi::impl::future_of(result_).then(
      boost::launch::deferred, [this](boost::future<int> f) {
          ran_on_ = std::this_thread::get_id();
          return f.get();
      });
    auto responder = respond(result_);

    ASSERT_EQ(7, future.get());

    ASSERT_EQ(std::this_thread::get_id(), ran_on_);
}

TEST_F(continuation_reader_test, leaves_the_thread_to_the_executor_of_the_user)
{
    std::thread::id executor_thread;
    boost::latch known(1);
    util::hz_thread_pool executor(1);
    executor.submit([&]() {
        executor_thread = std::this_thread::get_id();
        known.count_down();
    });
    known.wait();
    auto future = spi::impl::future_of(result_).then(
      executor, [this](boost::future<int> f) {
          ran_on_ = std::this_thread::get_id();
          return f.get();
      });
    auto responder = respond(result_);

    ASSERT_EQ(7, future.get());

    ASSERT_EQ(executor_thread, ran_on_);
}

TEST_F(continuation_reader_test, leaves_the_other_continuation_of_a_shared_one)
{
    auto shared = spi::impl::future_of(result_).share();
    std::thread::id first_ran_on;
    auto first =
      shared.then(boost::launch::sync, [&](boost::shared_future<int> f) {
          first_ran_on = std::this_thread::get_id();
          return f.get();
      });
    auto second =
      shared.then(boost::launch::sync, [&](boost::shared_future<int> f) {
          ran_on_ = std::this_thread::get_id();
          return f.get();
      });
    joined<std::thread> reader(result_, [&] { read(second); });
    ASSERT_TRUE(continuations_left(result_, 1));

    // The first continuation has no reader. The one of the second takes the
    // outcome, but may not run it.
    ASSERT_TRUE(is_accepted_in_time(
      [this] { return result_->set_value(response_, false); }));

    reader.join();
    ASSERT_EQ(7, value_);
    ASSERT_EQ(7, first.get());
    ASSERT_NE(reader_, first_ran_on);
    ASSERT_EQ(reader_, ran_on_);
}

TEST_F(continuation_reader_test, touches_no_state_that_another_thread_uses)
{
    // As the state of an unwrap(), which another thread may read already when
    // it is attached to the second future
    auto used = boost::make_shared<spi::impl::direct_state<int>>();
    boost::unique_lock<boost::mutex> in_use(used->mutex);
    std::thread([&] {
        boost::unique_lock<boost::mutex> lock(result_->mutex);
        result_->set_continuation_ptr(used, lock);
    }).join();

    ASSERT_TRUE(used->callback.empty());
}

// The race is not forced: many rounds make it likely, not certain.
TEST_F(continuation_reader_test,
       reads_an_unwrapped_future_during_the_first_call)
{
    constexpr int MAX_ROUNDS = 100000;
    using state_ptr = boost::shared_ptr<spi::impl::direct_state<int>>;
    state_ptr first;
    state_ptr second;
    std::atomic<int> started{ 0 };
    std::atomic<int> ended{ 0 };
    std::thread responder([&] {
        for (int round = 1;; ++round) {
            while (started < round) {
                std::this_thread::yield();
            }
            if (started > MAX_ROUNDS) {
                return;
            }
            // Runs the continuation, which attaches the state of the unwrap()
            first->set_value(1, true);
            if (!second->set_value(7, false)) {
                second->set_value(7, true);
            }
            ended = round;
        }
    });

    int wrong = 0;
    // Fewer rounds on a slow machine
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (int round = 1;
         round <= MAX_ROUNDS && std::chrono::steady_clock::now() < deadline;
         ++round) {
        first = boost::make_shared<spi::impl::direct_state<int>>();
        second = boost::make_shared<spi::impl::direct_state<int>>();
        auto next = second;
        auto future = spi::impl::future_of(first)
                        .then(boost::launch::sync,
                              [next](boost::future<int>) {
                                  return spi::impl::future_of(next);
                              })
                        .unwrap();
        started = round;
        for (std::atomic<int> pause{ round % 500 }; pause > 0; --pause) {
        }
        wrong += future.get() != 7;
        while (ended < round) {
            std::this_thread::yield();
        }
    }
    started = MAX_ROUNDS + 1;

    responder.join();
    ASSERT_EQ(0, wrong);
}

/// Takes the place of an invocation
class owner_with_pool : public spi::impl::result_owner
{
public:
    explicit owner_with_pool(std::size_t threads)
      : pool_(std::make_shared<util::hz_thread_pool>(threads))
    {
    }

    ~owner_with_pool() override { pool_->close(); }

    util::hz_thread_pool& user_executor() const override { return *pool_; }

    const std::shared_ptr<util::hz_thread_pool>& pool() const { return pool_; }

private:
    std::shared_ptr<util::hz_thread_pool> pool_;
};

/**
 * Continuations without a launch policy, with a user executor of one thread.
 */
class default_policy_test : public decoded_invocation_result_test
{
protected:
    default_policy_test()
      : owner_(std::make_shared<owner_with_pool>(1))
    {
        auto id = std::make_shared<boost::promise<std::thread::id>>();
        auto future = id->get_future();
        pool().submit([id]() { id->set_value(std::this_thread::get_id()); });
        pool_thread_ = future.get();
    }

    ~default_policy_test() override
    {
        // As the client does before it drops the pool
        if (owner_) {
            pool().close();
        }
    }

    boost::shared_ptr<spi::impl::decoded_invocation_result<int, decoder_t>>
    make_owned_result()
    {
        auto result =
          make_result([](protocol::ClientMessage&) { return 7; }, guard_);
        result->set_owner(owner_);
        return result;
    }

    /// The future of a result whose response is there
    boost::future<int> make_ready()
    {
        auto result = make_owned_result();
        EXPECT_TRUE(result->set_value(new_response(), false));
        return spi::impl::future_of(result);
    }

    util::hz_thread_pool& pool() { return owner_->user_executor(); }

    static std::thread::id this_thread() { return std::this_thread::get_id(); }

    std::shared_ptr<owner_with_pool> owner_;
    std::thread::id pool_thread_;
};

TEST_F(default_policy_test, a_continuation_that_nobody_waits_for_uses_the_pool)
{
    auto result = make_owned_result();
    std::atomic<int> calls{ 0 };
    auto future = spi::impl::future_of(result).then([&](boost::future<int> f) {
        ++calls;
        f.get();
        return this_thread();
    });

    ASSERT_FALSE(result->set_value(new_response(), false));
    pool().submit([result]() { result->set_value(new_response(), true); });
    future.wait();

    ASSERT_EQ(pool_thread_, future.get());
    ASSERT_EQ(1, calls);
}

TEST_F(default_policy_test, the_thread_that_reads_the_continuation_runs_it)
{
    auto result = make_owned_result();
    std::atomic<int> calls{ 0 };
    auto future = spi::impl::future_of(result).then([&](boost::future<int> f) {
        ++calls;
        f.get();
        return this_thread();
    });
    std::thread responder([&] {
        EXPECT_TRUE(is_accepted_or_delivered([&](bool may_block) {
            return result->set_value(new_response(), may_block);
        }));
    });

    auto ran_on = future.get();

    responder.join();
    ASSERT_EQ(this_thread(), ran_on);
    ASSERT_EQ(1, calls);
}

TEST_F(default_policy_test, then_does_not_run_it_if_the_result_is_there)
{
    std::atomic<int> calls{ 0 };
    auto future = make_ready().then([&](boost::future<int> f) {
        ++calls;
        f.get();
        return this_thread();
    });

    ASSERT_EQ(pool_thread_, value_without_reader(std::move(future)));
    ASSERT_EQ(1, calls);
}

TEST_F(default_policy_test, a_reader_takes_the_continuation_from_a_busy_pool)
{
    std::atomic<int> calls{ 0 };
    auto count = [&](boost::future<int> f) {
        ++calls;
        f.get();
        return this_thread();
    };
    busy_pool busy(pool());
    // The pool runs them in the end, if this thread does not
    late_delivery by_pool([&busy] { busy.release(); });

    // The result is there when then() is called
    auto late = make_ready().then(decltype(count)(count));
    // It comes after then(), but before the get()
    auto result = make_owned_result();
    auto early = spi::impl::future_of(result).then(decltype(count)(count));
    ASSERT_FALSE(result->set_value(new_response(), false));
    pool().submit([result]() { result->set_value(new_response(), true); });
    ASSERT_EQ(0, calls);

    ASSERT_EQ(this_thread(), late.get());
    ASSERT_EQ(this_thread(), early.get());
    ASSERT_EQ(2, calls);
    ASSERT_FALSE(by_pool.was_needed());

    // The pool has nothing left to run
    busy.release();
    pool().close();
    ASSERT_EQ(2, calls);
}

TEST_F(default_policy_test, each_continuation_runs_once_if_all_come_at_once)
{
    for (int i = 0; i < 1000; ++i) {
        std::atomic<int> calls{ 0 };
        auto result = make_owned_result();
        auto shared = spi::impl::future_of(result).share();
        auto count = [&](boost::shared_future<int> f) {
            ++calls;
            return f.get();
        };
        auto first = shared.then(decltype(count)(count));
        std::thread responder([&, result] {
            if (!result->set_value(new_response(), false)) {
                pool().submit_frequent(
                  [result]() { result->set_value(new_response(), true); });
            }
        });
        auto second = shared.then(decltype(count)(count));
        ASSERT_EQ(7, first.get());
        ASSERT_EQ(7, second.get());
        ASSERT_EQ(7, shared.get());
        responder.join();
        ASSERT_EQ(2, calls);
    }
}

TEST_F(default_policy_test, the_pool_decodes_the_result_that_is_there)
{
    // then() does not wait for a decoder which waits for another request
    std::thread::id decoded_on;
    auto result = make_result(
      [&](protocol::ClientMessage&) -> int {
          decoded_on = this_thread();
          throw std::runtime_error("bad response");
      },
      guard_);
    result->set_owner(owner_);
    ASSERT_TRUE(result->set_value(new_response(), false));

    auto future = spi::impl::future_of(result).then(
      [](boost::future<int> f) { return f.has_exception(); });

    ASSERT_TRUE(value_without_reader(std::move(future)));
    ASSERT_EQ(pool_thread_, decoded_on);
}

TEST_F(default_policy_test, then_can_come_while_the_outcome_arrives)
{
    // The invocation becomes the owner right before it delivers, if the result
    // is needed without the future. ThreadSanitizer reports it if then() looks
    // at the owner before the outcome is there. Only a run with ThreadSanitizer
    // can fail for that: the assertions hold with the race as well, and no job
    // of the pull request workflow builds with -fsanitize=thread.
    constexpr int ROUNDS = 20000;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    std::atomic<int> calls{ 0 };
    int rounds = 0;
    for (; rounds < ROUNDS && std::chrono::steady_clock::now() < deadline;
         ++rounds) {
        auto result =
          make_result([](protocol::ClientMessage&) { return 7; }, guard_);
        auto future = spi::impl::future_of(result);
        pool().submit([this, result]() {
            result->set_owner(owner_);
            if (!result->set_value(new_response(), false)) {
                result->set_value(new_response(), true);
            }
        });
        for (std::atomic<int> pause{ rounds % 500 }; pause > 0; --pause) {
        }

        ASSERT_EQ(7,
                  future
                    .then([&calls](boost::future<int> f) {
                        ++calls;
                        return f.get();
                    })
                    .get());
    }
    ASSERT_EQ(rounds, calls);
}

TEST_F(default_policy_test, get_releases_the_owner_and_wait_does_not)
{
    auto future = make_ready();
    ASSERT_EQ(2, owner_.use_count());
    future.wait();
    ASSERT_EQ(2, owner_.use_count());

    ASSERT_EQ(7, future.get());

    ASSERT_EQ(1, owner_.use_count());
    ASSERT_FALSE(future.valid());
}

TEST_F(default_policy_test, get_of_a_void_future_releases_the_owner)
{
    auto result = spi::impl::make_decoded_result<void>(
      [](protocol::ClientMessage&) {}, guard_);
    result->set_owner(owner_);
    auto future = spi::impl::future_of(result);
    ASSERT_TRUE(result->set_value(new_response(), false));

    future.get();

    ASSERT_EQ(1, owner_.use_count());
}

TEST_F(default_policy_test, get_that_throws_releases_the_owner)
{
    const auto exception =
      boost::copy_exception(std::runtime_error("of the call"));
    auto failed = make_owned_result();
    auto of_failed = spi::impl::future_of(failed);
    ASSERT_TRUE(failed->set_exception(exception, false));
    ASSERT_EQ(2, owner_.use_count());
    ASSERT_THROW(of_failed.get(), std::runtime_error);
    ASSERT_EQ(1, owner_.use_count());
    // The exception stays with the future
    ASSERT_TRUE(of_failed.has_exception());

    auto undecodable = make_result(
      [](protocol::ClientMessage&) -> int {
          throw std::logic_error("bad response");
      },
      guard_);
    undecodable->set_owner(owner_);
    auto of_undecodable = spi::impl::future_of(undecodable);
    ASSERT_TRUE(undecodable->set_value(new_response(), false));
    ASSERT_THROW(of_undecodable.get(), std::logic_error);
    ASSERT_EQ(1, owner_.use_count());
}

TEST_F(default_policy_test, get_in_a_continuation_releases_the_owner)
{
    for (const auto policy : { boost::launch::executor,
                               boost::launch::sync,
                               boost::launch::async,
                               boost::launch::deferred }) {
        auto read = [](boost::future<int> f) {
            EXPECT_EQ(7, f.get());
            return std::make_shared<boost::future<int>>(std::move(f));
        };
        auto future = policy == boost::launch::executor
                        ? make_ready().then(decltype(read)(read))
                        : make_ready().then(policy, decltype(read)(read));
        const auto kept = future.get();
        // The thread that asked the pool may still hold it for a moment
        ASSERT_TRUE_EVENTUALLY(owner_.use_count() == 1);
    }
}

TEST_F(default_policy_test, a_shared_future_keeps_its_owner)
{
    auto shared = make_ready().share();
    ASSERT_EQ(7, shared.get());

    // Another copy may still get a continuation, which needs the pool
    auto ran_on =
      shared.then([](boost::shared_future<int>) { return this_thread(); });

    ASSERT_EQ(pool_thread_, value_without_reader(std::move(ran_on)));
}

TEST_F(default_policy_test, when_all_leaves_the_owner_to_the_get)
{
    std::vector<boost::future<int>> futures;
    futures.push_back(make_ready());
    futures.push_back(make_ready());

    auto all = boost::when_all(futures.begin(), futures.end()).get();
    ASSERT_EQ(3, owner_.use_count());
    ASSERT_EQ(7, all[0].get());
    ASSERT_EQ(2, owner_.use_count());

    auto any = boost::when_any(std::move(all[1]), make_ready()).get();
    ASSERT_EQ(3, owner_.use_count());
    ASSERT_EQ(7, std::get<0>(any).get());
    ASSERT_EQ(7, std::get<1>(any).get());
    ASSERT_EQ(1, owner_.use_count());
}

// Boost takes a then() on a future that was read. The owner is gone.
TEST_F(default_policy_test, then_after_get_still_runs)
{
    auto future = make_ready();
    ASSERT_EQ(7, future.get());

    auto next = future.then([](boost::future<int> f) { return f.valid(); });

    ASSERT_FALSE(value_without_reader(std::move(next)));
}

TEST_F(default_policy_test, get_destroys_the_owner_after_the_unlock)
{
    // An invocation that did not deliver its outcome itself locks the mutex
    // when it is destroyed
    struct locking_owner : owner_with_pool
    {
        locking_owner(boost::mutex& mutex, bool& is_free)
          : owner_with_pool(1)
          , mutex_(mutex)
          , is_free_(is_free)
        {
        }

        ~locking_owner() override
        {
            std::thread([this] {
                is_free_ = mutex_.try_lock();
                if (is_free_) {
                    mutex_.unlock();
                }
            }).join();
        }

        boost::mutex& mutex_;
        bool& is_free_;
    };
    bool is_free = false;
    auto result = make_owned_result();
    result->set_owner(std::make_shared<locking_owner>(result->mutex, is_free));
    auto future = spi::impl::future_of(result);
    ASSERT_TRUE(result->set_value(new_response(), false));

    ASSERT_EQ(7, future.get());

    ASSERT_TRUE(is_free);
}

TEST_F(default_policy_test, launch_async_needs_no_thread_of_the_pool)
{
    // The only thread of the pool blocks in a continuation
    boost::latch go(1);
    auto blocked = make_ready().then([&go](boost::future<int>) { go.wait(); });

    auto run = [](boost::future<int> f) {
        f.get();
        return this_thread();
    };
    auto after =
      make_ready().then(boost::launch::async, [run](boost::future<int> f) {
          return run(std::move(f));
      });
    auto result = make_owned_result();
    auto before = spi::impl::future_of(result).then(
      boost::launch::async,
      [run](boost::future<int> f) { return run(std::move(f)); });
    // The thread that reads the response does not leave it to the pool
    EXPECT_TRUE(result->set_value(new_response(), false));
    auto timeout = boost::chrono::seconds(120);
    bool ended = after.wait_for(timeout) == boost::future_status::ready &&
                 before.wait_for(timeout) == boost::future_status::ready;
    go.count_down();
    // It may still use the latch
    blocked.wait();

    ASSERT_TRUE(ended);
    auto thread_after = after.get();
    auto thread_before = before.get();
    for (auto& id : { thread_after, thread_before }) {
        ASSERT_NE(pool_thread_, id);
        ASSERT_NE(this_thread(), id);
    }
}

TEST_F(default_policy_test, a_new_thread_runs_it_after_the_client_is_gone)
{
    auto of_a_call = make_ready();
    auto of_a_hit = spi::impl::ready_future(7, owner_->pool());
    pool().close();
    owner_.reset();

    auto run = [](boost::future<int> f) {
        f.get();
        return this_thread();
    };
    auto first = value_without_reader(of_a_call.then(
      [run](boost::future<int> f) { return run(std::move(f)); }));
    auto second = value_without_reader(
      of_a_hit.then([run](boost::future<int> f) { return run(std::move(f)); }));
    ASSERT_NE(this_thread(), first);
    ASSERT_NE(this_thread(), second);
}

TEST_F(default_policy_test, a_chain_can_be_extended_when_it_is_done)
{
    // Each one refers to the executor of the one before in Boost.
    // AddressSanitizer reports a use after free if ours gets into that.
    auto next = [](boost::future<int> f) { return f.get() + 1; };
    auto future = make_ready();
    for (int i = 0; i < 10; ++i) {
        future = future.then(
          [next](boost::future<int> f) { return next(std::move(f)); });
        future.wait();
        // Lets the state before this one go
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    ASSERT_EQ(17, future.get());
}

TEST_F(default_policy_test, the_executor_of_the_user_stays_in_a_chain)
{
    auto own = std::make_shared<util::hz_thread_pool>(1);
    std::thread::id first;
    auto second = make_ready()
                    .then(*own,
                          [&](boost::future<int> f) {
                              first = this_thread();
                              return f.get();
                          })
                    .then([](boost::future<int> f) {
                        f.get();
                        return this_thread();
                    })
                    .get();

    ASSERT_NE(pool_thread_, first);
    ASSERT_EQ(first, second);
    own->close();
}

TEST_F(default_policy_test, a_continuation_can_make_the_next_call)
{
    for (int i = 0; i < 1000; ++i) {
        auto first = make_owned_result();
        auto second = make_owned_result();
        auto future = spi::impl::future_of(first)
                        .then([second](boost::future<int> f) {
                            f.get();
                            return spi::impl::future_of(second);
                        })
                        .unwrap();
        pool().submit([first]() { first->set_value(new_response(), true); });
        pool().submit([second]() {
            if (!second->set_value(new_response(), false)) {
                second->set_value(new_response(), true);
            }
        });

        ASSERT_EQ(7, future.get());
    }
}

TEST_F(default_policy_test, the_shutdown_runs_the_queued_ones)
{
    constexpr int COUNT = 1000;
    boost::latch go(1);
    std::atomic<int> calls{ 0 };
    pool().submit([&go]() { go.wait(); });
    std::vector<boost::future<int>> futures;
    for (int i = 0; i < COUNT; ++i) {
        futures.push_back(make_ready().then([&calls](boost::future<int> f) {
            ++calls;
            return f.get();
        }));
    }
    std::thread closer([this]() { pool().close(); });
    go.count_down();
    closer.join();

    ASSERT_EQ(COUNT, calls);
    for (auto& future : futures) {
        ASSERT_EQ(7, future.get());
    }
}

TEST_F(default_policy_test, one_that_blocks_holds_up_no_other_of_the_same_call)
{
    owner_ = std::make_shared<owner_with_pool>(2);
    auto result = make_owned_result();
    auto shared = spi::impl::future_of(result).share();
    boost::latch go(1);
    auto first = shared.then([&go](boost::shared_future<int>) { go.wait(); });
    auto second =
      shared.then([](boost::shared_future<int> f) { return f.get(); });

    pool().submit([result]() { result->set_value(new_response(), true); });
    bool ended = second.wait_for(boost::chrono::seconds(120)) ==
                 boost::future_status::ready;
    go.count_down();
    first.wait();

    ASSERT_TRUE(ended);
    ASSERT_EQ(7, second.get());
}

TEST_F(default_policy_test, a_thread_can_use_two_clients_in_turn)
{
    // It keeps the state of its last ready future for the next one
    owner_with_pool other(1);
    auto pool_of = [](owner_with_pool& owner) {
        return value_without_reader(spi::impl::ready_future_of_thread(
                                      7, owner.pool(), &owner.user_executor())
                                      .then([](boost::future<int> f) {
                                          f.get();
                                          return this_thread();
                                      }));
    };
    auto other_thread = pool_of(other);

    ASSERT_NE(pool_thread_, other_thread);
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(pool_thread_, pool_of(*owner_));
        ASSERT_EQ(other_thread, pool_of(other));
    }
}

TEST_F(default_policy_test, the_pool_is_told_that_no_outcome_comes)
{
    auto result = make_owned_result();
    std::thread::id ran_on;
    auto broken =
      spi::impl::future_of(result).then([&ran_on](boost::future<int> f) {
          ran_on = this_thread();
          try {
              f.get();
          } catch (boost::broken_promise&) {
              return true;
          }
          return false;
      });

    result->abandon();
    broken.wait();

    ASSERT_TRUE(broken.get());
    ASSERT_EQ(pool_thread_, ran_on);
}

TEST_F(default_policy_test, a_future_of_boost_uses_the_pool_too)
{
    using spi::impl::on_user_executor;
    auto run = [](boost::future<int> f) {
        f.get();
        return this_thread();
    };
    boost::promise<int> promise;
    auto pending =
      on_user_executor(promise.get_future(), owner_->pool())
        .then([run](boost::future<int> f) { return run(std::move(f)); });
    promise.set_value(1);
    pending.wait();
    ASSERT_EQ(pool_thread_, pending.get());

    auto ready =
      on_user_executor(boost::make_ready_future(1), owner_->pool())
        .then([run](boost::future<int> f) { return run(std::move(f)); });
    ASSERT_EQ(pool_thread_, value_without_reader(std::move(ready)));

    ASSERT_THROW(on_user_executor(boost::make_exceptional_future<int>(
                                    std::runtime_error("failed")),
                                  owner_->pool())
                   .get(),
                 std::runtime_error);
    ASSERT_NO_THROW(
      on_user_executor(boost::make_ready_future(), owner_->pool()).get());
}

TEST_F(default_policy_test, a_ready_future_of_the_client_uses_the_pool)
{
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(
          pool_thread_,
          value_without_reader(spi::impl::ready_future_of_thread(
                                 i, owner_->pool(), &owner_->user_executor())
                                 .then([](boost::future<int> f) {
                                     f.get();
                                     return this_thread();
                                 })));
    }
    ASSERT_THROW(
      spi::impl::exceptional_future<int>(
        boost::copy_exception(std::runtime_error("failed")), owner_->pool())
        .get(),
      std::runtime_error);
    spi::impl::ready_void_future(owner_->pool()).get();
}

/**
 * A result whose decoder fills a container of the caller.
 */
class caller_changer_test : public ::testing::Test
{
protected:
    caller_changer_test()
    {
        auto fill = [this](protocol::ClientMessage&) {
            filled_.push_back(7);
            return filled_.size();
        };
        auto result = spi::impl::make_decoded_result<std::size_t>(
          spi::impl::caller_changer<decltype(fill)>{ fill },
          std::make_shared<util::lifetime_guard>());
        result_ = result;
        future_ = spi::impl::future_of(std::move(result));
    }

    std::shared_ptr<protocol::ClientMessage> response_ =
      std::make_shared<protocol::ClientMessage>(
        protocol::codec::client_ping_encode());
    boost::shared_ptr<spi::impl::invocation_result> result_;
    boost::future<std::size_t> future_;
    std::vector<int> filled_;
};

TEST_F(caller_changer_test, fills_the_container_before_the_future_is_ready)
{
    ASSERT_FALSE(result_->set_value(response_, false));
    ASSERT_FALSE(future_.is_ready());
    ASSERT_TRUE(filled_.empty());

    ASSERT_TRUE(result_->set_value(response_, true));
    ASSERT_TRUE(future_.is_ready());
    ASSERT_EQ(1U, filled_.size());

    ASSERT_EQ(1U, future_.get());
    ASSERT_EQ(1U, filled_.size());
}

TEST_F(caller_changer_test, fills_the_container_for_a_thread_which_only_waits)
{
    std::atomic<bool> waiting{ false };
    std::size_t size = 0;
    std::thread waiter([&] {
        waiting = true;
        future_.wait();
        size = filled_.size();
    });
    while (!waiting) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    EXPECT_TRUE(is_accepted_or_delivered([this](bool may_block) {
        return result_->set_value(response_, may_block);
    }));

    waiter.join();
    ASSERT_EQ(1U, size);
}

TEST_F(caller_changer_test, fills_the_container_although_the_future_is_dropped)
{
    future_ = boost::future<std::size_t>();

    // The invocation keeps the result
    ASSERT_TRUE(result_->is_needed_without_future());
    ASSERT_FALSE(result_->set_value(response_, false));
    ASSERT_TRUE(result_->set_value(response_, true));

    ASSERT_EQ(1U, filled_.size());
}

TEST_F(caller_changer_test, a_shared_future_is_ready_after_the_decoding)
{
    auto shared = future_.share();
    std::atomic<bool> wrong{ false };
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&, shared, i] {
            if (i % 2 == 0) {
                shared.get();
            } else {
                // Does not read the value, but may look at the container
                shared.wait();
            }
            if (filled_.size() != 1) {
                wrong = true;
            }
        });
    }
    // Lets them fall asleep
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    EXPECT_TRUE(is_accepted_or_delivered([this](bool may_block) {
        return result_->set_value(response_, may_block);
    }));

    for (auto& each : threads) {
        each.join();
    }
    ASSERT_FALSE(wrong);
    ASSERT_EQ(1U, filled_.size());
}

TEST_F(caller_changer_test, leaves_the_decoding_to_a_thread_in_get)
{
    std::atomic<bool> done{ false };
    std::size_t size = 0;
    std::thread reader([&] {
        size = future_.get();
        done = true;
    });
    EXPECT_TRUE(is_accepted_or_delivered([this](bool may_block) {
        return result_->set_value(response_, may_block);
    }));

    reader.join();
    ASSERT_TRUE(done);
    ASSERT_EQ(1U, size);
    ASSERT_EQ(1U, filled_.size());
}

TEST_F(caller_changer_test, a_thread_that_comes_later_takes_the_decoding)
{
    // The user executor is asked, but it can be busy for long
    ASSERT_FALSE(result_->set_value(response_, false));
    ASSERT_FALSE(future_.is_ready());
    late_delivery by_pool([this] { result_->set_value(response_, true); });

    ASSERT_EQ(1U, future_.get());
    ASSERT_FALSE(by_pool.was_needed());
    ASSERT_EQ(1U, filled_.size());

    // Now it gets to the outcome
    ASSERT_TRUE(result_->set_value(response_, true));
    ASSERT_EQ(1U, filled_.size());
}

TEST_F(caller_changer_test, a_wait_that_comes_later_takes_the_decoding)
{
    ASSERT_FALSE(result_->set_value(response_, false));
    late_delivery by_pool([this] { result_->set_value(response_, true); });

    auto shared = future_.share();
    shared.wait();
    ASSERT_FALSE(by_pool.was_needed());
    ASSERT_EQ(1U, filled_.size());

    ASSERT_TRUE(result_->set_value(response_, true));
    ASSERT_EQ(1U, shared.get());
    ASSERT_EQ(1U, filled_.size());
}

/**
 * Fills a near cache which is a plain map.
 */
class near_cache_fill_test : public ::testing::Test
{
protected:
    using data = serialization::pimpl::data;
    using fill = map::impl::nearcache::near_cache_fill;

    class plain_near_cache : public internal::nearcache::NearCache<data, data>
    {
    public:
        void put(const std::shared_ptr<data>& key,
                 const std::shared_ptr<data>& value) override
        {
            ++puts_;
            if (fail_) {
                throw std::logic_error("refused");
            }
            if (before_put_) {
                before_put_();
            }
            entries_[key->to_byte_array()] = value;
        }

        bool invalidate(const std::shared_ptr<data>& key) override
        {
            return entries_.erase(key->to_byte_array()) > 0;
        }

        std::shared_ptr<monitor::near_cache_stats> get_near_cache_stats()
          const override
        {
            return nullptr;
        }

        const std::string& get_name() const override { return name_; }

        void clear() override { entries_.clear(); }

        void destroy() override { entries_.clear(); }

        bool fail_{ false };
        int puts_{ 0 };
        std::function<void()> before_put_;
        std::map<std::vector<byte>, std::shared_ptr<data>> entries_;
        std::string name_;
    };

    static data make_data(byte last)
    {
        return data(std::vector<byte>{ 0, 0, 0, 0, 0, 0, 0, 0, last });
    }

    void arrive(fill& read, byte last)
    {
        auto bytes = make_data(last).to_byte_array();
        read.arrived(boost::span<const byte>(bytes));
    }

    std::shared_ptr<data> cached() const
    {
        auto found = plain_->entries_.find(key_.to_byte_array());
        return found == plain_->entries_.end() ? nullptr : found->second;
    }

    std::shared_ptr<plain_near_cache> plain_ =
      std::make_shared<plain_near_cache>();
    // All keys share one mark
    std::shared_ptr<fill::near_cache_type> near_cache_ =
      std::make_shared<fill::near_cache_type>(plain_, 1);
    data key_ = make_data(1);
};

TEST_F(near_cache_fill_test, keeps_the_value_when_it_arrives)
{
    fill read(near_cache_, key_, true);
    ASSERT_EQ(nullptr, cached());

    arrive(read, 2);

    ASSERT_EQ(make_data(2), *cached());
}

TEST_F(near_cache_fill_test, drops_a_value_which_was_invalidated_on_its_way)
{
    fill read(near_cache_, key_, true);
    near_cache_->invalidate(std::make_shared<data>(key_));

    arrive(read, 2);
    // Not even for a moment
    ASSERT_EQ(0, plain_->puts_);
    ASSERT_EQ(nullptr, cached());

    // The mark is free again
    fill next(near_cache_, key_, true);
    arrive(next, 3);
    ASSERT_EQ(make_data(3), *cached());
}

TEST_F(near_cache_fill_test, drops_a_value_which_was_cleared_on_its_way)
{
    fill first(near_cache_, key_, true);
    near_cache_->clear();

    // With a mark of its own this read would hide the clear from the first one
    fill second(near_cache_, key_, true);
    arrive(first, 2);
    ASSERT_EQ(nullptr, cached());
    arrive(second, 3);
    ASSERT_EQ(nullptr, cached());
    ASSERT_EQ(0, plain_->puts_);

    fill next(near_cache_, key_, true);
    arrive(next, 4);
    ASSERT_EQ(make_data(4), *cached());
}

TEST_F(near_cache_fill_test, takes_out_a_value_invalidated_while_it_is_put)
{
    const std::function<void()> invalidations[] = {
        [&]() { near_cache_->invalidate(std::make_shared<data>(key_)); },
        [&]() { near_cache_->clear(); }
    };
    for (auto& invalidate : invalidations) {
        fill read(near_cache_, key_, true);
        plain_->before_put_ = invalidate;
        arrive(read, 2);
        plain_->before_put_ = nullptr;
        ASSERT_EQ(nullptr, cached());

        fill next(near_cache_, key_, true);
        arrive(next, 3);
        ASSERT_EQ(make_data(3), *cached());
    }
}

TEST_F(near_cache_fill_test, does_not_keep_the_value_of_a_second_read)
{
    fill first(near_cache_, key_, true);
    fill second(near_cache_, key_, true);

    arrive(second, 2);
    ASSERT_EQ(nullptr, cached());

    arrive(first, 3);
    ASSERT_EQ(make_data(3), *cached());
}

TEST_F(near_cache_fill_test, keeps_that_there_is_no_value_if_asked)
{
    fill(near_cache_, key_, false).arrived(boost::none);
    ASSERT_EQ(nullptr, cached());

    fill(near_cache_, key_, true).arrived(boost::none);
    ASSERT_EQ(fill::near_cache_type::NULL_OBJECT, cached());
}

TEST_F(near_cache_fill_test, frees_the_mark_when_a_read_fails)
{
    fill(near_cache_, key_, true).failed();

    plain_->fail_ = true;
    fill refused(near_cache_, key_, true);
    ASSERT_THROW(arrive(refused, 2), std::logic_error);
    plain_->fail_ = false;

    // Neither a value nor an exception came, for instance at shutdown
    {
        fill first(near_cache_, key_, true);
        fill moved(std::move(first));
    }

    fill next(near_cache_, key_, true);
    arrive(next, 3);
    ASSERT_EQ(make_data(3), *cached());
}

/**
 * Delivers the outcome of a write the way an invocation does.
 */
class near_cache_write_test : public near_cache_fill_test
{
protected:
    using write = map::impl::nearcache::near_cache_write;

    /// Notes what is passed on to it, and what the near cache has then
    class next_result : public spi::impl::invocation_result
    {
    public:
        explicit next_result(plain_near_cache& near_cache)
          : near_cache_(near_cache)
        {
        }

        void set_owner(std::shared_ptr<spi::impl::result_owner>) override {}

        bool set_value(const std::shared_ptr<protocol::ClientMessage>&,
                       bool may_block) override
        {
            outcomes_ += may_block ? "V" : "v";
            cached_ = near_cache_.entries_.size();
            return may_block;
        }

        bool set_exception(const boost::exception_ptr&, bool) override
        {
            outcomes_ += "e";
            cached_ = near_cache_.entries_.size();
            return true;
        }

        void abandon() override { outcomes_ += "a"; }

        plain_near_cache& near_cache_;
        std::string outcomes_;
        std::size_t cached_{ 0 };
    };

    void cache(byte key)
    {
        near_cache_->put(std::make_shared<data>(make_data(key)),
                         std::make_shared<data>(make_data(10)));
    }

    boost::shared_ptr<next_result> next_ =
      boost::make_shared<next_result>(*plain_);
};

TEST_F(near_cache_write_test, invalidates_its_keys_before_the_future_is_ready)
{
    write keys(near_cache_, key_);
    keys.add(make_data(2));
    auto result = keys.before(next_);
    ASSERT_TRUE(result->is_needed_without_future());
    cache(1);
    cache(2);
    cache(3);

    ASSERT_FALSE(result->set_value(nullptr, false));
    ASSERT_EQ(1U, next_->cached_);

    // The call is repeated by another thread. What was read since then is new.
    cache(1);
    ASSERT_TRUE(result->set_value(nullptr, true));
    ASSERT_EQ(2U, next_->cached_);
    ASSERT_EQ("vV", next_->outcomes_);
}

TEST_F(near_cache_write_test, invalidates_when_the_write_fails)
{
    write keys(near_cache_, key_);
    auto failed = keys.before(next_);
    cache(1);
    ASSERT_TRUE(failed->set_exception(boost::exception_ptr(), false));
    ASSERT_EQ(0U, next_->cached_);

    auto abandoned = keys.before(next_);
    cache(1);
    abandoned->abandon();
    ASSERT_EQ(nullptr, cached());
    ASSERT_EQ("ea", next_->outcomes_);
}

TEST_F(near_cache_write_test, drops_a_value_which_was_read_before_the_write)
{
    write keys(near_cache_, key_);
    auto result = keys.before(next_);
    fill read(near_cache_, key_, true);

    result->set_value(nullptr, true);
    arrive(read, 2);

    ASSERT_EQ(nullptr, cached());
}

TEST_F(near_cache_write_test, invalidates_after_sending_or_failing_to)
{
    write keys(near_cache_, key_);
    cache(1);
    keys.invalidate_after([&]() { ASSERT_TRUE(cached()); });
    ASSERT_EQ(nullptr, cached());

    cache(1);
    ASSERT_THROW(
      keys.invalidate_after([]() { throw std::logic_error("not sent"); }),
      std::logic_error);
    ASSERT_EQ(nullptr, cached());
}

/// For a call which may change any entry
class near_cache_clear_test : public near_cache_write_test
{
protected:
    near_cache_clear_test()
    {
        auto decode = [this](protocol::ClientMessage&) {
            return static_cast<int>(plain_->entries_.size());
        };
        auto result = spi::impl::make_decoded_result<int>(
          map::impl::nearcache::near_cache_clearing_decoder<decltype(decode)>{
            near_cache_, decode },
          nullptr);
        result_ =
          boost::make_shared<map::impl::nearcache::near_cache_clear_result>(
            near_cache_, result);
        future_ = spi::impl::future_of(std::move(result));
        cache(1);
        cache(2);
    }

    std::shared_ptr<protocol::ClientMessage> response_ =
      std::make_shared<protocol::ClientMessage>(
        protocol::codec::client_ping_encode());
    boost::shared_ptr<spi::impl::invocation_result> result_;
    /// How many entries the near cache had after the clear
    boost::future<int> future_;
};

TEST_F(near_cache_clear_test, clears_on_a_user_thread_if_nobody_reads)
{
    ASSERT_TRUE(result_->is_needed_without_future());
    ASSERT_FALSE(result_->set_value(response_, false));
    ASSERT_EQ(2U, plain_->entries_.size());
    ASSERT_FALSE(future_.is_ready());

    ASSERT_TRUE(result_->set_value(response_, true));
    ASSERT_TRUE(future_.is_ready());
    ASSERT_EQ(0U, plain_->entries_.size());
    ASSERT_EQ(0, future_.get());
}

TEST_F(near_cache_clear_test, clears_on_the_thread_that_reads)
{
    // So the call needs no user thread: this one may be the only one
    std::thread responder([this]() {
        EXPECT_TRUE(is_accepted_or_delivered([this](bool may_block) {
            return result_->set_value(response_, may_block);
        }));
    });

    const int left = future_.get();

    responder.join();
    ASSERT_EQ(0, left);
    ASSERT_EQ(0U, plain_->entries_.size());
}

TEST_F(near_cache_clear_test, clears_where_a_failure_arrives)
{
    ASSERT_TRUE(result_->set_exception(
      boost::copy_exception(std::runtime_error("failed")), false));

    ASSERT_EQ(0U, plain_->entries_.size());
    ASSERT_THROW(future_.get(), std::runtime_error);
}

TEST_F(near_cache_clear_test, clears_once_if_a_failure_is_delivered_again)
{
    auto next = future_.then(boost::launch::sync, [](boost::future<int> f) {
        return f.has_exception();
    });
    auto failure = boost::copy_exception(std::runtime_error("failed"));

    ASSERT_FALSE(result_->set_exception(failure, false));
    ASSERT_EQ(0U, plain_->entries_.size());

    // The call is repeated by another thread. What was read since then is new.
    cache(1);
    ASSERT_TRUE(result_->set_exception(failure, true));
    ASSERT_EQ(1U, plain_->entries_.size());
    ASSERT_TRUE(next.get());
}

TEST_F(near_cache_clear_test, clears_when_no_outcome_comes)
{
    result_->abandon();

    ASSERT_EQ(0U, plain_->entries_.size());
    ASSERT_THROW(future_.get(), boost::broken_promise);
}

TEST_F(near_cache_write_test, many_keys_are_costly_to_remove)
{
    write keys(near_cache_, key_);
    ASSERT_FALSE(keys.before(next_)->is_costly_to_set());

    // As a put_all: the write of all partitions takes the keys of the others
    write others(near_cache_);
    for (int i = 2; i < 20; ++i) {
        others.add(make_data(static_cast<byte>(i)));
        cache(static_cast<byte>(i));
    }
    cache(1);
    keys.add(others);
    ASSERT_TRUE(keys.before(next_)->is_costly_to_set());

    keys.invalidate();
    ASSERT_TRUE(plain_->entries_.empty());
}

TEST_F(near_cache_write_test, does_nothing_without_a_near_cache)
{
    write keys(nullptr, key_);
    ASSERT_EQ(next_, keys.before(next_));
    ASSERT_NO_THROW(keys.invalidate());
}

/**
 * Reads and writes the keys of a member, which is an array of numbers, through
 * a near cache. A put takes its time, so that invalidations often come between
 * it and the end of the read.
 */
class near_cache_race_test : public offline_serialization
{
protected:
    using data = serialization::pimpl::data;
    using fill = map::impl::nearcache::near_cache_fill;
    using write = map::impl::nearcache::near_cache_write;

    class slow_near_cache
      : public internal::nearcache::impl::DefaultNearCache<data, data, data>
    {
    public:
        using DefaultNearCache::DefaultNearCache;

        void put(const std::shared_ptr<data>& key,
                 const std::shared_ptr<data>& value) override
        {
            DefaultNearCache::put(key, value);
            for (int i = 0; i < 5; ++i) {
                std::this_thread::yield();
            }
        }
    };

    /// The outcome of a write that nobody waits for
    class no_result : public spi::impl::invocation_result
    {
    public:
        void set_owner(std::shared_ptr<spi::impl::result_owner>) override {}
        bool set_value(const std::shared_ptr<protocol::ClientMessage>&,
                       bool) override
        {
            return true;
        }
        bool set_exception(const boost::exception_ptr&, bool) override
        {
            return true;
        }
        void abandon() override {}
    };

    static constexpr int KEYS = 4;

    static data make_data(int number)
    {
        std::vector<byte> bytes(12);
        std::memcpy(&bytes[8], &number, sizeof(number));
        return data(std::move(bytes));
    }

    near_cache_race_test()
      : config_("near-cache", config::BINARY)
    {
        auto cache = std::make_shared<slow_near_cache>(
          "near-cache", config_, nullptr, service_, logger_);
        cache->initialize();
        // All keys share one mark
        near_cache_ = std::make_shared<fill::near_cache_type>(cache, 1);
        for (int i = 0; i < KEYS; ++i) {
            keys_.push_back(make_data(i));
            on_member_[i] = 0;
            written_[i] = 0;
        }
    }

    /// @return whether it was a hit
    bool read(int key)
    {
        auto written = written_[key].load();
        {
            util::read_section section;
            auto* found =
              near_cache_->find(serialization::pimpl::lookup_key(keys_[key]));
            if (found) {
                int value;
                std::memcpy(
                  &value, &(*found)->to_byte_array()[8], sizeof(value));
                if (value < written) {
                    ++old_values_;
                }
                return true;
            }
        }
        fill request(near_cache_, keys_[key], true);
        auto response = make_data(on_member_[key]).to_byte_array();
        std::this_thread::yield();
        request.arrived(boost::span<const byte>(response));
        return false;
    }

    /// Only one thread may write to a key
    void write_next(int key)
    {
        write request(near_cache_, keys_[key]);
        auto result = request.before(boost::make_shared<no_result>());
        request.invalidate_after([]() {});
        auto value = ++on_member_[key];
        result->set_value(nullptr, false);
        written_[key] = value;
    }

    logger logger_{ "", "", logger::level::off, nullptr };
    config::near_cache_config config_;
    std::shared_ptr<fill::near_cache_type> near_cache_;
    std::vector<data> keys_;
    std::array<std::atomic<int>, KEYS> on_member_;
    /// What a caller knows to be written, since its write has completed
    std::array<std::atomic<int>, KEYS> written_;
    std::atomic<int> old_values_{ 0 };
};

constexpr int near_cache_race_test::KEYS;

TEST_F(near_cache_race_test, no_read_finds_a_value_older_than_a_completed_write)
{
    std::atomic<bool> stop{ false };
    std::atomic<int> hits{ 0 };
    std::vector<std::thread> readers;
    for (int t = 0; t < 6; ++t) {
        readers.emplace_back([&, t]() {
            for (int i = t; !stop; ++i) {
                hits += read(i % KEYS);
            }
        });
    }
    std::vector<std::thread> writers;
    for (int t = 0; t < 2; ++t) {
        writers.emplace_back([&, t]() {
            for (int i = 0; i < 20000; ++i) {
                if (i % 2000 == 0) {
                    // On few processors no read may find a value between two
                    // writes, so stop until one did
                    const int before = hits;
                    const auto end = std::chrono::steady_clock::now() +
                                     std::chrono::minutes(1);
                    while (hits == before &&
                           std::chrono::steady_clock::now() < end) {
                        std::this_thread::yield();
                    }
                }
                write_next(t + 2 * (i % (KEYS / 2)));
                std::this_thread::yield();
            }
        });
    }
    for (auto& writer : writers) {
        writer.join();
    }
    stop = true;
    for (auto& reader : readers) {
        reader.join();
    }

    ASSERT_EQ(0, old_values_);
    ASSERT_LT(0, hits);
    // No mark is left behind: every key can be cached again
    for (int i = 0; i < KEYS; ++i) {
        read(i);
        ASSERT_TRUE(read(i)) << "key " << i;
    }
}

TEST_F(near_cache_race_test, a_read_which_was_overtaken_leaves_the_others_alone)
{
    read(0);
    ASSERT_TRUE(read(0));

    // Has the mark, which is the one of the key 0, too
    fill overtaken(near_cache_, keys_[2], true);
    write_next(2);
    ASSERT_TRUE(read(0));

    auto old = make_data(0).to_byte_array();
    overtaken.arrived(boost::span<const byte>(old));
    ASSERT_FALSE(read(2));
    ASSERT_TRUE(read(2));
    ASSERT_EQ(0, old_values_);
}

/**
 * Fills the near cache with the entries of a response. The outcome goes to a
 * collector.
 */
class near_cache_fill_result_test : public near_cache_fill_test
{
protected:
    using entries_t = std::vector<std::pair<data, data>>;

    using fill_entries = map::impl::nearcache::near_cache_fill_entries;

    /// @return the future of the number of entries in the response
    boost::future<int> read()
    {
        auto collector = boost::make_shared<spi::impl::response_collector>(1);
        auto future = spi::impl::future_of_collected<int>(
          collector,
          [](spi::impl::response_collector& responses) {
              int count = 0;
              responses.for_each_response(
                [&](protocol::ClientMessage& response) {
                    response.for_each_entry(
                      [&](boost::span<const byte>, boost::span<const byte>) {
                          ++count;
                      });
                });
              return count;
          },
          nullptr);
        result_ =
          boost::make_shared<map::impl::nearcache::near_cache_fill_result>(
            fill_entries(near_cache_, { make_data(1), make_data(2) }),
            spi::impl::response_collector::part_result(collector, 0));
        return future;
    }

    static std::shared_ptr<protocol::ClientMessage> response(
      const entries_t& entries)
    {
        // The constructor writes this header; its length does not matter here.
        // A copy, since make_shared takes a reference, for which C++14 needs a
        // definition of the constant.
        size_t header = protocol::ClientMessage::REQUEST_HEADER_LEN;
        auto message = std::make_shared<protocol::ClientMessage>(header);
        message->set(entries, true);
        return message;
    }

    entries_t two_entries_{ { make_data(1), make_data(11) },
                            { make_data(2), make_data(12) } };
    boost::shared_ptr<spi::impl::invocation_result> result_;
};

TEST_F(near_cache_fill_result_test, keeps_the_entries_and_passes_them_on)
{
    auto future = read();
    ASSERT_TRUE(result_->is_needed_without_future());

    ASSERT_TRUE(result_->set_value(response(two_entries_), false));

    ASSERT_EQ(2U, plain_->entries_.size());
    ASSERT_EQ(make_data(11), *cached());
    ASSERT_EQ(2, future.get());

    fill next(near_cache_, key_, true);
    arrive(next, 3);
    ASSERT_EQ(make_data(3), *cached());
}

TEST_F(near_cache_fill_result_test, drops_all_entries_after_an_invalidation)
{
    auto future = read();
    // Of any key with the same mark
    near_cache_->invalidate(std::make_shared<data>(make_data(9)));

    ASSERT_TRUE(result_->set_value(response(two_entries_), false));

    ASSERT_EQ(0, plain_->puts_);
    ASSERT_TRUE(plain_->entries_.empty());
    ASSERT_EQ(2, future.get());
}

TEST_F(near_cache_fill_result_test, takes_out_all_entries_after_a_clear)
{
    auto future = read();
    // Before the first of them is put, and again before the second
    plain_->before_put_ = [&]() { near_cache_->clear(); };

    ASSERT_TRUE(result_->set_value(response(two_entries_), false));

    ASSERT_EQ(2, plain_->puts_);
    ASSERT_TRUE(plain_->entries_.empty());
    ASSERT_EQ(2, future.get());
}

TEST_F(near_cache_fill_result_test, only_keys_of_a_partition_share_a_mark)
{
    for (int partitions : { 1, 271, 5003, 16384, 20011 }) {
        int marks = fill::near_cache_type::marks_for(partitions);
        ASSERT_LE(16 * 1024, marks);
        ASSERT_EQ(0, marks % partitions);
        // At most twice what is needed
        ASSERT_GE(std::max(2 * 16 * 1024, partitions), marks);
    }
}

TEST_F(near_cache_fill_result_test, drops_only_what_was_invalidated)
{
    near_cache_ = std::make_shared<fill::near_cache_type>(plain_, 16 * 1024);
    auto* marker = near_cache_->get_key_state_marker();
    ASSERT_NE(marker->slot_of(make_data(1)), marker->slot_of(make_data(2)));

    // On the way of the entries, and while the first one is put
    for (bool is_late : { false, true }) {
        plain_->entries_.clear();
        auto future = read();
        auto invalidate = [&]() {
            near_cache_->invalidate(std::make_shared<data>(make_data(1)));
        };
        if (is_late) {
            plain_->before_put_ = [&]() {
                if (plain_->entries_.empty()) {
                    invalidate();
                }
            };
        } else {
            invalidate();
        }
        ASSERT_TRUE(result_->set_value(response(two_entries_), false));
        plain_->before_put_ = nullptr;

        ASSERT_EQ(1U, plain_->entries_.size());
        ASSERT_EQ(nullptr, cached());
        ASSERT_EQ(2, future.get());
        // Both marks are free
        ASSERT_TRUE(marker->try_mark(make_data(1)));
        ASSERT_TRUE(marker->try_mark(make_data(2)));
        marker->force_unmark(make_data(1));
        marker->force_unmark(make_data(2));
    }
}

TEST_F(near_cache_fill_result_test, leaves_a_key_to_the_read_with_its_mark)
{
    near_cache_ = std::make_shared<fill::near_cache_type>(plain_, 16 * 1024);
    fill other(near_cache_, key_, true);

    auto future = read();
    ASSERT_TRUE(result_->set_value(response(two_entries_), false));
    ASSERT_EQ(1U, plain_->entries_.size());
    ASSERT_EQ(nullptr, cached());
    ASSERT_EQ(2, future.get());

    arrive(other, 3);
    ASSERT_EQ(make_data(3), *cached());
}

TEST_F(near_cache_fill_result_test, fills_once_when_the_call_is_repeated)
{
    auto next = read().then(boost::launch::sync,
                            [](boost::future<int> f) { return f.get(); });

    ASSERT_FALSE(result_->set_value(response(two_entries_), false));
    ASSERT_EQ(2U, plain_->entries_.size());
    // What happens until then must not be undone, also if another read has the
    // mark
    plain_->clear();
    fill other(near_cache_, key_, true);
    ASSERT_TRUE(result_->set_value(response(two_entries_), true));

    ASSERT_TRUE(plain_->entries_.empty());
    ASSERT_EQ(2, next.get());
}

TEST_F(near_cache_fill_result_test, frees_the_mark_when_the_read_fails)
{
    auto failed = read();
    ASSERT_TRUE(result_->set_exception(
      boost::copy_exception(std::logic_error("failed")), false));
    ASSERT_THROW(failed.get(), std::logic_error);

    auto refused = read();
    plain_->fail_ = true;
    ASSERT_TRUE(result_->set_value(response(two_entries_), false));
    plain_->fail_ = false;
    ASSERT_THROW(refused.get(), std::logic_error);

    auto abandoned = read();
    result_->abandon();
    ASSERT_THROW(abandoned.get(), boost::broken_promise);

    auto next = read();
    ASSERT_TRUE(result_->set_value(response(two_entries_), false));
    ASSERT_EQ(make_data(11), *cached());
}

/**
 * A result whose decoder is told about the outcome when it arrives.
 */
class arrival_observer_test : public ::testing::Test
{
protected:
    struct decoder
    {
        using observes_arrival = void;

        void arrived(protocol::ClientMessage&)
        {
            ++test->arrived_;
            if (test->fail_on_arrival_) {
                throw std::logic_error("refused");
            }
        }

        boost::exception_ptr failed(const boost::exception_ptr&)
        {
            ++test->failed_;
            return boost::copy_exception(std::logic_error("converted"));
        }

        void unread(protocol::ClientMessage&) { ++test->unread_; }

        int operator()(protocol::ClientMessage&)
        {
            ++test->decoded_;
            return 7;
        }

        arrival_observer_test* test;
    };

    void make_result()
    {
        auto result = spi::impl::make_decoded_result<int>(
          decoder{ this }, std::make_shared<util::lifetime_guard>());
        result_ = result;
        future_ = spi::impl::future_of(std::move(result));
    }

    std::shared_ptr<protocol::ClientMessage> response_ =
      std::make_shared<protocol::ClientMessage>(
        protocol::codec::client_ping_encode());
    boost::shared_ptr<spi::impl::invocation_result> result_;
    boost::future<int> future_;
    bool fail_on_arrival_{ false };
    std::atomic<int> arrived_{ 0 }, failed_{ 0 }, unread_{ 0 }, decoded_{ 0 };
};

TEST_F(arrival_observer_test, is_told_before_the_value_is_decoded)
{
    make_result();

    ASSERT_TRUE(result_->is_needed_without_future());
    ASSERT_TRUE(result_->set_value(response_, false));
    ASSERT_EQ(1, arrived_);
    ASSERT_EQ(0, decoded_);

    ASSERT_EQ(7, future_.get());
    result_.reset();
    ASSERT_EQ(1, arrived_);
    ASSERT_EQ(1, decoded_);
    ASSERT_EQ(0, unread_);
}

TEST_F(arrival_observer_test, makes_the_future_fail_when_the_response_arrives)
{
    fail_on_arrival_ = true;
    make_result();

    ASSERT_TRUE(result_->set_value(response_, false));

    ASSERT_TRUE(future_.has_exception());
    ASSERT_THROW(future_.get(), std::logic_error);
    ASSERT_EQ(0, decoded_);
}

TEST_F(arrival_observer_test, is_told_once_when_a_continuation_waits)
{
    for (bool fail : { false, true }) {
        arrived_ = 0;
        fail_on_arrival_ = fail;
        make_result();
        auto next = future_.then(boost::launch::sync,
                                 [](boost::future<int> f) { return f.get(); });

        ASSERT_FALSE(result_->set_value(response_, false));
        ASSERT_TRUE(result_->set_value(response_, true));

        ASSERT_EQ(1, arrived_);
        if (fail) {
            ASSERT_THROW(next.get(), std::logic_error);
        } else {
            ASSERT_EQ(7, next.get());
        }
    }
}

TEST_F(arrival_observer_test, converts_an_exception_once)
{
    make_result();
    auto next = future_.then(boost::launch::sync,
                             [](boost::future<int> f) { return f.get(); });
    auto exception = boost::copy_exception(std::runtime_error("failed"));

    ASSERT_FALSE(result_->set_exception(exception, false));
    ASSERT_TRUE(result_->set_exception(exception, true));

    ASSERT_EQ(1, failed_);
    ASSERT_THROW(next.get(), std::logic_error);
}

TEST_F(arrival_observer_test, is_told_about_a_response_that_nobody_reads)
{
    make_result();
    future_ = boost::future<int>();

    ASSERT_TRUE(result_->set_value(response_, false));
    ASSERT_EQ(0, unread_);
    result_.reset();

    ASSERT_EQ(1, arrived_);
    ASSERT_EQ(1, unread_);
    ASSERT_EQ(0, decoded_);
}

class write_threads_test : public ::testing::Test
{
protected:
    using place = internal::socket::write_threads::place;

    static std::vector<boost::asio::io_context*> pointers(
      std::vector<boost::asio::io_context>& contexts)
    {
        std::vector<boost::asio::io_context*> result;
        for (auto& each : contexts) {
            result.push_back(&each);
        }
        return result;
    }

    std::unique_ptr<place> open()
    {
        return std::unique_ptr<place>(new place(threads_));
    }

    /// @return the number of the thread
    std::size_t thread_of(const place& p) const
    {
        return static_cast<std::size_t>(&p.context() - contexts_.data());
    }

    std::vector<std::size_t> open_many(int count)
    {
        std::vector<std::size_t> threads;
        for (int i = 0; i < count; ++i) {
            places_.push_back(open());
            threads.push_back(thread_of(*places_.back()));
        }
        return threads;
    }

    std::vector<boost::asio::io_context> contexts_{ 3 };
    internal::socket::write_threads threads_{ pointers(contexts_) };
    std::vector<std::unique_ptr<place>> places_;
};

TEST_F(write_threads_test, gives_each_thread_three_connections_first)
{
    ASSERT_EQ((std::vector<std::size_t>{ 0, 0, 0, 1, 1, 1, 2, 2, 2 }),
              open_many(9));
    // Then all get the same
    ASSERT_EQ((std::vector<std::size_t>{ 0, 1, 2, 0, 1, 2 }), open_many(6));
}

TEST_F(write_threads_test, gives_each_thread_as_many_first_as_it_is_told)
{
    internal::socket::write_threads two_each(pointers(contexts_), 2);
    std::vector<std::unique_ptr<place>> places;
    std::vector<std::size_t> threads;
    for (int i = 0; i < 8; ++i) {
        places.emplace_back(new place(two_each));
        threads.push_back(thread_of(*places.back()));
    }
    ASSERT_EQ((std::vector<std::size_t>{ 0, 0, 1, 1, 2, 2, 0, 1 }), threads);
}

TEST_F(write_threads_test, keeps_few_connections_on_one_thread_when_they_reopen)
{
    open_many(3);
    for (int i = 0; i < 100; ++i) {
        auto& reopened = places_[i % 3];
        reopened->give_back();
        reopened = open();
        ASSERT_EQ(0U, thread_of(*reopened));
    }
}

TEST_F(write_threads_test, takes_a_place_back_once)
{
    open_many(4);
    places_[0]->give_back();
    places_[0]->give_back();
    ASSERT_EQ(0U, thread_of(*places_[0]));
    // Also when it is destroyed
    places_.erase(places_.begin());

    // One place on the first thread, two on the second one
    ASSERT_EQ((std::vector<std::size_t>{ 0, 1, 1, 2 }), open_many(4));
}

TEST_F(write_threads_test, fills_the_thread_with_the_fewest_when_all_are_full)
{
    open_many(12);
    // Both are on the last thread, which has two left then
    places_[7].reset();
    places_[8].reset();
    ASSERT_EQ((std::vector<std::size_t>{ 2, 2, 0, 1, 2 }), open_many(5));
}

TEST_F(write_threads_test, works_with_one_thread)
{
    std::vector<boost::asio::io_context> one(1);
    internal::socket::write_threads threads(pointers(one));
    std::vector<std::unique_ptr<place>> places;
    for (int i = 0; i < 10; ++i) {
        places.push_back(std::unique_ptr<place>(new place(threads)));
        ASSERT_EQ(&one[0], &places.back()->context());
    }
}

TEST_F(write_threads_test, gets_the_place_of_a_socket_back_before_it_connected)
{
    open_many(2);
    boost::asio::io_context io;
    boost::asio::ip::tcp::resolver resolver(io);
    config::socket_options options;
    std::chrono::milliseconds timeout(1000);
    auto new_socket = [&]() {
        return std::unique_ptr<internal::socket::TcpSocket>(
          new internal::socket::TcpSocket(
            io, threads_, address("127.0.0.1", 1), options, timeout, resolver));
    };

    auto closed = new_socket();
    ASSERT_EQ(1U, thread_of(*open()));
    // As after a connect that failed
    closed->close();
    ASSERT_EQ(0U, thread_of(*open()));
    auto destroyed = new_socket();
    ASSERT_EQ(1U, thread_of(*open()));
    destroyed.reset();
    ASSERT_EQ(0U, thread_of(*open()));
    closed.reset();
    ASSERT_EQ((std::vector<std::size_t>{ 0, 1 }), open_many(2));
}

TEST_F(write_threads_test, counts_right_when_many_open_and_close_at_once)
{
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([this]() {
            for (int i = 0; i < 20000; ++i) {
                auto first = open();
                auto second = open();
                first->give_back();
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    ASSERT_EQ((std::vector<std::size_t>{ 0, 0, 0, 1, 1, 1, 2, 2, 2 }),
              open_many(9));
}

/**
 * A thread that reads at a clock of its own.
 */
class response_delivery_test : public ::testing::Test
{
protected:
    /**
     * @param share how much of a processor the thread uses while it delivers
     * the responses. It uses half of that while others do.
     * @param rate responses per second
     */
    void read(double share, double rate, std::chrono::milliseconds duration)
    {
        const std::chrono::milliseconds step(100);
        for (auto end = now_ + duration; now_ < end;) {
            now_ += step;
            bool by_others = delivery_.by_response_threads();
            by_reader_ += by_others ? 0 * step : step;
            used_ += std::chrono::duration_cast<std::chrono::nanoseconds>(
              step * (by_others ? share / 2 : share));
            // Not the clock of the thread that runs the test
            delivery_.count(static_cast<std::size_t>(rate / 10));
            auto before = delivery_.by_response_threads();
            delivery_.end_window(now_, used_);
            changes_ += before != delivery_.by_response_threads();
        }
    }

    spi::impl::response_delivery delivery_;
    spi::impl::response_delivery::clock::time_point now_ =
      spi::impl::response_delivery::clock::now();
    std::chrono::nanoseconds used_{ std::chrono::seconds(100) };
    /// How long the thread has delivered
    std::chrono::milliseconds by_reader_{ 0 };
    int changes_{ 0 };
};

TEST_F(response_delivery_test, stays_with_a_thread_that_has_time)
{
    read(0.8, 100000, std::chrono::seconds(60));
    ASSERT_FALSE(delivery_.by_response_threads());
    ASSERT_EQ(0, changes_);
}

TEST_F(response_delivery_test, goes_to_the_response_threads_when_it_is_busy)
{
    read(0.95, 200000, std::chrono::milliseconds(300));
    ASSERT_TRUE(delivery_.by_response_threads());

    // It has less to do now, but would be busy again
    by_reader_ = std::chrono::milliseconds(0);
    read(0.95, 200000, std::chrono::minutes(10));
    ASSERT_TRUE(delivery_.by_response_threads());
    ASSERT_GE(std::chrono::seconds(2), by_reader_);
}

TEST_F(response_delivery_test, comes_back_after_a_busy_moment)
{
    read(0.95, 200000, std::chrono::milliseconds(300));
    ASSERT_TRUE(delivery_.by_response_threads());

    // As many responses as before
    read(0.5, 200000, std::chrono::seconds(2));
    ASSERT_FALSE(delivery_.by_response_threads());
    read(0.5, 200000, std::chrono::minutes(1));
    ASSERT_FALSE(delivery_.by_response_threads());
    ASSERT_EQ(2, changes_);
}

TEST_F(response_delivery_test, comes_back_only_with_time_to_spare)
{
    // Not busy enough to hand over
    read(0.8, 200000, std::chrono::minutes(1));
    ASSERT_FALSE(delivery_.by_response_threads());

    read(0.95, 200000, std::chrono::milliseconds(100));
    ASSERT_TRUE(delivery_.by_response_threads());
    by_reader_ = std::chrono::milliseconds(0);
    read(0.8, 200000, std::chrono::minutes(10));
    ASSERT_TRUE(delivery_.by_response_threads());
    ASSERT_GE(std::chrono::seconds(2), by_reader_);
    read(0.7, 200000, std::chrono::seconds(61));
    ASSERT_FALSE(delivery_.by_response_threads());
}

TEST_F(response_delivery_test, comes_back_a_minute_after_a_long_busy_time)
{
    read(0.95, 200000, std::chrono::minutes(10));
    read(0.5, 200000, std::chrono::seconds(61));
    ASSERT_FALSE(delivery_.by_response_threads());

    // And soon when it was busy for a moment only after that
    read(0.5, 200000, std::chrono::minutes(2));
    read(0.95, 200000, std::chrono::milliseconds(100));
    ASSERT_TRUE(delivery_.by_response_threads());
    read(0.5, 200000, std::chrono::seconds(2));
    ASSERT_FALSE(delivery_.by_response_threads());
}

TEST_F(response_delivery_test, comes_back_when_there_are_fewer_responses)
{
    read(0.95, 200000, std::chrono::seconds(2));
    read(0.4, 100000, std::chrono::seconds(2));
    ASSERT_FALSE(delivery_.by_response_threads());
}

TEST_F(response_delivery_test, changes_once_a_second_at_most)
{
    for (int i = 0; i < 100; ++i) {
        read(0.95, 200000, std::chrono::milliseconds(100));
        read(0.1, 1000, std::chrono::milliseconds(100));
    }
    ASSERT_LT(0, changes_);
    ASSERT_GE(20, changes_);
}

#if defined(BOOST_ASIO_HAS_TIMERFD)
TEST(write_pause_test, goes_on_after_each_pause)
{
    boost::asio::io_context io;
    boost::asio::io_context::strand strand(io);
    internal::socket::write_pause pause(io);

    // More could be refused if the timers of the machine are late
    for (int i = 0; i < 3; ++i) {
        bool went_on = false;
        bool on_strand = false;
        auto start = std::chrono::steady_clock::now();
        ASSERT_TRUE(pause.start(strand, [&]() {
            went_on = true;
            on_strand = strand.running_in_this_thread();
        }));
        ASSERT_FALSE(went_on);

        io.restart();
        io.run();

        ASSERT_TRUE(went_on);
        ASSERT_TRUE(on_strand);
        ASSERT_LE(internal::socket::pause_meter::PAUSE.count(),
                  std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
    }
}

TEST(write_pause_test, frees_what_it_holds_if_the_client_ends_during_a_pause)
{
    auto connection = std::make_shared<int>(0);
    std::weak_ptr<int> held = connection;
    bool went_on = false;
    {
        boost::asio::io_context io;
        boost::asio::io_context::strand strand(io);
        internal::socket::write_pause pause(io);
        ASSERT_TRUE(
          pause.start(strand, [connection, &went_on]() { went_on = true; }));
        connection.reset();
        ASSERT_FALSE(held.expired());
    }
    ASSERT_TRUE(held.expired());
    ASSERT_FALSE(went_on);
}
#endif

/**
 * Completes a handled result the way the client does, without a member.
 */
class handled_invocation_result_test : public ::testing::Test
{
protected:
    ~handled_invocation_result_test() override
    {
        if (responder_.joinable()) {
            responder_.join();
        }
    }

    /// The response handler returns 1, or throws if fail_on_response_ is set
    boost::shared_ptr<spi::impl::invocation_result> make_result(
      std::function<int(const boost::exception_ptr&)> on_exception)
    {
        auto result = spi::impl::make_handled_result<int>(
          [this](protocol::ClientMessage&) {
              ++responses_;
              if (fail_on_response_) {
                  throw std::logic_error("of the response handler");
              }
              return 1;
          },
          [this, on_exception](const boost::exception_ptr& exception) {
              ++exceptions_;
              return on_exception(exception);
          });
        future_ = spi::impl::future_of(result);
        return result;
    }

    boost::shared_ptr<spi::impl::invocation_result> make_result()
    {
        return make_result([](const boost::exception_ptr& exception) -> int {
            boost::rethrow_exception(exception);
        });
    }

    std::shared_ptr<protocol::ClientMessage> response_ =
      std::make_shared<protocol::ClientMessage>(
        protocol::codec::client_ping_encode());
    boost::exception_ptr exception_ =
      boost::copy_exception(std::runtime_error("failed"));
    boost::future<int> future_;
    bool fail_on_response_{ false };
    std::atomic<int> responses_{ 0 };
    std::atomic<int> exceptions_{ 0 };
    std::thread responder_;
};

TEST_F(handled_invocation_result_test, handles_the_response_when_it_arrives)
{
    auto result = make_result();

    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_EQ(1, responses_);
    ASSERT_TRUE(future_.is_ready());
    ASSERT_EQ(1, future_.get());
    ASSERT_EQ(1, responses_);
}

TEST_F(handled_invocation_result_test, handles_the_response_without_a_future)
{
    auto result = make_result();
    future_ = boost::future<int>();

    ASSERT_TRUE(result->is_needed_without_future());
    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_EQ(1, responses_);
}

TEST_F(handled_invocation_result_test, get_releases_the_owner)
{
    auto invocation = std::make_shared<owner_with_pool>(1);
    std::weak_ptr<owner_with_pool> owner = invocation;
    auto result = make_result();
    result->set_owner(std::move(invocation));
    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_EQ(1, future_.get());

    ASSERT_TRUE(owner.expired());
}

TEST_F(handled_invocation_result_test, keeps_its_owner_as_long_as_the_future)
{
    auto invocation = std::make_shared<owner_with_pool>(1);
    std::weak_ptr<owner_with_pool> owner = invocation;
    auto result = make_result();

    // What the invocation does with the outcome
    result->set_owner(std::move(invocation));
    ASSERT_TRUE(result->set_value(response_, false));
    result.reset();

    ASSERT_FALSE(owner.expired());
    future_ = boost::future<int>();
    ASSERT_TRUE(owner.expired());
}

TEST_F(handled_invocation_result_test,
       passes_on_an_exception_of_the_response_handler)
{
    fail_on_response_ = true;
    auto result = make_result();

    ASSERT_TRUE(result->set_value(response_, false));

    ASSERT_THROW(future_.get(), std::logic_error);
    ASSERT_EQ(0, exceptions_);
}

TEST_F(handled_invocation_result_test,
       handles_an_exception_only_where_it_may_block)
{
    auto result = make_result([](const boost::exception_ptr&) { return 2; });

    ASSERT_FALSE(result->set_exception(exception_, false));
    ASSERT_EQ(0, exceptions_);
    ASSERT_FALSE(future_.is_ready());

    ASSERT_TRUE(result->set_exception(exception_, true));
    ASSERT_EQ(1, exceptions_);
    ASSERT_EQ(2, future_.get());
}

TEST_F(handled_invocation_result_test, leaves_an_exception_to_a_sleeping_reader)
{
    // So a call that fails ends also if all user threads wait for calls
    std::thread::id handled_on;
    bool fail = false;
    auto deliver_to_sleeper =
      [this](const boost::shared_ptr<spi::impl::invocation_result>& result) {
          EXPECT_TRUE(is_accepted_or_delivered([&](bool may_block) {
              return result->set_exception(exception_, may_block);
          }));
      };
    auto on_exception = [&](const boost::exception_ptr&) {
        handled_on = std::this_thread::get_id();
        if (fail) {
            throw std::logic_error("of the exception handler");
        }
        return 2;
    };

    std::thread(deliver_to_sleeper, make_result(on_exception)).swap(responder_);
    ASSERT_EQ(2, future_.get());
    ASSERT_EQ(std::this_thread::get_id(), handled_on);
    ASSERT_EQ(1, exceptions_);
    responder_.join();

    fail = true;
    std::thread(deliver_to_sleeper, make_result(on_exception)).swap(responder_);
    ASSERT_THROW(future_.get(), std::logic_error);
    ASSERT_EQ(2, exceptions_);
}

TEST_F(handled_invocation_result_test,
       a_thread_that_comes_later_handles_the_exception)
{
    std::thread::id handled_on;
    auto result = make_result([&](const boost::exception_ptr&) {
        handled_on = std::this_thread::get_id();
        return 2;
    });

    ASSERT_FALSE(result->set_exception(exception_, false));
    late_delivery by_pool([&] { result->set_exception(exception_, true); });
    ASSERT_EQ(2, future_.get());
    ASSERT_FALSE(by_pool.was_needed());
    ASSERT_EQ(std::this_thread::get_id(), handled_on);

    // Now the user executor gets to it
    ASSERT_TRUE(result->set_exception(exception_, true));
    ASSERT_EQ(1, exceptions_);
}

TEST_F(handled_invocation_result_test,
       a_continuation_is_run_with_the_handler_by_its_reader)
{
    auto result = make_result([](const boost::exception_ptr&) { return 2; });
    std::thread::id ran_on;
    auto next = future_.then(boost::launch::sync, [&](boost::future<int> f) {
        ran_on = std::this_thread::get_id();
        return f.get() + 1;
    });

    ASSERT_FALSE(result->set_exception(exception_, false));
    late_delivery by_pool([&] { result->set_exception(exception_, true); });
    ASSERT_EQ(3, next.get());
    ASSERT_FALSE(by_pool.was_needed());
    ASSERT_EQ(std::this_thread::get_id(), ran_on);

    ASSERT_TRUE(result->set_exception(exception_, true));
    ASSERT_EQ(1, exceptions_);
}

TEST_F(handled_invocation_result_test,
       one_thread_handles_the_exception_if_many_come)
{
    for (int i = 0; i < 300; ++i) {
        exceptions_ = 0;
        auto result =
          make_result([](const boost::exception_ptr&) { return 2; });
        auto shared = future_.share();
        std::atomic<int> sum{ 0 };
        std::vector<std::thread> threads;
        for (int k = 0; k < 3; ++k) {
            threads.emplace_back([&sum, shared] { sum += shared.get(); });
        }
        threads.emplace_back([this, result] {
            // As the invocation does
            if (!result->set_exception(exception_, false)) {
                EXPECT_TRUE(result->set_exception(exception_, true));
            }
        });
        for (auto& each : threads) {
            each.join();
        }
        ASSERT_EQ(6, sum);
        ASSERT_EQ(1, exceptions_);
    }
}

/// Of a client which can be destroyed
class owner_with_guard : public spi::impl::result_owner
{
public:
    util::hz_thread_pool& user_executor() const override { return pool_; }

    util::lifetime_guard* client_guard() const override { return &guard_; }

    mutable util::hz_thread_pool pool_{ 1 };
    mutable util::lifetime_guard guard_;
};

TEST_F(handled_invocation_result_test,
       a_client_is_not_destroyed_while_a_reader_handles)
{
    auto owner = std::make_shared<owner_with_guard>();
    std::atomic<bool> is_closed{ false };
    std::atomic<bool> closed_too_early{ false };
    auto result = make_result([&](const boost::exception_ptr&) {
        // The one who destroys the client comes now
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        closed_too_early = is_closed.load();
        return 2;
    });
    result->set_owner(owner);
    responder_ = std::thread([&, result]() {
        // Lets the reader fall asleep
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // It enters the guard for the reader, which may not have woken up yet
        EXPECT_TRUE(is_accepted_or_delivered([&](bool may_block) {
            return result->set_exception(exception_, may_block);
        }));
        owner->guard_.close();
        is_closed = true;
    });

    ASSERT_EQ(2, future_.get());
    responder_.join();
    ASSERT_FALSE(closed_too_early);
}

TEST_F(handled_invocation_result_test,
       a_reader_leaves_the_handler_alone_when_the_client_is_gone)
{
    auto owner = std::make_shared<owner_with_guard>();
    owner->guard_.close();
    std::thread::id handled_on;
    auto result = make_result([&](const boost::exception_ptr&) {
        handled_on = std::this_thread::get_id();
        return 2;
    });
    result->set_owner(owner);
    std::thread::id pool_thread;
    std::atomic<bool> was_refused{ false };
    responder_ = std::thread([&, result]() {
        pool_thread = std::this_thread::get_id();
        was_refused = !result->set_exception(exception_, false);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        EXPECT_TRUE(result->set_exception(exception_, true));
    });

    ASSERT_EQ(2, future_.get());
    responder_.join();
    ASSERT_TRUE(was_refused);
    ASSERT_EQ(pool_thread, handled_on);
    ASSERT_EQ(1, exceptions_);
}

TEST_F(handled_invocation_result_test, passes_on_what_the_handler_throws)
{
    auto result = make_result();

    ASSERT_TRUE(result->set_exception(exception_, true));

    ASSERT_THROW(future_.get(), std::runtime_error);
}

TEST_F(handled_invocation_result_test,
       handles_the_response_once_when_a_continuation_waits)
{
    auto result = make_result();
    std::atomic<int> calls{ 0 };
    auto next = future_.then(boost::launch::sync, [&](boost::future<int> f) {
        ++calls;
        return f.get() + 1;
    });

    ASSERT_FALSE(result->set_value(response_, false));
    ASSERT_EQ(1, responses_);
    ASSERT_EQ(0, calls);

    ASSERT_TRUE(result->set_value(response_, true));
    ASSERT_EQ(1, responses_);
    ASSERT_EQ(1, calls);
    ASSERT_EQ(2, next.get());
}

TEST_F(handled_invocation_result_test, handles_a_broken_promise)
{
    auto result = make_result();

    result->abandon();

    ASSERT_EQ(1, exceptions_);
    ASSERT_THROW(future_.get(), boost::broken_promise);
}

TEST_F(handled_invocation_result_test, wakes_a_thread_which_waits)
{
    auto result = make_result();
    std::atomic<int> value{ 0 };
    std::thread reader([&]() { value = future_.get(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    ASSERT_TRUE(result->set_value(response_, false));
    reader.join();

    ASSERT_EQ(1, value);
}

/**
 * Delivers to the parts of a collector the way invocations do, without a
 * member. A response carries the index of its part as its correlation id.
 */
class response_collector_test : public ::testing::Test
{
protected:
    using parts_t =
      std::vector<boost::shared_ptr<spi::impl::invocation_result>>;

    /// @return the future of the ids of the responses, as the merger sees them
    boost::future<std::vector<int64_t>> collect(std::size_t count)
    {
        auto collector =
          boost::make_shared<spi::impl::response_collector>(count);
        auto merger = [this](spi::impl::response_collector& responses) {
            ++merges_;
            std::vector<int64_t> ids;
            responses.for_each_response([&](protocol::ClientMessage& response) {
                ids.push_back(response.get_correlation_id());
            });
            return ids;
        };
        auto future = spi::impl::future_of_collected<std::vector<int64_t>>(
          collector, merger, nullptr);
        for (std::size_t i = 0; i < count; ++i) {
            parts_.push_back(
              spi::impl::response_collector::part_result(collector, i));
        }
        return future;
    }

    static std::shared_ptr<protocol::ClientMessage> response(int64_t id)
    {
        auto message = std::make_shared<protocol::ClientMessage>(
          protocol::codec::client_ping_encode());
        message->set_correlation_id(id);
        return message;
    }

    parts_t parts_;
    std::atomic<int> merges_{ 0 };
};

TEST_F(response_collector_test, completes_when_the_last_response_arrived)
{
    auto future = collect(3);

    ASSERT_TRUE(parts_[2]->set_value(response(2), false));
    ASSERT_TRUE(parts_[0]->set_value(response(0), false));
    ASSERT_FALSE(future.is_ready());

    ASSERT_TRUE(parts_[1]->set_value(response(1), false));
    ASSERT_TRUE(future.is_ready());
    ASSERT_EQ(0, merges_);

    ASSERT_EQ((std::vector<int64_t>{ 0, 1, 2 }), future.get());
    ASSERT_EQ(1, merges_);
}

TEST_F(response_collector_test,
       reports_the_first_exception_of_the_parts_after_every_outcome_arrived)
{
    auto future = collect(3);

    ASSERT_TRUE(parts_[2]->set_exception(
      boost::copy_exception(std::runtime_error("of the last part")), false));
    ASSERT_TRUE(parts_[1]->set_exception(
      boost::copy_exception(std::logic_error("of the middle part")), false));
    ASSERT_FALSE(future.is_ready());

    ASSERT_TRUE(parts_[0]->set_value(response(0), false));
    ASSERT_TRUE(future.is_ready());
    ASSERT_THROW(future.get(), std::logic_error);
    ASSERT_EQ(0, merges_);
}

TEST_F(response_collector_test, an_abandoned_part_breaks_the_promise)
{
    auto future = collect(2);

    parts_[0]->abandon();
    ASSERT_FALSE(future.is_ready());

    ASSERT_TRUE(parts_[1]->set_value(response(1), false));
    ASSERT_THROW(future.get(), boost::broken_promise);
}

TEST_F(response_collector_test, does_not_run_a_continuation_unless_asked)
{
    std::atomic<int> calls{ 0 };
    auto future = collect(2).then(boost::launch::sync,
                                  [&](boost::future<std::vector<int64_t>> f) {
                                      ++calls;
                                      return f.get().size();
                                  });

    ASSERT_TRUE(parts_[0]->set_value(response(0), false));
    auto last = response(1);
    ASSERT_FALSE(parts_[1]->set_value(last, false));
    ASSERT_EQ(0, calls);
    ASSERT_FALSE(future.is_ready());

    ASSERT_TRUE(parts_[1]->set_value(last, true));
    ASSERT_EQ(1, calls);
    ASSERT_EQ(2U, future.get());
    ASSERT_EQ(1, merges_);
}

TEST_F(response_collector_test,
       does_not_run_a_continuation_for_an_exception_unless_asked)
{
    std::atomic<int> calls{ 0 };
    auto future = collect(2).then(boost::launch::sync,
                                  [&](boost::future<std::vector<int64_t>> f) {
                                      ++calls;
                                      return f.get().size();
                                  });
    auto exception = boost::copy_exception(std::runtime_error("failed"));

    ASSERT_TRUE(parts_[1]->set_exception(exception, false));
    ASSERT_FALSE(parts_[0]->set_value(response(0), false));
    ASSERT_EQ(0, calls);

    ASSERT_TRUE(parts_[0]->set_value(response(0), true));
    ASSERT_EQ(1, calls);
    ASSERT_THROW(future.get(), std::runtime_error);
}

TEST_F(response_collector_test, the_future_alone_keeps_the_parts)
{
    auto future = collect(2);
    boost::weak_ptr<spi::impl::invocation_result> of_an_invocation = parts_[0];
    parts_.clear();
    ASSERT_FALSE(of_an_invocation.expired());

    future = boost::future<std::vector<int64_t>>();

    ASSERT_TRUE(of_an_invocation.expired());
}

TEST_F(response_collector_test, get_releases_the_parts)
{
    auto future = collect(2);
    ASSERT_TRUE(parts_[0]->set_value(response(0), false));
    ASSERT_TRUE(parts_[1]->set_value(response(1), false));
    boost::weak_ptr<spi::impl::invocation_result> of_an_invocation = parts_[0];
    parts_.clear();
    ASSERT_FALSE(of_an_invocation.expired());

    ASSERT_EQ((std::vector<int64_t>{ 0, 1 }), future.get());

    ASSERT_TRUE(of_an_invocation.expired());
}

TEST_F(response_collector_test, ignores_the_outcome_if_the_future_is_gone)
{
    // The calls of the parts are in flight when the caller drops the future
    collect(2);
    ASSERT_TRUE(parts_[0]->set_value(response(0), false));
    ASSERT_TRUE(parts_[1]->set_value(response(1), false));

    collect(2);
    ASSERT_TRUE(parts_[2]->set_value(response(0), false));
    ASSERT_TRUE(parts_[3]->set_exception(
      boost::copy_exception(std::runtime_error("failed")), false));

    ASSERT_EQ(0, merges_);
}

TEST_F(response_collector_test, completes_once_when_threads_deliver_together)
{
    const int rounds = 2000;
    const std::size_t count = 4;
    for (int round = 0; round < rounds; ++round) {
        parts_.clear();
        auto future = collect(count);
        std::atomic<bool> go{ false };
        std::vector<std::thread> threads;
        for (std::size_t i = 0; i < count; ++i) {
            threads.emplace_back([&, i]() {
                auto message = response(static_cast<int64_t>(i));
                while (!go.load()) {
                }
                ASSERT_TRUE(parts_[i]->set_value(message, false));
            });
        }
        go = true;
        const bool completed = future.wait_for(boost::chrono::seconds(60)) ==
                               boost::future_status::ready;
        for (auto& thread : threads) {
            thread.join();
        }
        ASSERT_TRUE(completed);
        ASSERT_EQ((std::vector<int64_t>{ 0, 1, 2, 3 }), future.get());
    }
    ASSERT_EQ(rounds, merges_);
}

/**
 * Deserialized by user code, which the test provides.
 */
struct user_deserialized
{
    static std::function<void()> on_read;
};

std::function<void()> user_deserialized::on_read;

struct without_serializer
{};

} // namespace test

namespace serialization {
template<>
struct hz_serializer<test::user_deserialized> : custom_serializer
{
    static constexpr int32_t get_type_id() noexcept { return 1499; }

    static void write(const test::user_deserialized&, object_data_output& out)
    {
        out.write<byte>(1);
    }

    static test::user_deserialized read(object_data_input&)
    {
        test::user_deserialized::on_read();
        return {};
    }
};
} // namespace serialization

namespace test {

/**
 * The parameters are the number of response threads, whether they are dynamic
 * and how long they wait awake before they sleep. A single IO thread makes
 * every response depend on that thread.
 */
class map_response_processing_test
  : public ClientTest
  , public ::testing::WithParamInterface<std::tuple<int, bool, int>>
{
protected:
    static void SetUpTestSuite()
    {
        member_ = new HazelcastServer{ default_server_factory() };
        second_member_ = new HazelcastServer{ default_server_factory() };
    }

    static void TearDownTestSuite()
    {
        delete second_member_;
        second_member_ = nullptr;
        delete member_;
        member_ = nullptr;
    }

    void SetUp() override
    {
        auto config = get_config();
        config.set_property(client_properties::IO_THREAD_COUNT, "1");
        config.set_property(client_properties::RESPONSE_THREAD_COUNT,
                            std::to_string(std::get<0>(GetParam())));
        config.set_property(client_properties::RESPONSE_THREAD_DYNAMIC,
                            std::get<1>(GetParam()) ? "true" : "false");
        config.set_property(client_properties::RESPONSE_THREAD_SPIN_MICROS,
                            std::to_string(std::get<2>(GetParam())));
        configure(config);
        client_ = std::unique_ptr<hazelcast_client>(
          new hazelcast_client(new_client(std::move(config)).get()));
        map_ = client_->get_map(get_test_name()).get();
        map_->put<int, std::string>(1, "one").get();
        map_->put<int, std::string>(2, "two").get();
    }

    void TearDown() override
    {
        if (map_) {
            map_->destroy().get();
            map_.reset();
        }
        if (client_) {
            client_->shutdown().get();
            client_.reset();
        }
    }

    /// Reads key 1 with a request of its own
    boost::future<boost::optional<serialization::pimpl::data>> invoke_get(
      std::weak_ptr<spi::impl::ClientInvocation>& invocation)
    {
        spi::ClientContext context(*client_);
        auto key = context.get_serialization_service().to_data<int>(1);
        auto decoder = [](protocol::ClientMessage& response) {
            return response
              .get_first_optional_var_sized_field<serialization::pimpl::data>();
        };
        auto result = spi::impl::make_decoded_result<
          boost::optional<serialization::pimpl::data>,
          decltype(decoder)>(decoder, context.get_lifetime_guard());
        auto future = spi::impl::future_of(result);
        auto request = protocol::codec::map_get_encode(
          map_->get_name(), key, util::get_current_thread_id());
        auto created = spi::impl::ClientInvocation::create(
          context,
          request,
          map_->get_name(),
          context.get_partition_service().get_partition_id(key));
        invocation = created;
        spi::impl::ClientInvocation::invoke(created, result);
        return future;
    }

    util::concurrency_detection& detection()
    {
        return spi::ClientContext(*client_)
          .get_invocation_service()
          .get_concurrency_detection();
    }

    virtual void configure(client_config&) {}

    /// Looks while the threads make their calls: the detection lasts for a time
    /// after the last two calls that met, and on a slow run the responses take
    /// longer than that to arrive.
    bool is_detected_while_threads_call()
    {
        auto& concurrency = detection();
        std::atomic<bool> detected{ false };
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([this, &concurrency, &detected]() {
                std::vector<boost::future<boost::optional<std::string>>>
                  futures;
                for (int i = 0; i < 500; ++i) {
                    futures.push_back(map_->get<int, std::string>(1));
                    if (concurrency.is_detected()) {
                        detected = true;
                    }
                }
                for (auto& f : futures) {
                    f.get();
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }
        return detected;
    }

    static bool has_threads() { return std::get<0>(GetParam()) > 0; }

    static bool is_dynamic() { return std::get<1>(GetParam()); }

    /// As if several threads used the client all the time
    void detect_for_long()
    {
        detection().on_detected(
          util::concurrency_detection::now() +
          std::chrono::nanoseconds(std::chrono::minutes(5)).count());
    }

    /// Tells which thread stored the response
    class thread_result : public spi::impl::invocation_result
    {
    public:
        explicit thread_result(bool is_costly)
          : is_costly_(is_costly)
        {
        }
        void set_owner(std::shared_ptr<spi::impl::result_owner>) override {}
        bool is_needed_without_future() const override { return true; }
        bool is_costly_to_set() const override { return is_costly_; }
        bool set_value(const std::shared_ptr<protocol::ClientMessage>&,
                       bool) override
        {
            thread_.set_value(std::this_thread::get_id());
            return true;
        }
        bool set_exception(const boost::exception_ptr& e, bool) override
        {
            thread_.set_exception(e);
            return true;
        }
        void abandon() override {}

        boost::promise<std::thread::id> thread_;

    private:
        const bool is_costly_;
    };

    /// Reads key 1
    boost::future<std::thread::id> thread_of_response(bool is_costly)
    {
        spi::ClientContext context(*client_);
        auto key = context.get_serialization_service().to_data<int>(1);
        auto to = boost::make_shared<thread_result>(is_costly);
        auto future = to->thread_.get_future();
        auto request = protocol::codec::map_get_encode(
          map_->get_name(), key, util::get_current_thread_id());
        spi::impl::ClientInvocation::invoke(
          spi::impl::ClientInvocation::create(
            context,
            request,
            map_->get_name(),
            context.get_partition_service().get_partition_id(key)),
          to);
        return future;
    }

    /// The one to the member which has key 1. The client opens it a moment
    /// after it started if it connected to the other member first.
    std::shared_ptr<connection::Connection> connection_of_key()
    {
        spi::ClientContext context(*client_);
        auto key = context.get_serialization_service().to_data<int>(1);
        auto& partitions = context.get_partition_service();
        auto partition = partitions.get_partition_id(key);
        for (int i = 0; i < 3000; ++i) {
            auto connection = context.get_connection_manager().get_connection(
              partitions.get_partition_owner(partition));
            if (connection) {
                return connection;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        throw std::runtime_error("no connection to the owner of the key");
    }

    /// Runs it on the thread which reads that connection
    template<typename F>
    auto run_on_reader(F f) -> decltype(f())
    {
        auto task = std::make_shared<std::packaged_task<decltype(f())()>>(f);
        auto result = task->get_future();
        boost::asio::post(connection_of_key()->get_socket().get_executor(),
                          [task]() { (*task)(); });
        return result.get();
    }

    /// Keeps the only IO thread from reading until all responses are there
    std::size_t count_by_reader_in_one_read(std::size_t responses)
    {
        auto release = std::make_shared<std::promise<void>>();
        auto reader = std::make_shared<std::promise<std::thread::id>>();
        boost::asio::post(connection_of_key()->get_socket().get_executor(),
                          [release, reader]() {
                              reader->set_value(std::this_thread::get_id());
                              release->get_future().wait();
                          });
        auto reader_id = reader->get_future().get();
        std::vector<boost::future<std::thread::id>> threads;
        for (std::size_t i = 0; i < responses; ++i) {
            threads.push_back(thread_of_response(false));
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
        release->set_value();

        std::size_t by_reader = 0;
        for (auto& thread : threads) {
            by_reader += thread_in_time(std::move(thread)) == reader_id;
            if (HasFailure()) {
                break;
            }
        }
        return by_reader;
    }

    /// A response that nobody delivers fails the test and does not hold it up
    /// @return the id of no thread if none came
    static std::thread::id thread_in_time(boost::future<std::thread::id> thread)
    {
        if (thread.wait_for(boost::chrono::seconds(60)) !=
            boost::future_status::ready) {
            ADD_FAILURE() << "A response was not delivered";
            return {};
        }
        return thread.get();
    }

    /**
     * Keeps the only thread that writes for the connections from doing so, as
     * long as this object exists.
     */
    class held_write_thread
    {
    public:
        explicit held_write_thread(hazelcast_client& client)
        {
            spi::ClientContext context(client);
            // The client has one IO thread, so these are the one which reads
            // and the one which writes
            auto& contexts = context.get_connection_manager().io_contexts_;
            auto release = release_;
            auto held = std::make_shared<std::promise<void>>();
            boost::asio::post(*contexts.at(1), [release, held]() {
                held->set_value();
                release->get_future().wait();
            });
            held->get_future().wait();
        }

        ~held_write_thread() { release_->set_value(); }

    private:
        std::shared_ptr<std::promise<void>> release_ =
          std::make_shared<std::promise<void>>();
    };

    /// @return whether this thread writes the request of its next call, and
    /// does not leave it to the thread that writes for the connections
    bool writes_next_request()
    {
        auto connection = connection_of_key();
        boost::future<boost::optional<std::string>> value;
        bool is_written = false;
        {
            held_write_thread held(*client_);
            // Later than now, so that the client does not take the connection
            // for idle and write to it
            auto mark =
              std::chrono::steady_clock::now() + std::chrono::hours(1);
            connection->last_write_time(mark);
            value = map_->get<int, std::string>(1);
            is_written = connection->last_write_time() != mark;
        }
        EXPECT_EQ(boost::future_status::ready,
                  value.wait_for(boost::chrono::seconds(60)));
        EXPECT_EQ("one", value.get().value());
        return is_written;
    }

    /// Lasts, since it is told at a time to come
    /// @return whether it is so now
    bool set_reader_busy(bool is_busy)
    {
        auto connection = connection_of_key();
        auto now = later_ += std::chrono::seconds(10);
        return run_on_reader([connection, now, is_busy]() {
            auto& delivery = connection->response_delivery_;
            const std::chrono::milliseconds window(100);
            auto used = delivery.used_before_;
            delivery.end_window(now, used);
            delivery.count(is_busy ? 1000 : 0);
            delivery.end_window(now + window,
                                used + (is_busy ? window : 0 * window));
            return delivery.by_response_threads() == is_busy;
        });
    }

    spi::impl::response_delivery::clock::time_point last_window_of_reader()
    {
        auto connection = connection_of_key();
        return run_on_reader([connection]() {
            return connection->response_delivery_.window_start_;
        });
    }

    static std::chrono::nanoseconds time_used_while_busy()
    {
        using delivery = spi::impl::response_delivery;
        auto before = delivery::used_by_this_thread();
        auto end = delivery::clock::now() + std::chrono::seconds(10);
        // The clock of a thread moves in steps of 16 ms on some platforms
        while (delivery::used_by_this_thread() == before &&
               delivery::clock::now() < end) {
        }
        return delivery::used_by_this_thread() - before;
    }

    static HazelcastServer* member_;
    static HazelcastServer* second_member_;
    std::unique_ptr<hazelcast_client> client_;
    std::shared_ptr<imap> map_;
    spi::impl::response_delivery::clock::time_point later_ =
      spi::impl::response_delivery::clock::now() + std::chrono::minutes(5);
};

HazelcastServer* map_response_processing_test::member_ = nullptr;
HazelcastServer* map_response_processing_test::second_member_ = nullptr;

TEST_P(map_response_processing_test, a_value_read_after_shutdown_is_returned)
{
    auto future = map_->get<int, std::string>(1);
    future.wait();

    client_->shutdown().get();

    ASSERT_EQ(std::string("one"), future.get());
}

TEST_P(map_response_processing_test,
       a_value_read_after_the_client_is_destroyed_fails)
{
    auto future = map_->get<int, std::string>(1);
    future.wait();

    map_->destroy().get();
    map_.reset();
    client_->shutdown().get();
    client_.reset();

    ASSERT_THROW(future.get(), exception::hazelcast_client_not_active);
}

TEST_P(map_response_processing_test, continuation_can_wait_for_another_response)
{
    for (int i = 0; i < 1000; ++i) {
        auto future = map_->get<int, std::string>(1).then(
          boost::launch::sync,
          [this](boost::future<boost::optional<std::string>> f) {
              auto previous = map_->put<int, std::string>(2, "two").get();
              return f.get().value() + previous.value();
          });
        ASSERT_EQ(boost::future_status::ready,
                  future.wait_for(boost::chrono::seconds(30)))
          << "iteration " << i;
        ASSERT_EQ("onetwo", future.get());
    }
}

TEST_P(map_response_processing_test, blocked_continuation_does_not_block_others)
{
    boost::latch release{ 1 };
    boost::latch blocked{ 1 };
    // The continuation runs on the attaching thread if the response is already
    // there, so this thread must not attach it.
    std::thread caller([&]() {
        map_->get<int, std::string>(1)
          .then(boost::launch::sync,
                [&](boost::future<boost::optional<std::string>>) {
                    blocked.count_down();
                    release.wait();
                })
          .get();
    });
    ASSERT_OPEN_EVENTUALLY(blocked);

    for (int i = 0; i < 100; ++i) {
        auto get = map_->get<int, std::string>(2);
        auto status = get.wait_for(boost::chrono::seconds(30));
        if (status != boost::future_status::ready) {
            ADD_FAILURE() << "no response at iteration " << i;
            break;
        }
    }
    release.count_down();
    caller.join();
}

TEST_P(map_response_processing_test, deserializer_can_wait_for_a_response)
{
    map_->put<int, user_deserialized>(3, {}).get();
    std::atomic<int> failures{ 0 };
    user_deserialized::on_read = [&]() {
        auto get = map_->get<int, std::string>(1);
        if (get.wait_for(boost::chrono::seconds(10)) !=
            boost::future_status::ready) {
            ++failures;
        }
    };

    for (int i = 0; i < 20 && failures == 0; ++i) {
        ASSERT_TRUE((map_->get<int, user_deserialized>(3).get().has_value()));
    }

    ASSERT_EQ(0, failures);
}

TEST_P(map_response_processing_test, deserialization_failure_reaches_the_caller)
{
    auto future = map_->get<int, without_serializer>(1);

    ASSERT_THROW(future.get(), exception::hazelcast_serialization);
    ASSERT_EQ("one", (map_->get<int, std::string>(1).get().value()));
}

TEST_P(map_response_processing_test, values_larger_than_the_socket_buffers)
{
    constexpr int thread_count = 8;
    std::vector<std::thread> threads;
    std::atomic<int> failures{ 0 };
    for (int t = 0; t < thread_count; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 20; ++i) {
                auto key = 100 + t;
                std::vector<byte> value((i % 5) * 700 * 1024 + 1,
                                        static_cast<byte>(t * 20 + i));
                try {
                    map_->put<int, std::vector<byte>>(key, value).get();
                    auto read = map_->get<int, std::vector<byte>>(key).get();
                    if (!read || *read != value) {
                        ++failures;
                    }
                } catch (...) {
                    ++failures;
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    ASSERT_EQ(0, failures);
}

TEST_P(map_response_processing_test, every_concurrent_caller_gets_its_response)
{
    constexpr int thread_count = 16;
    constexpr int keys_per_thread = 200;
    std::vector<std::thread> threads;
    std::atomic<int> failures{ 0 };
    for (int t = 0; t < thread_count; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < keys_per_thread; ++i) {
                auto key = 1000 + t * keys_per_thread + i;
                try {
                    map_->put<int, int>(key, key).get();
                    auto previous = map_->put<int, int>(key, -key).get();
                    auto current = map_->get<int, int>(key).get();
                    if (previous != key || current != -key) {
                        ++failures;
                    }
                } catch (...) {
                    ++failures;
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    ASSERT_EQ(0, failures);
}

TEST_P(map_response_processing_test, response_threads_help_a_busy_thread_only)
{
    auto& handler = spi::ClientContext(*client_)
                      .get_invocation_service()
                      .get_response_handler();
    const bool has_threads = std::get<0>(GetParam()) > 0;
    const bool is_dynamic = std::get<1>(GetParam());

    ASSERT_EQ(has_threads && !is_dynamic, handler.offloads(false));
    // Nobody else waits when the client is not used concurrently
    ASSERT_FALSE(detection().is_detected());
    ASSERT_EQ(has_threads && !is_dynamic, handler.offloads(true));

    // Lasts for some time
    auto later = util::concurrency_detection::now() +
                 std::chrono::nanoseconds(std::chrono::seconds(30)).count();
    detection().on_detected(later);
    ASSERT_EQ(has_threads && !is_dynamic, handler.offloads(false));
    ASSERT_EQ(has_threads, handler.offloads(true));
}

TEST_P(map_response_processing_test, a_costly_result_keeps_no_other_waiting)
{
    detect_for_long();
    auto reader = run_on_reader([]() { return std::this_thread::get_id(); });
    ASSERT_EQ(!has_threads(),
              reader == thread_in_time(thread_of_response(true)));
    if (is_dynamic()) {
        ASSERT_EQ(reader, thread_in_time(thread_of_response(false)));
    }
}

TEST_P(map_response_processing_test,
       the_reader_leaves_most_of_a_burst_to_others)
{
    detect_for_long();
    constexpr std::size_t burst = 300;
    auto by_reader = count_by_reader_in_one_read(burst);

    if (!has_threads()) {
        ASSERT_EQ(burst, by_reader);
    } else if (!is_dynamic()) {
        ASSERT_EQ(0U, by_reader);
    } else {
        // More than once so many if the burst came with more than one read
        ASSERT_LE(spi::impl::response_delivery::MOST_OF_ONE_READ, by_reader);
        ASSERT_GT(burst / 2, by_reader);
    }
}

TEST_P(map_response_processing_test,
       a_busy_reader_leaves_all_responses_to_others)
{
    detect_for_long();
    // Not more than the reader may deliver in one read
    constexpr std::size_t few = 10;

    ASSERT_TRUE(set_reader_busy(true));
    auto by_reader = count_by_reader_in_one_read(few);
    if (!has_threads()) {
        ASSERT_EQ(few, by_reader);
    } else if (!is_dynamic()) {
        ASSERT_EQ(0U, by_reader);
    } else {
        // One that comes with a read of its own is delivered by the reader
        ASSERT_GT(few / 2, by_reader);
    }

    ASSERT_TRUE(set_reader_busy(false));
    ASSERT_EQ(has_threads() && !is_dynamic() ? 0U : few,
              count_by_reader_in_one_read(few));
}

TEST_P(map_response_processing_test, each_read_tells_how_busy_the_reader_is)
{
    auto before = last_window_of_reader();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    ASSERT_EQ("one", (map_->get<int, std::string>(1).get().value()));

    // The state is written after the response is delivered; this runs later
    ASSERT_LT(before, last_window_of_reader());
#if defined(BOOST_CHRONO_HAS_THREAD_CLOCK)
    ASSERT_LT(std::chrono::nanoseconds(0), time_used_while_busy());
#endif
}

TEST_P(map_response_processing_test, every_call_ends_when_the_client_shuts_down)
{
    std::atomic<int> sent{ 0 };
    std::atomic<int> not_ended{ 0 };
    std::atomic<int> wrong_end{ 0 };
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&]() {
            std::vector<boost::future<boost::optional<std::string>>> calls;
            try {
                while (true) {
                    calls.clear();
                    for (int i = 0; i < 16; ++i) {
                        calls.push_back(map_->get<int, std::string>(1));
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
                }
            } catch (exception::hazelcast_client_not_active&) {
                // The client is shut down
            } catch (...) {
                ++wrong_end;
            }
            // The calls behind the one that failed first, and those that this
            // thread had sent before
            for (auto& call : calls) {
                if (!call.valid()) {
                    continue;
                }
                if (call.wait_for(boost::chrono::seconds(30)) !=
                    boost::future_status::ready) {
                    ++not_ended;
                    continue;
                }
                try {
                    call.get();
                } catch (exception::hazelcast_client_not_active&) {
                } catch (...) {
                    ++wrong_end;
                }
            }
        });
    }
    WAIT_TRUE_EVENTUALLY(sent > 2000);
    const bool are_busy = sent > 2000;

    client_->shutdown().get();

    for (auto& t : threads) {
        t.join();
    }
    ASSERT_TRUE(are_busy);
    ASSERT_EQ(0, not_ended);
    // A call that the shutdown ends says so: not a broken promise, for one
    ASSERT_EQ(0, wrong_end);
}

TEST_P(map_response_processing_test, a_caller_that_is_alone_writes_its_request)
{
    // From the start of the client
    ASSERT_TRUE_EVENTUALLY(!detection().is_detected());

    ASSERT_TRUE(writes_next_request());
}

TEST_P(map_response_processing_test,
       a_caller_leaves_its_request_to_the_write_thread_if_others_call)
{
    detect_for_long();

    ASSERT_FALSE(writes_next_request());
}

TEST_P(map_response_processing_test,
       a_caller_leaves_its_request_to_the_write_thread_if_it_made_other_calls)
{
    using spi::impl::call_pattern;
    ASSERT_TRUE_EVENTUALLY(!detection().is_detected());

    // A call of this thread that it did not read yet. At a time to come, so
    // that it counts however long the next call takes.
    call_pattern::is_one_of_many(
      util::concurrency_detection::now() +
      std::chrono::nanoseconds(std::chrono::minutes(5)).count());
    ASSERT_FALSE(writes_next_request());

    // Read now
    call_pattern::awaited();
    ASSERT_TRUE(writes_next_request());
}

TEST_P(map_response_processing_test, sequential_use_is_not_detected)
{
    for (int i = 0; i < 100; ++i) {
        auto value = map_->get<int, std::string>(1).get();
        ASSERT_EQ("one", value.value());
    }
    ASSERT_FALSE(detection().is_detected());
}

TEST_P(map_response_processing_test, concurrent_use_is_detected)
{
    ASSERT_TRUE(is_detected_while_threads_call());
}

// The caller allocated the invocation, so the caller should free it: freeing
// memory on another thread is slow with many allocators.
TEST_P(map_response_processing_test, the_future_keeps_its_invocation)
{
    std::weak_ptr<spi::impl::ClientInvocation> invocation;
    auto future = invoke_get(invocation);
    future.wait();

    ASSERT_TRUE_ALL_THE_TIME(!invocation.expired(), 1);

    future = {};
    ASSERT_TRUE_EVENTUALLY(invocation.expired());
}

TEST_P(map_response_processing_test, a_dropped_future_frees_its_invocation)
{
    std::weak_ptr<spi::impl::ClientInvocation> invocation;
    invoke_get(invocation);

    ASSERT_TRUE_EVENTUALLY(invocation.expired());
}

INSTANTIATE_TEST_SUITE_P(response_threads,
                         map_response_processing_test,
                         ::testing::Values(std::make_tuple(0, true, 100),
                                           std::make_tuple(2, false, 0),
                                           std::make_tuple(2, false, 100),
                                           std::make_tuple(2, true, 100)));

class map_without_write_through_test : public map_response_processing_test
{
protected:
    void configure(client_config& config) override
    {
        config.set_property(client_properties::IO_WRITE_THROUGH, "false");
    }
};

TEST_P(map_without_write_through_test, a_caller_that_is_alone_does_not_write)
{
    ASSERT_TRUE_EVENTUALLY(is_dynamic() != detection().is_detected());

    ASSERT_FALSE(writes_next_request());
}

TEST_P(map_without_write_through_test, concurrent_use_is_detected)
{
    ASSERT_TRUE(is_detected_while_threads_call());
}

TEST_P(map_without_write_through_test, response_threads_help_a_busy_thread)
{
    auto& handler = spi::ClientContext(*client_)
                      .get_invocation_service()
                      .get_response_handler();
    ASSERT_TRUE_EVENTUALLY(is_dynamic() != handler.offloads(true));

    detect_for_long();
    ASSERT_TRUE(handler.offloads(true));
}

INSTANTIATE_TEST_SUITE_P(response_threads,
                         map_without_write_through_test,
                         ::testing::Values(std::make_tuple(2, false, 0),
                                           std::make_tuple(2, true, 0)));

class concurrent_window_test : public ClientTest
{
protected:
    /// @return whether concurrency is detected so long after two calls met
    static bool is_detected_after(const char* window,
                                  std::chrono::milliseconds time)
    {
        auto config = get_config();
        if (window) {
            config.set_property(client_properties::CONCURRENT_WINDOW_MS,
                                window);
        }
        auto client = new_client(std::move(config)).get();
        auto& detection = spi::ClientContext(client)
                            .get_invocation_service()
                            .get_concurrency_detection();
        // Later than every detection of the client itself
        auto met = util::concurrency_detection::now() +
                   std::chrono::nanoseconds(std::chrono::minutes(5)).count();
        detection.on_detected(met);
        auto detected =
          detection.is_detected(met + std::chrono::nanoseconds(time).count());
        client.shutdown().get();
        return detected;
    }
};

TEST_F(concurrent_window_test, lasts_as_long_as_configured)
{
    HazelcastServer member{ default_server_factory() };
    using ms = std::chrono::milliseconds;
    ASSERT_TRUE(is_detected_after(nullptr, ms(99)));
    ASSERT_FALSE(is_detected_after(nullptr, ms(100)));
    ASSERT_TRUE(is_detected_after("7", ms(6)));
    ASSERT_FALSE(is_detected_after("7", ms(7)));
    // As in the Java client: no detection, and no error
    ASSERT_FALSE(is_detected_after("0", ms(0)));
    ASSERT_FALSE(is_detected_after("-5", ms(0)));
}

TEST_F(ClientTest, a_negative_response_thread_spin_is_rejected)
{
    HazelcastServer member{ default_server_factory() };
    auto config = get_config();
    config.set_property(client_properties::RESPONSE_THREAD_SPIN_MICROS, "-2");
    ASSERT_THROW(new_client(std::move(config)).get(),
                 exception::illegal_argument);
}

TEST_F(ClientTest, the_client_is_not_destroyed_while_a_thread_reads_a_value)
{
    HazelcastServer member{ default_server_factory() };
    const int rounds = 6;
    const std::size_t readers_of_round = 4;
    std::unordered_set<int> keys;
    std::unordered_map<int, user_deserialized> values;
    for (int key = 0; key < 40; ++key) {
        keys.insert(key);
        values.emplace(key, user_deserialized{});
    }
    // Set when the destructor of the client has returned
    std::atomic<bool> is_destroyed{ false };
    std::atomic<int> reads{ 0 };
    std::atomic<int> reads_without_client{ 0 };
    // A value takes so long that the client is destroyed in the middle of the
    // values of a call. The value is read with the serialization service of
    // the client: without the wait of the destructor this is a use of freed
    // memory, which AddressSanitizer reports.
    user_deserialized::on_read = [&]() {
        ++reads;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (is_destroyed) {
            ++reads_without_client;
        }
    };
    std::shared_ptr<void> reset_at_exit(
      nullptr, [](void*) { user_deserialized::on_read = nullptr; });
    std::atomic<int> complete{ 0 };
    std::atomic<int> refused{ 0 };
    std::atomic<int> wrong{ 0 };

    for (int round = 0; round < rounds; ++round) {
        is_destroyed = false;
        reads = 0;
        std::unique_ptr<hazelcast_client> client(
          new hazelcast_client(new_client(get_config()).get()));
        auto map = client->get_map(get_test_name()).get();
        map->put_all(values).get();
        std::vector<boost::future<std::unordered_map<int, user_deserialized>>>
          calls;
        bool arrived = true;
        for (std::size_t i = 0; i < readers_of_round; ++i) {
            calls.push_back(map->get_all<int, user_deserialized>(keys));
        }
        for (auto& call : calls) {
            arrived = arrived && call.wait_for(boost::chrono::seconds(60)) ==
                                   boost::future_status::ready;
        }
        ASSERT_TRUE(arrived);
        map.reset();
        if (round % 2 == 0) {
            // The destructor has nothing left to do but to wait for the readers
            client->shutdown().get();
        }

        std::vector<std::thread> readers;
        for (auto& call : calls) {
            readers.emplace_back([&]() {
                try {
                    ++(call.get().size() == keys.size() ? complete : wrong);
                } catch (exception::hazelcast_client_not_active&) {
                    // It came after the client had begun to go
                    ++refused;
                } catch (...) {
                    ++wrong;
                }
            });
        }
        // Until a reader is in the middle of its values
        for (int i = 0; i < 60 * 1000 && reads == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const bool was_reading = reads > 0;
        client.reset();
        is_destroyed = true;
        for (auto& reader : readers) {
            reader.join();
        }
        ASSERT_TRUE(was_reading);
    }

    ASSERT_EQ(0, reads_without_client);
    ASSERT_EQ(0, wrong);
    // The readers which the destructor had to wait for
    ASSERT_LT(0, complete);
    ASSERT_EQ(rounds * static_cast<int>(readers_of_round), complete + refused);
}

class partition_owner_test : public ClientTest
{
protected:
    static void SetUpTestSuite()
    {
        member_ = new HazelcastServer{ default_server_factory() };
        client_ = new hazelcast_client{ new_client(get_config()).get() };
    }

    static void TearDownTestSuite()
    {
        delete client_;
        client_ = nullptr;
        delete member_;
        member_ = nullptr;
    }

    static HazelcastServer* member_;
    static hazelcast_client* client_;
};

HazelcastServer* partition_owner_test::member_ = nullptr;
hazelcast_client* partition_owner_test::client_ = nullptr;

TEST_F(partition_owner_test, the_owner_follows_each_new_partition_table)
{
    auto& partitions = spi::ClientContext(*client_).get_partition_service();
    client_->get_map(get_test_name()).get()->put<int, int>(1, 1).get();
    ASSERT_TRUE_EVENTUALLY(!partitions.get_partition_owner(0).is_nil());

    auto other_owner = boost::uuids::nil_uuid();
    *other_owner.begin() = 1;
    std::vector<int> ids(partitions.get_partition_count());
    std::iota(ids.begin(), ids.end(), 0);
    // A connection id no real connection has, so that the table is applied
    partitions.handle_event(-1, 1, { { other_owner, ids } });
    ASSERT_EQ(other_owner, partitions.get_partition_owner(0));

    partitions.reset();
    ASSERT_TRUE(partitions.get_partition_owner(0).is_nil());
}

TEST_F(partition_owner_test, a_thread_reads_the_table_of_each_of_two_clients)
{
    // A thread keeps the table that it read last, with the number of the table.
    // The numbers are counted for the process: counted per client, two clients
    // get to the same number with different tables, and the thread takes the
    // table of the one for the table of the other.
    auto other_client = new_client(get_config()).get();
    auto& first = spi::ClientContext(*client_).get_partition_service();
    auto& second = spi::ClientContext(other_client).get_partition_service();
    client_->get_map(get_test_name()).get()->put<int, int>(1, 1).get();

    // No member has it, so no table of the second client names it
    auto other_owner = boost::uuids::nil_uuid();
    *other_owner.begin() = 1;
    std::vector<int> ids(first.get_partition_count());
    std::iota(ids.begin(), ids.end(), 0);
    int32_t version = 0;
    int wrong = 0;
    auto read_both = [&]() {
        first.get_partition_owner(0);
        wrong += second.get_partition_owner(0) == other_owner;
    };
    // A connection id no real connection has, so that the table is applied
    first.handle_event(-1, ++version, { { other_owner, ids } });
    read_both();
    // Whatever the numbers of the two tables are now, one of these steps would
    // make them equal
    for (int i = 0; i < 16; ++i) {
        second.reset();
        read_both();
    }
    for (int i = 0; i < 48; ++i) {
        first.handle_event(-1, ++version, { { other_owner, ids } });
        read_both();
    }
    other_client.shutdown().get();
    // As the test before leaves the client of the fixture
    first.reset();

    ASSERT_EQ(0, wrong);
}

} // namespace test
} // namespace client
} // namespace hazelcast

namespace std {
template<>
struct hash<hazelcast::client::test::PartitionAwareInt>
{
    std::size_t operator()(
      const hazelcast::client::test::PartitionAwareInt& object) const noexcept
    {
        return std::hash<int>{}(object.get_actual_key());
    }
};
} // namespace std

#if defined(WIN32) || defined(_WIN32) || defined(WIN64) || defined(_WIN64)
#pragma warning(pop)
#endif
