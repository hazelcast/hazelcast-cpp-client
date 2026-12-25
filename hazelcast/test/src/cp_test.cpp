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

#include <string>
#include <memory>

#include <hazelcast/client/hazelcast_client.h>
#include <hazelcast/cp/count_down_call.h>

#include "ClientTest.h"
#include "HazelcastServer.h"
#include "IdentifiedSerializables.h"
#include "TestHelperFunctions.h"
#include "remote_controller_client.h"

namespace hazelcast {
namespace client {
namespace test {
namespace cp {
template<typename T>
class cp_test : public ClientTest
{
protected:
    using session_manager_t =
      hazelcast::cp::internal::session::proxy_session_manager;

    virtual std::shared_ptr<T> get_cp_structure(const std::string& name) = 0;

    virtual client_config get_client_config()
    {
        client_config config = get_config();
        config.set_cluster_name("cp-test");
        return config;
    }

    virtual void SetUp()
    {
        if (client_) {
            client_->shutdown().get();
        }
        client_.reset(
          new hazelcast_client(new_client(get_client_config()).get()));
        auto test_name = get_test_name();
        cp_structure_ = get_cp_structure(test_name + "@cp_test_group");
    }

    virtual void TearDown()
    {
        if (cp_structure_) {
            cp_structure_->destroy().get();
        }

        if (client_) {
            client_->shutdown().get();
        }
    }

    void close_session(const hazelcast::cp::raft_group_id& group_id,
                       int64_t session_id)
    {
        auto request = client::protocol::codec::cpsession_closesession_encode(
          group_id, session_id);
        auto context = spi::ClientContext(*client_);
        spi::impl::ClientInvocation::create(context, request, "sessionManager")
          ->invoke()
          .get();
    }

    session_manager_t& get_session_manager()
    {
        return spi::ClientContext(*client_).get_proxy_session_manager();
    }

    int64_t get_session_id()
    {
        return get_session_manager().get_session(cp_structure_->get_group_id());
    }

    static void SetUpTestCase()
    {
        if (std::string(
              testing::UnitTest::GetInstance()->current_test_suite()->name()) ==
            "basic_sessionless_semaphore_test") {
            factory = new HazelcastServerFactory(
              "hazelcast/test/resources/"
              "hazelcast-cp-sessionless-semaphore.xml");
        } else {
            factory = new HazelcastServerFactory(
              "hazelcast/test/resources/hazelcast-cp.xml");
        }
        server1 = new HazelcastServer(*factory);
        server2 = new HazelcastServer(*factory);
        server3 = new HazelcastServer(*factory);
    }

    static void TearDownTestCase()
    {
        delete server1;
        delete server2;
        delete server3;
        delete factory;
    }

    static HazelcastServerFactory* factory;
    static HazelcastServer* server1;
    static HazelcastServer* server2;
    static HazelcastServer* server3;
    std::unique_ptr<hazelcast_client> client_;

