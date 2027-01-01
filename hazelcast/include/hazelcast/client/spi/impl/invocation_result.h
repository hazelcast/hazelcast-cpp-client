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

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

#include <boost/thread/executors/executor.hpp>
#include <boost/thread/future.hpp>

#include "hazelcast/client/exception/protocol_exceptions.h"
#include "hazelcast/client/protocol/ClientMessage.h"
#include "hazelcast/util/export.h"
#include "hazelcast/util/hz_thread_pool.h"
#include "hazelcast/util/lifetime_guard.h"
#include "hazelcast/util/thread_blocks.h"

namespace hazelcast {
namespace client {
namespace spi {
namespace impl {

// A test can switch it off, to run what the other platforms run
#if defined(__linux__) && !defined(HZ_RESULT_WITHOUT_FUTEX)
#define HZ_RESULT_USES_FUTEX
#endif

#ifdef __linux__
/// Sleeps as long as the word holds the value (futex wait).
HAZELCAST_API void
sleep_while_equal(std::atomic<std::int32_t>& word, std::int32_t value);

/// Wakes all threads which sleep on the word (futex wake).
HAZELCAST_API void
wake_sleepers(std::atomic<std::int32_t>& word);
#endif

/**
 * Tells a thread which waits for each of its calls from one which has several
 * of them in flight. The first one writes its request itself, which saves the
 * wake-up of the IO thread. The other one would spend its time in a system call
 * per request, while the IO thread writes all requests that are queued with
 * one.
 */
class HAZELCAST_API call_pattern
{
public:
    /**
     * Called for each request.
     * @param now the time in ns
     * @return true if this thread has made another call whose outcome it did
     * not read yet
     */
    static bool is_one_of_many(int64_t now);

    /// Called when this thread reads an outcome
    static void awaited();
};

/**
 * The executor of the futures which the client gives to the application. Boost
 * uses it for a continuation without a launch policy, which would get a new
 * thread otherwise.
 *
 * There is one for the process, which knows no client: a future of the client
 * decides itself where its continuations run, see invocation_state. So nothing
 * has to be freed with a client.
 */
class HAZELCAST_API default_executor final : public boost::executors::executor
{
public:
    /// As long as it lives, this thread runs what it launches with the executor
    class HAZELCAST_API launch_here
    {
    public:
        launch_here();
        ~launch_here();

        launch_here(const launch_here&) = delete;
        launch_here& operator=(const launch_here&) = delete;
    };

    /// The pointer counts no references
    static const boost::shared_ptr<boost::executors::executor>& instance();

    /// Whether the executor that Boost made for a continuation refers to this
    static bool is_behind(boost::executors::executor& of_continuation);

    /// Runs the work on a thread of the pool. If the pool is null or closed, it
    /// gets a new thread.
    static void run(util::hz_thread_pool* pool, work&& closure);

    /// On this thread in the scope of a launch_here, else on a new one
    void submit(work&& closure) override;
    void close() override {}
    bool closed() override;
    bool try_executing_one() override { return false; }

private:
    default_executor() = default;
};

/// What a result keeps alive as long as its outcome may be read
class HAZELCAST_API result_owner
{
public:
    virtual ~result_owner() = default;

    /// @return the user executor of the client, which the owner keeps alive
    virtual util::hz_thread_pool& user_executor() const = 0;

    /// @return closed before the client destroys what a handler may use, or
    /// null if there is nothing
    virtual util::lifetime_guard* client_guard() const { return nullptr; }
};

/**
 * The receiver of the outcome of one invocation.
 *
 * The thread which reads the response from the socket delivers the outcome.
 * That thread must not run code which may block, such as a continuation of the
 * user. If there is such code to run and no thread waits that will do it, both
 * methods return false, and the caller repeats the call on a user executor
 * thread with may_block set. A thread that reads the outcome meanwhile may run
 * the code first; then the repeated call does nothing.
 */
class invocation_result
{
public:
    virtual ~invocation_result() = default;

    /**
     * Keeps the owner alive until the outcome is no longer needed. The thread
     * which drops the outcome last frees the owner, and that is usually the
     * thread which allocated it.
     */
    virtual void set_owner(std::shared_ptr<result_owner> owner) = 0;

    /**
     * Whether the outcome is to be delivered even if the future is gone. Then
     * the invocation keeps the result alive until the outcome is there, and
     * calls set_owner only then.
     */
    virtual bool is_needed_without_future() const { return false; }

    /**
     * Whether set_value has much to do, not only to store the response. The
     * thread that reads the responses of a busy client leaves it to a response
     * thread then, since other responses would have to wait.
     */
    virtual bool is_costly_to_set() const { return false; }

    virtual bool set_value(
      const std::shared_ptr<protocol::ClientMessage>& response,
      bool may_block) = 0;

    virtual bool set_exception(const boost::exception_ptr& exception,
                               bool may_block) = 0;

    /**
     * Called when no outcome will be delivered: a thread which waits for the
     * outcome gets a broken promise.
     */
    virtual void abandon() = 0;
};

/**
 * The shared state of a future that the thread which received a response
 * completes: how a thread waits for the outcome, how it is woken up, and who
 * runs what the outcome needs.
 *
 * An outcome can need a thread that may block: for a handler, for a decoder
 * which changes something of the caller, or for a continuation. There is one
 * rule for all of them. What is to be run stays in this state, and the first
 * thread that may block takes it, under the mutex. That is a thread of the user
 * executor, or one that waits for exactly this outcome, with get() or wait() or
 * with the get() of a continuation, whether it came before the outcome or
 * after. So a thread that waits needs no other one, also if all threads of the
 * user executor wait. The future gets ready after a handler or a decoder which
 * had to run, and before the continuations.
 */
template<typename T>
class invocation_state : public boost::detail::shared_state<T>
{
public:
    invocation_state()
    {
        this->policy_ = boost::launch::executor;
        this->ex_ = default_executor::instance();
    }

