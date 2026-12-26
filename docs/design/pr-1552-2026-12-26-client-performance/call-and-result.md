# The call and its result

```mermaid
flowchart LR
    f["future of the<br/>caller"]:::caller --> r["result<br/>= state of the future"]:::caller
    r --> i["invocation<br/>= request + queue entry"]:::caller
    i -.->|"weak"| r
    t["table of open calls"]:::shared -->|"until the response"| i
    q["write queue"]:::shared -->|"until it is sent"| i
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef shared fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*Who keeps whom alive? Orange belongs to one call, grey to the client. After the response only the
future holds the orange part, so the caller frees it.*

## Problem

On master one `get` allocates its request, the invocation, an entry for the write queue and four
shared states: a promise and three continuations. The continuations free the call id, decode the
message and make the object, all on the user executor.

- **Two hand-overs too many.** The response thread wakes the executor, and the executor wakes the
  caller. A prototype without the executor alone was no faster (71,217 and 71,409 calls per second);
  without executor and response thread it made 108,268 (one run, laptop, three local members).
- **The wrong thread frees.** The caller allocates and another thread frees. glibc returns such a
  block under a lock. An early build had 9.3 such frees for each `get`.

`set` shows the cost of the hand-over alone, since it has no value to decode. With 32 callers the
branch without this change was 14% behind Java for twice its processor time.

## Java client reference

[`DelegatingCompletableFuture`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/spi/impl/DelegatingCompletableFuture.java)
decodes in `get()` and `join()`. The thread that receives the response completes the future. We do
the same.

## Design

- **The invocation holds the request.**
  [`ClientInvocation`](../../../hazelcast/include/hazelcast/client/spi/impl/ClientInvocation.h)
  has the request and the queue entry as members. A retry sends a copy, because a connection may
  still be writing the first request.
- **The result is the state of the future.** `invocation_state` derives from
  `boost::detail::shared_state<T>`. The reading thread stores the outcome there and wakes the
  caller. The invocation refers to the result weakly, and the result keeps the invocation alive.
- **A caller sleeps once.** On Linux it waits on a futex word. Boost's condition variable needs a
  second system call after each wake-up. Other platforms use it, and so does a `boost::thread`,
  which can be interrupted.
- **Delivery may refuse.** The reading thread must not run code that can block. If an outcome needs
  such code and no caller waits to run it, the delivery is repeated on the user executor.

```mermaid
flowchart TB
    a["reading thread has<br/>the response"]:::reading --> q1(["Does the outcome need<br/>code that may block?"])
    q1 -->|"no"| b["stores it,<br/>wakes the caller"]:::reading
    q1 -->|"yes"| q2(["Does a caller<br/>wait for it?"])
    q2 -->|"yes"| c["wakes the caller,<br/>which runs the code"]:::caller
    q2 -->|"no"| d["user executor<br/>runs the code"]:::executor
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef executor fill:#ffec99,stroke:#f08c00,color:#1f2328
```

*Which thread finishes a call? Most calls take the first way.*

**Life cycle.**

- If a connection closes, the client sends its open calls again with a new id, or ends them with
  `target_disconnected` if they must not be repeated. A call that only waits for its backup keeps
  waiting for it or for its timeout.
- At a shutdown the open calls end with `hazelcast_client_not_active`.
- If the caller drops the future, the request still goes out and the response ends the invocation.

## Key decisions

Figures here are older series, the branch without and with the change, unless the text says otherwise.

- **Derive from Boost's shared state.** Public signatures keep `boost::future`, and the dependence
  sits in one header. If Boost renames something, the client does not compile. If Boost changes the
  behaviour, we rely on the tests of the results. We checked Boost 1.83, 1.90 and 1.93.
- **The caller owns the call.** Of the 9.3 frees on another thread 4.2 were left, and the
  asynchronous `get` doubled with glibc, from about 275,000 to about 540,000 calls per second (3
  rounds, 40 hardware threads).
- **No continuation, also for calls without a value.** `set` with 32 callers went from 14% behind
  Java to 4% ahead, and its processor time from +103% to +6% (5 rounds).

| Idea | Result | Why not |
|---|---|---|
| A future type of our own | same cost at run time (not built) | changes every public signature |
| Fewer allocations only, same owner | 17 to 13 blocks for a `get`: about 3% more calls | who frees matters more than how many |
| Queue entry inside the invocation, alone | no gain | useful only with the [new write queue](writing-requests.md), and kept there |
| Invocation and result in one block | not built | 1,112 bytes, above the size that glibc keeps for each thread |

## Tests

- `decoded_invocation_result_test`: the test plays the reading thread. Who decodes, who waits,
  exceptions, dropped futures, a reader between two attempts of a delivery.
- `client_invocation_test`: a retry leaves the request alone that it sent before; one call has one
  outcome when a response and a closing connection race.
- `unwritten_requests_test`: a call whose request never left the queue ends too.

## Risks

- **PR 9 is the hardest to review.** Read `deliver`, then `wait_for_outcome` against `publish`, then
  the ownership in the first picture.
- **`retry()` while the first request is still queued.** The copy protects it; PR 1 has the test.

## Pull requests of this topic

| PR | Title | Purpose | Size | Needs |
|---|---|---|---|---|
| 1 | Keep the request and the state of a call inside its invocation | Fewer blocks for each call, and one owner | 340 | - |
| 9 | Complete a call without a second thread | The reading thread completes the future; first for calls that return nothing or a number | 950 | 1 |
