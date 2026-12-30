# Writing requests

```mermaid
flowchart TB
    p["caller queues<br/>its request"]:::caller --> q1(["Is somebody<br/>writing already?"])
    q1 -->|"yes"| a1["that writer<br/>takes it along"]:::shared
    q1 -->|"no"| q2(["Did callers meet<br/>in the last 100 ms?"])
    q2 -->|"yes"| w1["write thread writes"]:::writing
    q2 -->|"no"| q3(["Has this caller other<br/>calls in flight?"])
    q3 -->|"yes"| w1
    q3 -->|"no"| c1["caller writes"]:::caller
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef writing fill:#96f2d7,stroke:#099268,color:#1f2328
    classDef shared fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*Which thread writes a request? One thread at a time writes to a connection. TLS follows the same
rule.*

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

- **One IO thread reads and writes.** Under load a request waits behind the responses.
- **Queueing touches three shared words** and allocates two blocks. 9.5% of the slow memory accesses
  of the callers were in the push of `boost::lockfree::queue`.
- **Too few requests in each system call.** With 128 callers one system call sent only two or
  three requests. So the client sent more and smaller TCP packets: 176,000 per second, Java 123,000.
  A `get_all` of 100 keys has about 85 requests, and each could wake the writer.

## Java client reference

[`NioOutboundPipeline`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/networking/nio/NioOutboundPipeline.java)
lets the caller write unless several threads used the client in the last 100 ms
([`ConcurrencyDetection`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/util/ConcurrencyDetection.java)).
Otherwise an output thread writes. We follow both rules. The pause, the group and the number of
write threads are ours.

## Design

- **`outbound_queue`** is a list whose head is one atomic word. A special value says that nobody
  writes. One compare-and-swap adds the request and tells the caller if it has to find a writer. The
  queue replaces the one in
  [`BaseSocket`](../../../hazelcast/include/hazelcast/client/internal/socket/BaseSocket.h).
- **`write_threads`** gives a write thread three connections before the next thread gets one, or two with
  TLS, where the writer also encrypts. There are never more write threads than reading threads, so a
  client with up to 8 usable hardware threads has one. We have not measured that with more than three
  members.
- **`concurrency_detection`** remembers for 100 ms that callers met.
- **`call_pattern`** counts the calls of a thread that it has not read yet. Such a thread leaves the
  write to the write thread, which sends several requests together. The count starts again after a
  pause of 20 µs.
- **`write_pause`** waits 8 µs if new requests are there right after a write. A connection with an
  empty queue does not pause, so a caller that is alone never waits longer. `pause_meter` turns the
  pause off if timers are late. It needs `timerfd`, so it exists on Linux only.
- **`write_group`** hands each connection all requests of one `get_all` or `put_all` at once.

The socket does not block. If it is full, the caller leaves the rest to the write thread.

```mermaid
sequenceDiagram
    participant C as Callers
    participant W as Write thread
    participant M as Member
    C->>W: request 1
    W->>M: sends 1
    C->>W: requests 2, 3
    Note over W: more are there: wait 8 µs
    C->>W: requests 4, 5, 6
    W->>M: sends 2 to 6 with one system call
```

*How does the pause save system calls?*

## Key decisions

Figures here are older series, the branch without and with the change, unless the text says otherwise.

- **One write thread for every three connections.** Calls and processor time against Java:

  | | 3 threads | 2 threads | 1 thread | Rounds |
  |---|---|---|---|---|
  | 3 members, get, 128 callers | +20%, -1% | +30%, -7% | **+27%, -17%** | 4, 40 hardware threads |
  | 3 members, put, 128 callers | +12%, -2% | +4%, -5% | **+13%, -15%** | the same |
  | 8 members, get, 32 callers | **-3%, +9%** | -10%, +9% | -20%, +7% | 2, 24 hardware threads |
  | 8 members, put, 32 callers | **0%, +5%** | -1%, -2% | -11%, -3% | the same |

  Bold is what the rule gives. The evidence for eight members is weak, and 4, 5 and more than 8 were
  not measured. On the host with 24 hardware threads the rule costs a `get` with 128 callers 9% of its
  calls with three members (3 rounds).
- **The pause.** `get` with 128 callers went from 12% to 27% ahead of Java, its processor time from 0
  to -7% (5 rounds).
- **The group.** A `get_all` of 100 keys went from 8% more processor time than Java to 7% less, at the
  same speed (5 rounds).
- **A caller with calls in flight does not write.** One thread with 32 calls went from 27% behind
  Java to 3% ahead (3 rounds).
- **A caller that is alone writes.** The evidence is weak: 25,964 to 29,274 calls per second in two
  runs on a laptop. Java does the same.

| Idea | Result | Why not |
|---|---|---|
| Callers write small requests under load | 10 to 19% fewer calls (3 rounds) | the system call costs a busy caller more than the hand-over |
| The reading thread writes small requests | 3 to 4% fewer calls (4 rounds) | it has to read |
| A second thread for each IO context | asynchronous `get` of 10 KB 20% slower (3 rounds) | more processor time on every load |
| A write thread for each connection | `set` of 10 KB with 80 callers 6 and 10% more calls, small values no difference (12 rounds, two hosts) | 9 to 22% more processor time on every load |
| The client finds the number of write threads itself | built and dropped | nothing it can measure tells a good number from a bad one |

## Tests

`outbound_queue_test` (order, one writer at a time), `write_threads_test`,
`unwritten_requests_test` (a closed socket frees the requests that it has not written),
`concurrency_detection_test`, `call_pattern_test`, `pause_meter_test` and `write_pause_test`. The
tests set the clock themselves.

## Risks

- **A close can meet a write.** Look at `close_mutex_` in PR 14.
- **A thread of the application writes to the socket.** Look at a socket that takes only a part of the
  request in PR 15.
- **Bulk writes.** With one write thread `put_all` of 100 entries loses 11% of its calls and a `put` of
  10 KB 5%. Both stay ahead of Java (4 rounds).

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 14 | Write to a connection on another thread than the one that reads it | Write threads, and the queue that hands requests to them. Asynchronous `put` of 10 KB: 12 to 19% more calls | 465 | 1 |
| 15 | Write a request on the calling thread while the client is not busy | A lone caller saves a thread switch | 345 | 14 |
| 16 | Gather requests before they are sent | The pause, the group and `call_pattern`: fewer system calls | 425 | 11, 15 |