    T get(boost::unique_lock<boost::mutex>& lock) override
    {
        await_and_decode(lock);
        // An application may keep a future that it has read. The owner goes
        // after the unlock: its destructor may want the mutex.
        const auto owner = take_owner();
        boost::unique_lock<boost::mutex> until_read(std::move(lock));
        return boost::detail::shared_state<T>::get(until_read);
    }

    typename boost::detail::shared_state<T>::shared_future_get_result_type
    get_sh(boost::unique_lock<boost::mutex>& lock) override
    {
        await_and_decode(lock);
        return boost::detail::shared_state<T>::get_sh(lock);
    }

    void wait(boost::unique_lock<boost::mutex>& lock, bool rethrow) override
    {
        wait_for_outcome(lock);
        boost::detail::shared_state<T>::wait(lock, rethrow);
    }

    /**
     * Without a launch policy, and with launch::sync until the outcome is
     * there, a continuation stays in this state until a thread takes it.
     */
    void set_continuation_ptr(
      boost::detail::shared_state_base::continuation_ptr_type continuation,
      boost::unique_lock<boost::mutex>& lock) override
    {
        const bool is_launched_here =
          continuation->policy_ == boost::launch::none;
        const bool is_default =
          continuation->policy_ == boost::launch::executor &&
          default_executor::is_behind(*continuation->ex_);
        if (is_default) {
            // Boost would let a continuation of this one refer to the executor
            // object of this one, and the next to that of the next, and use
            // them when they are freed
            continuation->policy_ = boost::launch::none;
        }
        if (this->done && !is_default) {
            if (is_launched_here) {
                // With launch::sync or of an unwrap(). The state of an unwrap()
                // is never ready if the value throws when it is read. The
                // others decode the value where they run: that may wait for
                // another request, which then() must not.
                decode_outcome();
            }
            lock.unlock();
            continuation->launch_continuation();
            lock.lock();
            return;
        }
        {
            // The state of an unwrap() is attached to its second future when
            // another thread may already wait for it. Boost locks the mutex of
            // a continuation before the one of its parent, so this must not
            // block. Without the callback the user executor runs it.
            boost::unique_lock<boost::mutex> own(continuation->mutex,
                                                 boost::try_to_lock);
            if (own.owns_lock()) {
                // Boost calls the wait callback of a state before a thread
                // waits for it
                continuation->callback =
                  reader_of_continuation{ this->weak_from_this(),
                                          continuation.get() };
            }
        }
        // It keeps this state until it has run
        this->continuations.push_back(std::move(continuation));
        if (this->done) {
            const auto pool = user_executor();
            lock.unlock();
            ask_for_thread(pool.get());
            lock.lock();
        }
    }

protected:
    /**
     * set_value_deferred, but it constructs the value in the state. With Boost
     * 1.91 and later the assignment of an empty optional leaves the state
     * without a value.
     */
    template<typename Value>
    void emplace_deferred(Value&& value)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->has_value(lock)) {
            boost::throw_exception(boost::promise_already_satisfied());
        }
        this->result.emplace(std::forward<Value>(value));
        this->is_constructed = true;
    }

    /**
     * What the outcome needs before the future gets ready, on a thread that may
     * block. Called once at most and without the mutex. Must not throw.
     */
    virtual void run_outcome() {}

    /**
     * Called with the mutex held and the outcome there, before a continuation
     * runs: decodes the value, so that the continuation sees a failure of that
     * as the exception of its future. Must not throw.
     */
    virtual void decode_outcome() {}

    /**
     * To be called only when the outcome is there and with the mutex held: the
     * owner of a result can come with the outcome, on another thread, and goes
     * when the value is read.
     * @return the user executor of the client, or null if it is not known
     */
    virtual std::shared_ptr<util::hz_thread_pool> user_executor() const
    {
        return nullptr;
    }

    /// Called with the mutex held when get() reads the outcome: nothing needs
    /// the owner after that. A then() on a future that was read gets a new
    /// thread.
    virtual std::shared_ptr<result_owner> take_owner() { return nullptr; }

    /**
     * As user_executor.
     * @return closed before the client destroys what run_outcome uses, or null
     * if there is nothing. The threads of the user executor end before that, a
     * thread of the application need not.
     */
    virtual util::lifetime_guard* client_guard() const { return nullptr; }

    /// Whether deliver was not called yet. Called with the mutex held.
    bool is_undelivered() const { return work_ == work::none && !this->done; }

    /**
     * Makes the outcome available, or leaves it to a thread that may block.
     * @param lock holds the mutex; released when the function returns
     * @param needs_run whether run_outcome has to run even if there is no
     * continuation; looked at in the first call only
     * @return @see invocation_result
     */
    bool deliver(boost::unique_lock<boost::mutex>& lock,
                 bool may_block,
                 bool needs_run = false)
    {
        if (is_undelivered()) {
            needs_run_ = needs_run;
        } else if (this->done || work_ != work::offered) {
            // Another thread was first
            return true;
        }
        if (!needs_run_ && !has_code_to_run()) {
            publish(lock, false);
            return true;
        }
        if (!may_block) {
            return offer(lock);
        }
        run_and_publish(lock, true);
        return true;
    }

