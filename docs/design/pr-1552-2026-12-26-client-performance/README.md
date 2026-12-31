# Client performance: design and plan

**Date:** 2026-12-26 \
**Status:** Draft for review, documents only \
**Release:** 6.0.0 \
**Ticket:** CTT-1674 \
**Builds on:** [#1410](../pr-1410-2026-03-05-cpp-io-thread-count-design.md) and
[#1412](../pr-1412-2026-03-05-cpp-io-pipeline-sync-to-java-design.md)

The C++ client of master is slower than the Java client on nearly every load that we measured, and
it uses about three times the processor time for each call. We wrote and measured a set of changes
on a branch. It is ahead of Java on most loads and uses less processor time. This pull request asks
you to agree on two things before any code comes: the design, and the way we split it into
[37 pull requests](split.md).

## Problem

32 threads read a map in a loop, `map->get<int, std::string>(key).get()`. Master makes 32% fewer
calls per second than Java and needs 2.8 times the processor time for each. With 128 threads it
reaches 38% of Java's throughput.

We found four causes. Each has a measurement behind it.

| Cause | Evidence | Topic |
|---|---|---|
| Too many thread switches: the response of one `get` passes through three threads of the client before the caller has its value | A prototype without them made 108K calls per second instead of 71K. Without the hand-over to the user executor alone it was no faster (one run on a laptop) | [Call and result](call-and-result.md), [responses](delivering-responses.md) |
| A new thread for some calls: `then(f)` without a policy, `get_all`, `put_all` | `get_all` of 10 keys: 20% of Java's throughput, 7 times its processor time | [Continuations](continuations.md), [reading values](reading-values.md) |
| Too few requests in each system call | With 128 callers one system call sends only two or three requests. So the client sends more and smaller TCP packets: 176K per second, Java 123K | [Writing requests](writing-requests.md) |
| Memory costs: all threads update the same reference counts, and memory that one thread allocates is freed by another | A test build without the shared reference counts made 12% more asynchronous calls | [Memory](memory.md) |

## Result

Each cell has the change in calls per second, then in processor time per call. We measured on two different
machines with the same processors, 40 hardware threads each. On the first one the client may use all 40, on
the second one it is bound to 8, [on 8 separate cores](measurements.md#hardware-threads-and-cores). The
[terms](#appendix-terms) say what a hardware thread and a caller are. Medians of 5 rounds, 3 members, values
of 512 bytes. [measurements.md](measurements.md#method) has the method, a check that the two machines are
comparable, and more loads.

| Load: calls, time per call | 40 hardware threads: against master | 40 hardware threads: against Java | 8 hardware threads: against master | 8 hardware threads: against Java |
|---|---|---|---|---|
| get, 32 callers | +53%, -72% | +4%, -22% | +112%, -68% | +14%, -10% |
| put, 32 callers | +37%, -68% | +5%, -25% | +56%, -63% | +6%, -8% |
| get, 128 callers | +223%, -74% | +22%, -14% | +256%, -72% | +16%, -6% |
| put, 128 callers | +194%, -71% | +12%, -13% | +197%, -71% | +6%, -4% |
| get of 10 KB, 32 callers | +74%, -82% | +9%, -29% | +190%, -81% | +39%, -22% |
| get_all of 10 keys, 32 callers | +389%, -89% | -1%, -19% | +615%, -89% | +17%, -15% |
| `get(k).then(f).get()`, 32 callers | +688%, -92% | +22%, -58% | +598%, -88% | +52%, -41% |

At a fixed 25,000 `get` calls per second the client needs 51 to 55% less time per call than master and 33
to 35% less than Java.

Over all 106 loads the median against Java is +7% calls and -22% processor time with 40 hardware
threads, and +10% and -12% with 8. No load is behind master by more than the spread of its rounds.

```mermaid
%%{init: {"xyChart": {"width": 760, "height": 460}, "themeVariables": {"xyChart": {"plotColorPalette": "#8c959f, #f08c00, #2da44e"}}}}%%
%% -18 hides the bar: each client has its own color, and Mermaid draws a short bar for 0
xychart-beta horizontal
  title "Calls per second in thousands (longer is better)"
  x-axis ["get, 32 callers: master 207", "Java 304", "this design 317", "put, 32 callers: master 149", "Java 193", "this design 203", "get, 128 callers: master 248", "Java 657", "this design 803", "put, 128 callers: master 170", "Java 443", "this design 498"]
  y-axis 0 --> 900
  bar [207, -18, -18, 149, -18, -18, 248, -18, -18, 170, -18, -18]
  bar [-18, 304, -18, -18, 193, -18, -18, 657, -18, -18, 443, -18]
  bar [-18, -18, 317, -18, -18, 203, -18, -18, 803, -18, -18, 498]
```

*How many calls does each client make? Three bars for each load: grey is the C++ client of master, orange
is the Java client, green is the C++ client with this design. First machine, 40 hardware threads,
medians of 5 rounds. [measurements.md](measurements.md#final-figures) has more loads.*

## The way of a call, before and now

```mermaid
%%{init: {"themeVariables": {"fontSize": "20px"}, "flowchart": {"nodeSpacing": 30, "rankSpacing": 50, "subGraphTitleMargin": {"top": 5, "bottom": 25}}}}%%
flowchart TB
    subgraph after["this design: two hand-overs"]
        c3["caller"]:::caller -->|"1"| w1["write thread"]:::writing
        w1 --> m2["member"]:::other
        m2 --> rd["reading thread"]:::reading
        rd ---->|"2"| c4["caller decodes<br/>the value"]:::caller
    end
    subgraph before["master: four hand-overs"]
        c1["caller"]:::caller -->|"1"| io1["IO thread writes"]:::reading
        io1 --> m1["member"]:::other
        m1 --> io2["IO thread reads"]:::reading
        io2 -->|"2"| r1["response thread"]:::response
        r1 -->|"3"| e1["user executor"]:::executor
        e1 -->|"4"| c2["caller has<br/>the value"]:::caller
    end
    %% These hidden links keep the same steps of both sides on the same row
    c3 ~~~ io1
    e1 ~~~ c4
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef writing fill:#96f2d7,stroke:#099268,color:#1f2328
    classDef response fill:#eebefa,stroke:#9c36b5,color:#1f2328
    classDef executor fill:#ffec99,stroke:#f08c00,color:#1f2328
    classDef other fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*How many threads does a `get` pass through? The same steps are on the same row; the long arrow on the right
skips the two threads that a `get` no longer needs. A numbered arrow is a hand-over: one thread queues work
and wakes another one. This is the usual case under load. A caller that is alone writes itself and saves
arrow 1. A busy reading thread hands over to a response thread, one arrow more.*

The reading thread never runs a deserializer or a continuation of the application. A few other handlers of
the application can still run there, see the [risks](#risks). The client's own bookkeeping, such as the count
for `hazelcast.client.max.concurrent.invocations`, does not block. It runs directly on the thread that
delivers the response, before the caller gets its result.

These names hold in all documents. "Usable" hardware threads are those that the client process may use, see the
[terms](#appendix-terms):

| Thread | What it does | How many |
|---|---|---|
| caller | Thread of the application that calls the client | yours |
| reading thread | Reads the responses of its connections; #1410 calls it IO thread | 1 or 3, see "number of reading threads" below |
| write thread (new) | Sends the requests of its connections | 1 for every 3 connections, 1 for every 2 with TLS; never more than reading threads |
| response thread | Helps a reading thread that is busy | 4 |
| user executor | Pool for continuations | 2 for each usable hardware thread, at least 8 |

- **Number of reading threads:** by default the client starts 3. It starts only 1 in two cases: if it may use
  8 hardware threads or fewer, or if smart routing is off, because it then has a connection to one member
  only. `hazelcast.client.io.thread.count` sets another number.
- **Awake wait:** a response thread looks for more work for a moment before it sleeps.
- **Mark:** a note that a read of a near cache key is under way. Without its mark a value is not kept.
- **Before and after:** results of the finished design come from one final run, or from a later one with
  the same method where the table says so, and compare it with master and Java. A figure for a single
  change is older and compares the branch without and with it, unless the text names master.

## Java client reference

We took the structure from the Java client: the caller writes when it is alone, input and output
have threads of their own, the caller decodes. The design differs from Java in four main points, each
because a measurement asked for it:

- The reading thread also delivers under load.
- The write thread waits 8 µs to gather requests.
- One write thread serves three connections.
- A caller that waits for its continuation runs it.

There are smaller differences too. For example, with [flake ids](structures.md#key-decisions) every waiting
caller gets its id at once, while Java gives most ids to the threads that are already running. The topic
documents describe these differences. Their section "Java client reference" links the Java classes that we
compared with.

## Key decisions

1. **The result of a call is the shared state of the caller's future.** The reading thread
   completes it and wakes the caller. A call needs no continuation inside the library.
   `delete_entry` with 128 callers was 65% behind Java on master and is 18% ahead now.
   *Rejected:* a future type of our own. It costs the same at run time and changes every public
   signature. *Price:* we depend on `boost::detail::shared_state`.
   [Call and result](call-and-result.md)
2. **The caller decodes the value.** A deserializer runs in `get()`, on the thread that wants the
   value. *Rejected:* decoding on a client thread, which costs a hand-over and blocks that thread
   if a serializer waits. [Reading values](reading-values.md)
3. **The caller writes only when it is alone.** Under load a write thread gathers requests.
   *Rejected:* callers write small requests themselves under load; 10 to 19% fewer calls.
   [Writing requests](writing-requests.md)
4. **One write thread for every three connections.** In the series that
   decided it, a `get` with 128 callers and three members needed 17% less processor time than Java, and
   1% less with a thread for each connection.
   *Rejected:* one thread for all; with eight members it was up to 20% behind Java.
   [Writing requests](writing-requests.md)
5. **The reading thread hands the first 16 responses of each read to their callers itself.** One read from
   a socket can bring hundreds of responses. The reading thread gives the first 16 straight to their
   callers and passes the rest to a response thread, so its other connections do not wait too long. If it
   is more than 85% busy, the response threads deliver all of them. Compared with response threads only,
   this saves 9 to 14% processor time with 32 callers. The price: a small call beside bursts of others
   waits 11 to 17% longer at the 99th percentile in [three of the four loads](delivering-responses.md#key-decisions)
   that we put beside it. *Rejected:* no limit; such a call then waits up to four times as long.
   [Responses](delivering-responses.md)
6. **`then(f)` without a policy runs on the user executor, or on the caller that waits for it.**
   With 32 callers `then(f)` reaches 122% of Java's throughput, on master 16%. *Rejected:* a new
   thread for each, as Boost does. *Price:* continuations that wait for each other can block the
   pool. [Continuations](continuations.md)
7. **A hit in the near cache takes no lock and writes almost no memory that other callers use.** So
   callers hardly slow each other down: 60 million hits per second with 32 callers; master has 1.1
   million, Java 47. *Rejected:* a mutex for each of 128 shards. It gave 20 million where the first form
   of this map gave 51. *Price:* a map of our own. [Near cache](near-cache.md)
8. **One connection for each member stays.** A second one gave 2 to 3% more calls with 512 bytes and 28%
   more writes of 10 KB (2 rounds), and costs every member a socket and its buffers for each client.
   Java has one by default too.

## What changes for an application

- **Compile again.** Classes in installed headers have another layout.
- **`then(f)` without a policy** no longer gets a thread of its own. Give a continuation that
  blocks `boost::launch::async`. [Which calls need care](continuations.md#what-an-application-has-to-know).
- **A continuation can run on the thread that calls `get()`** and sees its locks and
  `thread_local` data.
- **Read or drop your futures.** A future that is ready but not read keeps the request and the response
  of its call, and so does a `shared_future`. On master the request is freed when the call ends. 100,000
  unread futures of `put` calls with 10 KB hold about 2.2 GB, on master 1 GB. After `get()` a
  `boost::future` [holds hardly anything](call-and-result.md#key-decisions).
- **Exceptions of a deserializer** come from `get()`. A future that is read after its client was
  destroyed throws `hazelcast_client_not_active`.
- **Properties and defaults:**

  | `hazelcast.client.` ... | Default | Meaning |
  |---|---|---|
  | `io.thread.count` | -1, was 3 | number of reading threads; -1 lets the client choose [1 or 3](#the-way-of-a-call-before-and-now) |
  | `response.thread.count` | 4, was 2 | 0: the reading thread delivers all responses |
  | `response.thread.dynamic` | true, new | false: response threads deliver all responses, as on master |
  | `response.thread.spin.micros` | -1, new | length of the awake wait; -1 is 100, or 0 with up to 4 usable hardware threads |
  | `concurrent.window.ms` | 100, new | for advanced use, as in Java: how long the client counts as used by several threads after it noticed that. Change it only if you measured your own load. Not built yet |
  | `io.write.through` | true, new | as in Java; false: a caller never writes its request itself. Not built yet |

- **The user executor** counts the [usable hardware threads](#appendix-terms) and no longer all of the
  host.
- **`get_all` and `put_all` at the call limit.** With `hazelcast.client.max.concurrent.invocations`
  and no backoff timeout, a call that needs more requests than the limit always fails. Java has the
  same rule.
- **TLS** needs OpenSSL 1.1.0 or later.
- **A `hazelcast_client` can be moved.** The source is empty afterwards; before, it was a copy.
  This comes with the open fix #1534.

## What is still slower than Java

| Load | Against Java | Why it stays |
|---|---|---|
| `get` and `put`, 128 callers, on an older host with 24 hardware threads | 5 to 6% fewer calls, 10% more processor time. With 32 callers 3 to 9% more calls for 22% less | [The clock](measurements.md#behind-java) of that host follows the load. C++ needs 12 to 15% fewer cycles for a call, so it gets a slower clock. At an equal, high clock it uses 2 to 18% less time, and is still about 3% behind in `get` |
| `pn_counter::get()`, 32 callers, 40 hardware threads | 8 to 16% fewer calls for 12 to 22% less processor time | Mostly the member: its queue for client calls. With 8 threads there instead of 40, Java is 34% and C++ 49% faster, and the two are equally fast. The median call is as fast as in Java, the slow calls are slower. Why the queue stalls more often for C++ is not known |
| `set` of 10 KB, 80 callers | 4 to 5% fewer calls for 28% less processor time | More write threads close it, for 9 to 22% more processor time [on every load](writing-requests.md#key-decisions) |
| `get_map()` of a map that exists | 99 million per second with 32 callers, Java 293 | The mutex in `boost::shared_future::get()`. Another return type would change the public API. Keep the map in a variable |
| Flake ids, 32 callers that never pause | 13% more ids per second, for more than 5 times the processor time | [On purpose](structures.md#key-decisions): every waiting caller is served at once |

Loads on a topic, list, set or ringbuffer with many callers scatter by up to a third with either client. They go
to one member, and [where its threads run](measurements.md#behind-java) decides.

All loads that are behind: [measurements.md](measurements.md#behind-java).

## Tests

Every topic names its tests. The suite of about 1,700 tests passes on the branch with
AddressSanitizer and ThreadSanitizer. ThreadSanitizer reports a few races in the reference counting
of `std::exception_ptr`, a kind that master has too. All 31 CI jobs pass on Linux, Windows
and macOS.
Stress programs made 61.6 million calls against real members while clients shut down and members
were killed; no call hung, was lost or ran twice. That run is of an earlier state of the branch.

## Risks

| Risk | What limits it |
|---|---|
| A new Boost version changes `boost::detail::shared_state` | One header uses it. The open fix #1511 adds a nightly build with Boost 1.93. We tested 1.83, 1.90 and 1.93 |
| One reading thread serves several connections. If code on it blocks, for example waits for a lock or for another call, the client reads no response from any of these connections until that code returns | *Code of the application:* continuations and deserializers never run there. By default they run on the caller that waits for the result or on the user executor ([details](continuations.md)). Three things can still run on the reading thread: a log handler, the destructor of a value whose future the application has dropped, and the `disconnected` handler of a lifecycle listener, until #1547 is merged. *Code of the client:* it must not block there. Nothing enforces this rule; only review and tests check it |
| Continuations that wait for each other block the user executor | At least 8 threads, a warning in the log after 5 seconds, `boost::launch::async`, the manual |
| Values such as the pause of 8 µs, 16 responses for each read, 85% for a busy reading thread and 3 connections for each write thread come from our hosts | The pause turns itself off with late timers. The others are constants |
| More code: queues, meters, tables, a map | Each part has unit tests without a member. A part that does not pay for itself can be left out, see [split.md](split.md) |
| A response thread stays awake after a busy moment and uses up to one whole hardware thread | The reading thread [tries to take the work back](delivering-responses.md#key-decisions) after a second. The state still begins, in about 1 of 10 to 20 runs of `set` with 32 callers. It then lasted 1 to 5 seconds, not to the end of the run |
| Something goes wrong in production | `response.thread.dynamic=false` gives the responses back to the response threads, `boost::launch::async` gives a continuation its own thread, both as on master. The write path and the near cache have no switch |
| Only on Linux: the sleep on a futex, the 8 µs pause, the count of usable hardware threads by affinity and quota, the end of the awake wait on a full host | Other systems use the condition variable, no pause, all hardware threads of the host. Where a system does not tell the processor time of a thread, response threads deliver under load |
| Speed on ARM, Windows and virtual machines | Not measured |

## How to read and review

New classes exist only on the branch. We write their names in code font without a link; the files
come with the pull requests. Links lead to files of master. The draft #1533 builds the whole branch in
the CI; look there for the code, but do not review it there.

| Document | Read it if you review |
|---|---|
| [split.md](split.md) | the plan: order, sizes, open fixes, questions. **Everyone**, at least the [questions](split.md#questions-for-the-reviewers) |
| [call-and-result.md](call-and-result.md) | the core. Read this first |
| [writing-requests.md](writing-requests.md) | sockets, write threads |
| [delivering-responses.md](delivering-responses.md) | response threads, thread counts, events |
| [continuations.md](continuations.md) | `then()`, the user executor, public behaviour |
| [reading-values.md](reading-values.md) | bulk calls, collections, SQL, transactions, serialization |
| [structures.md](structures.md) | CP, PN counter, flake ids, executor service |
| [near-cache.md](near-cache.md) | near cache, replicated map |
| [tls.md](tls.md) | TLS |
| [memory.md](memory.md) | allocations, shared memory, `get_map()` |
| [measurements.md](measurements.md) | the figures |

## Appendix: terms

| Term | Meaning |
|---|---|
| processor | The chip in a socket. Our test machines have two. In "processor time" it is the time that the threads of the client process run |
| core | A physical core of a processor |
| hardware thread | What Linux calls a CPU: it runs one software thread at a time. A core has one or two, see [the test machines](measurements.md#hardware-threads-and-cores) |
| usable hardware threads | Those that the client process may use. On Linux: the number in its CPU affinity (`taskset`, cpuset), or the CPU quota of its control group, rounded up, if that is smaller. On other systems: all of the host |
| software thread | A thread that a program opens, for example with `std::thread`. There can be many more of them than hardware threads; the operating system shares the hardware threads among them |
| shared memory word, shared memory words | A small piece of memory, 8 bytes or less, that several threads write, for example a counter or a pointer. It is like one pen that many people share: writing takes a moment, passing the pen around takes most of the time. The "pen" is the cache line, the 64 bytes around the word. Only the core that has it can write, so it moves from core to core and the others wait, although there is no lock |
| clock that follows the load | The clock is the speed of a processor in GHz. On our older host the system lowers it when a hardware thread has little to do, to save power, and raises it when it is busy. So a thread that sleeps often runs slower after it wakes up. On a host with a fixed or constant clock the speed stays the same |
| caller | A software thread of the application that calls the client. "128 callers" are 128 such threads. The threads of the client come on top |
