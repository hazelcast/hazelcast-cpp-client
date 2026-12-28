# Work handed to a closed thread pool

**PR:** [#1504](https://github.com/hazelcast/hazelcast-cpp-client/pull/1504) \
**Ticket:** [CTT-1681](https://hazelcast.atlassian.net/browse/CTT-1681)

**Rule:** if a caller waits for a piece of work, hand that work over with
`hz_thread_pool::submit()` or `submit_after()`. Never post it straight to the pool's
executor.

## Problem

A closed `boost::asio::thread_pool` accepts new work and never runs it. It reports no error.
Several calls hand their last step to a pool that `shutdown()` closes. When that step is
dropped, the caller waits forever.

- **A call during shutdown.** The code checked `closed()`, then used the pool. The pool could
  close between the two steps. This is the likely cause of a CI job on #1503 that hung in
  `testReconnectModeOFFTwoMembers`. On `5.7.z`, a 500 ms delay added between the two steps made
  `put().get()` hang.
- **A call after shutdown.** Adding or removing a listener always hung.
  `flake_id_generator::new_id()` hung when it needed a new batch of IDs.

```mermaid
sequenceDiagram
    participant C as Calling thread
    participant P as Thread pool
    participant S as shutdown()
    C->>P: closed()?
    P-->>C: no
    S->>P: close()
    C->>P: post the last step
    Note over P: Pool is closed, the work is dropped
    Note over C: get() waits forever
```

## Java client reference

Java's executors do not drop work silently: a closed one throws `RejectedExecutionException`.
The caller turns that into a result.

- [`ClientExecutionServiceImpl`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/spi/impl/ClientExecutionServiceImpl.java)
  rejects the work.
- [`ClientInvocation`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/spi/impl/ClientInvocation.java)
  catches the rejection of a retry, fast or delayed, and completes the call with
  `HazelcastClientNotActiveException`.
- [`ClientListenerServiceImpl`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/spi/impl/listener/ClientListenerServiceImpl.java)
  returns `true` when a listener is removed after shutdown.

The C++ client keeps the same promise, that every call completes, but runs the work instead of
rejecting it. See the key decisions.

## Design

One call checks the pool and hands the work over, under a lock. The work runs on the
pool or on the calling thread.

```mermaid
flowchart TD
    A["Invocation result, fast retry, listener call, ID batch retry"] --> S["submit()"]
    B["Delayed invocation retry"] --> T["submit_after()"]
    S --> L{"Pool closed?<br/>(checked under the lock)"}
    T --> L
    L -- no --> P["Runs on the pool<br/>close() waits for it"]
    L -- yes --> I["Runs now on the calling thread"]
    P --> D["The call completes"]
    I --> D
```

### The pool

[`hz_thread_pool`](../../hazelcast/include/hazelcast/util/hz_thread_pool.h) has a shared lock.

- `submit()` and `submit_after()` hold it shared, so they do not block each other.
- `close()` holds it alone, only to mark the pool closed. It then releases the lock and waits
  for the work that is already in the pool, timers included. That work may use the pool too.
- Work that runs on the calling thread runs after the lock is released.
- The destructor marks the pool closed and ends all work before the lock goes away. A pool
  destroyed without `close()` drops its queued work and timers, as before. The client closes
  its pools first.

### The callers

- **Invocation result and retries.**
  [`ClientInvocation`](../../hazelcast/include/hazelcast/client/spi/impl/ClientInvocation.h)
  no longer checks `closed()`. A retry on a closed client fails with
  `hazelcast_client_not_active`, and the call completes with it.
- **Listeners.**
  [`listener_service_impl`](../../hazelcast/include/hazelcast/client/spi/impl/listener/listener_service_impl.h)
  adds and removes listeners through `submit()`. Adding one throws
  `hazelcast_client_not_active` as soon as the shutdown starts. Java still accepts one until its
  executor closes. The client's own backup listener follows the same rule, so creating a client
  fails with this error if the client shuts down while it starts.
- **ID batches.**
  [`auto_batcher`](../../hazelcast/include/hazelcast/client/impl/auto_batcher.h) retries
  through `submit()`.

Repeating timers, such as heartbeats, do not use `submit_after()`. Nobody waits for them, and
they must not run after shutdown.

## Key decisions

- **Run the work on the calling thread, do not throw.** The last step of a call often runs as a
  future continuation, and no caller there handles an exception from the pool. Running the work
  needs no new error path. Rejected: throwing, as Java does.
- **A lock, not a second check.** Any check without a lock leaves a gap before the hand-over.
  The lock costs about 40-180 ns for each `submit()` (8-thread pool, macOS arm64).
- **No delay on a closed pool.** The client is not running, so a retry can only fail. Waiting
  first would not change the result.

## Tests

- `HzThreadPoolTest`: work submitted before, during and after `close()` runs, delayed work
  included. Work in the pool can use the pool while it closes or is
  destroyed.
- `AutoBatcherTest`, `FlakeIdGeneratorApiTest`: ID calls complete on a closed pool.
- `IssueTest`: listener calls, `execute()` and `schedule()` after shutdown.

## Risks

- **Nested calls.** On a closed pool a retry runs on the caller's stack, so many retries in a
  row nest. An invocation retry stops at once because the client is not running. An ID batch
  retry nests once for each lost race, so its depth depends on how many threads ask for IDs.
- **Not covered: calls that wait for a backup ack.** A call that has its response but still
  waits for a backup ack when the client shuts down can still hang. Java fails all remaining
  invocations in `ClientInvocationServiceImpl.shutdown()`, the C++ client does not. The problem
  is older than this change. It was found by reading the code, not by a test.
  Tracked in [CTT-1682](https://hazelcast.atlassian.net/browse/CTT-1682).
- **New code can bypass the rule.** Nothing stops a direct post to the executor. Reviews have to
  catch it.
