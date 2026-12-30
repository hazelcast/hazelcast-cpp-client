# Reading values where they are asked for

```mermaid
flowchart LR
    m["response<br/>as it arrived"]:::reading --> r["result keeps<br/>the message"]:::caller
    r -->|"caller calls get()"| d["caller decodes<br/>from the message"]:::caller
    d --> v["value"]:::caller
    classDef caller fill:#ffd8a8,stroke:#e8590c,color:#1f2328
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
```

*When does a response become a value? When somebody asks for it, on the thread that asks.*

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

On master a client thread copies the value out of the response and decodes it, and the caller frees
it. All structures do this, some of them more than once.

- **A continuation for each decoded value.** Master against Java, 128 callers: `delete_entry` -65%
  calls and +211% time, `replace` -59% and +189%.
- **`boost::when_all` starts a thread for each `get_all` and `put_all`.** `get_all` of 10 keys has 20%
  of Java's throughput.
- **A SQL page becomes a table of `boost::any`** before the caller sees a row. A `SELECT` by key has 44%
  of Java's throughput.
- **`pipelining` starts a thread** each time it waits for a free place, and reads all results only
  after the last response.
- **Numbers are written byte by byte**, and Compact and Portable look a field up more than once.

## Java client reference

[`DelegatingCompletableFuture`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/spi/impl/DelegatingCompletableFuture.java)
decodes in `get()`. [`ClientMapProxy`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/proxy/ClientMapProxy.java)
sends one request for each partition in `getAll` and waits for them in turn. We count the responses
instead, because our caller holds one future.

## Design

- **A decoder in the result.** `invoke_and_decode` of
  [`SerializingProxy`](../../../hazelcast/include/hazelcast/client/proxy/SerializingProxy.h)
  gives the result a function that reads the value from the message, without a copy between.
- **A guard for the client.** The decoder needs the serialization service. A reader enters
  `lifetime_guard` first, and the destructor of the client waits for the readers inside. After that
  `get()` throws `hazelcast_client_not_active`.
- **`response_collector`** gives each partition a place. An atomic counter finds the last response,
  and the thread that brings it completes the future. The caller decodes all parts.
- **Calls that fill a container of the caller**, such as `drain_to`, decode before the future is ready,
  on the waiting caller or on the user executor.
- **SQL:** a text or object column stays in the page until its field is read.
- **`pipelining`** reads finished calls when `add()` would have to wait.

```mermaid
sequenceDiagram
    participant C as Caller
    participant R as Reading thread
    C->>C: get_all: one request for each partition
    C->>C: sleeps in get()
    R->>R: response 1 of 3: count it
    R->>R: response 2 of 3: count it
    R->>C: response 3 of 3: complete the future
    C->>C: decodes all three
```

*Who completes a `get_all`? The last response. No thread waits for the others.*

## Key decisions

- **Decode late.** An exception of a deserializer now comes from `get()`, and a serializer that blocks
  holds the caller and no thread of the client.
- **One change for all structures.** The proxies share the same helper, so PR 21 is one change repeated
  for each operation.

Calls and processor time against Java, final run, `SELECT` later with the same method (40
hardware threads, 32 callers if not stated):

| Operation | Master | This design |
|---|---|---|
| `delete_entry`, 128 callers | -65%, +211% | +18%, -9% |
| `get_all` of 10 keys | -80%, +604% | -1%, -19% |
| `put_all` of 10 entries | -69%, +207% | +16%, -47% |
| map values, 10 of 10,000 | -21%, +208% | +1%, -28% |
| `SELECT` by key | -56%, +396% | +3%, -17% |
| `pipelining`, one thread | -79%, +223% | +4%, -63% |

Time to write and read one object without a cluster, the branch without and with PR 3 (one core, 5 rounds):

| | Write, without and with | Read, without and with |
|---|---|---|
| IdentifiedDataSerializable | 303 and 145 ns | 389 and 237 ns |
| Compact | 777 and 604 ns | 896 and 576 ns |
| Portable | 1,599 and 767 ns | 1,019 and 625 ns |

| Idea | Result | Why not |
|---|---|---|
| `get_all` with counted responses on master, without the new result | 12 to 25% fewer calls (5 rounds) | the counting pays only on top of PR 9 and 10 |
| `pipelining` goes on at any finished call, as in Java | +84% against Java with 8 threads, where the form before it had +103% | more processor time |
| A buffer filled with zeros ahead, up to 1 KB | byte array of 512 bytes 15% slower to write | the limit is 256 bytes |

## Tests

`map_response_processing_test`, `lifetime_guard_test`, `response_collector_test`,
`caller_changer_test`, `pipelining_test`, `SqlTest`, `SqlRowMetadataTest`, `query_utils_test`,
`ClientTxnTest`, `ClientSerializationTest`. The serialized bytes are identical before and after, and
identical to Java's for eight types.
**Missing:** a Compact serializer that names its fields in another order than before. PR 3 has to
bring it.

## Risks

- **What a decoder captures.** It may outlive the proxy, so it must never refer to it. Check this in
  PR 10 and 21.
- **A SQL page holds the message** and can be read after the client is gone. Look at `~sql_result` and
  `last_page_received_` in PR 22.
- **Transactions.** Every request must stay on the connection of its transaction. PR 23 needs #1506 for
  that.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 3 | Write and read serialized objects with less work | One store for each number, one lookup for each field, one buffer of the right size. One benchmark judges all three | 890 | - |
| 5 | Pipeline calls without a thread for each call | One thread 4% ahead of Java, 8 threads twice as fast | 160 | - |
| 10 | Read a value in the response, on the thread that asks for it | The decoder and the guard, first for the map | 430 | 9 |
| 11 | Collect the responses of get_all and put_all without a thread for each call | The largest gain for its size: `get_all` -66% to -3% against Java, the branch without and with it | 300 | 10 |
| 21 | Read collections, ringbuffers and map views where the caller asks | The same change for the other structures. List `get` against Java, final run: +1% (master -33%) | 840 | 11, 12 |
| 22 | Read a SQL result where the caller asks for it, with fewer allocations | A page stays in the response, and a `SELECT` allocates less | 930 | 12, 20 |
| 23 | Read the results of a transaction where the caller asks | 37.8K (master with #1506) to 46.1K transactions per second, 243 to 113 µs | 215 | 21 |
