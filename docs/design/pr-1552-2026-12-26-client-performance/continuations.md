# Continuations

```mermaid
flowchart TB
    s["you call then(f)<br/>on a future of the client"]:::caller --> q1(["Which policy?"])
    q1 -->|"launch::async"| n["a new thread"]:::other
    q1 -->|"your executor"| y["a pool thread hands f<br/>to your executor"]:::other
    q1 -->|"none or<br/>launch::sync"| q3(["Does a thread call get() on<br/>the new future before a<br/>pool thread takes f?"])
    q3 -->|"yes"| c2["that thread runs f"]:::caller
    q3 -->|"no"| e["user executor runs f"]:::executor
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef executor fill:#ffec99,stroke:#f08c00,color:#1f2328
    classDef other fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*Where does my continuation run? If the result is there already, `launch::sync` runs `f` at once on
the thread that calls `then()`. While all pool threads are busy, your executor waits too.*

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

A continuation is code of the application and may block, so the reading thread must not run it.

- **`then(f)` without a policy starts a thread for each call.** Our own examples use this form. With 32
  callers it reaches 16% of Java's throughput, for 5.2 times the processor time
  (master, final run).
- **`then(launch::sync, f)` wakes a pool thread for each result.** With 128 callers the branch
  without this change was 33% behind Java, with three quarters of the profile in the kernel.
- **Calls of the client itself need the pool.** If all its threads wait, the client cannot reconnect or
  fetch a schema.

## Java client reference

[`ClientDelegatingFuture`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/ClientDelegatingFuture.java)
passes `thenApply` on as `thenApplyAsync` with a default executor, the common `ForkJoinPool`
([`ConcurrencyUtil`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/util/ConcurrencyUtil.java)).
C++ has no such pool, so we use the user executor of the client.

## Design

One rule covers continuations, decoders and handlers: **the first thread that may block takes the
outcome.**

- **The reader runs it.** Boost calls a wait callback when a thread enters `get()` of the future that
  `then()` returned. The callback takes the continuation back, waits for the response and runs it.
- **The pool shares wake-ups.** `submit_frequent` of
  [`hz_thread_pool`](../../../hazelcast/include/hazelcast/util/hz_thread_pool.h) wakes one thread at
  most. That thread wakes the next one before it runs anything, so a continuation that blocks holds up
  no other one while a thread is free.
- **`default_executor`** brings `then(f)` without a policy onto the same way. There is one object for
  the process, and it knows no client.
- **Calls of the client itself** end on the thread that gets the response.

```mermaid
flowchart LR
    r["reading thread"]:::reading -->|"results 1, 2, 3"| q["queue"]:::shared
    r -->|"wakes one thread"| b1["pool thread 1<br/>runs 1, then 3"]:::executor
    b1 -->|"wakes, then runs"| b2["pool thread 2<br/>runs 2"]:::executor
    q -.-> b1
    q -.-> b2
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef executor fill:#ffec99,stroke:#f08c00,color:#1f2328
    classDef shared fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*What does it cost to hand three results to the pool? One wake-up for the reading thread. On master it
makes three.*

## Key decisions

- **The pool for `then(f)`, in spite of the risk.** A program whose continuations wait for each other
  ends on master and can block here. The change therefore comes with a major release, and
  `launch::async` brings the old behaviour back for a single call.

Calls and processor time against Java's `thenApply`, in the series that decided (older, all options built
on the branch, 3 rounds for each column, 40 hardware threads):

| | 32 callers wait | 4 callers, nobody waits |
|---|---|---|
| a thread for each: `then(f)` on master | -84%, +348% | -94%, +473% |
| pool, a wake-up for each: `launch::sync` on master | -1%, -6% | -42%, +56% |
| **the reader in `get()`** | +20%, -56% | |
| **the pool with a shared wake-up** | | -11%, -15% |

Today, with the later changes: 32 callers that wait make 22% more calls than Java for 58% less time (final
run). Four callers with 64 calls in flight each, and nobody who waits, make 9% more for 33% less with
`launch::sync`, and 8% more for 29% less without a policy (8 rounds, 3 members).

| Idea | Result | Why not |
|---|---|---|
| Give a whole batch, or 16 results, to one pool thread | 16% fewer calls (3 rounds) | the other pool threads stay idle |

## What an application has to know

- **Do not wait in a continuation for something that needs the pool:** the first `get_map()` of a map
  that does not exist yet, `wait()` on a future that `then()` returned (`get()` is fine),
  `shutdown().get()`, or another continuation. Use `boost::launch::async` there.
- **A continuation can see the locks of the thread that calls `get()`.** Do not hold a mutex there that
  the continuation locks too.
- **Only the first continuation of a chain** follows the rule. `then()` returns a future of Boost, and a
  second continuation without a policy gets a new thread as before.
- **The client warns** if results wait for 5 seconds and no pool thread becomes free.

## Tests

- `default_policy_test`, `continuation_reader_test`, `ready_future_test`: who runs `f`, `unwrap()`,
  exceptions, a reader that comes while the response arrives.
- `HzThreadPoolTest`: a blocked continuation holds up no other one.
- Stress runs on an earlier state: 29 million continuations in ten forms; each ran once.

## Risks

- **Deadlock with a small pool.** Two reviews found six ways to hang, all with small pools. All are
  corrected except those listed above, which the manual names.
- **PR 12 changes the four states of `work`** in `invocation_state`. Check every change between them.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 12 | Run a continuation without a launch policy on the user executor | One rule for all futures, with the shared wake-up. It has no smaller form: half of it leaves some futures with the old behaviour | 850 | 10 |
| 13 | Keep the client working when all user threads wait | Its own calls end without the pool, and it logs a warning. A fix, no gain in speed | 360 | 12 |