    /// No outcome will come: the future gets a broken promise, unless a thread
    /// already has the outcome
    void break_promise()
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->done || work_ == work::promised || work_ == work::taken) {
            return;
        }
        work_ = work::taken;
        this->exception = boost::copy_exception(boost::broken_promise());
        publish(lock, false);
    }

private:
    /// The code that the outcome needs a thread for
    enum class work : char
    {
        /// None that is known
        none,
        /// Any thread may take it. The user executor is asked for one.
        offered,
        /// A thread that sleeps in wait_for_outcome will take it. The user
        /// executor is not asked, and the guard of the client is entered.
        promised,
        /// A thread runs it
        taken
    };

    /// The wait callback of a continuation
    struct reader_of_continuation
    {
        void operator()() const
        {
            // Boost marks the state as read before the get of a boost::future
            // waits. A wait which may end before the continuation has run,
            // such as wait_for, does not do that.
            if (continuation->is_valid_) {
                return;
            }
            if (auto parent = state.lock()) {
                static_cast<invocation_state*>(parent.get())
                  ->run_for_reader(continuation);
            }
        }

        boost::weak_ptr<boost::detail::shared_state_base> state;
        /// It owns this callback
        boost::detail::shared_state_base* continuation;
    };

    void await_and_decode(boost::unique_lock<boost::mutex>& lock)
    {
        if (!was_awaited_) {
            call_pattern::awaited();
        }
        wait_for_outcome(lock);
        decode_outcome();
    }

    /**
     * Sleeps until the outcome is available, or until it needs a thread: then
     * this one is it.
     *
     * On Linux it sleeps on a futex word rather than on the condition variable
     * of the state. A thread which returns from a wait on a condition variable
     * holds a mutex that the kernel marked as contended, so its next unlock is
     * a system call that wakes nobody. Here the reader makes one system call,
     * and none if the outcome is already there.
     */
    void wait_for_outcome(boost::unique_lock<boost::mutex>& lock)
    {
        while (!this->done) {
            if (take_outcome()) {
                run_and_publish(lock, false);
                lock.lock();
            } else if (boost::this_thread::interruption_enabled()) {
                // Can throw, so nothing may be promised to this thread
                this->waiters.wait(lock);
            } else {
                ++sleepers_;
                sleep(lock);
                --sleepers_;
            }
        }
    }

    void sleep(boost::unique_lock<boost::mutex>& lock)
    {
#ifdef HZ_RESULT_USES_FUTEX
        wait_word_.store(1, std::memory_order_relaxed);
        lock.unlock();
        while (wait_word_.load(std::memory_order_acquire) == 1) {
            sleep_while_equal(wait_word_, 1);
        }
        lock.lock();
#else
        this->waiters.wait(lock);
#endif
    }

    /**
     * Called with the mutex held, right before the sleepers have something to
     * look at.
     * @return whether a thread sleeps on the word, for wake
     */
    bool change_word()
    {
        return wait_word_.exchange(2, std::memory_order_release) == 1;
    }

    /// Notifies without the lock. Otherwise the thread which wakes up blocks
    /// again right away, on the lock.
    void wake(bool word_sleeps)
    {
        this->waiters.notify_all();
#ifdef HZ_RESULT_USES_FUTEX
        if (word_sleeps) {
            wake_sleepers(wait_word_);
        }
#else
        (void)word_sleeps;
#endif
    }

    /**
     * Called with the mutex held.
     * @return whether code of the application would run on the thread that
     * publishes the outcome. With launch::async it runs on a new thread, which
     * must not wait for one of the user executor, and with launch::deferred on
     * the one that reads the continuation. An executor of the application can
     * block or run the code in its submit().
     */
    bool has_code_to_run() const
    {
        return !std::all_of(
          this->continuations.begin(),
          this->continuations.end(),
          [](const boost::detail::shared_state_base::continuation_ptr_type&
               each) {
              return each->policy_ == boost::launch::async ||
                     each->policy_ == boost::launch::deferred;
          });
    }

    /// @param lock holds the mutex; released when the function returns
    /// @return whether a thread that sleeps will do the work
    bool offer(boost::unique_lock<boost::mutex>& lock)
    {
        // The client can be destroyed before the sleeper has woken up, but not
        // before this function returns. So the guard is entered for it here.
        auto* guard = client_guard();
        const bool promised =
          sleepers_ > 0 && (guard == nullptr || guard->enter());
        work_ = promised ? work::promised : work::offered;
        const bool word_sleeps = change_word();
        lock.unlock();
        wake(word_sleeps);
        return promised;
    }

    /// Called with the mutex held, by a thread which may block
    /// @return whether this thread has to call run_and_publish
    bool take_outcome()
    {
        if (work_ == work::offered) {
            auto* guard = client_guard();
            // If it is closed, the user executor has the work already
            if (guard != nullptr && !guard->enter()) {
                return false;
            }
        } else if (work_ != work::promised) {
            return false;
        }
        return true;
    }

    /**
     * @param lock holds the mutex; released when the function returns
     * @param is_pool whether this is a thread of the user executor, which can
     * run a continuation. Otherwise this thread waits for the outcome, not for
     * the continuations, and take_outcome entered the guard.
     */
    void run_and_publish(boost::unique_lock<boost::mutex>& lock, bool is_pool)
    {
        work_ = work::taken;
        lock.unlock();
        run_outcome();
        if (!is_pool) {
            if (auto* guard = client_guard()) {
                guard->leave();
            }
        }
        lock.lock();
        publish(lock, is_pool);
    }

