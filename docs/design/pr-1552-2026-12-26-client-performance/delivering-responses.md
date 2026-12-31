# Delivering responses

```mermaid
flowchart TB
    s["reading thread has<br/>read some responses"]:::reading --> q1(["Do several<br/>callers call?"])
    q1 -->|"no"| r1["reading thread<br/>delivers"]:::reading
    q1 -->|"yes"| q2(["Is it more than<br/>85% busy?"])
    q2 -->|"yes"| t["one response thread<br/>gets them as a batch"]:::response
    q2 -->|"no"| r2["reading thread delivers<br/>the first 16"]:::reading
    r2 -->|"the rest"| t
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef response fill:#eebefa,stroke:#9c36b5,color:#1f2328
```

*Which thread gives a response to its caller? Two cases are not in the picture. Responses that change many
near cache keys go to a response thread when several callers call. If only one response is left over and
no response thread is awake, the reading thread delivers it: to wake a thread for it would cost as much
as to wake the caller.*

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

- **Every response takes a lock and a wake-up** on its way to a response thread.
- **Two response threads are too few for 128 callers.** They were 99% busy, half of it with waking
  callers. Four gave 21% more `get` calls (2 rounds). With 32 callers more threads gave nothing.
- **Thread counts ignore the machine.** Master has the rule of the Java client for small machines, but
  the default of the property is 3, so the rule never runs. The user executor counts the hardware threads
  of the host, also in a container with a quota.
- **Every event is a task of its own** for the event threads.

## Java client reference

- [`ClientResponseHandlerSupplier`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/spi/impl/ClientResponseHandlerSupplier.java):
  the input thread delivers while the client is not used concurrently, else one of 2 response threads.
  Our reading thread delivers under load too.
