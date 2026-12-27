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

#include <random>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/algorithm/string.hpp>

#include <gtest/gtest.h>

#include "hazelcast/client/hazelcast_client.h"
#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/client/spi/impl/ClientExecutionServiceImpl.h"
#include "hazelcast/client/spi/impl/ClientInvocation.h"
#include "hazelcast/client/spi/impl/ClientInvocationServiceImpl.h"
#include "hazelcast/client/spi/impl/sequence/CallIdSequence.h"
#include "hazelcast/util/hz_thread_pool.h"

inline std::string
random_string()
{
    std::random_device rand{};

    auto text = boost::uuids::to_string(
      boost::uuids::basic_random_generator<std::random_device>{ rand }());

    boost::replace_all(text, "-", "");

    return "random" + text;
}

/// Occupies one user thread until the result is reset or destroyed. The client
/// must live longer, since its end waits for the thread.
inline std::shared_ptr<void>
keep_user_thread_busy(const hazelcast::client::hazelcast_client& client)
{
    auto until = std::make_shared<boost::latch>(1);
    hazelcast::client::spi::ClientContext(client)
      .get_client_execution_service()
      .get_user_executor()
      .submit([until]() { until->wait(); });
    return std::shared_ptr<void>(nullptr,
                                 [until](void*) { until->count_down(); });
}

/// Waits until the response of the last call that the client sent is on its way
/// to the user executor.
inline void
wait_for_response_of_last_call(
  const hazelcast::client::hazelcast_client& client)
{
    hazelcast::client::spi::ClientContext context(client);
    auto id = context.get_call_id_sequence()->get_last_call_id();
    for (int i = 0; i < 6000; ++i) {
        // Deregistered after its future is completed
        if (!context.get_invocation_service().get_invocation(id)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    FAIL() << "no response came";
}

/// Makes the call on the only user thread of a client. If the call does not
/// end, it blocks that thread, and this returns false.
template<typename F>
bool
ends_on_the_only_user_thread(hazelcast::client::hazelcast_client& client,
                             F call)
{
    auto result = boost::async(hazelcast::client::spi::ClientContext(client)
                                 .get_client_execution_service()
                                 .get_user_executor(),
                               std::move(call))
                    .unwrap();
    if (result.wait_for(boost::chrono::seconds(60)) !=
        boost::future_status::ready) {
        // Its shutdown would wait for the thread for ever, so this client is
        // never shut down
        new hazelcast::client::hazelcast_client(client);
        return false;
    }
    result.get();
    return true;
}

inline hazelcast::client::hazelcast_client
connect_with_one_user_thread(hazelcast::client::client_config config)
{
    config.set_executor_pool_size(1);
    return hazelcast::new_client(std::move(config)).get();
}

#define ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT_MSG(                                 \
  message, expected, actual, timeoutSeconds)                                   \
    do {                                                                       \
        bool __result__ = false;                                               \
        for (int i = 0; i < timeoutSeconds * 5 && !__result__; i++) {          \
            if ((expected) == (actual)) {                                      \
                __result__ = true;                                             \
            } else {                                                           \
                std::this_thread::sleep_for(std::chrono::milliseconds(200));   \
            }                                                                  \
        }                                                                      \
        ASSERT_TRUE(__result__) << message;                                    \
    } while (0)

#define WAIT_TRUE_EVENTUALLY(expression)                                       \
    do {                                                                       \
        for (int i = 0; i < 5 * 120 && !(expression); i++) {                   \
            std::this_thread::sleep_for(std::chrono::milliseconds(200));       \
        }                                                                      \
    } while (0)

#define ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT(expected, actual, timeoutSeconds)    \
    ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT_MSG(                                     \
      "", (expected), (actual), timeoutSeconds)
#define ASSERT_EQ_EVENTUALLY(expected, actual)                                 \
    ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT((expected), (actual), 120)

#define ASSERT_TRUE_ALL_THE_TIME(expression, seconds)                          \
    do {                                                                       \
        for (int i = 0; i < 10 * seconds; i++) {                               \
            ASSERT_TRUE(expression);                                           \
            std::this_thread::sleep_for(std::chrono::milliseconds(100));       \
        }                                                                      \
    } while (0)

#define ASSERT_EQ_ALL_THE_TIME(expected, expression, seconds)                  \
    do {                                                                       \
        for (int i = 0; i < 10 * seconds; i++) {                               \
            ASSERT_EQ((expected), (expression));                               \
            std::this_thread::sleep_for(std::chrono::milliseconds(100));       \
        }                                                                      \
    } while (0)

#define WAIT_EQ_EVENTUALLY(expected, expression)                               \
    WAIT_TRUE_EVENTUALLY((expected) == (expression))
#define WAIT_NE_EVENTUALLY(expected, expression)                               \
    WAIT_NE_EVENTUALLY((expected) != (expression))

#define ASSERT_EQ_PTR(expected, actual, type)                                  \
    do {                                                                       \
        ASSERT_NE((type*)NULL, actual);                                        \
        ASSERT_EQ((expected), (*actual));                                      \
    } while (0)

#define ASSERT_NULL(msg, value, type) ASSERT_EQ((type*)NULL, value) << msg
#define ASSERT_NOTNULL(value, type) ASSERT_NE((type*)NULL, value)
#define ASSERT_TRUE_EVENTUALLY(value) ASSERT_EQ_EVENTUALLY(true, (value))
#define ASSERT_FALSE_EVENTUALLY(value) ASSERT_EQ_EVENTUALLY(false, (value))
#define ASSERT_TRUE_EVENTUALLY_WITH_TIMEOUT(value, timeout)                    \
    ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT(value, true, timeout)
#define ASSERT_NULL_EVENTUALLY(value, type)                                    \
    ASSERT_EQ_EVENTUALLY((type*)NULL, value)
#define ASSERT_OPEN_EVENTUALLY(latch1)                                         \
    ASSERT_EQ(boost::cv_status::no_timeout,                                    \
              (const_cast<boost::latch&>(latch1))                              \
                .wait_for(boost::chrono::seconds(120)))
#define EXPECT_OPEN_EVENTUALLY_ASYNC(latch1)                                   \
    EXPECT_EQ(std::cv_status::no_timeout,                                      \
              (latch1->wait_for(std::chrono::seconds(120)).get()))

#define assertSizeEventually(expectedSize, container)                          \
    assertSizeEventuallyWithTimeout(expectedSize, container, 120)
#define assertSizeEventuallyWithTimeout(                                       \
  expectedSize, container, timeoutSeconds)                                     \
    do {                                                                       \
        ASSERT_EQ_EVENTUALLY_WITH_TIMEOUT_MSG(                                 \
          "the size of the map is not correct",                                \
          expectedSize,                                                        \
          ((container)->size().get()),                                         \
          timeoutSeconds);                                                     \
    } while (0)

#define EXPECT_THROW_FN(statement, expected_exception, fn)                     \
    try {                                                                      \
        statement;                                                             \
        FAIL();                                                                \
    } catch (const expected_exception& e) {                                    \
        fn(e);                                                                 \
    } catch (...) {                                                            \
        FAIL();                                                                \
    }

template<typename Exception, typename Fn, typename Handler>
inline void
assert_that_thrown_by(Fn fn, Handler h)
{
    try {
        fn();
        GTEST_FAIL();
    } catch (const Exception& e) {
        h(e);
    } catch (...) {
        GTEST_FAIL();
    }
}