    /**
     * Makes the outcome available and launches the continuations.
     * @param lock holds the mutex; released when the function returns
     * @param may_run whether this thread runs a continuation if there is only
     * one
     */
    void publish(boost::unique_lock<boost::mutex>& lock, bool may_run)
    {
        this->is_constructed = true;
        const bool word_sleeps = change_word();
        this->done = true;
        if (this->continuations.empty() && this->external_waiters.empty()) {
            lock.unlock();
            wake(word_sleeps);
            return;
        }
        for (auto* each : this->external_waiters) {
            each->notify_all();
        }
        // The rest stay in this state until a thread takes them
        const auto with_policy = std::stable_partition(
          this->continuations.begin(),
          this->continuations.end(),
          [](const boost::detail::shared_state_base::continuation_ptr_type&
               each) { return each->policy_ == boost::launch::none; });
        const std::vector<
          boost::detail::shared_state_base::continuation_ptr_type>
          launched(with_policy, this->continuations.end());
        this->continuations.erase(with_policy, this->continuations.end());
        auto waiting = this->continuations.size();
        // A continuation may be what keeps this state
        const auto self = this->shared_from_this();
        const bool runs_here = may_run && waiting == 1 && launched.empty();
        const auto pool = waiting > 0 && !runs_here ? user_executor() : nullptr;
        lock.unlock();
        wake(word_sleeps);
        for (const auto& each : launched) {
            each->launch_continuation();
        }
        if (runs_here) {
            run_waiting_continuation();
            return;
        }
        for (; waiting > 0; --waiting) {
            ask_for_thread(pool.get());
        }
    }

    /// Asks the user executor for a thread which runs a continuation that waits
    /// in this state
    void ask_for_thread(util::hz_thread_pool* pool)
    {
        auto self = this->shared_from_this();
        default_executor::run(pool, boost::executors::work([self]() {
                                  static_cast<invocation_state*>(self.get())
                                    ->run_waiting_continuation();
                              }));
    }

    void run_waiting_continuation()
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->continuations.empty()) {
            // The one who waits for the continuation was first
            return;
        }
        auto taken = std::move(this->continuations.front());
        this->continuations.erase(this->continuations.begin());
        run(*taken, lock);
    }

    /// Runs the continuation on this thread, whose code waits for exactly that.
    /// Does nothing if another thread is about to run it.
    void run_for_reader(boost::detail::shared_state_base* continuation)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        auto place = std::find_if(
          this->continuations.begin(),
          this->continuations.end(),
          [continuation](
            const boost::detail::shared_state_base::continuation_ptr_type&
              each) { return each.get() == continuation; });
        if (place == this->continuations.end()) {
            return;
        }
        auto taken = std::move(*place);
        this->continuations.erase(place);
        if (!was_awaited_) {
            // The continuation reads the value on this thread, which is the
            // same call and not another one
            was_awaited_ = true;
            call_pattern::awaited();
        }
        try {
            wait_for_outcome(lock);
        } catch (...) {
            // The thread was interrupted
            if (!this->done) {
                this->continuations.push_back(std::move(taken));
                throw;
            }
            run(*taken, lock);
            throw;
        }
        run(*taken, lock);
    }

    /// @param lock holds the mutex; released when the function returns
    void run(boost::detail::shared_state_base& continuation,
             boost::unique_lock<boost::mutex>& lock)
    {
        decode_outcome();
        lock.unlock();
        default_executor::launch_here here;
        continuation.launch_continuation();
    }

    // The mutex guards all of these

    /// 0: no reader sleeps on this word, 1: at least one does, 2: there is
    /// something to look at. Not used without a futex.
    std::atomic<std::int32_t> wait_word_{ 0 };
    /// The threads that sleep and do nothing else when they wake up
    int sleepers_{ 0 };
    work work_{ work::none };
    bool needs_run_{ false };
    /// Whether the thread which runs the continuation counted the call as
    /// awaited
    bool was_awaited_{ false };
};

/**
 * Whether a decoder has something to do when the outcome arrives, even if the
 * caller does not read or even keep the future. Such a decoder defines:
 *
 * - using observes_arrival = void;
 * - void arrived(protocol::ClientMessage&): called with the response, before
 *   the future gets ready. What it throws is the exception of the future.
 * - boost::exception_ptr failed(const boost::exception_ptr&): called with the
 *   exception of the invocation. What it returns is the one of the future.
 * - void unread(protocol::ClientMessage&): called with the response if the
 *   last owner of the future drops it without reading the value.
 *
 * The functions may run on the thread which received the response, so they
 * must not block.
 */
template<typename Decoder, typename = void>
struct is_arrival_observer : std::false_type
{};

template<typename Decoder>
struct is_arrival_observer<Decoder, typename Decoder::observes_arrival>
  : std::true_type
{};

/**
 * Whether a decoder changes something of the caller besides the value it makes,
 * such as a container which the call fills. The change is there as soon as the
 * future is ready, also for a caller which only waits for the future, and it is
 * made even if nobody keeps the future: see run_outcome of invocation_state.
 * Such a decoder defines: using changes_caller = void;
 */
template<typename Decoder, typename = void>
struct is_caller_changer : std::false_type
{};

template<typename Decoder>
struct is_caller_changer<Decoder, typename Decoder::changes_caller>
  : std::true_type
{};

/// Makes a decoder of a function which changes something of the caller
template<typename F>
struct caller_changer
{
    using changes_caller = void;

    auto operator()(protocol::ClientMessage& response)
      -> decltype(std::declval<F&>()(response))
    {
        return f(response);
    }

    F f;
};