- [`TcpClientConnectionManager`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/connection/tcp/TcpClientConnectionManager.java):
  "input thread" is Java's name for a reading thread. By default the client starts 3 of them. If the
  process may use 8 hardware threads or fewer (`availableProcessors()`), it starts only 1. It counts what
  the [process may use](README.md#appendix-terms), not what the host has: a container with a CPU quota
  of 4 on a host with 40 hardware threads gets 1. We follow this rule.

## Design

- **`response_delivery`** measures every 100 ms how busy the reading thread is: its processor time as a
  part of the time that passed. If it ran for 75 of the last 100 ms, it is 75% busy; the rest of the time
  it slept or waited for a processor. Above 85% the response threads take over. The reading thread gets
  the work back when the responses per second fall below 70% of the number at the change.
- **How it is measured.** After a read, once 100 ms have passed, the reading thread asks the operating
  system how much processor time it has used so far (`boost::chrono::thread_clock`; on Linux the CPU clock
  of the thread). It divides the increase by the time that passed. The time counts all work of the
  thread, for all its connections; each connection decides for itself. Where Boost has no such clock, the
  response threads always deliver.
- **It tries again.** A steady load hardly ever falls below 70%, so one busy moment could hand the work
  over until the load falls, which may take hours. After a second the reading thread takes the work back
  for 100 ms, and keeps it if it was at most 75% busy in that time. This limit is below 85%, so that it
  does not hand the work over again soon after. If it was busier, or if it is soon busy again, the next
  try comes after 2 seconds, then 4, up to a minute. A failed try costs a few percent of the calls in its
  100 ms, up to 17% for near cache misses.
- **A batch for one thread.** What the reading thread leaves over goes to one response thread at the
  end of the read, with one lock and at most one wake-up.
  [`ClientResponseHandler`](../../../hazelcast/include/hazelcast/client/spi/impl/ClientResponseHandler.h)
  takes the first thread that is awake and has no batch waiting. A thread that still works on a batch
  counts as awake, so one more batch can wait behind it, also while other threads sleep. Only the batch
  after that goes to another thread. So the load stays on as few threads as keep up.
- **Why not split a batch?** Each further thread costs the reading thread a lock, and a wake-up if it
  sleeps. An earlier version split each read over all response threads. Even a small read woke several,
  and under load all stayed awake where one or two were enough. The price: in a burst of hundreds of
  responses in one read, the last ones wait for one thread. Such batches are rare, and to avoid the wait
  [brought nothing](#rejected-ideas).
- **The awake wait.** A response thread looks for more work for up to 100 µs before it sleeps, but only
  if its last responses came less than 10 µs apart. It stops when the system takes the hardware
  thread away from it, and never runs with at most 4 usable hardware threads.
- **Usable hardware threads.** On Linux the client counts them from the CPU affinity and the quota of its
  control group ([terms](README.md#appendix-terms)). With at most 8 it starts one reading thread, else
  three.
- **Events.** The events of one read that must keep their order go to
  [`listener_service_impl`](../../../hazelcast/include/hazelcast/client/spi/impl/listener/listener_service_impl.h)
  as one task.

## Key decisions

Figures here are older series, the branch without and with the change, unless the text says otherwise.

- **16 responses for each read.** One read can bring hundreds, and the other connections of the thread
  would wait for them. This table compares limits. Its last column is the slowest 1% (p99) of small `get`
  calls on another connection, while bursts of 500 calls with a continuation arrive:

  | Limit | `get`, 32 callers: processor time per call | small `get` beside the bursts: p99 |
  |---|---|---|
  | response threads only | 18.6 µs | 896 µs |
  | 8 | 17.1 µs | 709 µs |
  | **16** | 16.6 µs | 801 µs |
  | 32 | 16.6 µs | 1,036 µs |
  | none | 16.4 µs | 2,964 µs |

  (4 rounds on the left, 6 runs on another host on the right.) 8 and 16 are close.

  We measured the same small `get` beside three more kinds of load. p99 again:

  | Load beside the small `get` | response threads only | **limit of 16** | no limit | 16 against response threads only |
  |---|---|---|---|---|
  | bursts of 500 calls with a continuation | 896 µs | **801 µs** | 2,964 µs | 11% better |
  | bursts of 2,000 calls with a continuation | 1,643 µs | **1,830 µs** | 7,754 µs | 11% worse |
  | bursts of 2,000 asynchronous calls | 604 µs | **708 µs** | 922 µs | 17% worse |
  | 500 blocked callers that call at once | 512 µs | **568 µs** | 1,109 µs | 11% worse |

  So in three of the four a small `get` waits longer than with response threads only. We accept that,
  because the reading thread saves 9 to 14% processor time for each `get` and `put` with 32 callers.
- **Wait awake only while responses come close together.** A thread that waits awake uses its processor
  all the time. That is a waste when little arrives. With only 25,000 calls per second (5 rounds):

  | What a response thread does when it has no more work | processor time per call |
  |---|---|
  | always waits awake for 100 µs before it sleeps | 179 µs |
  | **waits awake only if its last responses came less than 10 µs apart** | 100 µs |
  | sleeps at once | 100 µs |

  So with little load our rule costs no more than to sleep at once. Under load the wait has a use: on
  a host whose [clock follows the load](README.md#appendix-terms), a client without it makes 9% fewer calls with 32 callers. On a host
  with a constant clock the wait costs 2 to 4% more processor time.
- **The reading thread tries to take the delivery back, and keeps it if it is at most 75% busy.** Without
  these tries one busy moment of 100 ms could hand the delivery to a response thread until the load
  falls: in an application perhaps for hours, in our tests until the test run ends after some seconds.
  That thread then waits awake between the responses and uses up to a whole hardware thread. This
  "stuck" state came by itself in 14 of 150 test runs of `set` with 32 callers on one host and in 4 of 80
  on another. To compare, we caused one busy moment on purpose, in 10 test runs on each host:

  | `set`, 32 callers | stuck to the end of the test run | processor time per call, host 1 and 2 |
  |---|---|---|
  | no tries | 19 of 20 runs | 24.6 and 25.4 µs |
  | **tries, limit 75%** | 0 of 20 | 20.8 and 22.0 µs |
  | tries, limit 65% | 0 of 20 | 20.8 and 22.3 µs |

  65% was no better: `get` with 8 callers and 64 in flight shows no difference outside the
  [spread](measurements.md#method) between the two limits (20 rounds).

  The tries do not prevent the stuck state, they end it: after about a second when we caused it, after 1
  to 5 seconds in the 7 of 80 normal runs where it came by itself. In the mean over all normal runs the
  processor time per call is the same with and without the tries, within the spread: the stuck state is
  too rare to show in the mean.

  In calls we found no loss that both hosts confirm (13 loads on all 40 hardware threads, 13 on 8,
  10 rounds or more). The largest one outside the spread is 2.3% on one host, near cache misses with 128
  callers on 8 hardware threads. Processor time moved by at most 3%, less than two builds can differ by their
  [layout](measurements.md#how-to-repeat-it).
- **One reading thread with up to 8 usable hardware threads.** Both settings against the Java client:
  calls per second (more is better) and processor time per call (less is better). Earlier state, CPU quota
  of 8 (5 rounds):

  | | 3 reading threads: calls | 3 reading threads: processor time | **1 reading thread: calls** | **1 reading thread: processor time** |
  |---|---|---|---|---|
  | put, 128 callers | -8% | +13% | **+3%** | **+1%** |
  | get, 32 callers | +8% | +3% | **+7%** | **-5%** |
  | get of 10 KB, 32 callers | +43% | -4% | **-4%** | **-1%** |

  Large values pay for it. In the final run, bound to 8 hardware threads, `get` of 10 KB with one reading
  thread is 39% ahead of Java. We have not measured three threads in that state. An application that
  moves them on a small machine sets `hazelcast.client.io.thread.count` to 3.

### Rejected ideas

| What we tried | Result | Why we rejected it |
|---|---|---|
| **Awake wait:** count each batch as one arrival, not each response in it | 5 to 14% fewer calls where the [clock follows the load](README.md#appendix-terms) (2 rounds), 2 to 7% fewer with a constant clock (3 rounds, inside the spread) | Batches come more than 10 µs apart even with 128 callers, so the thread never waited awake |
| **Awake wait:** a moving average of the distance between responses, not a count over 4 ms | `get`, 32 callers: 248K calls per second; our count 267K, always awake 264K (5 rounds) | The average kept crossing the limit, so the thread switched back and forth |
| **Taking the delivery back:** a try passes at up to 85% busy, not 75% | `get`, 8 callers, 64 in flight: 6% fewer calls in 16 runs, 2% (inside the spread) in 10 later rounds | Weak evidence, but at 85% the thread has hardly any time left for reading |
| **Reading:** at most 64 KB at a time from a connection, so that the others get their turn sooner | Small `get` beside large responses, median: 1,453 µs, without the limit 1,525, with response threads only 1,177 (3 rounds) | Little gain, and the lead over Java for `get` of 10 KB with 128 callers fell from 31% to 17% |
| **Large batches:** share them over several threads that are awake | Not built. With 500 blocked callers 8 to 10% of the responses come in batches above 64, in other loads at most 4% (3 runs, two hosts) | In the bursts there were never two idle threads awake to share one |
| **Batches behind a busy thread:** wake another thread, or prefer one with no work | No better p99 in the bursts (12 rounds, two hosts). On one host the second way made 3.5 to 5.2% more calls with 128 and 256 callers. Another load test disturbed part of the runs, so a gain of about 10% is not excluded | The other threads sleep in a burst, so avoiding the wait costs a wake-up. On one host it took 5.6% more processor time with 500 blocked callers (first way) and 2.7% more for `put` with 128 callers (second way) |

## Tests

`response_delivery_test` and `ResponseThreadSpinTest` set clock and counters.
`map_response_processing_test` runs against a member with four settings of the response threads and a
burst of 300 responses in one read. `CpuQuotaTest`, `IoThreadCountTest`, `UserExecutorSizeTest`.
**Missing:** a test for the order of the events of one partition. PR 29 has to bring it.

## Risks

- **The reading thread completes calls.** Nothing there may block. On master the library hands each result
  to the user executor first, so PR 17 can come before the core. Read in it what a failed call does on
  this thread, and merge #1547 before it: a `disconnected` handler can run there today.
- **PR 17 alone gains little.** On master with delivery on the reading thread, `get` and `set` take 9 to
  18% less processor time. With 32 callers they make 2 to 6% fewer calls, with 128 callers between 5% fewer
  and 3% more (10 rounds, two hosts). The calls per second grow with [PR 9](call-and-result.md#key-decisions).
- **The awake wait costs processor time to save waiting time.** It is the first part to drop if you
  do not want it. With `hazelcast.client.response.thread.spin.micros=0` it is off.
- **PR 19 was measured with write threads of their own,** so it follows PR 14. It follows PR 18 because
  one thread for both directions of TLS [is slower than master](tls.md#problem) on 8 hardware
  threads.
- **The gain of PR 29 is weak evidence:** single runs of 3 seconds, 9.6 to 7.0 µs for an event of a
  map with 4 listeners. No other pull request needs it. It waits until it is measured in several rounds
  and has the test for the order of events.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 4 | Hand the responses of one read over together and wait awake while more come | One lock and one wake-up for a read. `get` with 32 callers 233K to 277K, `put` 160K to 179K | 380 | - |
| 17 | Deliver the responses on the reading thread while it has time | One hand-over less under load: 9 to 14% less processor time with 32 callers, measured on top of the core. Before PR 9 expect less, see the risks | 320 | 4, 15 |
| 19 | Size the thread pools by the usable hardware threads | With a CPU quota of 4, 128 callers: 10 to 13% more calls for 9 to 12% less time | 175 | 14, 18 |
| 29 | Give the events that arrive together to the listeners in one task | Less work for each event. Waits for a measurement and a test, see the risks | 170 | - |
