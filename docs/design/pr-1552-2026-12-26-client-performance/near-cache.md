# The near cache

```mermaid
flowchart TB
    c["caller asks the<br/>near cache"]:::caller --> q1(["Is the value there?"])
    q1 -->|"yes"| h["caller has it:<br/>no lock, no request"]:::caller
    q1 -->|"no"| m["caller marks the key<br/>and sends the request"]:::caller
    m --> q2(["Response arrives:<br/>is the mark still there?"]):::reading
    q2 -->|"yes"| f["keep the value and<br/>give it to the caller"]:::reading
    q2 -->|"no"| o["give it to<br/>the caller only"]:::reading
    w["a write or an event<br/>changes the key"]:::shared -.->|"removes the mark"| q2
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef shared fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*How does an old value stay out of the near cache? A value without its mark is not kept.*

## Problem

Final run, 40 hardware threads, calls per second and processor time per call:

| Load | Java | Master | This design |
|---|---|---|---|
| hits, 32 callers | 46.9M, 0.7 µs | 1.1M, 27.5 µs | 60.3M, 0.5 µs |
| 90% reads, 10% writes, 32 callers | 1.12M, 7.3 µs | 0.59M, 30.4 µs | 1.12M, 6.0 µs |
| nearly all misses, 32 callers | 200K, 37.4 µs | 3K, 540 µs | 253K, 27.4 µs |
| nearly all misses, 128 callers | 231K, 33.0 µs | 2K, 660 µs | 462K, 24.0 µs |

- **A hit** takes a lock, counts a reference and writes statistics, all in memory that every caller
  writes. It also builds a future with a continuation.
- **A miss in a full near cache** walks through the map under the lock to find an entry to evict.
- **A fill** needs a continuation on the user executor.

## Java client reference

[`NearCachedClientMapProxy`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/map/impl/nearcache/NearCachedClientMapProxy.java)
fills after the response: a blocking `get` on the caller, an asynchronous one on an executor.
[`DefaultNearCache`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/nearcache/impl/DefaultNearCache.java)
evicts on the caller, before the request goes out, when it reserves a place for the value. We evict on
the thread that delivers the response. Java keeps the access time in seconds; we write it once a second.

## Design

- **`sharded_map`** is a hash map that threads read without a lock. A reader announces itself in a slot
  of its own (`read_section`). A removed entry goes onto a list, and its memory is freed when no reader
  can see it (`removed_objects`).
- **The record writes less.** Access time once a second, a hit count only for LFU, statistics in 32
  stripes (`striped_counter`).
- **A hit** looks a number key up without serializing it and uses the future state of its thread again
  if that is free.
- **A miss** fills in `near_cache_fill`, which runs on the thread that delivers the response. Long work,
  such as the values of a `get_all` or the removal of more than 16 keys, goes to a response thread.
- **At least 16,384 marks** for each near cache (65 KB) in place of one for each partition.
- **An own write** removes its key when its response arrives (`near_cache_write`).

```mermaid
sequenceDiagram
    participant R as Reader
    participant M as sharded_map
    participant W as Writer
    R->>M: enters its slot, reads entry A
    W->>M: replaces A by B, puts A on the list
    Note over W: a reader may see A: keep it
    R->>M: leaves its slot
    W->>M: next removal: nobody can see A, free it
```

*When is the memory of a removed entry freed? Not while a reader that may see it is in its slot.*

## Key decisions

Figures here are older series, the branch without and with the change, unless the text says otherwise.

- **A map of our own.** A mutex for each of 128 shards gave 20 million hits per second with 32 callers,
  the map without locks 51 million, Java 47 (3 rounds, two series). `read_section` is the part to
  review most carefully.
- **More marks, although some loads lose.** With one mark for each partition 10 to 43% of the misses
  lost their mark and did not fill. Now 99% fill. The load with 10% writes and 128 callers gains 19
  to 26%. Loads that nearly always miss lose 7 to 29%, a `get_all` with half of its keys cached 4 to
  5%, since each fill evicts another entry (5 rounds, two hosts). They stay ahead of Java. PR 33
  brings this and can be judged alone.
- **Own writes keep their second removal.** Without it an old value can stay after a repeated write. It
  costs about 4% of the calls at 10% writes.

| Idea | Result | Why not |
|---|---|---|
| Evict on the caller, as Java | 16 to 29% more calls on one host, for 32 to 62% more processor time | nothing gained on the other host |
| Skip the events of own writes | 6 points more calls against Java at 10% writes, 32 callers | an old value can stay after a repeated write |
| Complete own writes in a continuation | 9% behind Java for 33% more time | the arrival costs less: 5% behind, 7% more time |
| Evict two entries of one sample | 1 to 20% fewer calls (one series) | also changes which entries go |

## Tests

- `sharded_map_test`, `removed_objects_test`: readers and writers of the same keys. Its stress test
  catches a guard that we removed on purpose.
- `near_cache_race_test`, `near_cache_fill_test`, `near_cache_write_test`: no read finds a value older
  than a completed write.
- `key_state_marker_test`, `near_cache_clear_test`, `sampleable_map_test`, `near_cache_store_test`,
  `ClientReplicatedMapNearCacheTest`.

## Risks

- **An old value stays.** This is the worst that can happen here. Reviews found two cases on the branch,
  after `put_all` and in a replicated map (master has the second one too, #1540). Both are corrected.
- **Memory is freed too early or never.** Take the reviewer who knows memory orders best for PR 8.
- **An entry can stay up to a second longer** than `max_idle_seconds`.

## Pull requests of this topic

| PR | Title | Purpose | Size | Needs |
|---|---|---|---|---|
| 7 | Write less to shared memory when the near cache has the value | Smaller record (128 to 80 bytes), fewer shared writes. On master the memory shows, the speed only after PR 30 | 190 | - |
| 8 | Add a hash map that threads read without a lock | The base of PR 30 and 36. No gain alone | 850 | - |
| 30 | Keep the near cache in a map that is read without a lock | Hits without a lock, eviction from a list. Misses with 128 callers: -23% to +121% against Java | 1,080 | 7, 8 |
| 31 | Answer a hit of the near cache without a continuation | Completes the hit: from 1.1M (master) to 51M per second, together with PR 8 and 30 | 340 | 12, 30 |
| 32 | Fill the near cache where the response arrives | 37K to 227K misses per second | 630 | 31 |
| 33 | Let a near cached get_all fill the near cache where the responses arrive | `get_all` with half of the keys cached: -14% to +152% against Java. More marks | 350 | 11, 32 |
| 34 | Remove written keys from the near cache without a user thread | Own writes, `clear()`, `evict_all()`. Also ends calls that wait while the pool is full | 570 | 32 |
| 35 | Read a replicated map as a map is read | One code for both. Final run against Java: `get` +7% (master -32%), hits +22% | 245 | 21, 34 |

PR 30 is above 1,000 lines. The map, the store and the eviction share one interface, and nearly half
of the lines are removed ones.
