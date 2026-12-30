# TLS

```mermaid
flowchart LR
    w["writer<br/>encrypts"]:::writing --> s["tls_stream<br/>one record at a time"]:::other
    s --> k["TCP socket"]:::other
    k --> s2["tls_stream<br/>one record at a time"]:::other
    s2 --> r["reading thread<br/>decrypts"]:::reading
    classDef reading fill:#a5d8ff,stroke:#1971c2,color:#1f2328
    classDef writing fill:#96f2d7,stroke:#099268,color:#1f2328
    classDef other fill:#dee2e6,stroke:#868e96,color:#1f2328
```

*Who works on a TLS connection? Two threads at the same time. They exclude each other only while
OpenSSL works on one record.*

PR numbers in this document are those of [the plan](split.md), not GitHub numbers.

## Problem

The TLS stream of Boost.Asio does not allow a read and a write at the same time. So one IO thread
decrypts, encrypts, reads and writes. Each step is a turn of its event loop. We counted about 250,000
`epoll_wait` calls per second, half of them for nothing. With 128 callers master reaches 31% of Java's
throughput.

The other changes help TLS only in part. With all of them and without this one, a `get` with 128 callers
was still 37% behind Java. On 8 hardware threads, where the client then had one IO thread, a TLS client
lost against master: `put` with 128 callers went from 63% to 77% behind Java, `put` of 10 KB with 32
callers from 14% to 44%. So the rule for few hardware threads (PR 19) comes after this change, and until
then a TLS client keeps its three IO threads. We have not measured that state on 8 hardware threads.

## Java client reference

Java puts a TLS handler into each of its two pipelines, so the input thread decrypts and the output
thread encrypts. [`NioInboundPipeline`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/networking/nio/NioInboundPipeline.java)
and [`NioOutboundPipeline`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/networking/nio/NioOutboundPipeline.java)
run on different threads. We follow this structure. The TLS handlers are not in the open source
repository, so we link none.

## Design

- **`tls_stream`** uses OpenSSL on the TCP socket of Asio. It replaces the stream in
  [`SSLSocket`](../../../hazelcast/include/hazelcast/client/internal/socket/SSLSocket.h).
  A mutex covers each call of OpenSSL and nothing else.
- **The whole [write path](writing-requests.md) serves TLS too:** the caller that writes when it is
  alone, the pause, the write threads.
- **Small requests share a record** of up to 16 KB, and up to 64 KB go out with one send. A record holds
  6.7 `put` requests of 512 bytes in place of 1.8.
- **A write thread serves two connections**, not three, because it encrypts.
- Protocols, ciphers and certificates come from the SSL context of the application, as before.

## Key decisions

- **Our own code between OpenSSL and the socket.** Calls and processor time against Java, TLS 1.3 with
  AES-256-GCM, 5 rounds, 3 members, earlier state ("without" has all other changes of that time):

  | Load | 40 hardware threads: master | without | with | 8 hardware threads: master | with |
  |---|---|---|---|---|---|
  | get, 32 callers | -38%, +131% | +6%, -17% | **+8%, -19%** | -45%, +179% | **+15%, -10%** |
  | get, 128 callers | -69%, +220% | -37%, 0% | **+11%, -8%** | -68%, +263% | **+12%, -2%** |
  | put, 128 callers | -68%, +202% | -42%, +13% | **+14%, -7%** | -63%, +243% | **+10%, -4%** |
  | get of 10 KB, 32 callers | -34%, +163% | -12%, -28% | **+11%, -26%** | -7%, +207% | **+29%, -25%** |

  TLS itself costs a `get` with 32 callers about 6 µs of processor time. The figures are older than some
  corrections of this code.
- **OpenSSL 1.1.0 is the minimum.** The BIO functions that we use came with that version.
- **OpenSSL keeps its buffers** (`SSL_MODE_RELEASE_BUFFERS` is not set). Releasing them costs 3 to 6%
  processor time for values up to 1 KB. A connection therefore needs about 80 KB, up to 0.35 MB after
  large batches, where master needs 68 KB.

## Tests

- `tls_stream_test`: both directions at once, a full socket, a peer that closes, a context that lets
  OpenSSL take only a part of a write.
- `tls_relay_test`: a relay between client and member that delays, stops reading, or asks for a new
  handshake with TLS 1.2.
- `ssl_socket_connect_test`: a peer that refuses or never answers.
- All run with TLS 1.2 and 1.3 under both sanitizers. ThreadSanitizer does not see into OpenSSL, so its
  build counts each call in one field and reports a call without the mutex.

## Risks

- **An error here can cut or mix up requests.** Review the mutex, the partial write and the new handshake of
  TLS 1.2 first. A test covers a context that allows partial writes.
- **Large values with up to 8 usable hardware threads.** One reading thread also decrypts. With values of
  10 KB three threads gave 30 to 64% more throughput than one (32 and 128 callers, 3 rounds). A `get` then
  took 26 to 39% more processor time.
- **Not measured:** OpenSSL other than 3.0, Windows, macOS.

## Pull requests of this topic

| PR | Title | Purpose | Product lines | Needs |
|---|---|---|---|---|
| 18 | Read and write a TLS connection on two threads | Two threads in place of one. The class means nothing without the socket that uses both directions, so they come together | 720 | 15 |
