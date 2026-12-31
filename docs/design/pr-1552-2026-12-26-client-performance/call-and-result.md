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
future holds the orange part. So the caller frees it: when `get()` returns, or when it drops the future.*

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
- **Delivery may refuse.** The reading thread must not run code that can block. There are three kinds:
  a continuation, a call that fills a container of the caller, such as `drain_to`, and some error
  handlers of the client. If an outcome needs such code and no caller waits to run it, the delivery is
  repeated on the user executor.

```mermaid
flowchart TB
    a["reading thread stores<br/>the response"]:::reading --> q1(["Must other code run,<br/>such as a continuation?"])
    q1 -->|"no"| b["wakes the caller,<br/>which decodes the value"]:::reading
    q1 -->|"yes"| q2(["Does a caller<br/>wait for it?"])
    q2 -->|"yes"| c["wakes the caller,<br/>which runs the code"]:::caller
    q2 -->|"no"| d["user executor<br/>runs the code"]:::executor
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef executor fill:#ffec99,stroke:#f08c00,color:#1f2328
```

*Which thread finishes a call? Most calls, such as a plain `get`, take the way on the left. The other two
keep code that may block off the reading thread.*

**Who runs the code that may block?** `invocation_state` keeps this in one of four states, under the mutex
of the future:

```mermaid
stateDiagram-v2
    [*] --> none
    none --> ready: no such code
    none --> promised: a caller sleeps in get()
    none --> offered: nobody waits
    promised --> taken: that caller wakes up
    offered --> taken: a pool thread or<br/>a caller that comes now
    taken --> ready
    ready --> [*]
```

*What if a caller comes right after the delivery was refused? The code is `offered`, and the first thread
that takes it runs it, so it runs once. `ready` is the state of the future, not one of the four.*

**Life cycle.**

- If a connection closes, the client sends its open calls again with a new id, or ends them with
  `target_disconnected` if they must not be repeated.
- If an attempt fails after the invocation timeout, the call is not sent again. It ends with
  `operation_timeout`.
- A call that has its response and waits only for its backup keeps waiting when the connection closes. If
  the backup does not answer in time, the caller gets the response. With
  `hazelcast.client.operation.fail.on.indeterminate.state` it gets `indeterminate_operation_state`.
- At a shutdown the open calls end with `hazelcast_client_not_active`. A call between two attempts gets
  the same error when its next attempt starts, and the shutdown waits for that.
- The thread that ends the call frees its call id, just before the caller can see the outcome. So the
  caller can start its next call at once.
- If the caller drops the future, the request still goes out and the response ends the invocation.

## Key decisions

Figures here are older series, the branch without and with the change, unless the text says otherwise.

- **Derive from Boost's shared state.** Public signatures keep `boost::future`, and the dependence
  sits in one header, `invocation_result.h`. The public header `imap.h` includes it. So if a newer Boost
  renames something, neither the client nor an application that includes `imap.h` compiles. If Boost
  changes the behaviour, we rely on the tests of the results. We checked Boost 1.83, 1.90 and 1.93, and
  PR 9 has to name the supported versions in the user docs.
- **The caller owns the call.** Of the 9.3 frees on another thread 4.2 were left, and the
  asynchronous `get` doubled with glibc, from about 275,000 to about 540,000 calls per second (3
  rounds, 40 hardware threads).
- **`get()` lets go of the call when it returns or throws.** Else a future that is read and kept would
  hold its request and response. Heap in use after 100,000 `put` calls, all futures kept (3 rounds):

  | | master | without this | with it |
  |---|---|---|---|
  | 10 KB, after `get()` | 40 MB | 1,985 MB | **85 MB** |
  | 1 KB, after `get()` | 40 MB | 401 MB | **57 MB** |
  | 10 KB, not read | 1,018 MB | 2,173 MB | 2,173 MB |

  No load is slower by a rule that we fixed before (two hosts, 10 or 20 rounds). A future that nobody
  reads still holds both messages; 1,018 MB of the last row are the old values that `put` returns. A
  `shared_future` also keeps its call, because another copy may still attach a continuation. The master
  column is from an earlier series.
- **A caller sleeps on a futex.** Without it a call takes 3 to 8% more processor time with 32 and 128
  callers and makes up to 2% fewer calls. With one caller we can measure no difference (10 rounds, two
  hosts). The build without it, which other systems use, passes the tests with both sanitizers.
- **No continuation, also for calls without a value.** `set` with 32 callers went from 14% behind
  Java to 4% ahead, and its processor time from +103% to +6% (5 rounds).

| Idea | Result | Why not |
|---|---|---|
| A future type of our own | same cost at run time (not built) | changes every public signature |
| Remove only the response thread: the reading thread delivers, the user executor and `boost::promise` stay | against master 6% fewer to 10% more calls for 9 to 18% less processor time. The branch: 27 to 229% more for 50 to 74% less (1, 32 and 128 callers, 10 rounds, two hosts) | the hand-over to the executor costs more than the one to the response thread. With it, our design takes 34 to 70% more processor time with 32 and 128 callers |
| Free the request when the call ends, also for futures that nobody reads | 41% less memory for such futures at 10 KB. The peak with 4 threads does not fall | about 270 lines with state for each thread, for futures that an application should read or drop |
| Fewer allocations only, same owner | 17 to 13 blocks for a `get`: about 3% more calls | who frees matters more than how many |
| Queue entry inside the invocation, alone | no gain | useful only with the [new write queue](writing-requests.md), and kept there |
| Invocation and result in one block | not built | 1,112 bytes, above the size that glibc keeps for each thread |

## Tests

- `decoded_invocation_result_test`: the test plays the reading thread. Who decodes, who waits,
  exceptions, dropped futures, a reader between two attempts of a delivery.
- `default_policy_test` and others: `get()` frees the call, also when it throws. A `shared_future` keeps it.
- `client_invocation_test`: a retry leaves the request alone that it sent before; one call has one
  outcome when a response and a closing connection race.

## Risks

The work is split into 37 planned pull requests. "PR 1" and "PR 9" are numbers in
[that plan](split.md), not on GitHub. The table below lists the two that build this design.

- **PR 9, "Complete a call without a second thread", is the hardest to review here.** It adds
  `invocation_state`, where the reading thread and the caller meet. Read `deliver`, then
  `wait_for_outcome` against `publish`, then the ownership in the first picture.
- **`retry()` while the first request is still queued.** The copy protects it; PR 1, which moves
  the request into the invocation, has the test.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 1 | Keep the request and the state of a call inside its invocation | Fewer blocks for each call, and one owner | 340 | - |
| 9 | Complete a call without a second thread | The reading thread completes the future; first for calls that return nothing or a number | 995 | 1 |
