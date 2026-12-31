# Writing requests

```mermaid
flowchart TB
    p["caller queues<br/>its request"]:::caller --> q1(["Is somebody<br/>writing already?"])
    q1 -->|"yes"| a1["that writer<br/>takes it along"]:::shared
    q1 -->|"no"| q2(["Did several threads call at<br/>once in the last 100 ms?"])
    q2 -->|"yes"| w1["write thread writes"]:::writing
    q2 -->|"no"| q3(["Does this caller have<br/>other unread calls?"])
    q3 -->|"yes"| w1
    q3 -->|"no"| c1["caller writes"]:::caller
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef writing fill:#96f2d7,stroke:#099268,color:#1f2328
    classDef shared fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*Which thread writes a request? One thread at a time writes to a connection. TLS follows the same
rule.*

| Box | What it means |
|---|---|
| caller queues its request | The thread of the application that calls, for example, `get` puts the request into the write queue. Each connection has a queue of its own |
| Is somebody writing already? | Another thread is sending requests on this connection right now |
| that writer takes it along | The writer looks into the queue again before it stops, so it sends this request too. The caller has nothing more to do |
| Did several threads call at once in the last 100 ms? | The client notices it when a request is queued while another thread is still writing on the same connection. Then it stores one time for the whole client: "several threads call until now + 100 ms". Until that time the answer is yes on every connection. If it happens again, the time moves on. If not, the time passes and the answer is no again |
| Does this caller have other unread calls? | A call is unread until the caller calls `get()` on its future, whether the reply is there or not. A thread that starts several calls before it reads them has unread calls. More requests will probably follow. If its last call started more than 20 µs ago, the answer is no: the client forgets the older calls |
| write thread writes | A thread of the client that only sends. It can send many waiting requests with one system call |
| caller writes | The calling thread sends the request itself. This saves the switch to another thread, the fastest way for a single call |

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

```mermaid
sequenceDiagram
    participant C as Callers
    participant Q as Write queue
    participant IO as One IO thread,<br/>reads and writes
    participant M as Member
    M->>IO: many responses
    activate IO
    C->>Q: requests 1, 2
    Note over C,Q: Problem 1: all callers write<br/>the same shared memory words
    Note over Q,IO: Problem 2: 1 and 2 wait until<br/>the responses are handled
    deactivate IO
    IO->>M: system call: sends 1, 2
    C->>Q: request 3
    IO->>M: system call: sends 3
    C->>Q: requests 4, 5
    IO->>M: system call: sends 4, 5
    Note over IO,M: Problem 3: three system calls<br/>for five requests
