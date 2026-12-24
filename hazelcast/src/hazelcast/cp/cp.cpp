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
#include <boost/algorithm/string.hpp>

#include "hazelcast/cp/cp.h"
#include "hazelcast/cp/count_down_call.h"
#include "hazelcast/client/spi/ClientContext.h"
#include "hazelcast/util/Preconditions.h"
#include "hazelcast/client/protocol/codec/codecs.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/client/spi/impl/ClientInvocation.h"
#include "hazelcast/client/impl/hazelcast_client_instance_impl.h"

namespace hazelcast {
namespace cp {
using namespace hazelcast::client::protocol;
using namespace hazelcast::client::protocol::codec;
using namespace hazelcast::util;

raft_proxy_factory::raft_proxy_factory(client::spi::ClientContext& context)
  : context_(context)
{
}

std::shared_ptr<fenced_lock>
raft_proxy_factory::create_fenced_lock(raft_group_id&& group_id,
                                       const std::string& proxy_name,
                                       const std::string& object_name)
{
    while (true) {
        auto proxy = lock_proxies_.get(proxy_name);
        if (proxy) {
            if (proxy->get_group_id() != group_id) {
                lock_proxies_.remove(proxy_name, proxy);
            } else {
                return proxy;
            }
        }

        proxy = std::make_shared<fenced_lock>(
          proxy_name, context_, group_id, object_name);
        auto existing = lock_proxies_.put_if_absent(proxy_name, proxy);
        if (!existing) {
            return proxy;
        } else if (existing->get_group_id() == group_id) {
            return existing;
        }

        group_id = get_group_id(proxy_name, object_name).get();
    }
}

std::shared_ptr<counting_semaphore>
raft_proxy_factory::create_semaphore(raft_group_id&& group_id,
                                     const std::string& proxy_name,
                                     const std::string& object_name)
{
    auto request =
      client::protocol::codec::semaphore_getsemaphoretype_encode(proxy_name);
    // Completed where the response arrives: this may run on an executor thread,
    // which must not wait for another one
    auto result = client::spi::impl::make_decoded_result<bool>(
      [](client::protocol::ClientMessage& response) {
          return response.get_first_fixed_sized_field<bool>();
      },
      nullptr);
    client::spi::impl::ClientInvocation::invoke(
      client::spi::impl::ClientInvocation::create(
        context_, request, object_name),
      result);
    auto is_sessionless = client::spi::impl::future_of(std::move(result)).get();
    if (is_sessionless) {
        return std::shared_ptr<counting_semaphore>(
          new sessionless_semaphore(proxy_name,
                                    &context_,
                                    group_id,
                                    object_name,
                                    context_.get_proxy_session_manager()));
    } else {
        return std::shared_ptr<counting_semaphore>(
          new session_semaphore(proxy_name,
                                &context_,
                                group_id,
                                object_name,
                                context_.get_proxy_session_manager()));
    }
}

std::string
raft_proxy_factory::without_default_group_name(const std::string& n)
{
    std::string name = n;
    boost::trim(name);
    auto index = name.find('@');
    if (index == std::string::npos) {
        return name;
    }

    Preconditions::check_true(
      name.find('@', index + 1) == std::string::npos,
      "Custom group name must be specified at most once");

    auto group_name = name.substr(index + 1);
    boost::trim(group_name);
    if (group_name == DEFAULT_GROUP_NAME) {
        return name.substr(0, index);
    }
    return name;
}

std::string
raft_proxy_factory::object_name_for_proxy(const std::string& name)
{
    auto index = name.find('@');
    if (index == std::string::npos) {
        return name;
    }

    Preconditions::check_true(index < (name.size() - 1),
                              "Object name cannot be empty string");
    Preconditions::check_true(
      name.find('@', index + 1) == std::string::npos,
      "Custom CP group name must be specified at most once");

    auto object_name = name.substr(0, index);
    boost::trim(object_name);
    Preconditions::check_true(object_name.size() > 0,
                              "Object name cannot be empty string");
    return object_name;
}

boost::future<raft_group_id>
raft_proxy_factory::get_group_id(const std::string& proxy_name,
                                 const std::string& object_name)
{
    auto result = client::spi::impl::make_decoded_result<raft_group_id>(
      [](client::protocol::ClientMessage& response) {
          return std::move(
            *response.get_first_var_sized_field<raft_group_id>());
      },
      nullptr);
    request_group_id(proxy_name, object_name, result);
    return client::spi::impl::future_of(std::move(result));
}

std::shared_ptr<util::lifetime_guard>
raft_proxy_factory::client_guard() const
{
    return context_.get_invocation_anchors()->guard_of_this_thread();
}

void
raft_proxy_factory::request_group_id(
  const std::string& proxy_name,
  const std::string& object_name,
  const boost::shared_ptr<client::spi::impl::invocation_result>& result)
{
    auto request = cpgroup_createcpgroup_encode(proxy_name);
    client::spi::impl::ClientInvocation::invoke(
      client::spi::impl::ClientInvocation::create(
        context_, request, object_name),
      result);
}

cp_subsystem::cp_subsystem(client::spi::ClientContext& context)
  : context_(context)
  , proxy_factory_(context)
{
}

boost::future<std::shared_ptr<atomic_long>>
cp_subsystem::get_atomic_long(const std::string& name)
{
    return proxy_factory_.create_proxy<atomic_long>(name);
}

boost::future<std::shared_ptr<atomic_reference>>
cp_subsystem::get_atomic_reference(const std::string& name)
{
    return proxy_factory_.create_proxy<atomic_reference>(name);
}

boost::future<std::shared_ptr<latch>>
cp_subsystem::get_latch(const std::string& name)
{
    return proxy_factory_.create_proxy<latch>(name);
}

boost::future<std::shared_ptr<fenced_lock>>
cp_subsystem::get_lock(const std::string& name)
{
    return proxy_factory_.create_proxy<fenced_lock>(name);
}

boost::future<std::shared_ptr<counting_semaphore>>
cp_subsystem::get_semaphore(const std::string& name)
{
    return proxy_factory_.create_proxy<counting_semaphore>(name);
}

cp_proxy::cp_proxy(const std::string& service_name,
                   const std::string& proxy_name,
                   client::spi::ClientContext* context,
                   const raft_group_id& group_id,
                   const std::string& object_name)
  : ProxyImpl(service_name, proxy_name, context)
  , group_id_(group_id)
  , object_name_(object_name)
{
}

void
cp_proxy::on_destroy()
{
    auto request = cpgroup_destroycpobject_encode(
      group_id_, get_service_name(), object_name_);
    invoke(request).get();
}

const raft_group_id&
cp_proxy::get_group_id() const
{
    return group_id_;
}

atomic_long::atomic_long(const std::string& name,
                         client::spi::ClientContext& context,
                         const raft_group_id& group_id,
                         const std::string& object_name)
  : cp_proxy(SERVICE_NAME, name, &context, group_id, object_name)
{
}

boost::future<int64_t>
atomic_long::add_and_get(int64_t delta)
{
    auto request = atomiclong_addandget_encode(group_id_, object_name_, delta);
    return invoke_and_get_future<int64_t>(request);
}

boost::future<bool>
atomic_long::compare_and_set(int64_t expect, int64_t update)
{
    auto request =
      atomiclong_compareandset_encode(group_id_, object_name_, expect, update);
    return invoke_and_get_future<bool>(request);
}

boost::future<int64_t>
atomic_long::get_and_decrement()
{
    return get_and_add(-1);
}

boost::future<int64_t>
atomic_long::decrement_and_get()
{
    return add_and_get(-1);
}

boost::future<int64_t>
atomic_long::get()
{
    auto request = atomiclong_get_encode(group_id_, object_name_);
    return invoke_and_get_future<int64_t>(request);
}

boost::future<int64_t>
atomic_long::get_and_add(int64_t delta)
{
    auto request = atomiclong_getandadd_encode(group_id_, object_name_, delta);
    return invoke_and_get_future<int64_t>(request);
}

boost::future<int64_t>
atomic_long::get_and_set(int64_t new_value)
{
    auto request =
      atomiclong_getandset_encode(group_id_, object_name_, new_value);
    return invoke_and_get_future<int64_t>(request);
}

boost::future<int64_t>
atomic_long::increment_and_get()
{
    return add_and_get(1);
}

boost::future<int64_t>
atomic_long::get_and_increment()
{
    return get_and_add(1);
}

boost::future<void>
atomic_long::set(int64_t new_value)
{
    auto request =
      atomiclong_getandset_encode(group_id_, object_name_, new_value);
    return invoke_and_get_future<void>(request);
}

boost::future<int64_t>
atomic_long::alter_data(client::serialization::pimpl::data& function_data,
                        alter_result_type result_type)
{
    auto request = atomiclong_alter_encode(group_id_,
                                           object_name_,
                                           function_data,
                                           static_cast<int32_t>(result_type));
    return invoke_and_get_future<int64_t>(request);
}

boost::future<void>
atomic_long::alter_data(const client::serialization::pimpl::data& function_data)
{
    auto request = atomiclong_alter_encode(
      group_id_,
      object_name_,
      function_data,
      static_cast<int32_t>(alter_result_type::NEW_VALUE));
    return invoke_and_get_future<void>(request);
}

client::protocol::ClientMessage
atomic_long::apply_request(
  const client::serialization::pimpl::data& function_data)
{
    return atomiclong_apply_encode(group_id_, object_name_, function_data);
}

atomic_reference::atomic_reference(const std::string& name,
                                   client::spi::ClientContext& context,
                                   const raft_group_id& group_id,
                                   const std::string& object_name)
  : cp_proxy(SERVICE_NAME, name, &context, group_id, object_name)
{
}

client::protocol::ClientMessage
atomic_reference::get_request()
{
    return atomicref_get_encode(group_id_, object_name_);
}

client::protocol::ClientMessage
atomic_reference::set_request(
  const client::serialization::pimpl::data& new_value_data,
  bool return_old_value)
{
    return atomicref_set_encode(
      group_id_, object_name_, &new_value_data, return_old_value);
}

boost::future<bool>
atomic_reference::compare_and_set_data(
  const client::serialization::pimpl::data& expect_data,
  const client::serialization::pimpl::data& update_data)
{
    auto request = atomicref_compareandset_encode(
      group_id_, object_name_, &expect_data, &update_data);
    return invoke_and_get_future<bool>(request);
}

boost::future<bool>
atomic_reference::contains_data(
  const client::serialization::pimpl::data& value_data)
{
    auto request =
      atomicref_contains_encode(group_id_, object_name_, &value_data);
    return invoke_and_get_future<bool>(request);
}

boost::future<void>
atomic_reference::alter_data(
  const client::serialization::pimpl::data& function_data)
{
    auto request =
      apply_request(function_data, return_value_type::NO_VALUE, true);
    return invoke_and_get_future<void>(request);
}

boost::future<bool>
atomic_reference::is_null()
{
    return contains(static_cast<byte*>(nullptr));
}

boost::future<void>
atomic_reference::clear()
{
    auto request =
      set_request(to_data<byte>(static_cast<byte*>(nullptr)), false);
    return invoke_and_get_future<void>(request);
}

client::protocol::ClientMessage
atomic_reference::apply_request(
  const client::serialization::pimpl::data& function_data,
  return_value_type return_type,
  bool alter)
{
    return atomicref_apply_encode(group_id_,
                                  object_name_,
                                  function_data,
                                  static_cast<int32_t>(return_type),
                                  alter);
}

latch::latch(const std::string& name,
             client::spi::ClientContext& context,
             const raft_group_id& group_id,
             const std::string& object_name)
  : cp_proxy(SERVICE_NAME, name, &context, group_id, object_name)
{
}

boost::future<bool>
latch::try_set_count(int32_t count)
{
    util::Preconditions::check_positive(count, "count must be positive!");

    auto request =
      countdownlatch_trysetcount_encode(group_id_, object_name_, count);
    return invoke_and_get_future<bool>(request);
}

boost::future<int32_t>
latch::get_count()
{
    auto request = countdownlatch_getcount_encode(group_id_, object_name_);
    return invoke_and_get_future<int32_t>(request);
}

namespace {
/// The call whose request this thread sends at the moment
thread_local const count_down_call* sending = nullptr;
} // namespace

count_down_call::count_down_call(
  sender send,
  raft_group_id group_id,
  std::string object_name,
  boost::uuids::uuid invocation_uid,
  boost::shared_ptr<client::spi::impl::invocation_result> to)
  : send_(std::move(send))
  , group_id_(std::move(group_id))
  , object_name_(std::move(object_name))
  , invocation_uid_(invocation_uid)
  , to_(std::move(to))
{
}

boost::future<void>
count_down_call::start(sender send,
                       raft_group_id group_id,
                       std::string object_name,
                       boost::uuids::uuid invocation_uid)
{
    auto to = client::spi::impl::make_decoded_result<void>(
      [](client::protocol::ClientMessage&) {}, nullptr);
    auto request = countdownlatch_getround_encode(group_id, object_name);
    auto call = boost::make_shared<count_down_call>(std::move(send),
                                                    std::move(group_id),
                                                    std::move(object_name),
                                                    invocation_uid,
                                                    to);
    call->send_(request, call, true);
    return client::spi::impl::future_of(std::move(to));
}

bool
count_down_call::set_value(
  const std::shared_ptr<client::protocol::ClientMessage>& response,
  bool may_block)
{
    if (has_round_ && !failure_) {
        return to_->set_value(response, may_block);
    }
    if (!failure_) {
        try {
            response->wrap_for_read();
            round_ = response->get_first_fixed_sized_field<int32_t>();
            has_round_ = true;
            send_count_down();
            return true;
        } catch (...) {
            failure_ = boost::current_exception();
        }
    }
    return to_->set_exception(failure_, may_block);
}

bool
count_down_call::set_exception(const boost::exception_ptr& exception,
                               bool may_block)
{
    if (!failure_) {
        try {
            boost::rethrow_exception(exception);
        } catch (client::exception::operation_timeout&) {
            // A request that times out while it is sent, because the invocation
            // timeout is 0, would do so for ever
            if (has_round_ && sending != this) {
                try {
                    // I can retry safely because my retry would be
                    // idempotent...
                    send_count_down();
                    return true;
                } catch (...) {
                    failure_ = boost::current_exception();
                }
            }
        } catch (...) {
            // Passed on as it is
        }
        if (!failure_) {
            failure_ = exception;
        }
    }
    return to_->set_exception(failure_, may_block);
}

void
count_down_call::abandon()
{
    to_->abandon();
}

void
count_down_call::send_count_down()
{
    auto request = countdownlatch_countdown_encode(
      group_id_, object_name_, invocation_uid_, round_);
    const std::unique_ptr<const count_down_call*,
                          void (*)(const count_down_call**)>
      reset(&sending, [](const count_down_call** p) { *p = nullptr; });
    sending = this;
    send_(request, shared_from_this(), false);
}

boost::future<void>
latch::count_down()
{
    auto& context = get_context();
    auto& name = object_name_;
    return count_down_call::start(
      [&context, name](
        client::protocol::ClientMessage& request,
        const boost::shared_ptr<client::spi::impl::invocation_result>& result,
        bool may_block) {
          client::spi::impl::ClientInvocation::invoke(
            client::spi::impl::ClientInvocation::create(context, request, name),
            result,
            may_block);
      },
      group_id_,
      object_name_,
      context.random_uuid());
}

boost::future<bool>
latch::try_wait()
{
    auto request = countdownlatch_getcount_encode(group_id_, object_name_);
    return invoke_and_decode<bool>(
      [](client::protocol::ClientMessage& response) {
          return response.get_first_fixed_sized_field<int32_t>() == 0;
      },
      request);
}

client::protocol::ClientMessage
latch::await_request(std::chrono::milliseconds timeout)
{
    auto timeout_millis = std::max<int64_t>(0, timeout.count());
    auto invoation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();
    return countdownlatch_await_encode(
      group_id_, object_name_, invoation_uid, timeout_millis);
}

boost::future<void>
latch::wait()
{
    auto request = await_request(std::chrono::milliseconds(INT64_MAX));
    return invoke_and_get_future<void>(request);
}

boost::future<std::cv_status>
latch::wait_for(std::chrono::milliseconds timeout)
{
    auto request = await_request(timeout);
    return invoke_and_decode<std::cv_status>(
      [](client::protocol::ClientMessage& response) {
          return response.get_first_fixed_sized_field<bool>()
                   ? std::cv_status::no_timeout
                   : std::cv_status::timeout;
      },
      request);
}

bool
raft_group_id::operator==(const raft_group_id& rhs) const
{
    return name == rhs.name && seed == rhs.seed && group_id == rhs.group_id;
}

bool
raft_group_id::operator!=(const raft_group_id& rhs) const
{
    return !(rhs == *this);
}

constexpr int64_t fenced_lock::INVALID_FENCE;

fenced_lock::fenced_lock(const std::string& name,
                         client::spi::ClientContext& context,
                         const raft_group_id& group_id,
                         const std::string& object_name)
  : session_aware_proxy(SERVICE_NAME,
                        name,
                        &context,
                        group_id,
                        object_name,
                        context.get_proxy_session_manager())
{
}

boost::future<void>
fenced_lock::lock()
{
    return lock_and<void>([](int64_t) {});
}

boost::future<int64_t>
fenced_lock::lock_and_get_fence()
{
    return lock_and<int64_t>([](int64_t fence) { return fence; });
}

template<typename T>
boost::future<T>
fenced_lock::lock_and(T (*to_result)(int64_t))
{
    auto thread_id = util::get_current_thread_id();
    auto invocation_uid = get_context().random_uuid();

    auto new_session = [=]() {
        auto session_id = session_manager_.acquire_session(group_id_);
        verify_locked_session_id_if_present(thread_id, session_id, true);
        return session_id;
    };
    auto new_request = [=](int64_t session_id) {
        return client::protocol::codec::fencedlock_lock_encode(
          group_id_, object_name_, session_id, thread_id, invocation_uid);
    };

    auto session_id = new_session();
    auto request = new_request(session_id);
    return invoke_and_handle<T>(
      [=](client::protocol::ClientMessage& response) {
          return to_result(
            locked(response.get_first_fixed_sized_field<int64_t>(),
                   session_id,
                   thread_id));
      },
      [=](const boost::exception_ptr& exception) {
          auto expired = session_id;
          auto last = exception;
          for (;;) {
              handle_lock_exception(last, expired, thread_id);
              expired = new_session();
              auto repeated = new_request(expired);
              auto future = invoke_and_get_future<int64_t>(repeated);
              future.wait();
              if (!future.has_exception()) {
                  return to_result(locked(future.get(), expired, thread_id));
              }
              last = future.get_exception_ptr();
          }
      },
      request);
}

int64_t
fenced_lock::locked(int64_t fence, int64_t session_id, int64_t thread_id)
{
    if (fence == INVALID_FENCE) {
        release_session(session_id);
        BOOST_THROW_EXCEPTION(client::exception::lock_acquire_limit_reached(
          "fenced_lock::lock_and_get_fence",
          (boost::format(
             "Lock [%1%] reentrant lock limit is already reached!") %
           object_name_)
            .str()));
    }
    locked_session_ids_.put(thread_id, std::make_shared<int64_t>(session_id));
    return fence;
}

void
fenced_lock::handle_lock_exception(const boost::exception_ptr& exception,
                                   int64_t session_id,
                                   int64_t thread_id)
{
    try {
        boost::rethrow_exception(exception);
    } catch (client::exception::session_expired&) {
        invalidate_session(session_id);
        verify_no_locked_session_id_present(thread_id);
    } catch (client::exception::wait_key_cancelled&) {
        release_session(session_id);
        BOOST_THROW_EXCEPTION(client::exception::lock_acquire_limit_reached(
          "fenced_lock::lock_and_get_fence",
          (boost::format("Lock [%1%] not acquired because the lock call on the "
                         "CP group is cancelled, possibly because of another "
                         "indeterminate call from the same thread.") %
           object_name_)
            .str()));
    } catch (...) {
        release_session(session_id);
        throw;
    }
}

void
fenced_lock::verify_locked_session_id_if_present(int64_t thread_id,
                                                 int64_t session_id,
                                                 bool should_release)
{
    auto locked_session_id = locked_session_ids_.get(thread_id);
    if (locked_session_id && *locked_session_id != session_id) {
        locked_session_ids_.remove(thread_id);
        if (should_release) {
            release_session(session_id);
        }

        throw_lock_ownership_lost(*locked_session_id);
    }
}

void
fenced_lock::verify_no_locked_session_id_present(int64_t thread_id)
{
    auto locked_session_id = locked_session_ids_.remove(thread_id);
    if (locked_session_id) {
        locked_session_ids_.remove(thread_id);
        throw_lock_ownership_lost(*locked_session_id);
    }
}

void
fenced_lock::throw_lock_ownership_lost(int64_t session_id) const
{
    BOOST_THROW_EXCEPTION(client::exception::lock_ownership_lost(
      "fenced_lock",
      (boost::format("Current thread is not owner of the Lock[%1%] because its "
                     "Session[%2%] is closed by server!") %
       get_name() % session_id)
        .str()));
}

void
fenced_lock::throw_illegal_monitor_state() const
{
    BOOST_THROW_EXCEPTION(client::exception::illegal_monitor_state(
      "fenced_lock",
      (boost::format("Current thread is not owner of the Lock[%1%]") %
       get_name())
        .str()));
}

template<typename T, typename ToResult>
boost::future<T>
fenced_lock::ask_ownership(int64_t session_id,
                           int64_t thread_id,
                           ToResult to_result)
{
    auto request = client::protocol::codec::fencedlock_getlockownership_encode(
      group_id_, object_name_);
    return invoke_and_handle<T>(
      [=](client::protocol::ClientMessage& response) {
          lock_ownership_state state;
          state.fence = response.get_first_fixed_sized_field<int64_t>();
          state.lock_count = response.get<int32_t>();
          state.session_id = response.get<int64_t>();
          state.thread_id = response.get<int64_t>();
          auto is_owner = state.is_locked_by(session_id, thread_id);
          if (is_owner) {
              locked_session_ids_.put(thread_id,
                                      std::make_shared<int64_t>(session_id));
          } else {
              verify_no_locked_session_id_present(thread_id);
          }
          return to_result(state, is_owner);
      },
      [](const boost::exception_ptr& exception) -> T {
          boost::rethrow_exception(exception);
      },
      request);
}

void
fenced_lock::invalidate_session(int64_t session_id)
{
    session_manager_.invalidate_session(group_id_, session_id);
}

boost::future<bool>
fenced_lock::try_lock()
{
    return try_lock(std::chrono::milliseconds(0));
}

boost::future<bool>
fenced_lock::try_lock(std::chrono::milliseconds timeout)
{
    return try_lock_and<bool>(
      timeout, [](int64_t fence) { return fence != INVALID_FENCE; });
}

boost::future<int64_t>
fenced_lock::try_lock_and_get_fence()
{
    return try_lock_and_get_fence(std::chrono::milliseconds(0));
}

boost::future<int64_t>
fenced_lock::try_lock_and_get_fence(std::chrono::milliseconds timeout)
{
    return try_lock_and<int64_t>(timeout, [](int64_t fence) { return fence; });
}

template<typename T>
boost::future<T>
fenced_lock::try_lock_and(std::chrono::milliseconds timeout,
                          T (*to_result)(int64_t))
{
    // the server takes a negative timeout as no limit
    timeout = (std::max)(timeout, std::chrono::milliseconds::zero());

    auto thread_id = util::get_current_thread_id();
    auto session_id = session_manager_.acquire_session(group_id_);
    verify_locked_session_id_if_present(thread_id, session_id, true);
    auto request = client::protocol::codec::fencedlock_trylock_encode(
      group_id_,
      object_name_,
      session_id,
      thread_id,
      get_context().random_uuid(),
      timeout.count());
    return invoke_and_handle<T>(
      [=](client::protocol::ClientMessage& response) {
          auto fence = response.get_first_fixed_sized_field<int64_t>();
          if (fence != INVALID_FENCE) {
              locked_session_ids_.put(thread_id,
                                      std::make_shared<int64_t>(session_id));
          } else {
              release_session(session_id);
          }
          return to_result(fence);
      },
      [=](const boost::exception_ptr& exception) {
          try {
              boost::rethrow_exception(exception);
          } catch (client::exception::session_expired&) {
              invalidate_session(session_id);
              verify_no_locked_session_id_present(thread_id);
          } catch (client::exception::wait_key_cancelled&) {
              release_session(session_id);
          } catch (...) {
              release_session(session_id);
              throw;
          }
          return to_result(INVALID_FENCE);
      },
      request);
}

boost::future<void>
fenced_lock::unlock()
{
    auto thread_id = util::get_current_thread_id();
    int64_t session_id = session_manager_.get_session(group_id_);

    // the order of the following checks is important.
    verify_locked_session_id_if_present(thread_id, session_id, false);
    if (session_id == internal::session::proxy_session_manager::NO_SESSION_ID) {
        locked_session_ids_.remove(thread_id);
        throw_illegal_monitor_state();
    }

    auto request = client::protocol::codec::fencedlock_unlock_encode(
      group_id_,
      object_name_,
      session_id,
      thread_id,
      get_context().random_uuid());
    return invoke_and_handle<void>(
      [=](client::protocol::ClientMessage& response) {
          auto still_locked_by_current_thread =
            response.get_first_fixed_sized_field<bool>();
          if (still_locked_by_current_thread) {
              locked_session_ids_.put(thread_id,
                                      std::make_shared<int64_t>(session_id));
          } else {
              locked_session_ids_.remove(thread_id);
          }
          release_session(session_id);
      },
      [=](const boost::exception_ptr& exception) {
          try {
              boost::rethrow_exception(exception);
          } catch (client::exception::session_expired&) {
              invalidate_session(session_id);
              locked_session_ids_.remove(thread_id);
              throw_lock_ownership_lost(session_id);
          } catch (client::exception::illegal_monitor_state&) {
              locked_session_ids_.remove(thread_id);
              throw;
          }
      },
      request);
}

boost::future<int64_t>
fenced_lock::get_fence()
{
    auto thread_id = util::get_current_thread_id();
    int64_t session_id = session_manager_.get_session(group_id_);

    // the order of the following checks is important.
    verify_locked_session_id_if_present(thread_id, session_id, false);
    if (session_id == internal::session::proxy_session_manager::NO_SESSION_ID) {
        locked_session_ids_.remove(thread_id);
        throw_illegal_monitor_state();
    }

    return ask_ownership<int64_t>(
      session_id,
      thread_id,
      [this](const lock_ownership_state& state, bool is_owner) {
          if (!is_owner) {
              throw_illegal_monitor_state();
          }
          return state.fence;
      });
}

boost::future<bool>
fenced_lock::is_locked()
{
    auto thread_id = util::get_current_thread_id();
    int64_t session_id = session_manager_.get_session(group_id_);

    verify_locked_session_id_if_present(thread_id, session_id, false);

    return ask_ownership<bool>(
      session_id, thread_id, [](const lock_ownership_state& state, bool) {
          return state.is_locked();
      });
}

boost::future<bool>
fenced_lock::is_locked_by_current_thread()
{
    auto thread_id = util::get_current_thread_id();
    int64_t session_id = session_manager_.get_session(group_id_);

    verify_locked_session_id_if_present(thread_id, session_id, false);

    return ask_ownership<bool>(
      session_id, thread_id, [](const lock_ownership_state&, bool is_owner) {
          return is_owner;
      });
}

boost::future<int32_t>
fenced_lock::get_lock_count()
{
    auto thread_id = util::get_current_thread_id();
    int64_t session_id = session_manager_.get_session(group_id_);

    verify_locked_session_id_if_present(thread_id, session_id, false);

    return ask_ownership<int32_t>(
      session_id, thread_id, [](const lock_ownership_state& state, bool) {
          return state.lock_count;
      });
}

const raft_group_id&
fenced_lock::get_group_id()
{
    return group_id_;
}

bool
operator==(const fenced_lock& lhs, const fenced_lock& rhs)
{
    return lhs.get_service_name() == rhs.get_service_name() &&
           lhs.get_name() == rhs.get_name();
}

void
fenced_lock::post_destroy()
{
    ClientProxy::post_destroy();
    locked_session_ids_.clear();
}

session_aware_proxy::session_aware_proxy(
  const std::string& service_name,
  const std::string& proxy_name,
  client::spi::ClientContext* context,
  const raft_group_id& group_id,
  const std::string& object_name,
  internal::session::proxy_session_manager& session_manager)
  : cp_proxy(service_name, proxy_name, context, group_id, object_name)
  , session_manager_(session_manager)
{
}

void
session_aware_proxy::release_session(int64_t session_id)
{
    session_manager_.release_session(group_id_, session_id);
}

bool
fenced_lock::lock_ownership_state::is_locked_by(int64_t session,
                                                int64_t thread) const
{
    return is_locked() && session_id == session && thread_id == thread;
}

bool
fenced_lock::lock_ownership_state::is_locked() const
{
    return fence != INVALID_FENCE;
}

counting_semaphore::counting_semaphore(
  const std::string& proxy_name,
  client::spi::ClientContext* context,
  const raft_group_id& group_id,
  const std::string& object_name,
  internal::session::proxy_session_manager& session_manager)
  : session_aware_proxy(SERVICE_NAME,
                        proxy_name,
                        context,
                        group_id,
                        object_name,
                        session_manager)
{
}

boost::future<bool>
counting_semaphore::init(int32_t permits)
{
    util::Preconditions::check_not_negative(permits,
                                            "Permits must be non-negative!");

    auto request = client::protocol::codec::semaphore_init_encode(
      group_id_, object_name_, permits);
    return invoke_and_get_future<bool>(request);
}

boost::future<bool>
counting_semaphore::try_acquire(int32_t permits)
{
    return try_acquire_for(std::chrono::milliseconds::zero(), permits);
}

boost::future<bool>
counting_semaphore::try_acquire_for(std::chrono::milliseconds rel_time,
                                    int32_t permits)
{
    if (rel_time < std::chrono::milliseconds::zero()) {
        rel_time = std::chrono::milliseconds ::zero();
    }
    return try_acquire_for_millis(permits, rel_time);
}

client::protocol::ClientMessage
counting_semaphore::release_request(int32_t permits,
                                    int64_t thread_id,
                                    int64_t session_id)
{
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();
    return codec::semaphore_release_encode(
      group_id_, object_name_, session_id, thread_id, invocation_uid, permits);
}

boost::future<int32_t>
counting_semaphore::available_permits()
{
    auto request =
      codec::semaphore_availablepermits_encode(group_id_, object_name_);
    return invoke_and_get_future<int32_t>(request);
}

boost::future<void>
counting_semaphore::reduce_permits(int32_t reduction)
{
    util::Preconditions::check_not_negative(reduction,
                                            "Reduction must be non-negative!");
    if (reduction == 0) {
        return boost::make_ready_future();
    }
    return do_change_permits(-reduction);
}

boost::future<void>
counting_semaphore::increase_permits(int32_t increase)
{
    util::Preconditions::check_not_negative(increase,
                                            "Increase must be non-negative!");
    if (increase == 0) {
        return boost::make_ready_future();
    }
    return do_change_permits(increase);
}

sessionless_semaphore::sessionless_semaphore(
  const std::string& proxy_name,
  client::spi::ClientContext* context,
  const raft_group_id& group_id,
  const std::string& object_name,
  internal::session::proxy_session_manager& session_manager)
  : counting_semaphore(proxy_name,
                       context,
                       group_id,
                       object_name,
                       session_manager)
{
}

boost::future<void>
sessionless_semaphore::acquire(int32_t permits)
{
    util::Preconditions::check_positive(permits,
                                        "permits must be positive number.");

    return do_try_acquire<void>(
      permits, std::chrono::milliseconds(-1), [](bool) {});
}

template<typename T>
boost::future<T>
sessionless_semaphore::do_try_acquire(int32_t permits,
                                      std::chrono::milliseconds timeout_ms,
                                      T (*to_result)(bool))
{
    auto cluster_wide_threadId = get_thread_id();
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();
    auto request = client::protocol::codec::semaphore_acquire_encode(
      group_id_,
      object_name_,
      internal::session::proxy_session_manager::NO_SESSION_ID,
      cluster_wide_threadId,
      invocation_uid,
      permits,
      timeout_ms.count());
    return invoke_and_handle<T>(
      [=](client::protocol::ClientMessage& response) {
          return to_result(response.get_first_fixed_sized_field<bool>());
      },
      [=,
       self = shared_from_this()](const boost::exception_ptr& exception) -> T {
          try {
              boost::rethrow_exception(exception);
          } catch (client::exception::wait_key_cancelled&) {
              throw client::exception::illegal_state(
                "sessionless_semaphore::acquire",
                (boost::format(
                   "Semaphore[%1%] ] not acquired because the acquire call "
                   "on the CP group is cancelled, possibly because of "
                   "another indeterminate call from the same thread.") %
                 object_name_)
                  .str());
          }
      },
      request);
}

boost::future<bool>
sessionless_semaphore::try_acquire_for_millis(int32_t permits,
                                              std::chrono::milliseconds timeout)
{
    util::Preconditions::check_positive(permits, "Permits must be positive!");

    return do_try_acquire<bool>(permits,
                                timeout > std::chrono::milliseconds::zero()
                                  ? timeout
                                  : std::chrono::milliseconds::zero(),
                                [](bool acquired) { return acquired; });
}

boost::future<void>
sessionless_semaphore::release(int32_t permits)
{
    util::Preconditions::check_positive(permits, "Permits must be positive!");
    auto thread_id = get_thread_id();
    auto request =
      release_request(permits,
                      thread_id,
                      internal::session::proxy_session_manager::NO_SESSION_ID);
    return invoke_and_get_future<void>(request);
}

int64_t
sessionless_semaphore::get_thread_id()
{
    return session_manager_.get_or_create_unique_thread_id(group_id_);
}

boost::future<int32_t>
sessionless_semaphore::drain_permits()
{
    auto cluster_wide_threadId = get_thread_id();
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();
    auto request = client::protocol::codec::semaphore_drain_encode(
      group_id_,
      object_name_,
      internal::session::proxy_session_manager::NO_SESSION_ID,
      cluster_wide_threadId,
      invocation_uid);
    return invoke_and_get_future<int32_t>(request);
}

boost::future<void>
sessionless_semaphore::do_change_permits(int32_t delta)
{
    auto cluster_wide_threadId = get_thread_id();
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();
    auto request = client::protocol::codec::semaphore_change_encode(
      group_id_,
      object_name_,
      internal::session::proxy_session_manager::NO_SESSION_ID,
      cluster_wide_threadId,
      invocation_uid,
      delta);
    return invoke_and_get_future<void>(request);
}

session_semaphore::session_semaphore(
  const std::string& proxy_name,
  client::spi::ClientContext* context,
  const raft_group_id& group_id,
  const std::string& object_name,
  internal::session::proxy_session_manager& session_manager)
  : counting_semaphore(proxy_name,
                       context,
                       group_id,
                       object_name,
                       session_manager)
{
}

boost::future<void>
session_semaphore::acquire(int32_t permits)
{
    return acquire_and<void>(
      permits, std::chrono::milliseconds(-1), [](bool) {});
}

boost::future<bool>
session_semaphore::try_acquire_for_millis(int32_t permits,
                                          std::chrono::milliseconds timeout)
{
    return acquire_and<bool>(
      permits, timeout, [](bool acquired) { return acquired; });
}

template<typename T>
boost::future<T>
session_semaphore::acquire_and(int32_t permits,
                               std::chrono::milliseconds timeout,
                               T (*to_result)(bool))
{
    util::Preconditions::check_not_negative(
      permits, "permits must not be negative number.");

    auto thread_id = get_thread_id();
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();

    auto new_request = [=](int64_t session_id,
                           std::chrono::milliseconds time_left) {
        return client::protocol::codec::semaphore_acquire_encode(
          group_id_,
          object_name_,
          session_id,
          thread_id,
          invocation_uid,
          permits,
          time_left.count());
    };
    auto finish = [=](bool acquired, int64_t session_id) {
        if (!acquired) {
            session_manager_.release_session(group_id_, session_id, permits);
        }
        return to_result(acquired);
    };

    auto start = std::chrono::steady_clock::now();
    auto session_id = session_manager_.acquire_session(group_id_, permits);
    auto request = new_request(session_id, timeout);
    return invoke_and_handle<T>(
      [=](client::protocol::ClientMessage& response) {
          return finish(response.get_first_fixed_sized_field<bool>(),
                        session_id);
      },
      // Holds the semaphore for both handlers: they live equally long
      [=, self = shared_from_this()](const boost::exception_ptr& exception) {
          using namespace std::chrono;
          auto expired = session_id;
          auto time_left = timeout;
          auto last = exception;
          for (;;) {
              if (!was_session_closed(last, expired, permits, timeout)) {
                  return to_result(false);
              }
              if (timeout >= milliseconds::zero()) {
                  time_left = timeout - duration_cast<milliseconds>(
                                          steady_clock::now() - start);
                  if (time_left <= milliseconds::zero()) {
                      return to_result(false);
                  }
              }
              expired = session_manager_.acquire_session(group_id_, permits);
              auto repeated = new_request(expired, time_left);
              auto future = invoke_and_get_future<bool>(repeated);
              future.wait();
              if (!future.has_exception()) {
                  return finish(future.get(), expired);
              }
              last = future.get_exception_ptr();
          }
      },
      request);
}

bool
session_semaphore::was_session_closed(const boost::exception_ptr& exception,
                                      int64_t session_id,
                                      int32_t permits,
                                      std::chrono::milliseconds timeout)
{
    try {
        boost::rethrow_exception(exception);
    } catch (client::exception::session_expired&) {
        session_manager_.invalidate_session(group_id_, session_id);
        return true;
    } catch (client::exception::wait_key_cancelled&) {
        session_manager_.release_session(group_id_, session_id, permits);
        if (timeout < std::chrono::milliseconds::zero()) {
            BOOST_THROW_EXCEPTION(client::exception::illegal_state(
              "session_semaphore::try_acquire_for_millis",
              (boost::format("Semaphore[%1%] not acquired because the acquire "
                             "call on the CP group is cancelled, possibly "
                             "because of another indeterminate call from the "
                             "same thread.") %
               object_name_)
                .str()));
        }
        return false;
    }
}

boost::future<void>
session_semaphore::release(int32_t permits)
{
    util::Preconditions::check_positive(permits, "Permits must be positive!");
    auto session_id = session_manager_.get_session(group_id_);
    if (session_id == internal::session::proxy_session_manager::NO_SESSION_ID) {
        throw_illegal_state_exception(nullptr);
    }

    auto thread_id = get_thread_id();
    auto request = release_request(permits, thread_id, session_id);
    return invoke_and_handle<void>(
      [=](client::protocol::ClientMessage&) {
          session_manager_.release_session(group_id_, session_id, permits);
      },
      [=, self = shared_from_this()](const boost::exception_ptr& exception) {
          try {
              boost::rethrow_exception(exception);
          } catch (client::exception::session_expired&) {
              session_manager_.invalidate_session(group_id_, session_id);
              session_manager_.release_session(group_id_, session_id, permits);
              throw_illegal_state_exception(std::current_exception());
          }
      },
      request);
}

void
session_semaphore::throw_illegal_state_exception(std::exception_ptr e)
{
    auto ise = boost::enable_current_exception(client::exception::illegal_state(
      "session_semaphore::illegal_state", "No valid session!"));
    if (!e) {
        throw ise;
    }
    try {
        std::rethrow_exception(e);
    } catch (...) {
        std::throw_with_nested(ise);
    }
}

int64_t
session_semaphore::get_thread_id()
{
    return util::get_current_thread_id();
}

boost::future<int32_t>
session_semaphore::drain_permits()
{
    auto thread_id = get_thread_id();
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();

    auto new_request = [=](int64_t session_id) {
        return client::protocol::codec::semaphore_drain_encode(
          group_id_, object_name_, session_id, thread_id, invocation_uid);
    };
    auto finish = [=](int32_t count, int64_t session_id) {
        // a semaphore can have a negative number of permits, the session holds
        // none of them then
        session_manager_.release_session(group_id_,
                                         session_id,
                                         DRAIN_SESSION_ACQ_COUNT -
                                           (std::max)(count, 0));
        return count;
    };

    auto session_id =
      session_manager_.acquire_session(group_id_, DRAIN_SESSION_ACQ_COUNT);
    auto request = new_request(session_id);
    return invoke_and_handle<int32_t>(
      [=](client::protocol::ClientMessage& response) {
          return finish(response.get_first_fixed_sized_field<int32_t>(),
                        session_id);
      },
      [=, self = shared_from_this()](const boost::exception_ptr& exception) {
          auto expired = session_id;
          auto last = exception;
          for (;;) {
              try {
                  boost::rethrow_exception(last);
              } catch (client::exception::session_expired&) {
                  session_manager_.invalidate_session(group_id_, expired);
              }
              expired = session_manager_.acquire_session(
                group_id_, DRAIN_SESSION_ACQ_COUNT);
              auto repeated = new_request(expired);
              auto future = invoke_and_get_future<int32_t>(repeated);
              future.wait();
              if (!future.has_exception()) {
                  return finish(future.get(), expired);
              }
              last = future.get_exception_ptr();
          }
      },
      request);
}

boost::future<void>
session_semaphore::do_change_permits(int32_t delta)
{
    auto session_id = session_manager_.acquire_session(group_id_);
    auto thread_id = get_thread_id();
    auto invocation_uid =
      get_context().get_hazelcast_client_implementation()->random_uuid();

    auto request = client::protocol::codec::semaphore_change_encode(
      group_id_, object_name_, session_id, thread_id, invocation_uid, delta);
    return invoke_and_handle<void>(
      [=](client::protocol::ClientMessage&) {
          session_manager_.release_session(group_id_, session_id);
      },
      [=, self = shared_from_this()](const boost::exception_ptr& exception) {
          try {
              boost::rethrow_exception(exception);
          } catch (client::exception::session_expired&) {
              session_manager_.invalidate_session(group_id_, session_id);
              throw_illegal_state_exception(std::current_exception());
          }
      },
      request);
}
} // namespace cp
} // namespace hazelcast

namespace std {
std::size_t
hash<hazelcast::cp::raft_group_id>::operator()(
  const hazelcast::cp::raft_group_id& group_id) const noexcept
{
    std::size_t seed = 0;
    boost::hash_combine(seed, group_id.name);
    boost::hash_combine(seed, group_id.seed);
    boost::hash_combine(seed, group_id.group_id);
    return seed;
}
} // namespace std

namespace boost {
std::size_t
hash<hazelcast::cp::raft_group_id>::operator()(
  const hazelcast::cp::raft_group_id& group_id) const noexcept
{
    return std::hash<hazelcast::cp::raft_group_id>()(group_id);
}
} // namespace boost
