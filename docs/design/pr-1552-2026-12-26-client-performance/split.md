# The split into pull requests

37 pull requests with about 18,200 changed lines of product code. Tests come on top, about two lines for
each three. The numbers give the order of merging.

**All sizes are estimates.** We gave each line of the final difference to the commit that wrote it,
and each commit to a pull request. Lines that a later one replaces are not in the sum, so a pull
request can have up to a third more: the method said 259 lines for PR 1, and the branch that we built
has 340. A plain diff of the whole branch against master gives 19,976 product and 15,894 test lines. It
also holds the open fixes (about 1,200 product lines) and three parts that we [leave out](#left-out)
(about 300).

## The order

```mermaid
flowchart LR
    subgraph core["core"]
        direction LR
        c1["1 request"] --> c9["9 result"]:::big --> c10["10 decode<br/>late"] --> c11["11 get_all"]
        c10 --> c12["12 then"]:::big --> c13["13 full pool"]
    end
    subgraph net["network"]
        direction LR
        n14["14 write<br/>threads"] --> n15["15 caller<br/>writes"] --> n16["16 gather"]
        n15 --> n17["17 reading thread<br/>delivers"]
        n15 --> n18["18 TLS"]:::big --> n19["19 thread counts"]
        n4["4 batches"] --> n17
    end
    subgraph structs["structures"]
        s["21 to 28"]
    end
    subgraph near["near cache"]
        k["7, 8, then 30 to 35"]
    end
    c1 --> n14
    c1 --> m20["20 shared<br/>memory"]
    c11 --> n16
    c12 --> structs
    c12 --> near
    classDef big stroke-width:3px
```

*What has to come before what? Main lines only, the table has all needs. A thick border marks a pull
request that needs the most careful review. PR 24 and 25 need only PR 10. PR 22 and 36 also wait for
PR 20. PR 2, 3, 5, 6, 29, 36 and 37 are not in the picture.*

| PR | Title | Product lines | Needs | Open fixes first | Topic |
|---|---|---|---|---|---|
| 1 | Keep the request and the state of a call inside its invocation | 340 | - | - | [call](call-and-result.md) |
| 2 | Build and read messages with fewer blocks | 350 | - | - | [memory](memory.md) |
| 3 | Write and read serialized objects with less work | 890 | - | - | [values](reading-values.md) |
| 4 | Hand the responses of one read over together and wait awake while more come | 380 | - | - | [responses](delivering-responses.md) |
| 5 | Pipeline calls without a thread for each call | 160 | - | - | [values](reading-values.md) |
| 6 | Share the lock of the CP session manager between readers | 130 | - | #1516, #1546 | [structures](structures.md) |
| 7 | Write less to shared memory when the near cache has the value | 190 | - | - | [near cache](near-cache.md) |
| 8 | Add a hash map that threads read without a lock | 850 | - | - | [near cache](near-cache.md) |
| 9 | Complete a call without a second thread | 995 | 1 | #1511, #1512, #1531, #1532 | [call](call-and-result.md) |
| 10 | Read a value in the response, on the thread that asks for it | 430 | 9 | #1536 | [values](reading-values.md) |
| 11 | Collect the responses of get_all and put_all without a thread for each call | 300 | 10 | #1536 | [values](reading-values.md) |
| 12 | Run a continuation without a launch policy on the user executor | 850 | 10 | #1537, #1538 | [continuations](continuations.md) |
| 13 | Keep the client working when all user threads wait | 360 | 12 | #1518, #1537, #1538, #1548 | [continuations](continuations.md) |
| 14 | Write to a connection on another thread than the one that reads it | 465 | 1 | #1534 | [writing](writing-requests.md) |
| 15 | Write a request on the calling thread while the client is not busy | 345 | 14 | - | [writing](writing-requests.md) |
| 16 | Gather requests before they are sent | 425 | 11, 15 | - | [writing](writing-requests.md) |
| 17 | Deliver the responses on the reading thread while it has time | 320 | 4, 15 | #1547 | [responses](delivering-responses.md) |
| 18 | Read and write a TLS connection on two threads | 720 | 15 | - | [TLS](tls.md) |
| 19 | Size the thread pools by the usable hardware threads | 175 | 14, 18 | - | [responses](delivering-responses.md) |
| 20 | Start a call without writing to memory that all callers write | 705 | 1 | #1512, #1531, #1539 | [memory](memory.md) |
| 21 | Read collections, ringbuffers and map views where the caller asks | 840 | 11, 12 | #1520, #1538, #1543 | [values](reading-values.md) |
| 22 | Read a SQL result where the caller asks for it, with fewer allocations | 930 | 12, 20 | #1509, #1510, #1513, #1514, #1535, #1538, #1539 | [values](reading-values.md) |
| 23 | Read the results of a transaction where the caller asks | 215 | 21 | #1506, #1532 | [values](reading-values.md) |
| 24 | Complete the calls of the executor service where the response arrives | 140 | 10 | #1544, #1545 | [structures](structures.md) |
| 25 | Complete the calls of the CP atomics and the latch where the response arrives | 555 | 10 | #1523, #1528, #1537 | [structures](structures.md) |
| 26 | Handle the responses of a PN counter where they arrive | 850 | 12 | #1532, #1538, #1544 | [structures](structures.md) |
| 27 | Handle the responses of the fenced lock and the semaphore where they arrive | 760 | 6, 26 | #1516, #1523, #1538, #1541, #1542 | [structures](structures.md) |
| 28 | Hand a batch of flake ids to the waiting callers directly | 290 | 12 | #1522, #1532 | [structures](structures.md) |
| 29 | Give the events that arrive together to the listeners in one task | 170 | - | #1529 | [responses](delivering-responses.md) |
| 30 | Keep the near cache in a map that is read without a lock | 1,080 | 7, 8 | #1521, #1524 | [near cache](near-cache.md) |
| 31 | Answer a hit of the near cache without a continuation | 340 | 12, 30 | #1527 | [near cache](near-cache.md) |
| 32 | Fill the near cache where the response arrives | 630 | 31 | #1525, #1527 | [near cache](near-cache.md) |
| 33 | Let a near cached get_all fill the near cache where the responses arrive | 350 | 11, 32 | #1507 | [near cache](near-cache.md) |
| 34 | Remove written keys from the near cache without a user thread | 570 | 32 | #1527 | [near cache](near-cache.md) |
| 35 | Read a replicated map as a map is read | 245 | 21, 34 | #1529, #1532, #1540 | [near cache](near-cache.md) |
| 36 | Give a thread the same future again for an object that exists | 415 | 8, 12, 20 | #1515, #1534, #1549 | [memory](memory.md) |
| 37 | Hand the memory of a call back to the thread that made it | 530 | 9 | - | [memory](memory.md) |

## Rules of the split

1. **Master stays releasable after each one, and each has a reason to be merged alone:** a measured
   gain, a fix, or a class with a clear contract and tests. PR 1 and 8 are the base of later ones
   and show little gain alone.
2. **Neighbours share one** if they change the same area, follow each other, and one measurement judges
   them.
3. **About 1,000 lines by this estimate is the upper end,** and above 600 there is a reason: removed or
   moved lines (3, 22, 32, and 30, where map, store and eviction also share one interface), one change
   repeated (21), or a class that means nothing without its user (8, 9, 12, 18, 26). PR 20 and 27 hold
   parts that could stand alone: 20 because one measurement judges them, 27 because the lock and the
   semaphore take the same change. With the third on top PR 9 and 30 can reach 1,300 to 1,450. If one
   does, we ask before we open it.
4. **Each one is measured on its base before it is opened.** Nearly all gains in these documents were
   measured on the branch, on top of other changes.
5. **After the last one the tree equals the branch** without the three parts below and with the open
   fixes. We check the difference.

## What can be reviewed in parallel

- **Now, without any open fix:** 1, 2, 3, 4, 5, 7, 8. With their fixes also 6 and 29.
- **One reviewer for 9, 10 and 12,** one after the other. Nothing else for that person.
- **The network side** (14 to 19) runs beside it with a second reviewer. Only 16 needs the core.
- **20 and 37** beside the core: 20 after 1, 37 after 9.
- **After 12:** 21, 24, 25, 26 and 28 side by side; 22 and 36 after 20, 23 after 21, 27 after 6 and 26.
  The near cache (30 to 35) one after the other.
- **At most six open at a time.** Many of them touch `spi.cpp`, `ClientInvocation.h`,
  `SerializingProxy.h` and `imap.h`, and each merge brings conflicts to the rest.

The longest chain has 8: 1, 9, 10, 12, 31, 32, 34, 35.

**Good places to stop and measure:** after 11 `get`, `put` and the bulk calls of a map are fast, after
21 the collections. After 19 the network side is complete.

## Open fixes that come first

The table names open pull requests of master. They repair defects that master has today, and they are
needed on their own, also for 5.7.z. Merge these first, because the most depends on them:

- #1511, #1512, #1531, #1532 for PR 9, #1536 for PR 10 and 11
- #1537, then #1538 for PR 12 and most structures
- #1534 for PR 14, #1512, #1531 and #1539 for PR 20

Some stand on each other: #1507, #1525, #1527. #1516, #1523, #1528. #1537, #1538. #1534, #1549. #1542
needs #1516 and #1538. No pull request here depends on #1550, #1551 or #1553.

#1549 touches 22 product files and meets PR 20, 36 and most structures. We decide how the two fit
together before PR 20 is opened. The branch that we measured does not contain #1539, #1541 to #1543,
#1545 to #1551 and #1553. We merged them into it for a trial. The test suite passes with both
sanitizers, and `get` and `set` execute the same number of instructions within 0.3% (counted before
#1553 was in). #1549 needed three additions there. After the fixes are in, the main loads have to be
measured again.

## Left out

- **A thread keeps its long buffers:** 1.4 to 4.3% less processor time, only for a `put` of 1 KB, measured
  before PR 37 existed.
- **The class of a portable object without a lock:** no gain in a whole call.
- **A text about allocators in the manual:** its figure is out of date.

## Questions for the reviewers

1. **Is 37 the right number,** or do you want another cut? 9 and 12 are the ones that we would not split.
2. **`then(f)` without a policy on the user executor** ([PR 12](continuations.md)): do you accept the
   risk of a blocked pool for 6.0.0?
3. **`boost::detail::shared_state`** ([PR 9](call-and-result.md)): do you accept the dependence on it?
4. **A map of our own** ([PR 8](near-cache.md)) in place of a mutex for each shard: are 51 million hits
   per second against 20 million worth 850 lines?
5. **About 16,000 marks for a near cache, not one for each partition** ([PR 33](near-cache.md)). A
   mark says that a read is under way; two keys with one mark stop each other from being kept. 10%
   writes with 128 callers gain 19 to 26%, loads that nearly always miss lose 7 to 29% and
   stay ahead of Java. Do you agree?
6. **Keep or leave out?** The awake wait in PR 4, where a response thread looks for work for up to 100
   µs before it sleeps: it costs 2 to 4% processor time with a fixed clock and saves 9% of the calls
   where the clock follows the load. With PR 17 a busy moment can keep a response thread awake for
   [some seconds](delivering-responses.md#key-decisions).
   The latch in PR 25: a call that programs make rarely. The events in PR 29: weak evidence, so it [waits](delivering-responses.md#risks) for a
   measurement in several rounds and a test.
7. **New defaults and properties** ([README](README.md#what-changes-for-an-application)): one reading
   thread with up to 8 usable hardware threads. In the final run it is ahead of Java there, also with 10
   KB (+39%); in an older series three threads were faster still with 10 KB. Is one the right default?
8. **Who reviews what?** We need one person for 9, 10 and 12, one for the network side, and somebody who
   knows memory orders for 8.