/**
 * Completes the future that the user holds with the response, and decodes the
 * value on the thread which reads it, like the Java client: the thread which
 * received the response neither decodes nor allocates the value. No
 * intermediate future is needed, and a thread waiting on the future is woken up
 * directly by the thread which received the response. If a continuation is
 * attached before the response arrives, the value is decoded before the
 * continuation is launched. If the response is there already, that is so for a
 * continuation with launch::sync or without a policy; the others decode the
 * value when they read it.
 *
 * The result is the shared state of the future, so a call allocates one object
 * for both. The future owns it; the invocation refers to it weakly, and the
 * result keeps the invocation alive (set_owner). Created with
 * make_decoded_result.
 */
template<typename T, typename Decoder>
class decoded_invocation_result final
  : public invocation_state<T>
  , public invocation_result
{
public:
    /**
     * @param guard closed before the client destroys what the decoder uses;
     * null if the decoder uses nothing of the client
     */
    decoded_invocation_result(Decoder decoder,
                              std::shared_ptr<util::lifetime_guard> guard)
      : decoder_(std::move(decoder))
      , guard_(std::move(guard))
    {
    }

    ~decoded_invocation_result() override
    {
        if (response_) {
            notify_unread(is_observer());
        }
    }

    void set_owner(std::shared_ptr<result_owner> owner) override
    {
        owner_ = std::move(owner);
    }

    bool is_needed_without_future() const override
    {
        // The caller may look at what the decoder changes, and not at the value
        return is_observer::value || is_caller_changer<Decoder>::value;
    }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        auto refusal = notify_arrived(*response, is_observer());
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (!this->is_undelivered()) {
            return this->deliver(lock, may_block);
        }
        if (refusal) {
            this->exception = std::move(refusal);
            return this->deliver(lock, may_block);
        }
        // Without a continuation the value is decoded when it is read
        response_ = response;
        return this->deliver(
          lock, may_block, is_caller_changer<Decoder>::value);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        auto failure = notify_failed(exception, is_observer());
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->is_undelivered()) {
            this->exception = std::move(failure);
        }
        return this->deliver(lock, may_block);
    }

    void abandon() override { this->break_promise(); }

private:
    using is_observer = is_arrival_observer<Decoder>;

    static boost::exception_ptr notify_arrived(protocol::ClientMessage&,
                                               std::false_type)
    {
        return boost::exception_ptr();
    }

    /// @return what the decoder threw, if it refused the response
    boost::exception_ptr notify_arrived(protocol::ClientMessage& response,
                                        std::true_type)
    {
        // The call which delivers the outcome may be repeated
        if (!notified_) {
            notified_ = true;
            try {
                response.wrap_for_read();
                decoder_.arrived(response);
            } catch (...) {
                return boost::current_exception();
            }
        }
        return boost::exception_ptr();
    }

    static boost::exception_ptr notify_failed(
      const boost::exception_ptr& exception,
      std::false_type)
    {
        return exception;
    }

    boost::exception_ptr notify_failed(const boost::exception_ptr& exception,
                                       std::true_type)
    {
        if (notified_) {
            return exception;
        }
        notified_ = true;
        return decoder_.failed(exception);
    }

    void notify_unread(std::false_type) {}

    void notify_unread(std::true_type)
    {
        if (guard_ && !guard_->enter()) {
            return;
        }
        try {
            response_->wrap_for_read();
            decoder_.unread(*response_);
        } catch (...) {
            // Nobody is left to tell
        }
        leave_guard();
    }

    void store(protocol::ClientMessage& message, std::false_type)
    {
        this->result.emplace(decoder_(message));
    }

    /// A response without a value
    void store(protocol::ClientMessage& message, std::true_type)
    {
        decoder_(message);
    }

    void leave_guard()
    {
        if (guard_) {
            guard_->leave();
        }
    }

    /// No other thread reads the value before it is there
    void run_outcome() override { decode_outcome(); }

    /// Decodes the response once, on the first thread which reads the value
    void decode_outcome() override
    {
        if (!response_) {
            return;
        }
        auto message = std::move(response_);
        response_.reset();
        if (guard_ && !guard_->enter()) {
            this->exception =
              boost::copy_exception(exception::hazelcast_client_not_active(
                "decoded_invocation_result::decode",
                "The client was destroyed before the value was read"));
            return;
        }
        try {
            message->wrap_for_read();
            store(*message, std::is_void<T>());
        } catch (...) {
            this->exception = boost::current_exception();
        }
        leave_guard();
    }

    std::shared_ptr<util::hz_thread_pool> user_executor() const override
    {
        return { owner_, owner_ ? &owner_->user_executor() : nullptr };
    }

    std::shared_ptr<result_owner> take_owner() override
    {
        return std::move(owner_);
    }

    /// The invocation, which lives as long as the outcome may be read
    std::shared_ptr<result_owner> owner_;
    Decoder decoder_;
    std::shared_ptr<util::lifetime_guard> guard_;
    /// The response to decode when the value is read
    std::shared_ptr<protocol::ClientMessage> response_;
    /// Whether an arrival observer was told about the outcome
    bool notified_{ false };
};

/// In a block of the calling thread
template<typename Result, typename... Args>
boost::shared_ptr<Result>
make_result(std::true_type, Args&&... args)
{
    return boost::allocate_shared<Result>(
      util::thread_block_allocator<Result>(), std::forward<Args>(args)...);
}

/**
 * For a value with an alignment which a block does not have. The memory is
 * what new gives, as before the blocks: it has the alignment of the value only
 * where the compiler has aligned new (C++17, or -faligned-new with C++14).
 */
template<typename Result, typename... Args>
boost::shared_ptr<Result>
make_result(std::false_type, Args&&... args)
{
    return boost::make_shared<Result>(std::forward<Args>(args)...);
}

