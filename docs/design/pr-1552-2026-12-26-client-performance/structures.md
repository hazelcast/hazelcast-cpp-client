# Calls that have work to do when the response arrives

```mermaid
flowchart LR
    a["reading thread has<br/>the response"]:::reading --> h["handler of the library<br/>notes session, clock or ids"]:::reading
    h --> w["wakes the caller"]:::reading
    a -->|"the call failed"| x["waiting caller or user executor<br/>handles it, may repeat the call"]:::caller
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
```

*Who does the bookkeeping of a call? The thread that has the response. Only a failure needs a thread
that may block.*

## Problem

Some structures do more than return a value. A fenced lock notes its session, a PN counter stores its
clock, a flake id generator shares a batch among its callers. On master each takes a continuation on the
user executor for that.

| Operation, 32 callers | Master against Java | Cause besides the continuation |
|---|---|---|
| Fenced lock | -26%, +86% | every call takes an upgrade lock in the session manager, and all callers queue for it |
| Semaphore, acquire and release | -26%, +297% | the same |
| PN counter `get` | -31%, +199% | each response stores its clock under a mutex, also an unchanged one |
| Latch, count down | -7%, +106% | a thread of the user executor waits for the round |
| Flake id | -7%, nearly 8 times | a wake-up for each caller and batch |
| Executor service, key owner | -20%, +66% | two continuations for each task |

(Final measurement, 40 hardware threads, 3 members, 5 rounds. CP calls wait for the members, so
there the processor time tells more than the calls.)

## Java client reference

[`ClientPNCounterProxy`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/proxy/ClientPNCounterProxy.java)
keeps the clock in a volatile field and stores only a newer one, without a lock. [`ProxySessionManager`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/cp/internal/session/ProxySessionManager.java)
takes a read lock for an open session. We follow the second; our clock keeps its mutex and is left alone
when nothing changed.

## Design

- **`handled_invocation_result`** is a result with two handlers. The response handler runs where the
  response arrives and must not block. The exception handler may block, for example to repeat the call,
  so it runs on the waiting caller or on the user executor. Both run even if nobody keeps the future.
- **The session manager** takes a shared lock for an open session and the unique lock only to create or
  remove one. It holds no lock while it waits for a member.
- **PN counter:** an unchanged clock is not stored.
- **Latch:** `count_down_call` does both steps, ask for the round and count, where the responses arrive.
- **Flake ids:** the thread that gets a batch gives each waiting caller its id.
- **Executor service and CP atomics** need no handler. They use the plain result of
  [PR 9](call-and-result.md).

## Key decisions

- **Handlers of the library run on the reading thread.** The alternative is the executor hop that we
  want to remove. The price is a rule that no compiler checks: a handler takes no lock that somebody
  holds during a request. A review of our own code found one such lock in the session manager. It is
  gone.
- **The session lock comes first and alone (PR 6).** It is 130 lines, needs no other part, and
  brings most of the throughput: 61,800 to 94,600 lock and unlock calls per second, 99th percentile
  2.7 to 0.5 ms (older series, the branch without and with it, 3 rounds, 32 callers). The handler
  then took the processor time from 54 to 33 µs.

This design against Java (final state, 32 callers, 5 rounds):

| Operation | Calls | Processor time |
|---|---|---|
| Fenced lock | +1% | -44% |
| Semaphore | -1% | -25% |
| Latch, count down | 0% | -30% |
| Atomic long and reference, 6 operations | -2% to +3% | -45% to -49% |
| Executor service, key owner | +12% | -46% |
| PN counter `get` | -13% | -13% |
| Flake id | +13% | 5.5 times |

*Rejected* for flake ids: a cursor without a lock in place of the shared pointer to the batch. An id
cost 7.0 to 7.2 µs, the present form 6.6.

**Left open.** A PN counter and flake ids stay behind Java. For the counter a part is in the member: with
fewer threads for client calls in the member, both clients gain a third or more. For flake ids it is the
wake-up of each waiting caller.

## Tests

`handled_invocation_result_test`, `vector_clock_test`, `basic_lock_test`, `count_down_call_test`,
`basic_latch_test`, `AutoBatcherTest`.
**Missing:** many threads that open one session at the same time. PR 6 has to bring it.

## Risks

- **A handler outlives its object.** It has to hold what it uses. The open fixes #1523, #1532 and #1541
  bring this, so they go first.
- **Repeated calls.** Look at `retry_on_other_replicas` (PR 26), at the loop after a closed session
  (PR 27) and at the repeated count (PR 25).
- **The latch is the least useful part:** 280 lines for a call that programs make rarely. You may decide
  to leave it out of PR 25.

## Pull requests of this topic

| PR | Title | Purpose | Size | Needs |
|---|---|---|---|---|
| 6 | Share the lock of the CP session manager between readers | Callers of different locks no longer wait for each other | 130 | - |
| 24 | Complete the calls of the executor service where the response arrives | -12% to +12% against Java, the branch without and with it; master -20% | 140 | 10 |
| 25 | Complete the calls of the CP atomics and the latch where the response arrives | Master needs 1.4 to 2.1 times Java's processor time, this design 0.5 to 0.7 times | 555 | 10 |
| 26 | Handle the responses of a PN counter where they arrive | Brings `handled_invocation_result` with its first user | 570 | 12 |
| 27 | Handle the responses of the fenced lock and the semaphore where they arrive | Less processor time than Java; master needs twice and four times as much | 760 | 6, 26 |
| 28 | Hand a batch of flake ids to the waiting callers directly | 8.4 to 6.5 µs for an id, 99th percentile 1.7 to 0.5 ms, the branch without and with it | 290 | 12 |