    std::shared_ptr<T> cp_structure_;
};

template<typename T>
HazelcastServerFactory* cp_test<T>::factory = nullptr;
template<typename T>
HazelcastServer* cp_test<T>::server1 = nullptr;
template<typename T>
HazelcastServer* cp_test<T>::server2 = nullptr;
template<typename T>
HazelcastServer* cp_test<T>::server3 = nullptr;

class basic_atomic_long_test : public cp_test<hazelcast::cp::atomic_long>
{
protected:
    std::shared_ptr<hazelcast::cp::atomic_long> get_cp_structure(
      const std::string& name) override
    {
        return client_->get_cp_subsystem().get_atomic_long(name).get();
    }
};

TEST_F(basic_atomic_long_test, create_proxy_on_metadata_cp_group)
{
    ASSERT_THROW(
      client_->get_cp_subsystem().get_atomic_long("long@METADATA").get(),
      exception::illegal_argument);
}

TEST_F(basic_atomic_long_test, test_set)
{
    cp_structure_->set(271).get();
    ASSERT_EQ(271, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_get)
{
    ASSERT_EQ(0, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_get_and_decrement)
{
    ASSERT_EQ(0, cp_structure_->get_and_decrement().get());
    ASSERT_EQ(-1, cp_structure_->get_and_decrement().get());
}

TEST_F(basic_atomic_long_test, test_decrement_and_get)
{
    ASSERT_EQ(-1, cp_structure_->decrement_and_get().get());
    ASSERT_EQ(-2, cp_structure_->decrement_and_get().get());
}

TEST_F(basic_atomic_long_test, test_get_and_increment)
{
    ASSERT_EQ(0, cp_structure_->get_and_increment().get());
    ASSERT_EQ(1, cp_structure_->get_and_increment().get());
}

TEST_F(basic_atomic_long_test, test_increment_and_get)
{
    ASSERT_EQ(1, cp_structure_->increment_and_get().get());
    ASSERT_EQ(2, cp_structure_->increment_and_get().get());
}

TEST_F(basic_atomic_long_test, test_get_and_set)
{
    ASSERT_EQ(0, cp_structure_->get_and_set(271).get());
    ASSERT_EQ(271, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_add_and_get)
{
    ASSERT_EQ(271, cp_structure_->add_and_get(271).get());
    ASSERT_EQ(271, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_get_and_add)
{
    ASSERT_EQ(0, cp_structure_->get_and_add(271).get());
    ASSERT_EQ(271, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_compare_and_set_when_success)
{
    ASSERT_TRUE(cp_structure_->compare_and_set(0, 271).get());
    ASSERT_EQ(271, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_compare_and_set_when_not_success)
{
    ASSERT_FALSE(cp_structure_->compare_and_set(172, 0).get());
    ASSERT_EQ(0, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_alter)
{
    if (cluster_version() < member::version{ 4, 1, 0 })
        GTEST_SKIP();

    cp_structure_->set(2).get();
    ASSERT_NO_THROW(cp_structure_->alter(multiplication{ 5 }).get());
    ASSERT_EQ(10, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_alter_and_get)
{
    if (cluster_version() < member::version{ 4, 1, 0 })
        GTEST_SKIP();

    cp_structure_->set(2).get();
    auto result = cp_structure_->alter_and_get(multiplication{ 5 }).get();
    ASSERT_EQ(10, result);
    ASSERT_EQ(10, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_get_and_alter)
{
    if (cluster_version() < member::version{ 4, 1, 0 })
        GTEST_SKIP();

    cp_structure_->set(2).get();
    auto result = cp_structure_->get_and_alter(multiplication{ 5 }).get();
    ASSERT_EQ(2, result);
    ASSERT_EQ(10, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_apply)
{
    if (cluster_version() < member::version{ 4, 1, 0 })
        GTEST_SKIP();

    cp_structure_->set(2).get();
    auto result = cp_structure_->apply<multiplication, int64_t>({ 5 }).get();
    ASSERT_TRUE(result);
    ASSERT_EQ(10, *result);
    ASSERT_EQ(2, cp_structure_->get().get());
}

TEST_F(basic_atomic_long_test, test_use_after_destroy)
{
    cp_structure_->destroy().get();
    ASSERT_THROW(cp_structure_->increment_and_get().get(),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_atomic_long_test, test_create_after_destroy)
{
    auto name = cp_structure_->get_name();
    cp_structure_->destroy().get();

    cp_structure_ = client_->get_cp_subsystem().get_atomic_long(name).get();
    ASSERT_THROW(cp_structure_->increment_and_get().get(),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_atomic_long_test, test_multiple_destroy)
{
    ASSERT_NO_THROW(cp_structure_->destroy().get());
    ASSERT_NO_THROW(cp_structure_->destroy().get());
}

class basic_atomic_ref_test : public cp_test<hazelcast::cp::atomic_reference>
{
protected:
    std::shared_ptr<hazelcast::cp::atomic_reference> get_cp_structure(
      const std::string& name) override
    {
        return client_->get_cp_subsystem().get_atomic_reference(name).get();
    }
};

TEST_F(basic_atomic_ref_test, create_proxy_on_metadata_cp_group)
{
    ASSERT_THROW(
      client_->get_cp_subsystem().get_atomic_reference("ref@METADATA").get(),
      exception::illegal_argument);
}

TEST_F(basic_atomic_ref_test, test_set)
{
    cp_structure_->set(std::string("str1")).get();
    ASSERT_EQ("str1", *cp_structure_->get<std::string>().get());
    ASSERT_EQ("str1", *cp_structure_->get_and_set<std::string>("str2").get());
    ASSERT_EQ("str2", *cp_structure_->get<std::string>().get());
}

TEST_F(basic_atomic_ref_test, test_compare_and_set)
{
    std::string str1("str1");
    std::string str2("str2");
    ASSERT_TRUE(
      cp_structure_->compare_and_set(static_cast<std::string*>(nullptr), &str1)
        .get());
    ASSERT_EQ(str1, *cp_structure_->get<std::string>().get());
    ASSERT_FALSE(
      cp_structure_->compare_and_set(static_cast<std::string*>(nullptr), &str1)
        .get());
    ASSERT_TRUE(cp_structure_->compare_and_set(str1, str2).get());
    ASSERT_EQ(str2, *cp_structure_->get<std::string>().get());
    ASSERT_FALSE(cp_structure_->compare_and_set(str1, str2).get());
    ASSERT_TRUE(
      cp_structure_->compare_and_set(&str2, static_cast<std::string*>(nullptr))
        .get());
    ASSERT_FALSE(cp_structure_->get<std::string>().get());
    ASSERT_FALSE(
      cp_structure_->compare_and_set(&str2, static_cast<std::string*>(nullptr))
        .get());
}

TEST_F(basic_atomic_ref_test, test_is_null)
{
    ASSERT_TRUE(cp_structure_->is_null().get());
    cp_structure_->set(std::string("str1")).get();
    ASSERT_FALSE(cp_structure_->is_null().get());
}

TEST_F(basic_atomic_ref_test, test_clear)
{
    cp_structure_->set(std::string("str1")).get();
    cp_structure_->clear().get();
    ASSERT_TRUE(cp_structure_->is_null().get());
}

TEST_F(basic_atomic_ref_test, test_contains)
{
    std::string str1("str1");
    ASSERT_TRUE(
      cp_structure_->contains(static_cast<std::string*>(nullptr)).get());
    ASSERT_FALSE(cp_structure_->contains(str1).get());

    cp_structure_->set(str1).get();

    ASSERT_FALSE(
      cp_structure_->contains(static_cast<std::string*>(nullptr)).get());
    ASSERT_TRUE(cp_structure_->contains(str1).get());
}

TEST_F(basic_atomic_ref_test, test_alter)
{
    if (cluster_version() < member::version{ 4, 1, 0 })
        GTEST_SKIP();

    cp_structure_->set(std::string("str1")).get();

    cp_structure_->alter(test::append_string{ "str2" }).get();

    ASSERT_EQ("str1str2", *cp_structure_->get<std::string>().get());

    auto val =
      cp_structure_->alter_and_get<std::string>(test::append_string{ "str3" })
        .get();
    ASSERT_TRUE(val);
    ASSERT_EQ("str1str2str3", *val);

    val =
      cp_structure_->get_and_alter<std::string>(test::append_string{ "str4" })
        .get();
    ASSERT_TRUE(val);
    ASSERT_EQ("str1str2str3", *val);

    ASSERT_EQ("str1str2str3str4", *cp_structure_->get<std::string>().get());
}

TEST_F(basic_atomic_ref_test, test_apply)
{
    if (cluster_version() < member::version{ 4, 1, 0 })
        GTEST_SKIP();

    cp_structure_->set(std::string("str1")).get();

    auto val =
      cp_structure_->apply<std::string>(test::append_string{ "str2" }).get();
    ASSERT_TRUE(val);
    ASSERT_EQ("str1str2", *val);
    ASSERT_EQ("str1", *cp_structure_->get<std::string>().get());
}

TEST_F(basic_atomic_ref_test, test_use_after_destroy)
{
    cp_structure_->destroy().get();
    ASSERT_THROW((cp_structure_->set(std::string("str1")).get()),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_atomic_ref_test, test_create_after_destroy)
{
    auto name = cp_structure_->get_name();
    cp_structure_->destroy().get();

    cp_structure_ =
      client_->get_cp_subsystem().get_atomic_reference(name).get();
    ASSERT_THROW(cp_structure_->set(std::string("str1")).get(),
                 exception::distributed_object_destroyed);
}

// Without the fix it is AddressSanitizer that fails this test.
TEST_F(basic_atomic_ref_test, test_get_of_dropped_reference)
{
    client_->shutdown().get();
    auto config = get_client_config();
    config.set_executor_pool_size(1);
    client_.reset(new hazelcast_client(new_client(std::move(config)).get()));
    cp_structure_ = get_cp_structure(cp_structure_->get_name());
    ASSERT_NO_THROW(cp_structure_->set(std::string("value")).get());
    auto reference = get_cp_structure(cp_structure_->get_name());

    // The response has to wait until the reference is gone
    auto release = std::make_shared<boost::latch>(1);
    std::shared_ptr<void> release_at_exit(
      nullptr, [release](void*) { release->try_count_down(); });
    spi::ClientContext(*client_)
      .get_client_execution_service()
      .get_user_executor()
      .submit([release]() { release->wait(); });
    auto value = reference->get<std::string>();
    reference.reset();
    release->count_down();

    ASSERT_EQ(boost::future_status::ready,
              value.wait_for(boost::chrono::seconds(60)));
    ASSERT_EQ("value", value.get().value());
}

TEST_F(basic_atomic_ref_test, test_multiple_destroy)
{
    ASSERT_NO_THROW(cp_structure_->destroy().get());
    ASSERT_NO_THROW(cp_structure_->destroy().get());
}

class basic_latch_test : public cp_test<hazelcast::cp::latch>
{
protected:
    std::shared_ptr<hazelcast::cp::latch> get_cp_structure(
      const std::string& name) override
    {
        return client_->get_cp_subsystem().get_latch(name).get();
    }

    /// Connects again, with a latch whose count is 1
    void connect_with_user_threads(int threads)
    {
        client_->shutdown().get();
        auto config = get_client_config();
        config.set_executor_pool_size(threads);
        client_.reset(
          new hazelcast_client(new_client(std::move(config)).get()));
        cp_structure_ = get_cp_structure(cp_structure_->get_name());
        ASSERT_TRUE(cp_structure_->try_set_count(1).get());
    }

    /// Connects again, with one thread that receives all responses and also
    /// handles them, and a latch whose count is 1
    void connect_with_one_response_thread()
    {
        client_->shutdown().get();
        auto config = get_client_config();
        config.set_property(client_properties::IO_THREAD_COUNT, "1");
        config.set_property(client_properties::RESPONSE_THREAD_COUNT, "0");
        client_.reset(
          new hazelcast_client(new_client(std::move(config)).get()));
        cp_structure_ = get_cp_structure(cp_structure_->get_name());
        ASSERT_TRUE(cp_structure_->try_set_count(1).get());
    }

    /// Needs connect_with_one_response_thread
    /// @return the responses are handled again when this is destroyed
    std::shared_ptr<void> hold_the_responses_back()
    {
        auto held = std::make_shared<boost::latch>(1);
        auto release = std::make_shared<boost::latch>(1);
        spi::ClientContext context(*client_);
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
        return std::shared_ptr<void>(
          nullptr, [release](void*) { release->try_count_down(); });
    }

    /// @return the thread is free again when this is destroyed
    std::shared_ptr<void> keep_a_user_thread_busy()
    {
        auto release = std::make_shared<boost::latch>(1);
        spi::ClientContext(*client_)
          .get_client_execution_service()
          .get_user_executor()
          .submit([release]() { release->wait(); });
        return std::shared_ptr<void>(
          nullptr, [release](void*) { release->try_count_down(); });
    }
};

TEST_F(basic_latch_test, create_proxy_on_metadata_cp_group)
{
    ASSERT_THROW(client_->get_cp_subsystem().get_latch("ref@METADATA").get(),
                 exception::illegal_argument);
}

TEST_F(basic_latch_test, test_try_set_count_when_argument_negative)
{
    ASSERT_THROW(cp_structure_->try_set_count(-20).get(),
                 exception::illegal_argument);
}

TEST_F(basic_latch_test, test_try_set_count_when_argument_zero)
{
    ASSERT_THROW(cp_structure_->try_set_count(0).get(),
                 exception::illegal_argument);
}

TEST_F(basic_latch_test, test_try_set_count_when_count_is_not_zero)
{
    ASSERT_TRUE(cp_structure_->try_set_count(10).get());

    ASSERT_FALSE(cp_structure_->try_set_count(20).get());
    ASSERT_FALSE(cp_structure_->try_set_count(1).get());
    ASSERT_EQ(10, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, test_try_set_count_when_already_set)
{
    ASSERT_TRUE(cp_structure_->try_set_count(10).get());

    ASSERT_FALSE(cp_structure_->try_set_count(20).get());
    ASSERT_FALSE(cp_structure_->try_set_count(100).get());
    ASSERT_FALSE(cp_structure_->try_set_count(1).get());
    ASSERT_EQ(10, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, test_count_down)
{
    cp_structure_->try_set_count(20).get();

    for (int i = 19; i >= 0; i--) {
        cp_structure_->count_down().get();
        ASSERT_EQ(i, cp_structure_->get_count().get());
    }

    cp_structure_->count_down().get();
    ASSERT_EQ(0, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, calls_do_not_wait_for_an_executor_thread)
{
    auto config = get_client_config();
    config.set_executor_pool_size(1);
    auto client = new_client(std::move(config)).get();
    auto& cp = client.get_cp_subsystem();
    auto name = get_test_name() + "@cp_test_group";

    // On the only thread of the executor
    auto created = cp.get_latch(name).then(
      boost::launch::sync,
      [&](boost::future<std::shared_ptr<hazelcast::cp::latch>> f) {
          f.get();
          return cp.get_semaphore(name).get();
      });
    ASSERT_EQ(boost::future_status::ready,
              created.wait_for(boost::chrono::seconds(60)));
    created.get();

    auto latch = cp.get_latch(name).get();
    ASSERT_TRUE(latch->try_set_count(50).get());
    std::vector<boost::future<void>> calls;
    for (int i = 0; i < 50; ++i) {
        calls.push_back(latch->count_down());
    }
    for (auto& call : calls) {
        ASSERT_EQ(boost::future_status::ready,
                  call.wait_for(boost::chrono::seconds(60)));
        call.get();
    }
    ASSERT_EQ(0, latch->get_count().get());
    client.shutdown().get();
}

TEST_F(basic_latch_test, a_count_down_that_fails_needs_no_executor_thread)
{
    auto config = get_client_config();
    config.set_executor_pool_size(1);
    auto client = new_client(std::move(config)).get();
    auto map = client.get_map(get_test_name()).get();
    cp_structure_->destroy().get();
    auto latch = client.get_cp_subsystem()
                   .get_latch(get_test_name() + "@cp_test_group")
                   .get();

    // On the only thread of the executor
    auto failed =
      map->size().then(boost::launch::sync, [&](boost::future<int> f) {
          f.get();
          try {
              latch->count_down().get();
          } catch (exception::distributed_object_destroyed&) {
              return true;
          }
          return false;
      });

    ASSERT_EQ(boost::future_status::ready,
              failed.wait_for(boost::chrono::seconds(60)));
    ASSERT_TRUE(failed.get());
    client.shutdown().get();
}

/// The requests of a count_down, answered by the test. Nothing of it blocks.
class count_down_call_test : public ::testing::Test
{
protected:
    using result_ptr = boost::shared_ptr<spi::impl::invocation_result>;

    struct sent_request
    {
        std::vector<byte> bytes;
        result_ptr result;
        bool may_block;
    };

    boost::future<void> start(
      boost::uuids::uuid invocation_uid = boost::uuids::random_generator()())
    {
        return hazelcast::cp::count_down_call::start(
          [this](protocol::ClientMessage& request,
                 const result_ptr& result,
                 bool may_block) {
              if (refuse_) {
                  BOOST_THROW_EXCEPTION(exception::hazelcast_client_not_active(
                    "count_down_call_test", "refused"));
              }
              std::vector<byte> bytes;
              for (const auto& piece : request.get_buffer()) {
                  bytes.insert(bytes.end(), piece.begin(), piece.end());
              }
              sent_.push_back({ bytes, result, may_block });
              // Not without end: a call that repeats such a request would
              // do so until the stack is full
              if (time_out_ && sent_.size() > 1 && sent_.size() < 10) {
                  result->set_exception(failure<exception::operation_timeout>(),
                                        false);
              }
          },
          hazelcast::cp::raft_group_id{ "group", 1, 2 },
          "latch",
          invocation_uid);
    }

    /// @return the count down request of a new call that got the round
    std::vector<byte> count_down_of(boost::uuids::uuid invocation_uid,
                                    int32_t round)
    {
        start(invocation_uid);
        sent_.back().result->set_value(response(round), false);
        return sent_.back().bytes;
    }

    static std::shared_ptr<protocol::ClientMessage> response(int32_t round)
    {
        size_t length = protocol::ClientMessage::RESPONSE_HEADER_LEN;
        auto message = std::make_shared<protocol::ClientMessage>();
        auto* header = message->wr_ptr(length + sizeof(round));
        std::memset(header, 0, length + sizeof(round));
        header[0] = static_cast<unsigned char>(length + sizeof(round));
        header[length] = static_cast<unsigned char>(round);
        return message;
    }

    template<typename E>
    static boost::exception_ptr failure()
    {
        return boost::copy_exception(E("count_down_call_test", "failed"));
    }

    std::vector<sent_request> sent_;
    bool refuse_{ false };
    /// Every request but the first one times out while it is sent
    bool time_out_{ false };
};

TEST_F(count_down_call_test, sends_the_round_that_it_got)
{
    auto future = start();
    ASSERT_EQ(1U, sent_.size());
    ASSERT_TRUE(sent_[0].may_block);

    ASSERT_TRUE(sent_[0].result->set_value(response(7), false));
    ASSERT_EQ(2U, sent_.size());
    ASSERT_FALSE(sent_[1].may_block);
    ASSERT_FALSE(future.is_ready());

    ASSERT_TRUE(sent_[1].result->set_value(response(0), false));
    ASSERT_TRUE(future.is_ready());
    ASSERT_NO_THROW(future.get());

    // With one id, so that the requests differ in nothing but the round
    const auto id = boost::uuids::random_generator()();
    const auto of_round_7 = count_down_of(id, 7);
    ASSERT_NE(of_round_7, count_down_of(id, 8));
    ASSERT_EQ(of_round_7, count_down_of(id, 7));
}

TEST_F(count_down_call_test, repeats_the_same_request_after_a_timeout)
{
    auto future = start();
    sent_[0].result->set_value(response(7), false);

    for (size_t i = 1; i < 4; ++i) {
        ASSERT_TRUE(sent_[i].result->set_exception(
          failure<exception::operation_timeout>(), false));
        ASSERT_EQ(i + 2, sent_.size());
        ASSERT_FALSE(sent_[i + 1].may_block);
        // The same id: the member counts it once
        ASSERT_EQ(sent_[1].bytes, sent_[i + 1].bytes);
        ASSERT_FALSE(future.is_ready());
    }

    ASSERT_TRUE(sent_[4].result->set_value(response(0), false));
    ASSERT_NO_THROW(future.get());
}

TEST_F(count_down_call_test, passes_other_failures_on_where_they_arrive)
{
    auto no_round = start();
    ASSERT_TRUE(sent_[0].result->set_exception(
      failure<exception::operation_timeout>(), false));
    ASSERT_THROW(no_round.get(), exception::operation_timeout);
    ASSERT_EQ(1U, sent_.size());

    auto failed = start();
    sent_[1].result->set_value(response(7), false);
    ASSERT_TRUE(sent_[2].result->set_exception(
      failure<exception::distributed_object_destroyed>(), false));
    ASSERT_THROW(failed.get(), exception::distributed_object_destroyed);
    ASSERT_EQ(3U, sent_.size());

    auto refused = start();
    refuse_ = true;
    ASSERT_TRUE(sent_[3].result->set_value(response(7), false));
    ASSERT_THROW(refused.get(), exception::hazelcast_client_not_active);
}

TEST_F(count_down_call_test, does_not_repeat_what_times_out_while_it_is_sent)
{
    auto future = start();
    time_out_ = true;
    sent_[0].result->set_value(response(7), false);

    // Before the get(): nobody answers the last request of a call that repeats
    ASSERT_EQ(2U, sent_.size());
    ASSERT_THROW(future.get(), exception::operation_timeout);

    // Another call of the thread is repeated as before
    time_out_ = false;
    auto next = start();
    sent_[2].result->set_value(response(7), false);
    sent_[3].result->set_exception(failure<exception::operation_timeout>(),
                                   false);
    ASSERT_EQ(5U, sent_.size());
    sent_[4].result->set_value(response(0), false);
    ASSERT_NO_THROW(next.get());
}

TEST_F(count_down_call_test, a_second_delivery_does_not_send_again)
{
    // With a continuation the failure is delivered again by a user thread,
    // which is not the thread that sends
    auto failed = start().then(boost::launch::sync, [](boost::future<void> f) {
        return f.has_exception();
    });
    time_out_ = true;
    ASSERT_TRUE(sent_[0].result->set_value(response(7), false));
    ASSERT_EQ(2U, sent_.size());
    ASSERT_FALSE(failed.is_ready());

    ASSERT_TRUE(sent_[1].result->set_exception(
      failure<exception::operation_timeout>(), true));
    ASSERT_EQ(2U, sent_.size());
    ASSERT_TRUE(failed.is_ready());
    ASSERT_TRUE(failed.get());
}

TEST_F(count_down_call_test, passes_its_invocation_on_to_the_future)
{
    // The future finds the user executor of the client through it
    class owner : public spi::impl::result_owner
    {
    public:
        util::hz_thread_pool& user_executor() const override { return *pool_; }

        std::shared_ptr<util::hz_thread_pool> pool_ =
          std::make_shared<util::hz_thread_pool>(1);
    };
    auto invocation = std::make_shared<owner>();
    std::shared_ptr<void> close_at_exit(
      nullptr, [invocation](void*) { invocation->pool_->close(); });
    boost::promise<std::thread::id> id;
    invocation->pool_->submit(
      [&id]() { id.set_value(std::this_thread::get_id()); });
    auto future = start();

    // What the client does with each of the two responses
    for (std::size_t i = 0; i < 2; ++i) {
        ASSERT_EQ(i + 1, sent_.size());
        auto result = sent_[i].result;
        result->set_owner(invocation);
        ASSERT_TRUE(result->set_value(response(3), false));
    }

    auto ran_on = future.then([](boost::future<void> f) {
        f.get();
        return std::this_thread::get_id();
    });
    // Nobody is in its get(), so it is left to the user executor
    ran_on.wait();
    ASSERT_EQ(id.get_future().get(), ran_on.get());
}

TEST_F(count_down_call_test, delivers_a_failure_again_for_a_continuation)
{
    auto next = start().then(boost::launch::sync, [](boost::future<void> f) {
        return f.has_exception();
    });
    sent_[0].result->set_value(response(7), false);

    // Not on the thread which receives the responses
    ASSERT_FALSE(sent_[1].result->set_exception(
      failure<exception::distributed_object_destroyed>(), false));
    ASSERT_FALSE(next.is_ready());
    ASSERT_TRUE(sent_[1].result->set_exception(
      failure<exception::distributed_object_destroyed>(), true));
    ASSERT_TRUE(next.get());
    ASSERT_EQ(2U, sent_.size());
}

TEST_F(basic_latch_test, test_count_down_without_a_reader)
{
    cp_structure_->try_set_count(1).get();
    cp_structure_->count_down();
    ASSERT_TRUE_EVENTUALLY(cp_structure_->try_wait().get());
}

TEST_F(basic_latch_test, test_get_count)
{
    cp_structure_->try_set_count(20).get();

    ASSERT_EQ(20, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, test_wait_for)
{
    cp_structure_->try_set_count(1).get();
    auto countdown = boost::async(boost::launch::async,
                                  [=]() { cp_structure_->count_down().get(); });

    EXPECT_OPEN_EVENTUALLY_ASYNC(cp_structure_);
    countdown.get();
}

TEST_F(basic_latch_test, test_wait_until)
{
    cp_structure_->try_set_count(1).get();
    auto countdown = boost::async(boost::launch::async,
                                  [=]() { cp_structure_->count_down().get(); });

    EXPECT_EQ(std::cv_status::no_timeout,
              cp_structure_
                ->wait_until(std::chrono::steady_clock::now() +
                             std::chrono::seconds(120))
                .get());

    countdown.get();
}

TEST_F(basic_latch_test, test_wait)
{
    cp_structure_->try_set_count(1).get();

    auto countdown = boost::async(boost::launch::async,
                                  [=]() { cp_structure_->count_down().get(); });

    cp_structure_->wait().get();
    countdown.get();
}

TEST_F(basic_latch_test, test_wait_for_when_timeout)
{
    cp_structure_->try_set_count(1).get();
    auto start = std::chrono::steady_clock::now();
    ASSERT_EQ(std::cv_status::timeout,
              cp_structure_->wait_for(std::chrono::milliseconds(100)).get());
    auto elapsed = std::chrono::steady_clock::now() - start;

    // Real awaited time can be lower than expected.
    // 70 milliseconds is an approximation for 100 ms.
    // Ref:
    // https://stackoverflow.com/questions/8415628/java-scheduled-executor-accuracy
    ASSERT_GE(
      std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
      70);
    ASSERT_EQ(1, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, test_count_down_after_destroy)
{
    cp_structure_->destroy().get();

    ASSERT_THROW(cp_structure_->count_down().get(),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_latch_test, test_multiple_destroy)
{
    ASSERT_NO_THROW(cp_structure_->destroy().get());
    ASSERT_NO_THROW(cp_structure_->destroy().get());
}

TEST_F(basic_latch_test, test_count_down_of_dropped_latch)
{
    connect_with_one_response_thread();
    // The second request is sent when the latch is gone
    auto latch = get_cp_structure(cp_structure_->get_name());
    auto held = hold_the_responses_back();
    std::weak_ptr<hazelcast::cp::latch> dropped = latch;
    auto counted_down = latch->count_down();
    latch.reset();
    ASSERT_TRUE(dropped.expired());
    ASSERT_FALSE(counted_down.is_ready());
    held.reset();
    ASSERT_NO_THROW(counted_down.get());
    ASSERT_EQ(0, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, test_count_down_with_one_free_user_thread)
{
    connect_with_user_threads(2);
    // If the call waits for a second thread, it gets one when the test ends
    auto busy = keep_a_user_thread_busy();
    auto counted_down = cp_structure_->count_down();

    ASSERT_EQ(boost::future_status::ready,
              counted_down.wait_for(boost::chrono::seconds(60)));
    ASSERT_NO_THROW(counted_down.get());
    ASSERT_EQ(0, cp_structure_->get_count().get());
}

TEST_F(basic_latch_test, test_count_down_whose_second_request_fails)
{
    hazelcast_client other(new_client(get_client_config()).get());
    auto same =
      other.get_cp_subsystem().get_latch(cp_structure_->get_name()).get();
    connect_with_one_response_thread();

    // The second request is sent when the latch is destroyed
    auto held = hold_the_responses_back();
    auto counted_down = cp_structure_->count_down();
    same->destroy().get();
    held.reset();

    ASSERT_EQ(boost::future_status::ready,
              counted_down.wait_for(boost::chrono::seconds(60)));
    ASSERT_THROW(counted_down.get(), exception::distributed_object_destroyed);
    other.shutdown().get();
}

TEST_F(basic_latch_test, test_try_wait)
{
    cp_structure_->try_set_count(1).get();

    ASSERT_FALSE(cp_structure_->try_wait().get());

    cp_structure_->count_down().get();

    ASSERT_TRUE_EVENTUALLY(cp_structure_->try_wait().get());
}

class basic_lock_test : public cp_test<hazelcast::cp::fenced_lock>
{
protected:
    static constexpr size_t LOCK_SERVICE_WAIT_TIMEOUT_TASK_UPPER_BOUND_MILLIS =
      1500; // msecs

    std::shared_ptr<hazelcast::cp::fenced_lock> get_cp_structure(
      const std::string& name) override
    {
        return client_->get_cp_subsystem().get_lock(name).get();
    }

    void try_lock(const std::chrono::milliseconds timeout)
    {
        std::async([=]() { cp_structure_->lock().get(); }).get();

        auto fence = cp_structure_->try_lock_and_get_fence(timeout).get();

        ASSERT_EQ(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
        ASSERT_TRUE(cp_structure_->is_locked().get());
        ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());
        ASSERT_EQ(1, cp_structure_->get_lock_count().get());
    }

    void test_when_session_closed(std::function<void()> f)
    {
        auto fence = cp_structure_->lock_and_get_fence().get();
        ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);

        auto group_id = cp_structure_->get_group_id();
        auto session_id =
          spi::ClientContext(*client_).get_proxy_session_manager().get_session(
            group_id);
        close_session(group_id, session_id);

        ASSERT_THROW(f(), exception::lock_ownership_lost);
    }

    void test_when_new_session_created(std::function<void()> f)
    {
        auto fence = cp_structure_->lock_and_get_fence().get();
        ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);

        auto group_id = cp_structure_->get_group_id();
        auto session_id =
          spi::ClientContext(*client_).get_proxy_session_manager().get_session(
            group_id);
        close_session(group_id, session_id);

        std::async([=]() { cp_structure_->lock().get(); }).get();

        // now we have a new session
        try {
            f();
        } catch (exception::lock_ownership_lost&) {
            // ignored
        }

        ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());
    }
};

TEST_F(basic_lock_test, test_lock_when_not_locked)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
    ASSERT_EQ(fence, cp_structure_->get_fence().get());
}

TEST_F(basic_lock_test, test_lock_when_locked_by_self)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);

    auto new_fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_EQ(fence, new_fence);
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(2, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_lock_when_locked_by_other)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    ASSERT_TRUE(cp_structure_->is_locked().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());

    boost::latch start(1);
    auto f = std::async([=, &start]() {
        auto invocation = cp_structure_->lock();
        start.count_down();
        invocation.get();
        return true;
    });

    ASSERT_EQ(boost::cv_status::no_timeout,
              start.wait_for(boost::chrono::seconds(120)));
    ASSERT_EQ(std::future_status::timeout, f.wait_for(std::chrono::seconds(3)));
    // the following line is ready for the async task to finish and hence the
    // test can finish
    cp_structure_->destroy().get();
}

TEST_F(basic_lock_test, test_unlock_when_free)
{
    ASSERT_THROW(cp_structure_->unlock().get(),
                 exception::illegal_monitor_state);
}

TEST_F(basic_lock_test, test_get_fence_when_free)
{
    ASSERT_THROW(cp_structure_->get_fence().get(),
                 exception::illegal_monitor_state);
}

TEST_F(basic_lock_test, test_is_locked_when_free)
{
    ASSERT_FALSE(cp_structure_->is_locked().get());
}

TEST_F(basic_lock_test, test_lock_is_acquired_by_current_thread_when_free)
{
    ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());
}

TEST_F(basic_lock_test, test_get_lock_count_when_free)
{
    ASSERT_EQ(0, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_unlock_when_locked_by_self)
{
    cp_structure_->lock().get();

    cp_structure_->unlock().get();

    ASSERT_FALSE(cp_structure_->is_locked().get());
    ASSERT_EQ(0, cp_structure_->get_lock_count().get());

    ASSERT_THROW(cp_structure_->get_fence().get(),
                 exception::illegal_monitor_state);
}

TEST_F(basic_lock_test, test_unlock_when_reentrantly_locked_by_self)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    cp_structure_->lock().get();
    cp_structure_->unlock().get();

    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_TRUE(cp_structure_->is_locked().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
    ASSERT_EQ(fence, cp_structure_->get_fence().get());
}

TEST_F(basic_lock_test, test_lock_unlock_then_lock)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    cp_structure_->unlock().get();

    auto f =
      std::async([=]() { return cp_structure_->lock_and_get_fence().get(); });

    ASSERT_EQ(std::future_status::ready, f.wait_for(std::chrono::seconds(120)));

    ASSERT_GE(f.get(), fence);
    ASSERT_TRUE(cp_structure_->is_locked().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
    ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());

    ASSERT_THROW(cp_structure_->get_fence().get(),
                 exception::illegal_monitor_state);
}

TEST_F(basic_lock_test, test_lock_unlock_when_pending_lock_of_other_thread)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);

    boost::latch start(1);
    auto f = std::async([=, &start]() {
        auto invocation =
          cp_structure_->try_lock_and_get_fence(std::chrono::seconds(60));
        start.count_down();
        return invocation.get();
    });

    ASSERT_EQ(boost::cv_status::no_timeout,
              start.wait_for(boost::chrono::seconds(120)));

    cp_structure_->unlock().get();

    ASSERT_EQ(std::future_status::ready, f.wait_for(std::chrono::seconds(120)));
    ASSERT_GE(f.get(), fence);

    ASSERT_TRUE(cp_structure_->is_locked().get());
    ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
    ASSERT_THROW(cp_structure_->get_fence().get(),
                 exception::illegal_monitor_state);
}

TEST_F(basic_lock_test, test_unlock_when_locked_by_other)
{
    std::async([=]() { cp_structure_->lock().get(); }).get();

    ASSERT_THROW(cp_structure_->unlock().get(),
                 exception::illegal_monitor_state);

    ASSERT_TRUE(cp_structure_->is_locked().get());
    ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_try_lock_when_not_locked)
{
    auto fence = cp_structure_->try_lock_and_get_fence().get();

    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    ASSERT_EQ(fence, cp_structure_->get_fence().get());
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_try_lock_when_locked_by_self)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);

    auto new_fence = cp_structure_->try_lock_and_get_fence().get();
    ASSERT_EQ(fence, new_fence);
    ASSERT_EQ(fence, cp_structure_->get_fence().get());
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(2, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_try_lock_timeout)
{
    auto fence =
      cp_structure_->try_lock_and_get_fence(std::chrono::seconds(1)).get();

    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(1, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_try_lock_timeout_when_locked_by_self)
{
    auto fence = cp_structure_->lock_and_get_fence().get();
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);

    auto new_fence =
      cp_structure_->try_lock_and_get_fence(std::chrono::seconds(1)).get();

    ASSERT_EQ(fence, new_fence);
    ASSERT_EQ(fence, cp_structure_->get_fence().get());
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_EQ(2, cp_structure_->get_lock_count().get());
}

TEST_F(basic_lock_test, test_try_lock_timeout_when_locked_by_other)
{
    try_lock(std::chrono::milliseconds(100));
}

TEST_F(basic_lock_test, test_try_lock_long_timeout_when_locked_by_other)
{
    try_lock(std::chrono::milliseconds(
      LOCK_SERVICE_WAIT_TIMEOUT_TASK_UPPER_BOUND_MILLIS + 1));
}

TEST_F(basic_lock_test, test_try_lock_negative_timeout_when_locked_by_other)
{
    std::async([=]() { cp_structure_->lock().get(); }).get();

    auto fence =
      cp_structure_->try_lock_and_get_fence(std::chrono::milliseconds(-1));

    ASSERT_EQ(boost::future_status::ready,
              fence.wait_for(boost::chrono::seconds(30)));
    ASSERT_EQ(hazelcast::cp::fenced_lock::INVALID_FENCE, fence.get());
}

TEST_F(basic_lock_test, test_waiting_lock_when_session_closed_twice)
{
    // Another client holds the lock, so the call waits and its session can be
    // closed. The call has to send its request once more each time. If it does
    // not, it never ends, and neither does the shutdown of the client.
    hazelcast_client holder(new_client(get_client_config()).get());
    auto held_lock =
      holder.get_cp_subsystem().get_lock(cp_structure_->get_name()).get();
    held_lock->lock().get();

    auto fence = cp_structure_->lock_and_get_fence();
    auto session_id = get_session_id();
    close_session(cp_structure_->get_group_id(), session_id);

    ASSERT_TRUE_EVENTUALLY(get_session_id() !=
                             session_manager_t::NO_SESSION_ID &&
                           get_session_id() != session_id);
    close_session(cp_structure_->get_group_id(), get_session_id());

    held_lock->unlock().get();

    ASSERT_EQ(boost::future_status::ready,
              fence.wait_for(boost::chrono::seconds(120)));
    ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, fence.get());
    ASSERT_TRUE(cp_structure_->is_locked_by_current_thread().get());
    holder.shutdown().get();
}

TEST_F(basic_lock_test, test_reentrant_lock_fails_when_session_closed)
{
    test_when_session_closed([=]() { cp_structure_->lock().get(); });
}

TEST_F(basic_lock_test, test_reentrant_try_lock_fails_when_session_closed)
{
    test_when_session_closed([=]() { cp_structure_->try_lock().get(); });
}

TEST_F(basic_lock_test,
       test_reentrant_try_lock_with_timeout_fails_when_session_closed)
{
    test_when_session_closed(
      [=]() { cp_structure_->try_lock(std::chrono::seconds(1)).get(); });
}

TEST_F(basic_lock_test, test_reentrant_unlock_fails_when_session_closed)
{
    test_when_session_closed([=]() { cp_structure_->unlock().get(); });

    ASSERT_FALSE(cp_structure_->is_locked_by_current_thread().get());
    ASSERT_FALSE(cp_structure_->is_locked().get());
}

TEST_F(basic_lock_test, test_unlock_fails_when_session_created)
{
    test_when_new_session_created([=]() { cp_structure_->unlock().get(); });
}

TEST_F(basic_lock_test, test_get_fence_fails_when_session_created)
{
    test_when_new_session_created([=]() { cp_structure_->get_fence().get(); });
}

TEST_F(basic_lock_test, test_failed_try_lock_does_not_acquire_session)
{
    std::async([=]() { cp_structure_->lock().get(); }).get();

    auto group_id = cp_structure_->get_group_id();
    auto& session_manager =
      spi::ClientContext(*client_).get_proxy_session_manager();
    auto session_id = session_manager.get_session(group_id);
    ASSERT_NE(
      ::hazelcast::cp::internal::session::proxy_session_manager::NO_SESSION_ID,
      session_id);
    ASSERT_EQ(1,
              session_manager.get_session_acquire_count(group_id, session_id));

    auto fence = cp_structure_->try_lock_and_get_fence().get();
    ASSERT_EQ(hazelcast::cp::fenced_lock::INVALID_FENCE, fence);
    ASSERT_EQ(1,
              session_manager.get_session_acquire_count(group_id, session_id));
}

TEST_F(basic_lock_test, test_invalidate_session_keeps_the_next_session)
{
    auto group_id = cp_structure_->get_group_id();
    auto& session_manager = get_session_manager();
    auto closed_session_id = session_manager.acquire_session(group_id);
    session_manager.invalidate_session(group_id, closed_session_id);
    auto session_id = session_manager.acquire_session(group_id);
    ASSERT_NE(closed_session_id, session_id);

    // another call that used the closed session reports it later
    session_manager.invalidate_session(group_id, closed_session_id);

    ASSERT_EQ(session_id, get_session_id());
    ASSERT_EQ(1,
              session_manager.get_session_acquire_count(group_id, session_id));
}

// Without the fix it is AddressSanitizer that fails this test.
TEST_F(basic_lock_test, test_acquire_session_while_it_is_invalidated)
{
    auto group_id = cp_structure_->get_group_id();
    auto& session_manager = get_session_manager();
    std::atomic<bool> stop{ false };
    std::vector<std::future<void>> futures;
    for (int i = 0; i < 4; ++i) {
        futures.push_back(std::async(std::launch::async, [&]() {
            while (!stop) {
                session_manager.release_session(
                  group_id, session_manager.acquire_session(group_id));
            }
        }));
    }

    for (int i = 0; i < 1000; ++i) {
        auto session_id = get_session_id();
        if (session_id != session_manager_t::NO_SESSION_ID) {
            session_manager.invalidate_session(group_id, session_id);
            EXPECT_NO_THROW(close_session(group_id, session_id));
        }
    }

    stop = true;
    for (auto& f : futures) {
        EXPECT_NO_THROW(f.get());
    }
}

TEST_F(basic_lock_test, test_waiting_locks_when_session_closed)
{
    constexpr int number_of_locks = 8;

    // A lock() that repeats its request keeps a thread of the user executor and
    // needs another one for the response
    client_->shutdown().get();
    auto config = get_client_config();
    config.set_executor_pool_size(2 * number_of_locks);
    client_.reset(new hazelcast_client(new_client(std::move(config)).get()));
    cp_structure_ = get_cp_structure(cp_structure_->get_name());

    hazelcast_client holder(new_client(get_client_config()).get());
    std::vector<std::shared_ptr<hazelcast::cp::fenced_lock>> locks;
    std::vector<std::shared_ptr<hazelcast::cp::fenced_lock>> held_locks;
    for (int i = 0; i < number_of_locks; ++i) {
        auto name =
          get_test_name() + "_" + std::to_string(i) + "@cp_test_group";
        locks.push_back(client_->get_cp_subsystem().get_lock(name).get());
        held_locks.push_back(holder.get_cp_subsystem().get_lock(name).get());
        held_locks.back()->lock().get();
    }

    std::vector<boost::future<int64_t>> futures;
    for (auto& lock : locks) {
        futures.push_back(lock->lock_and_get_fence());
    }

    close_session(cp_structure_->get_group_id(), get_session_id());

    for (auto& lock : held_locks) {
        lock->unlock().get();
    }

    for (int i = 0; i < number_of_locks; ++i) {
        ASSERT_EQ(boost::future_status::ready,
                  futures[i].wait_for(boost::chrono::seconds(120)));
        ASSERT_NE(hazelcast::cp::fenced_lock::INVALID_FENCE, futures[i].get());
        ASSERT_NO_THROW(locks[i]->unlock().get());
        locks[i]->destroy().get();
    }
    holder.shutdown().get();
}

TEST_F(basic_lock_test, test_destroy)
{
    cp_structure_->try_lock().get();
    cp_structure_->destroy().get();

    ASSERT_THROW(cp_structure_->try_lock().get(),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_lock_test, test_lock_auto_release_on_client_shutdown)
{
    auto c =
      hazelcast::new_client(std::move(get_config().set_cluster_name(
                              client_->get_client_config().get_cluster_name())))
        .get();
    auto proxy_name = get_test_name();
    auto l = c.get_cp_subsystem().get_lock(proxy_name).get();
    l->lock().get();

    c.shutdown().get();

    std::ostringstream script;
    script << "result = instance_0.getCPSubsystem().getLock(\"" << proxy_name
           << "\").isLocked() ? \"1\" : \"0\";";
    Response response;

    ASSERT_TRUE_EVENTUALLY(
      (remote_controller_client().executeOnController(response,
                                                      factory->get_cluster_id(),
                                                      script.str().c_str(),
                                                      Lang::JAVASCRIPT),
       response.success && response.result == "0"));
}

TEST_F(basic_lock_test, test_equality_operator)
{
    auto fenced_locked_1 =
      client_->get_cp_subsystem().get_lock(get_test_name()).get();
    auto fenced_locked_2 =
      client_->get_cp_subsystem().get_lock(get_test_name()).get();
    auto fenced_locked_3 =
      client_->get_cp_subsystem().get_lock(get_test_name() + "_3").get();

    EXPECT_TRUE(*fenced_locked_1 == *fenced_locked_2);
    EXPECT_FALSE(*fenced_locked_1 == *fenced_locked_3);
}

class basic_sessionless_semaphore_test
  : public cp_test<hazelcast::cp::counting_semaphore>
{
protected:
    std::shared_ptr<hazelcast::cp::counting_semaphore> get_cp_structure(
      const std::string& name) override
    {
        return client_->get_cp_subsystem().get_semaphore(name).get();
    }

    client_config get_client_config() override
    {
        return std::move(cp_test::get_client_config().set_cluster_name(
          "sessionless-semaphore"));
    }
};

TEST_F(basic_sessionless_semaphore_test, create_proxy_on_metadata_cp_group)
{
    ASSERT_THROW(
      client_->get_cp_subsystem().get_semaphore("semaphore@METADATA").get(),
      exception::illegal_argument);
}

TEST_F(basic_sessionless_semaphore_test, test_init)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_EQ(7, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test,
       test_init_fails_when_already_initialized)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_FALSE(cp_structure_->init(5).get());
    ASSERT_EQ(7, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_acquire)
{
    int32_t number_of_permits = 20;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        cp_structure_->acquire().get();
    }

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_acquire_when_no_permits)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    ASSERT_TRUE_ALL_THE_TIME((f.wait_for(std::chrono::seconds::zero()) ==
                                std::future_status::timeout &&
                              cp_structure_->available_permits().get() == 0),
                             3);

    // let the async task finish
    cp_structure_->destroy().get();
}

TEST_F(basic_sessionless_semaphore_test,
       test_acquire_when_no_permits_and_semaphore_destroyed)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    cp_structure_->destroy().get();

    try {
        f.get();
    } catch (exception::iexception& e) {
        std::cout << e << '\n';
    }
}

TEST_F(basic_sessionless_semaphore_test, test_release)
{
    int32_t number_of_permits = 20;
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(i, cp_structure_->available_permits().get());
        cp_structure_->release().get();
    }

    ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_allow_negative_permits)
{
    ASSERT_TRUE(cp_structure_->init(10).get());

    cp_structure_->reduce_permits(15).get();

    ASSERT_EQ(-5, cp_structure_->available_permits().get());

    cp_structure_->release(10).get();

    ASSERT_EQ(5, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test,
       test_allow_negative_permits_juc_compatibility)
{
    ASSERT_TRUE(cp_structure_->init(0).get());

    cp_structure_->reduce_permits(100).get();
    cp_structure_->release(10).get();

    ASSERT_EQ(-90, cp_structure_->available_permits().get());
    ASSERT_EQ(-90, cp_structure_->drain_permits().get());

    cp_structure_->release(10).get();

    ASSERT_EQ(10, cp_structure_->available_permits().get());
    ASSERT_EQ(10, cp_structure_->drain_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_increase_permits)
{
    ASSERT_TRUE(cp_structure_->init(10).get());

    ASSERT_EQ(10, cp_structure_->available_permits().get());

    cp_structure_->increase_permits(100).get();

    ASSERT_EQ(110, cp_structure_->drain_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_release_when_argument_negative)
{
    ASSERT_THROW(cp_structure_->release(-5).get(), exception::illegal_argument);

    ASSERT_EQ(0, cp_structure_->drain_permits().get());
}

TEST_F(basic_sessionless_semaphore_test,
       test_release_when_blocked_acquire_thread)
{
    ASSERT_TRUE(cp_structure_->init(0).get());

    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    cp_structure_->release().get();

    ASSERT_EQ_EVENTUALLY(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_multiple_acquire)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        cp_structure_->acquire(5).get();
    }

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_multiple_acquire_when_negative)
{
    int32_t number_of_permits = 10;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());

    ASSERT_THROW(cp_structure_->acquire(-5).get(), exception::illegal_argument);

    ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test,
       test_multiple_acquire_when_not_enough_permits)
{
    int32_t number_of_permits = 5;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());

    auto f = std::async([=]() {
        cp_structure_->acquire(6).get();
        ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
        cp_structure_->acquire(6).get();
        ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
    });

    ASSERT_TRUE_ALL_THE_TIME(
      (f.wait_for(std::chrono::seconds::zero()) ==
         std::future_status::timeout &&
       cp_structure_->available_permits().get() == number_of_permits),
      3);

    // let the async task finish
    cp_structure_->destroy().get();
}

TEST_F(basic_sessionless_semaphore_test, test_multiple_release)
{
    int32_t number_of_permits = 20;

    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(i, cp_structure_->available_permits().get());
        cp_structure_->release(5).get();
    }

    ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_multiple_release_when_negative)
{
    ASSERT_TRUE(cp_structure_->init(0).get());

    ASSERT_THROW(cp_structure_->release(-5).get(), exception::illegal_argument);

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test,
       test_multiple_release_when_blocked_acquire_threads)
{
    int32_t number_of_permits = 10;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    ASSERT_NO_THROW(cp_structure_->acquire(number_of_permits).get());

    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    ASSERT_NO_THROW(cp_structure_->release().get());

    ASSERT_NO_THROW(f.get());
}

TEST_F(basic_sessionless_semaphore_test, test_drain)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    ASSERT_NO_THROW(cp_structure_->acquire(5).get());
    ASSERT_EQ(number_of_permits - 5, cp_structure_->drain_permits().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_drain_when_no_permits)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    ASSERT_EQ(0, cp_structure_->drain_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_reduce)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_NO_THROW(cp_structure_->reduce_permits(5).get());
    }

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_reduce_when_negative)
{
    ASSERT_THROW(cp_structure_->reduce_permits(-5).get(),
                 exception::illegal_argument);
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_increase_when_negative)
{
    ASSERT_THROW(cp_structure_->increase_permits(-5).get(),
                 exception::illegal_argument);
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_try_acquire)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(cp_structure_->try_acquire().get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_try_acquire_for)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(
          cp_structure_->try_acquire_for(std::chrono::seconds(120)).get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire_for(std::chrono::seconds(0)).get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_try_acquire_for_when_no_permit)
{
    ASSERT_FALSE(cp_structure_->try_acquire_for(std::chrono::seconds(2)).get());
}

TEST_F(basic_sessionless_semaphore_test, test_try_acquire_until)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(cp_structure_
                      ->try_acquire_until(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(120))
                      .get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_try_acquire_until_when_no_permit)
{
    ASSERT_FALSE(cp_structure_
                   ->try_acquire_until(std::chrono::steady_clock::now() +
                                       std::chrono::seconds(2))
                   .get());
}

TEST_F(basic_sessionless_semaphore_test, test_try_acquire_multiple)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(cp_structure_->try_acquire(5).get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test,
       test_try_acquire_multiple_when_argument_negative)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    ASSERT_THROW(cp_structure_->try_acquire(-5).get(),
                 exception::illegal_argument);
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_sessionless_semaphore_test, test_destroy)
{
    ASSERT_NO_THROW(cp_structure_->destroy().get());
    ASSERT_THROW(cp_structure_->init(1).get(),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_sessionless_semaphore_test, test_waiting_acquire_keeps_semaphore)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto acquired = cp_structure_->acquire();
    ASSERT_GT(cp_structure_.use_count(), 1);
    // from this thread it would cancel the waiting call
    std::async([=]() { cp_structure_->increase_permits(1).get(); }).get();
    ASSERT_EQ(boost::future_status::ready,
              acquired.wait_for(boost::chrono::seconds(120)));
    ASSERT_NO_THROW(acquired.get());
}

TEST_F(basic_sessionless_semaphore_test, test_acquire_on_multiple_proxies)
{
    hazelcast_client client2(
      new_client(std::move(client_config().set_cluster_name(
                   client_->get_client_config().get_cluster_name())))
        .get());
    auto semaphore2 =
      client2.get_cp_subsystem().get_semaphore(cp_structure_->get_name()).get();
    ASSERT_TRUE(cp_structure_->init(1).get());
    ASSERT_TRUE(cp_structure_->try_acquire().get());
    ASSERT_FALSE(semaphore2->try_acquire().get());

    client2.shutdown().get();
}

class basic_session_semaphore_test
  : public cp_test<hazelcast::cp::counting_semaphore>
{
protected:
    std::shared_ptr<hazelcast::cp::counting_semaphore> get_cp_structure(
      const std::string& name) override
    {
        return client_->get_cp_subsystem().get_semaphore(name).get();
    }

    int64_t get_acquire_count()
    {
        return get_session_manager().get_session_acquire_count(
          cp_structure_->get_group_id(), get_session_id());
    }
};

TEST_F(basic_session_semaphore_test, create_proxy_on_metadata_cp_group)
{
    ASSERT_THROW(
      client_->get_cp_subsystem().get_semaphore("semaphore@METADATA").get(),
      exception::illegal_argument);
}

TEST_F(basic_session_semaphore_test, test_init)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_EQ(7, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_init_fails_when_already_initialized)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_FALSE(cp_structure_->init(5).get());
    ASSERT_EQ(7, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_acquire)
{
    int32_t number_of_permits = 20;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        cp_structure_->acquire().get();
    }

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_acquire_when_no_permits)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    ASSERT_TRUE_ALL_THE_TIME((f.wait_for(std::chrono::seconds::zero()) ==
                                std::future_status::timeout &&
                              cp_structure_->available_permits().get() == 0),
                             3);

    // let the async task finish
    cp_structure_->destroy().get();
}

TEST_F(basic_session_semaphore_test,
       test_acquire_when_no_permits_and_semaphore_destroyed)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    cp_structure_->destroy().get();