template<typename T, typename Decoder>
boost::shared_ptr<decoded_invocation_result<T, Decoder>>
make_decoded_result(Decoder decoder,
                    std::shared_ptr<util::lifetime_guard> guard)
{
    using result = decoded_invocation_result<T, Decoder>;
    return make_result<result>(
      util::fits_thread_block<result>(), std::move(decoder), std::move(guard));
}

/// For a caller which reads the response itself
struct whole_response
{
    protocol::ClientMessage operator()(protocol::ClientMessage& response) const
    {
        return response;
    }
};

inline boost::shared_ptr<
  decoded_invocation_result<protocol::ClientMessage, whole_response>>
make_message_result()
{
    return make_decoded_result<protocol::ClientMessage>(whole_response(),
                                                        nullptr);
}

/// @return the future of the result; to be called once
template<typename T, typename Decoder>
boost::future<T>
future_of(
  const boost::shared_ptr<decoded_invocation_result<T, Decoder>>& result)
{
    boost::future<T> future;
    future.future_ = result;
    return future;
}

/**
 * For a caller which does not need its pointer to the result any more: the
 * pointer becomes the pointer of the future, and no reference is counted.
 */
template<typename T, typename Decoder>
boost::future<T>
future_of(boost::shared_ptr<decoded_invocation_result<T, Decoder>>&& result)
{
    boost::future<T> future;
    future.future_ = std::move(result);
    return future;
}

/**
 * For an operation that has something to do when its outcome arrives, such as
 * bookkeeping of the client, whether or not the caller reads or even keeps the
 * future. Created with make_handled_result.
 *
 * The response handler runs on the thread which received the response, so it
 * must not block. The exception handler may block, for instance to repeat the
 * operation: it runs on the thread which waits for the future or on a user
 * executor thread, see invocation_state. What a handler returns is the value of
 * the future, and what it throws is its exception.
 */
template<typename T, typename OnResponse, typename OnException>
class handled_invocation_result final
  : public invocation_state<T>
  , public invocation_result
{
public:
    handled_invocation_result(OnResponse on_response, OnException on_exception)
      : on_response_(std::move(on_response))
      , on_exception_(std::move(on_exception))
    {
    }

    void set_owner(std::shared_ptr<result_owner> owner) override
    {
        owner_ = std::move(owner);
    }

    bool is_needed_without_future() const override { return true; }

    bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                   bool may_block) override
    {
        if (!is_known_) {
            is_known_ = true;
            response->wrap_for_read();
            handle(on_response_, *response);
        }
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return this->deliver(lock, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception,
                       bool may_block) override
    {
        if (!is_known_) {
            is_known_ = true;
            failure_ = exception;
        }
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return this->deliver(lock, may_block, true);
    }

    void abandon() override
    {
        set_exception(boost::copy_exception(boost::broken_promise()), true);
    }

private:
    template<typename Handler, typename Outcome>
    void handle(Handler& handler, Outcome& outcome)
    {
        try {
            store(handler, outcome, std::is_void<T>());
        } catch (...) {
            this->set_exception_deferred(boost::current_exception());
        }
    }

    template<typename Handler, typename Outcome>
    void store(Handler& handler, Outcome& outcome, std::false_type)
    {
        this->emplace_deferred(handler(outcome));
    }

    template<typename Handler, typename Outcome>
    void store(Handler& handler, Outcome& outcome, std::true_type)
    {
        handler(outcome);
        this->set_value_deferred();
    }

    void run_outcome() override
    {
        if (failure_) {
            const auto failure = std::move(failure_);
            failure_ = boost::exception_ptr();
            handle(on_exception_, failure);
        }
    }

    std::shared_ptr<util::hz_thread_pool> user_executor() const override
    {
        return { owner_, owner_ ? &owner_->user_executor() : nullptr };
    }

    std::shared_ptr<result_owner> take_owner() override
    {
        return std::move(owner_);
    }

    util::lifetime_guard* client_guard() const override
    {
        return owner_ ? owner_->client_guard() : nullptr;
    }

    OnResponse on_response_;
    OnException on_exception_;
    /// The invocation, once the outcome is there
    std::shared_ptr<result_owner> owner_;
    /// The exception that the handler has to handle
    boost::exception_ptr failure_;
    /// Whether the outcome is there. The invocation delivers from one thread at
    /// a time.
    bool is_known_{ false };
};

template<typename T, typename OnResponse, typename OnException>
boost::shared_ptr<handled_invocation_result<T, OnResponse, OnException>>
make_handled_result(OnResponse on_response, OnException on_exception)
{
    return boost::make_shared<
      handled_invocation_result<T, OnResponse, OnException>>(
      std::move(on_response), std::move(on_exception));
}

/// @return the future of the result; to be called once
template<typename T, typename OnResponse, typename OnException>
boost::future<T>
future_of(const boost::shared_ptr<
          handled_invocation_result<T, OnResponse, OnException>>& result)
{
    boost::future<T> future;
    future.future_ = result;
    return future;
}

/**
 * The state of a future whose outcome does not come from an invocation of its
 * own. Like invocation_result: the methods with may_block return false and do
 * nothing if there is a continuation that a thread which must not block may not
 * run; the call is then repeated on a user executor thread with may_block set.
 */
template<typename T>
class direct_state final : public invocation_state<T>
{
public:
    /// @param user_executor null if it is not known: each continuation without
    /// a launch policy then gets a new thread
    explicit direct_state(
      std::shared_ptr<util::hz_thread_pool> user_executor = nullptr)
      : user_executor_(std::move(user_executor))
    {
    }