```

*What happens on master with many callers? Compare it with [the picture of the new design](#design), where
one system call sends five requests.*

1. **Queueing touches three [shared memory words](README.md#appendix-terms)** and allocates two memory
   blocks, that is two calls of `new` for each request. 9.5% of the slow memory accesses of the callers
   were in the push of `boost::lockfree::queue`.
2. **One IO thread reads and writes.** Under load a request waits behind the responses.
3. **Too few requests in each system call.** With 128 callers one system call sent only two or
   three requests. So the client sent more and smaller TCP packets: 176,000 per second, Java 123,000.
   A `get_all` of 100 keys has about 85 requests, and each could wake the writer.

## Java client reference

[`NioOutboundPipeline`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/networking/nio/NioOutboundPipeline.java)
lets the caller write unless several threads used the client in the last 100 ms
([`ConcurrencyDetection`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/util/ConcurrencyDetection.java)).
Otherwise an output thread writes. We follow both rules. The pause, the group and the number of
write threads are ours.

## Design

- **`outbound_queue`** is a list whose head is one atomic memory word. A special value says that nobody
  writes. One compare-and-swap adds the request and tells the caller if it has to find a writer. The
  queue replaces the one in
  [`BaseSocket`](../../../hazelcast/include/hazelcast/client/internal/socket/BaseSocket.h).
- **`write_threads`** gives a write thread three connections before the next thread gets one, or two with
  TLS, where the writer also encrypts. There are never more write threads than reading threads, so a
  client with up to 8 usable hardware threads has one. We have not measured that with more than three
  members.
- **`concurrency_detection`** holds the time until which the client counts as used by several threads, see
  the table under the first picture. Threads that meet all the time move it at most once in 50 ms, so that
  they rarely write to this shared memory word. So the answer turns to no 50 to 100 ms after they last met.
  The 100 ms are fixed in the code so far. PR 15 makes them a property,
  `hazelcast.client.concurrent.window.ms`, with the name and the default of Java. They also decide
  whether [response threads](delivering-responses.md) may help.
- **`call_pattern`** counts the unread calls of each thread. A thread that has some leaves the write to the
  write thread, which sends several requests together. If a thread starts a call more than 20 µs after
  its last one, the count goes back to 0 first. Two reasons: its calls do not come close together, so there
  is nothing to gather. And a thread may never read some of its futures; without this rule it would count
  as having unread calls for ever. Only the count changes, not the older calls.
- **`write_pause`** lets requests gather, like a lift that keeps its door open for a moment. When the write
  thread has sent all it took and new requests are already in the queue, it does not send them at once. It
  leaves this connection alone for 8 µs, and then sends them with those that came in the meantime in one
  system call. The thread itself does not wait: it can serve its other connections. If the queue is
  empty after a write, there is no pause, and the next request goes out at once. So a caller that is
  alone never waits longer. The price is that a request can leave a little later, by 8 µs plus the time the
  timer is late. The pause needs `timerfd`, so it exists on Linux only.
- **`pause_meter`** protects against late timers. On a virtual machine, or a host that saves power, a
  pause of 8 µs can take many times as long, and the requests would wait for nothing. So the client
  measures how long each pause really took. If the average of the last pauses is above 32 µs, it sends
  without a pause for 1 second and then tries again, because the host may only have been busy. If the
  timers are still late, it stops for 2 seconds, then 4, up to a minute. One late pause alone does not
  turn it off. The 32 µs are three times the pause plus the time to wake up. That is reasoned, not measured,
  and we have not measured yet if `pause_meter` helps on a virtual machine.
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
  | 3 members, get, 128 callers | +20%, -1% | +30%, -7% | ✅ **+27%, -17%** | 4, 40 hardware threads |
  | 3 members, put, 128 callers | +12%, -2% | +4%, -5% | ✅ **+13%, -15%** | the same |
  | 8 members, get, 32 callers | ✅ **-3%, +9%** | -10%, +9% | -20%, +7% | 2, 24 hardware threads |
  | 8 members, put, 32 callers | ✅ **0%, +5%** | -1%, -2% | -11%, -3% | the same |

  ✅ marks the number of threads that our rule gives. The evidence for eight members is weak, and 4, 5
  and more than 8 were not measured. On the host with 24 hardware threads the rule costs a `get` with
  128 callers 9% of its calls with three members (3 rounds).

  With more than 8 usable hardware threads and 9 members or more, a client has three write threads by
  default, however many members there are. We have not measured whether that is enough for large
  clusters. `hazelcast.client.io.thread.count` raises it, together with the number of reading threads.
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
  request in PR 15. The PR also brings `hazelcast.client.io.write.through` of Java: with `false` callers
  never write, so a problem there needs no new release.
- **The window of 100 ms is taken from Java.** We did not measure other values. Callers that come in bursts
  about 100 ms apart may make the client switch back and forth. PR 15 has to bring a measurement.
- **Bulk writes.** With one write thread `put_all` of 100 entries loses 11% of its calls and a `put` of
  10 KB 5%. Both stay ahead of Java (4 rounds).

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 14 | Write to a connection on another thread than the one that reads it | Write threads, and the queue that hands requests to them. Asynchronous `put` of 10 KB: 12 to 19% more calls | 465 | 1 |
| 15 | Write a request on the calling thread while the client is not busy | A lone caller saves a thread switch. Also the properties `concurrent.window.ms` and `io.write.through`, not built yet and not in the size | 345 | 14 |
| 16 | Gather requests before they are sent | The pause, the group and `call_pattern`: fewer system calls | 425 | 11, 15 |