    try {
        f.get();
    } catch (exception::iexception& e) {
        std::cout << e << '\n';
    }
}

TEST_F(basic_session_semaphore_test, test_release)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_NO_THROW(cp_structure_->acquire().get());
    ASSERT_NO_THROW(cp_structure_->release().get());
    ASSERT_EQ(7, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_release_when_not_acquired)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_NO_THROW(cp_structure_->acquire().get());
    ASSERT_THROW(cp_structure_->release(3).get(), exception::illegal_state);
}

TEST_F(basic_session_semaphore_test, test_release_when_no_session_created)
{
    ASSERT_TRUE(cp_structure_->init(7).get());
    ASSERT_THROW(cp_structure_->release().get(), exception::illegal_state);
}

TEST_F(basic_session_semaphore_test, test_acquire_after_release)
{
    ASSERT_TRUE(cp_structure_->init(1).get());
    ASSERT_NO_THROW(cp_structure_->acquire().get());

    auto f =
      std::async([=]() { ASSERT_NO_THROW(cp_structure_->release().get()); });

    ASSERT_NO_THROW(cp_structure_->acquire().get());
    ASSERT_NO_THROW(f.get());
}

TEST_F(basic_session_semaphore_test, test_multiple_acquires_after_release)
{
    ASSERT_TRUE(cp_structure_->init(2).get());
    ASSERT_NO_THROW(cp_structure_->acquire(2).get());

    auto latch1 = std::make_shared<boost::latch>(2);
    auto latch2 = std::make_shared<boost::latch>(2);
    std::vector<std::future<void>> futures;
    for (int i = 0; i < 2; ++i) {
        futures.emplace_back(std::async([=]() {
            latch1->count_down();
            ASSERT_NO_THROW(cp_structure_->acquire().get());
            latch2->count_down();
        }));
    }

    ASSERT_OPEN_EVENTUALLY(*latch1);
    // This sleep exists at Java test but sleep is not good and reliable in
    // tests and vital here.
    // std::this_thread::sleep_for(std::chrono::seconds(2));

    ASSERT_NO_THROW(cp_structure_->release(2).get());

    ASSERT_OPEN_EVENTUALLY(*latch2);
}

TEST_F(basic_session_semaphore_test, test_allow_negative_permits)
{
    ASSERT_TRUE(cp_structure_->init(10).get());

    cp_structure_->reduce_permits(15).get();

    ASSERT_EQ(-5, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test,
       test_allow_negative_permits_juc_compatibility)
{
    ASSERT_TRUE(cp_structure_->init(0).get());

    cp_structure_->reduce_permits(100).get();
    ASSERT_EQ(-100, cp_structure_->available_permits().get());
    ASSERT_EQ(-100, cp_structure_->drain_permits().get());

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_increase_permits)
{
    ASSERT_TRUE(cp_structure_->init(10).get());

    ASSERT_EQ(10, cp_structure_->available_permits().get());

    cp_structure_->increase_permits(100).get();

    ASSERT_EQ(110, cp_structure_->drain_permits().get());
}

TEST_F(basic_session_semaphore_test, test_release_when_argument_negative)
{
    ASSERT_THROW(cp_structure_->release(-5).get(), exception::illegal_argument);

    ASSERT_EQ(0, cp_structure_->drain_permits().get());
}

TEST_F(basic_session_semaphore_test, test_release_when_blocked_acquire_thread)
{
    int32_t permits = 10;
    ASSERT_TRUE(cp_structure_->init(permits).get());
    ASSERT_NO_THROW(cp_structure_->acquire(permits).get());

    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    cp_structure_->release().get();

    ASSERT_NO_THROW(f.get());
}

TEST_F(basic_session_semaphore_test, test_multiple_acquire)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        cp_structure_->acquire(5).get();
    }

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_multiple_acquire_when_negative)
{
    int32_t number_of_permits = 10;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());

