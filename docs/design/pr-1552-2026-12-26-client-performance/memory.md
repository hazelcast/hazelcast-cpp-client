# Memory: shared memory words and memory blocks

```mermaid
flowchart LR
    subgraph before["master"]
        a1["caller 1"]:::caller --> s["one counter<br/>of the client"]:::bad
        a2["caller 2"]:::caller --> s
        a3["caller 3"]:::caller --> s
    end
    subgraph after["this design"]
        b1["caller 1"]:::caller --> t1["copy 1"]:::shared
        b2["caller 2"]:::caller --> t2["copy 2"]:::shared
        b3["caller 3"]:::caller --> t3["copy 3"]:::shared
    end
    before ~~~ after
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef bad fill:#ffc9c9,stroke:#e03131,color:#1f2328
    classDef shared fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*Why do more callers make each call slower? All of them write the same
[memory word](README.md#appendix-terms), and its cache line moves from core to core.*

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

- **Reference counts** were 20 to 30% of the callers' time in an asynchronous `get`. The expensive ones
  are on objects of the whole client. A test build without them, not safe at a shutdown, made 12% more
  calls for 11% less time.
- **The table of open calls** is one `boost::concurrent_flat_map`. 13% of the reads that hit memory just
  changed by another core were there.
- **`get_map()` for a map that exists** counts on one pointer for all threads: 77% of the samples with 32
  callers. Master makes 0.6 million such calls per second.
- **One thread allocates, another frees.** A memory block is one heap allocation. A request with only a
  key takes a block of 1 KB. The IO thread allocates each response and another thread frees it.
  After a continuation the pool thread frees what the caller allocated.

## Java client reference

Java has no reference counts, and its collector does not care which thread drops an object. It keeps
the open calls in one `ConcurrentHashMap`
([`ClientInvocationServiceImpl`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/spi/impl/ClientInvocationServiceImpl.java)).
This topic is work that C++ needs and Java does not.

## Design

- **`invocation_anchor`**: 256 objects with equal content hold what a call keeps alive (user executor,
  call ids, guard). A thread always counts on the same one.
- **Connections and partitions.** A thread uses one of 256 copies of the connections and keeps the last
  partition table. A change clears the copies.
- **`invocation_registry`**: call ids are consecutive, so `id modulo 1024` is a slot that no other recent
  call uses. An older call that still has the slot sends the new one to the map as before.
- **Ready futures.** The client keeps ready futures of a map in 64 stripes, at most 4,096, and gives them
  out again.
- **Messages.** The first 128 bytes are inside
  [`ClientMessage`](../../../hazelcast/include/hazelcast/client/protocol/ClientMessage.h),
  and new bytes are no longer filled with zeros first. A connection reads the next response into a
  message that nobody holds any more.
- **`thread_blocks`**: a pool thread that frees a call puts its memory blocks on a list of the caller,
  without a lock.

```mermaid
flowchart LR
    c["caller takes two<br/>memory blocks"]:::caller --> k["call"]:::caller
    k --> e["pool thread runs f,<br/>frees both"]:::executor
    e -->|"puts them back"| l["list of<br/>this caller"]:::caller
    l -->|"next call"| c
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef executor fill:#ffec99,stroke:#f08c00,color:#1f2328
```

*What happens to the memory of a call that a pool thread ends? It returns to its caller.*

## Key decisions

Figures here are older series, the branch without and with the change, unless the text says otherwise.

| Change | Gain | Price |
|---|---|---|
| Anchors | 8% more asynchronous calls for 7% less time (5 rounds) | 48 KB for each client |
| Copies of the connections | 2 to 5% less time together with the anchors (5 rounds) | 48 KB for each client; a pointer from the lookup lives only until the connections change |
| Table of slots | 2 to 6% less time (5 rounds) | 64 KB for each client |
| Ready futures | 98.6 million `get_map()` calls per second (10 rounds); Java 293 | up to 4.1 MB |
| Short message in the object | 25% more calls for 15% less time: 4 callers, 64 continuations each (8 rounds) | none measured outside the spread |
| Response into an old message | `put` with 32 callers 4% more calls (3 rounds); values of 1 KB with 128 callers 7 to 10% more on one host | at most 1,024 messages of up to 8 KB for each connection |
| Blocks return to their caller | 9% more calls for 15% less time: the same load (8 rounds) | `put` with 32 callers 2.7% more time; at most 131 KB for each thread |

**One idle client** on a host with 40 hardware threads uses about 0.9 MB of heap. Its process has 16.5 MB
resident and 115 threads, with a CPU quota of 4 it is 13.8 MB and 37 threads (one run each). The prices
above come on top as far as a load needs them. A near cache adds 65 KB of marks, a TLS connection [about
80 KB](tls.md#key-decisions). A later change with its own ticket lowers the number of threads.

| Idea | Result | Why not |
|---|---|---|
| Another allocator | tcmalloc: 2.8 times the asynchronous `get` calls at first, 2% once the caller owned its call | the application chooses its allocator; ownership was the cause |
| Keep 64 old messages for each connection | asynchronous `put` 392K to 305K | a `put` holds its response until its backup is there |

## Tests

`ClientMessageTest` (compares requests byte by byte), `ClientMessageBuilderTest`,
`invocation_registry_test` (100,000 ids that collide), `partition_owner_test`, `proxy_lookup_test`,
`thread_blocks_test`, `call_memory_test`.

## Risks

- **Requests are no longer filled with zeros first,** so each encoder writes all of its fields. A
  test compares the requests.
- **Bytes inside the object move with it.** A pointer from `wr_ptr` is valid until the next write. We read
  all its callers by hand.
- **PR 37 is a small allocator of our own.** Look at the end of a thread. AddressSanitizer needs marks to
  see a use of a kept block; the PR has them.
- **The shutdown.** The anchors keep the executor alive for a call. PR 20 has to fit the open fix #1549,
  which gives each object the implementation of its client. In a trial merge an object that is kept after
  the shutdown holds 250 KB of its client, on master with #1549 70 KB. The anchors, the copies of the
  connections and the table of slots are the difference.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 2 | Build and read messages with fewer blocks | No zeros first, short messages in the object, responses into old messages. The gain of the short message shows after PR 1 | 350 | - |
| 20 | Start a call without writing to memory that all callers write | Anchors, lookup of owner and connection, table of slots, choice of a member. Moves the guard of PR 10 into the anchors. One measurement judges them: processor time with 128 callers | 705 | 1 |
| 36 | Give a thread the same future again for an object that exists | `get_map()` in front of each operation: 0.6 to 98.6 million per second | 415 | 8, 12, 20 |
| 37 | Hand the memory of a call back to the thread that made it | For programs with continuations that nobody waits for | 530 | 9 |