    template<typename Value>
    bool set_value(const Value& value, bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->is_undelivered()) {
            this->result.emplace(value);
        }
        return this->deliver(lock, may_block);
    }

    bool set_exception(const boost::exception_ptr& exception, bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        if (this->is_undelivered()) {
            this->exception = exception;
        }
        return this->deliver(lock, may_block);
    }

    /// Takes the outcome of a ready future; finish_deferred makes it available
    void take_deferred(boost::future<T>& from)
    {
        try {
            take(from, std::is_void<T>());
        } catch (...) {
            this->set_exception_deferred(boost::current_exception());
        }
    }

    bool finish_deferred(bool may_block)
    {
        boost::unique_lock<boost::mutex> lock(this->mutex);
        return this->deliver(lock, may_block);
    }

    /**
     * For a ready state which no future refers to any more.
     * @return false if it is not as good as a new one
     */
    bool can_be_used_again()
    {
        this->is_valid_ = true;
        return !this->exception && !this->callback &&
               this->continuations.empty() && this->external_waiters.empty();
    }

    /// Counts no reference if it is the same as before
    template<typename Owner>
    void set_user_executor(const std::shared_ptr<Owner>& owner,
                           util::hz_thread_pool* user_executor)
    {
        // This state keeps the owner, so another one has another address
        if (user_executor_.get() != user_executor) {
            user_executor_ = { owner, user_executor };
        }
    }

    /// For a state which no future refers to yet: takes no lock. Without an
    /// argument for void.
    template<typename... Value>
    void make_ready(Value&&... value)
    {
        emplace(std::forward<Value>(value)...);
        this->is_constructed = true;
        this->done = true;
    }

    /// As make_ready
    void make_exceptional(boost::exception_ptr exception)
    {
        this->exception = std::move(exception);
        this->is_constructed = true;
        this->done = true;
    }

private:
    void take(boost::future<T>& from, std::false_type)
    {
        this->emplace_deferred(from.get());
    }

    void take(boost::future<T>& from, std::true_type)
    {
        from.get();
        this->set_value_deferred();
    }

    void emplace() {}

    template<typename Value>
    void emplace(Value&& value)
    {
        this->result.emplace(std::forward<Value>(value));
    }

    std::shared_ptr<util::hz_thread_pool> user_executor() const override
    {
        return user_executor_;
    }

    std::shared_ptr<util::hz_thread_pool> user_executor_;
};

/// @return the future of the state; to be called once
template<typename T>
boost::future<T>
future_of(const boost::shared_ptr<direct_state<T>>& state)
{
    boost::future<T> future;
    future.future_ = state;
    return future;
}

template<typename T>
boost::future<T>
future_of(boost::shared_ptr<direct_state<T>>&& state)
{
    boost::future<T> future;
    future.future_ = std::move(state);
    return future;
}

/**
 * boost::make_ready_future without a promise and the locks of it, for a future
 * that the application gets.
 * @param user_executor @see direct_state
 */
template<typename T>
boost::future<T>
ready_future(
  T value,
  const std::shared_ptr<util::hz_thread_pool>& user_executor = nullptr)
{
    auto state = boost::make_shared<direct_state<T>>(user_executor);
    state->make_ready(std::move(value));
    return future_of(std::move(state));
}

inline boost::future<void>
ready_void_future(const std::shared_ptr<util::hz_thread_pool>& user_executor)
{
    auto state = boost::make_shared<direct_state<void>>(user_executor);
    state->make_ready();
    return future_of(std::move(state));
}

template<typename T>
boost::future<T>
exceptional_future(boost::exception_ptr exception,
                   const std::shared_ptr<util::hz_thread_pool>& user_executor)
{
    auto state = boost::make_shared<direct_state<T>>(user_executor);
    state->make_exceptional(std::move(exception));
    return future_of(std::move(state));
}

/**
 * For a future that Boost made and the application gets: a continuation
 * without a launch policy runs on the user executor, as for the other futures
 * of the client.
 */
template<typename T>
boost::future<T>
on_user_executor(boost::future<T> from,
                 const std::shared_ptr<util::hz_thread_pool>& user_executor)
{
    auto state = boost::make_shared<direct_state<T>>(user_executor);
    auto future = future_of(state);
    from.then(boost::launch::sync,
              [state, user_executor](boost::future<T> outcome) {
                  state->take_deferred(outcome);
                  // This may be the only thread for something else
                  if (!state->finish_deferred(false)) {
                      user_executor->submit_frequent(
                        [state]() { state->finish_deferred(true); });
                  }
              });
    return future;
}

/**
 * Keeps the last state of ready_future_of_thread, and with that the mutex, the
 * condition variable and the memory of it.
 */
template<typename T>
class spare_state
{
public:
    template<typename Owner>
    static boost::shared_ptr<direct_state<T>> take(
      const std::shared_ptr<Owner>& owner,
      util::hz_thread_pool* user_executor)
    {
        auto make_state = [&] {
            return boost::make_shared<direct_state<T>>(
              std::shared_ptr<util::hz_thread_pool>(owner, user_executor));
        };
        if (is_destroyed()) {
            return make_state();
        }
        static thread_local spare_state spare;
        // With a count of one no future has it, on any thread
        if (!spare.state_ || spare.state_.use_count() != 1 ||
            !spare.state_->can_be_used_again()) {
            spare.state_ = make_state();
        } else {
            spare.state_->set_user_executor(owner, user_executor);
        }
        return spare.state_;
    }

private:
    spare_state() = default;

    ~spare_state() { is_destroyed() = true; }

    /// Another object of a thread which ends may still make a future
    static bool& is_destroyed()
    {
        static thread_local bool destroyed = false;
        return destroyed;
    }

    boost::shared_ptr<direct_state<T>> state_;
};