    ASSERT_THROW(cp_structure_->acquire(-5).get(), exception::illegal_argument);

    ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test,
       test_multiple_acquire_when_not_enough_permits)
{
    int32_t number_of_permits = 5;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());

    auto f = std::async([=]() {
        cp_structure_->acquire(6).get();
        ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
        cp_structure_->acquire(6).get();
        ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
    });

    ASSERT_TRUE_ALL_THE_TIME(
      (f.wait_for(std::chrono::seconds::zero()) ==
         std::future_status::timeout &&
       cp_structure_->available_permits().get() == number_of_permits),
      3);

    // let the async task finish
    cp_structure_->destroy().get();
}

TEST_F(basic_session_semaphore_test, test_multiple_release)
{
    int32_t number_of_permits = 20;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    ASSERT_NO_THROW(cp_structure_->acquire(number_of_permits).get());

    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(i, cp_structure_->available_permits().get());
        cp_structure_->release(5).get();
    }

    ASSERT_EQ(number_of_permits, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_multiple_release_when_negative)
{
    ASSERT_TRUE(cp_structure_->init(0).get());

    ASSERT_THROW(cp_structure_->release(-5).get(), exception::illegal_argument);

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test,
       test_multiple_release_when_blocked_acquire_threads)
{
    int32_t number_of_permits = 10;
    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    ASSERT_NO_THROW(cp_structure_->acquire(number_of_permits).get());

    auto f = std::async([=]() { cp_structure_->acquire().get(); });

    ASSERT_NO_THROW(cp_structure_->release().get());

    ASSERT_NO_THROW(f.get());
}

