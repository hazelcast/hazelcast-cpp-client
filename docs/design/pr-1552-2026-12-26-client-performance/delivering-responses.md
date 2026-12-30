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

*Which thread gives a response to its caller? Responses that change many near cache keys always go to
a response thread.*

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
  3 input threads, or 1 with at most 8 usable hardware threads (`availableProcessors()`). We follow it.

## Design

- **`response_delivery`** compares the processor time of the reading thread with the clock every
  100 ms. Above 85% the response threads take over. The reading thread gets the work back when the
  responses per second fall below 70% of the number at the change.
- **It tries again.** A steady load hardly ever falls below 70%, so one busy moment could hand the work
  over for the rest of the run. After a second the reading thread takes the work back for 100 ms, and
  keeps it if it needs at most 75% of a processor. If not, or if it is soon busy again, the next try
  comes after 2 seconds, then 4, up to a minute. A failed try costs a few percent of the calls in its
  100 ms, up to 17% for near cache misses.
- **A batch for one thread.** What the reading thread leaves over goes to one response thread at the
  end of the read, with one lock and at most one wake-up.
  [`ClientResponseHandler`](../../../hazelcast/include/hazelcast/client/spi/impl/ClientResponseHandler.h)
  prefers a thread that is awake.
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
  would wait for them.

  | Limit | get, 32 callers: time per call | small get beside bursts of 500 calls: p99 |
  |---|---|---|
  | response threads only | 18.6 µs | 896 µs |
  | 8 | 17.1 µs | 709 µs |
  | **16** | 16.6 µs | 801 µs |
  | 32 | 16.6 µs | 1,036 µs |
  | none | 16.4 µs | 2,964 µs |

  (4 rounds on the left, 6 runs on another host on the right.) 8 and 16 are close.
  The table shows the one of four patterns where 16 beats response threads only. In the others it is 11
  to 17% worse: 568 against 512 µs beside 500 blocked callers, 708 against 604 beside 2,000 asynchronous
  calls, 1,830 against 1,643 beside 2,000 calls with a continuation. We accept that for 9 to 14% less
  processor time.
- **Wait awake only while responses come close together.** At 25,000 calls per second a fixed wait
  costs 179 µs for each call, the rule 100 µs, no wait 100 µs (5 rounds). Where the clock follows the
  load, a client without the wait loses 9% of its calls with 32 callers. With a constant clock the wait
  costs 2 to 4% processor time.
- **Try again, at 75%.** Without the tries one busy window of 100 ms can leave a response thread awake
  until the end of the run. An awake thread showed up in 14 of 150 runs of `set` with 32 callers on one
  host and in 4 of 80 on another. With such a window made on purpose, 10 runs on each host:

  | `set`, 32 callers | awake to the end | processor time per call, host 1 and 2 |
  |---|---|---|
  | no tries | 19 of 20 runs | 24.6 and 25.4 µs |
  | **tries, limit 75%** | 0 of 20 | 20.8 and 22.0 µs |
  | tries, limit 65% | 0 of 20 | 20.8 and 22.3 µs |

  65% was no better: `get` with 8 callers and 64 in flight is level at both limits (20 rounds).

  The tries do not prevent the state, they end it: after about a second when we made it on purpose,
  after 1 to 5 seconds in the 7 of 80 normal runs where it came by itself. In the mean over all normal
  runs the time per call is level.

  In calls we found no loss that both hosts confirm (13 loads on all 40 hardware threads, 13 on 8,
  10 rounds or more). The largest one outside the spread is 2.3% on one host, near cache misses with 128
  callers on 8 hardware threads. Processor time moved by at most 3%, less than two builds can differ by their
  [layout](measurements.md#how-to-repeat-it).
- **One reading thread with up to 8 usable hardware threads.** Calls and time against Java, earlier state,
  CPU quota of 8 (5 rounds):

  | | 3 reading threads | 1 reading thread |
  |---|---|---|
  | put, 128 callers | -8%, +13% | **+3%, +1%** |
  | get, 32 callers | +8%, +3% | **+7%, -5%** |
  | get of 10 KB, 32 callers | +43%, -4% | **-4%, -1%** |

  Large values pay for it. In the final run, bound to 8 hardware threads, `get` of 10 KB with one reading
  thread is 39% ahead of Java. We have not measured three threads in that state. An application that
  moves them on a small machine sets `hazelcast.client.io.thread.count` to 3.

| Idea | Result | Why not |
|---|---|---|
| The awake wait counts hand-overs, not responses | 5 to 14% fewer calls (2 rounds) | it never switched on |
| A try passes at 85%, the limit for handing over | `get` with 8 callers and 64 in flight: 6% fewer calls in 16 runs, 2% (inside the spread) in 10 later rounds | weak evidence. Just below 85% hardly any time is left for reading, so we took the lower limit |
| A moving average in place of counting over 4 ms | 254K where the fixed wait has 270K | it jumps around the limit |
| A limit of 64 KB for each read | `get` of 10 KB: lead over Java down from 31% to 17% (3 rounds) | did not protect the other connections |

## Tests

`response_delivery_test` and `ResponseThreadSpinTest` set clock and counters.
`map_response_processing_test` runs against a member with four settings of the response threads and a
burst of 300 responses in one read. `CpuQuotaTest`, `IoThreadCountTest`, `UserExecutorSizeTest`.
**Missing:** a test for the order of the events of one partition. PR 29 has to bring it.

## Risks

- **The reading thread completes calls.** Nothing there may block. On master the library hands each result
  to the user executor first, so PR 17 can come before the core. Read in it what a failed call does on
  this thread, and merge #1547 before it: a `disconnected` handler can run there today.
- **The awake wait costs processor time to save waiting time.** It is the first part to drop if you
  do not want it. With `hazelcast.client.response.thread.spin.micros=0` it is off.
- **PR 19 was measured with write threads of their own,** so it follows PR 14. It follows PR 18 because
  one thread for both directions of TLS [is slower than master](tls.md#problem) on 8 hardware
  threads.
- **The gain of PR 29 is weak evidence:** single runs of 3 seconds, 9.6 to 7.0 µs for an event of a
  map with 4 listeners.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 4 | Hand the responses of one read over together and wait awake while more come | One lock and one wake-up for a read. `get` with 32 callers 233K to 277K, `put` 160K to 179K | 380 | - |
| 17 | Deliver the responses on the reading thread while it has time | One hand-over less under load: 9 to 14% less processor time with 32 callers, measured on top of the core; before PR 9 expect less | 320 | 4, 15 |
| 19 | Size the thread pools by the usable hardware threads | With a CPU quota of 4, 128 callers: 10 to 13% more calls for 9 to 12% less time | 175 | 14, 18 |
| 29 | Give the events that arrive together to the listeners in one task | Less work for each event | 170 | - |