/**
 * Like ready_future, but uses the state of the last future again which this
 * thread got here, unless that is still in use. A value which nobody took out
 * of its future is freed later than the future: by the next call or when the
 * thread ends. So this is for small values without a destructor of the user.
 * The thread also keeps the user executor of the last client it was called for.
 * @param owner keeps the executor alive
 */
template<typename T, typename Owner>
boost::future<T>
ready_future_of_thread(T value,
                       const std::shared_ptr<Owner>& owner,
                       util::hz_thread_pool* user_executor)
{
    auto state = spare_state<T>::take(owner, user_executor);
    state->make_ready(std::move(value));
    return future_of(std::move(state));
}

/**
 * Collects the responses of several invocations and completes one result when
 * the last of them arrived. A call which the client splits into an invocation
 * per partition needs neither a thread which waits for all of them nor a
 * continuation on each: boost::when_all starts a thread per call for futures
 * which are not deferred.
 *
 * Each invocation gets a part of the collector as its result. The thread which
 * delivers the last outcome completes the target: with the first exception in
 * the order of the parts if there is one, else with a value, which the decoder
 * of the target makes from the responses when it is read.
 *
 * The decoder of the target holds the collector, see future_of_collected. The
 * collector refers to the target weakly, as an invocation does to its result.
 */
class response_collector
{
public:
    /// @param count the number of invocations, at least one
    explicit response_collector(std::size_t count)
      : parts_(count)
      , pending_(count)
    {
        for (auto& each : parts_) {
            each.collector_ = this;
        }
    }

    response_collector(const response_collector&) = delete;
    response_collector& operator=(const response_collector&) = delete;

    /// To be called before the first invocation is started
    void deliver_to(const boost::shared_ptr<invocation_result>& target)
    {
        target_ = target;
    }

    /// @return the result for the invocation at the index; it shares the
    /// ownership of the collector
    static boost::shared_ptr<invocation_result> part_result(
      const boost::shared_ptr<response_collector>& self,
      std::size_t index)
    {
        return boost::shared_ptr<invocation_result>(self, &self->parts_[index]);
    }

    /// Calls f with each response, in the order of the parts. For the decoder
    /// of the target, which runs after every response arrived.
    template<typename F>
    void for_each_response(F f)
    {
        for (auto& each : parts_) {
            each.response_->wrap_for_read();
            f(*each.response_);
        }
    }

private:
    class part final : public invocation_result
    {
    public:
        void set_owner(std::shared_ptr<result_owner> owner) override
        {
            owner_ = std::move(owner);
        }

        bool set_value(const std::shared_ptr<protocol::ClientMessage>& response,
                       bool may_block) override
        {
            if (!counted_) {
                response_ = response;
            }
            return collector_->outcome_arrived(*this, may_block);
        }

        bool set_exception(const boost::exception_ptr& exception,
                           bool may_block) override
        {
            if (!counted_) {
                exception_ = exception;
            }
            return collector_->outcome_arrived(*this, may_block);
        }

        void abandon() override
        {
            set_exception(boost::copy_exception(boost::broken_promise()), true);
        }

    private:
        friend class response_collector;

        response_collector* collector_{ nullptr };
        /// The invocation, which lives as long as the outcome may be read
        std::shared_ptr<result_owner> owner_;
        std::shared_ptr<protocol::ClientMessage> response_;
        boost::exception_ptr exception_;
        /// Whether the outcome is in. An invocation delivers from one thread
        /// at a time, so only the count is shared between threads.
        bool counted_{ false };
    };

    /**
     * @return false if the target has a continuation which this thread must
     * not run; the invocation of the part then repeats the call with may_block
     * set.
     */
    bool outcome_arrived(part& arrived, bool may_block)
    {
        const bool is_repeated = arrived.counted_;
        if (!is_repeated) {
            arrived.counted_ = true;
            if (pending_.fetch_sub(1, std::memory_order_acq_rel) != 1) {
                return true;
            }
        }
        // Every part has its outcome, and only the thread which delivered the
        // last one gets here.
        auto target = target_.lock();
        if (!target) {
            return true;
        }
        if (!is_repeated) {
            // Later a thread that waits for the target may read the owner
            target->set_owner(arrived.owner_);
        }
        for (auto& each : parts_) {
            if (each.exception_) {
                return target->set_exception(each.exception_, may_block);
            }
        }
        return target->set_value(parts_.front().response_, may_block);
    }

    std::vector<part> parts_;
    std::atomic<std::size_t> pending_;
    boost::weak_ptr<invocation_result> target_;
};

/// The decoder of a result which a response_collector completes
template<typename Merger>
struct collected_decoder
{
    boost::shared_ptr<response_collector> collector;
    Merger merger;

    auto operator()(protocol::ClientMessage&) -> decltype(merger(*collector))
    {
        // The invocations of the parts go with it, not with the future
        const auto read = std::move(collector);
        return merger(*read);
    }
};

/**
 * @param merger called with the collector when the value is read, to make the
 * value from the responses
 * @param guard as for make_decoded_result
 * @return the future of what the merger returns. The invocations are to be
 * started after this call, each with a part of the collector.
 */
template<typename T, typename Merger>
boost::future<T>
future_of_collected(const boost::shared_ptr<response_collector>& collector,
                    Merger merger,
                    std::shared_ptr<util::lifetime_guard> guard)
{
    auto result = make_decoded_result<T, collected_decoder<Merger>>(
      collected_decoder<Merger>{ collector, std::move(merger) },
      std::move(guard));
    collector->deliver_to(result);
    return future_of(std::move(result));
}

} // namespace impl
} // namespace spi
} // namespace client
} // namespace hazelcast