TEST_F(basic_session_semaphore_test, test_drain)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    ASSERT_NO_THROW(cp_structure_->acquire(5).get());
    ASSERT_EQ(number_of_permits - 5, cp_structure_->drain_permits().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_drain_when_no_permits)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    ASSERT_EQ(0, cp_structure_->drain_permits().get());
}

TEST_F(basic_session_semaphore_test, test_reduce)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_NO_THROW(cp_structure_->reduce_permits(5).get());
    }

    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_reduce_when_negative)
{
    ASSERT_THROW(cp_structure_->reduce_permits(-5).get(),
                 exception::illegal_argument);
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_increase_when_negative)
{
    ASSERT_THROW(cp_structure_->increase_permits(-5).get(),
                 exception::illegal_argument);
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_try_acquire)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(cp_structure_->try_acquire().get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_try_acquire_for)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(
          cp_structure_->try_acquire_for(std::chrono::seconds(120)).get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire_for(std::chrono::seconds(0)).get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_try_acquire_for_when_no_permit)
{
    ASSERT_FALSE(cp_structure_->try_acquire_for(std::chrono::seconds(2)).get());
}

TEST_F(basic_session_semaphore_test, test_try_acquire_until)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; ++i) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(cp_structure_
                      ->try_acquire_until(std::chrono::steady_clock::now() +
                                          std::chrono::seconds(120))
                      .get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test, test_try_acquire_until_when_no_permit)
{
    ASSERT_FALSE(cp_structure_
                   ->try_acquire_until(std::chrono::steady_clock::now() +
                                       std::chrono::seconds(2))
                   .get());
}

TEST_F(basic_session_semaphore_test, test_try_acquire_multiple)
{
    int32_t number_of_permits = 20;

    ASSERT_TRUE(cp_structure_->init(number_of_permits).get());
    for (int32_t i = 0; i < number_of_permits; i += 5) {
        ASSERT_EQ(number_of_permits - i,
                  cp_structure_->available_permits().get());
        ASSERT_TRUE(cp_structure_->try_acquire(5).get());
    }

    ASSERT_FALSE(cp_structure_->try_acquire().get());
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test,
       test_try_acquire_multiple_when_argument_negative)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    ASSERT_THROW(cp_structure_->try_acquire(-5).get(),
                 exception::illegal_argument);
    ASSERT_EQ(0, cp_structure_->available_permits().get());
}

TEST_F(basic_session_semaphore_test,
       test_failed_try_acquire_does_not_acquire_session)
{
    ASSERT_TRUE(cp_structure_->init(2).get());
    ASSERT_FALSE(cp_structure_->try_acquire(3).get());
    ASSERT_NE(session_manager_t::NO_SESSION_ID, get_session_id());
    ASSERT_EQ(0, get_acquire_count());

    ASSERT_TRUE(cp_structure_->try_acquire(2).get());
    ASSERT_EQ(2, get_acquire_count());
}

TEST_F(basic_session_semaphore_test,
       test_change_of_permits_does_not_acquire_session)
{
    ASSERT_NO_THROW(cp_structure_->increase_permits(5).get());
    ASSERT_NE(session_manager_t::NO_SESSION_ID, get_session_id());
    ASSERT_EQ(0, get_acquire_count());

    ASSERT_NO_THROW(cp_structure_->reduce_permits(3).get());
    ASSERT_EQ(0, get_acquire_count());
}

TEST_F(basic_session_semaphore_test, test_drain_of_negative_permits)
{
    ASSERT_TRUE(cp_structure_->init(1).get());
    ASSERT_TRUE(cp_structure_->try_acquire().get());
    ASSERT_NO_THROW(cp_structure_->reduce_permits(1).get());

    auto drained = cp_structure_->drain_permits();
    ASSERT_EQ(boost::future_status::ready,
              drained.wait_for(boost::chrono::seconds(30)));
    ASSERT_EQ(-1, drained.get());
    ASSERT_EQ(1, get_acquire_count());
}

TEST_F(basic_session_semaphore_test, test_drain_when_session_closed)
{
    ASSERT_TRUE(cp_structure_->init(5).get());
    ASSERT_TRUE(cp_structure_->try_acquire().get());
    close_session(cp_structure_->get_group_id(), get_session_id());

    ASSERT_EQ(5, cp_structure_->drain_permits().get());
    ASSERT_EQ(5, get_acquire_count());
}

TEST_F(basic_session_semaphore_test, test_waiting_acquire_when_session_closed)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto acquired = cp_structure_->try_acquire_for(std::chrono::minutes(5), 2);
    close_session(cp_structure_->get_group_id(), get_session_id());

    // from this thread it would cancel the waiting call
    hazelcast_client other(new_client(get_client_config()).get());
    auto semaphore =
      other.get_cp_subsystem().get_semaphore(cp_structure_->get_name()).get();
    ASSERT_NO_THROW(semaphore->increase_permits(2).get());

    ASSERT_EQ(boost::future_status::ready,
              acquired.wait_for(boost::chrono::seconds(120)));
    ASSERT_TRUE(acquired.get());
    ASSERT_EQ(2, get_acquire_count());
    other.shutdown().get();
}

TEST_F(basic_session_semaphore_test, test_calls_keep_the_semaphore)
{
    ASSERT_TRUE(cp_structure_->init(3).get());
    ASSERT_NO_THROW(cp_structure_->acquire().get());

    auto released = cp_structure_->release();
    ASSERT_GT(cp_structure_.use_count(), 1);
    ASSERT_NO_THROW(released.get());
    auto increased = cp_structure_->increase_permits(1);
    ASSERT_GT(cp_structure_.use_count(), 1);
    ASSERT_NO_THROW(increased.get());
    auto drained = cp_structure_->drain_permits();
    ASSERT_GT(cp_structure_.use_count(), 1);
    ASSERT_EQ(4, drained.get());
    ASSERT_EQ(4, get_acquire_count());
}

TEST_F(basic_session_semaphore_test, test_waiting_acquire_of_dropped_semaphore)
{
    ASSERT_TRUE(cp_structure_->init(0).get());
    auto semaphore = get_cp_structure(cp_structure_->get_name());
    auto acquired = semaphore->try_acquire_for(std::chrono::minutes(5), 2);
    ASSERT_GT(semaphore.use_count(), 1);
    std::weak_ptr<hazelcast::cp::counting_semaphore> dropped = semaphore;
    semaphore.reset();

    // the call sends its request once more
    close_session(cp_structure_->get_group_id(), get_session_id());

    // from this thread it would cancel the waiting call
    hazelcast_client other(new_client(get_client_config()).get());
    auto other_semaphore =
      other.get_cp_subsystem().get_semaphore(cp_structure_->get_name()).get();
    ASSERT_NO_THROW(other_semaphore->increase_permits(2).get());

    ASSERT_EQ(boost::future_status::ready,
              acquired.wait_for(boost::chrono::seconds(120)));
    ASSERT_TRUE(acquired.get());
    ASSERT_EQ(2, get_acquire_count());
    // the future holds the continuations, and they hold the semaphore
    acquired = boost::future<bool>();
    ASSERT_TRUE_EVENTUALLY(dropped.expired());
    other.shutdown().get();
}

TEST_F(basic_session_semaphore_test, test_destroy)
{
    ASSERT_NO_THROW(cp_structure_->destroy().get());
    ASSERT_THROW(cp_structure_->init(1).get(),
                 exception::distributed_object_destroyed);
}

TEST_F(basic_session_semaphore_test, test_acquire_on_multiple_proxies)
{
    hazelcast_client client2(
      new_client(std::move(client_config().set_cluster_name(
                   client_->get_client_config().get_cluster_name())))
        .get());
    auto semaphore2 =
      client2.get_cp_subsystem().get_semaphore(cp_structure_->get_name()).get();
    ASSERT_TRUE(cp_structure_->init(1).get());
    ASSERT_TRUE(cp_structure_->try_acquire().get());
    ASSERT_FALSE(semaphore2->try_acquire().get());
    client2.shutdown().get();
}

} // namespace cp
} // namespace test
} // namespace client
} // namespace hazelcast
