# The steps of a connect run in the strand of the socket

**PR:** [#1505](https://github.com/hazelcast/hazelcast-cpp-client/pull/1505)

**Rule:** use a socket only in its strand. A step that the connect timeout has to end must be
asynchronous: closing a socket does not wake a thread that waits in a blocking call on it.

## Problem

`BaseSocket::connect()` ran on the connecting thread. It waited for the resolve and for the TCP
connect with `use_future`, then made the TLS handshake, set the socket options and wrote the
protocol bytes as blocking calls. A timer on the io thread enforced `connection_timeout`: its
handler cancelled the resolver and called `close()` on the socket.

- **The timeout does not end a TLS handshake.** A peer that accepts the TCP connection and
  does not answer the handshake keeps the client connecting. In the new test (timeout 200 ms,
  cluster connect timeout 1 s) the client is still connecting after 30 s.
- **A client without a connection timeout often fails to connect.** A timeout of 0 means "wait
  until connected" and reaches the socket as the largest duration. The timer cannot represent
  it and expires at once. The handler cancels the resolver, and the connect fails with
  "Operation canceled" when that comes before the resolve starts. With a single attempt the
  new test fails 18 times of 20. Retries hide it in practice.
- **Two threads use one socket.** A `boost::asio` socket is not safe for that. ThreadSanitizer
  reports the `close()` on the io thread against the connect on the connecting thread.
- **A timeout during the name lookup removes the timeout.** Cancelling the resolver does not
  stop a lookup that is running, and closing a socket that is not open yet changes nothing.
  When the lookup then succeeds, the connect and the handshake run with no timer.
- **The timeout of one connection cancels the lookups of others.** The connections of an io
  thread share one resolver, and `cancel()` drops every lookup queued on it.
- **The handler can outlive the socket.** It captured `this`, not the connection. Found by
  reading the code.
- **A finished connect can be closed.** If the timer expired just before the connect finished,
  the cancel came too late and the handler closed a socket that was in use. Found by reading
  the code.

```mermaid
sequenceDiagram
    participant C as Connecting thread
    participant S as Socket
    participant I as io thread
    C->>S: resolve, connect (waits on futures)
    C->>S: TLS handshake (blocking read)
    Note over S: The peer does not answer
    I->>S: connect timeout: close()
    Note over C,I: Two threads use the socket
    Note over C: The blocking read does not wake up
```

## Java client reference

The Java client has no second thread in its connect. It resolves the address, then connects a
blocking socket on the calling thread with the timeout as the argument of the call.

- [`TcpClientConnectionManager.createSocketConnection()`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/client/impl/connection/tcp/TcpClientConnectionManager.java)
  builds an `InetSocketAddress` from the resolved address and calls
  `channel.connect(address, connectionTimeoutMillis)`. The name lookup is outside the timeout.
- [`AbstractChannel.connect()`](https://github.com/hazelcast/hazelcast/blob/v5.7.0/hazelcast/src/main/java/com/hazelcast/internal/networking/nio/AbstractChannel.java)
  calls `socketChannel.socket().connect(address, timeoutMillis)` on that thread, and
  `socketChannel.connect(address)` when there is no timeout.
- A configured timeout of 0 becomes the largest `int`: no timeout in practice.

The C++ client follows both: the timeout starts when the address is resolved, and a timeout of
0 starts no timer.

The TLS handshake of the Java client is part of Hazelcast Enterprise. Its source is not public
and is not compared here. In the C++ client the timeout covers the handshake.

`boost::asio` has no connect call with a timeout. A timer is the way to get one, and the timer
handler runs on an io thread. So the C++ client needs a rule for which thread uses the socket.

## Design

The connecting thread posts the first step to the strand of the socket and waits for the
outcome. Each step starts the next one from its completion handler, in the strand. The handler
of the timeout runs in the same strand.

```mermaid
flowchart TD
    C["connect() on the connecting thread"] -- "posts, then waits for the outcome" --> R
    subgraph Strand of the socket
        R["Resolve"] --> S["Start the timer"]
        S --> T["TCP connect"]
        T --> H["TLS handshake<br/>(TLS sockets only)"]
        H --> O["Socket options, protocol bytes"]
        O --> D["First read starts"]
        X["Connect timeout"] --> F
        R -- error --> F["Close the socket,<br/>fail the attempt"]
        T -- error --> F
        H -- error --> F
        O -- error --> F
    end
    D --> OK["connect() returns"]
    F --> E["connect() throws"]
```

### The steps

[`BaseSocket`](../../hazelcast/include/hazelcast/client/internal/socket/BaseSocket.h) keeps
the state of one attempt in a `connect_attempt`: the timer, the promise the caller waits on,
and whether the attempt finished.

- `start_connect()` starts the resolve.
- `start_connect_timer()` starts the timer when the address is resolved.
- `connect_to()` connects and calls `post_connect()`.
- `post_connect()` takes a completion handler. A plain socket calls it at once.
  [`SSLSocket`](../../hazelcast/include/hazelcast/client/internal/socket/SSLSocket.h) starts
  `async_handshake` with it.
- `send_protocol_type()` sets the socket options, writes the protocol bytes and starts the
  first read.
- `finish_connect()` cancels the timer and completes the promise. On a failure it closes the
  socket first.

### The timeout

The handler fails the attempt with `timed_out` and closes the socket. The step that is pending
completes later, sees that the attempt finished and does nothing. The handler itself does
nothing if the attempt already finished. One helper, `unless_finished`, wraps the handler of
every step after the lookup and of the timer and makes that check. The timer handler holds the
connection, so the socket outlives it.

No timer is started for a timeout that the timer cannot represent. That is the largest
duration, which the client passes for a configured timeout of 0.

The handler does not touch the resolver. A lookup is never abandoned: the timer starts after
it.

### What the caller sees

`connect()` still blocks until the socket is connected or the attempt failed, and still throws
`boost::system::system_error`.

- A timeout reports `connect: Connection timed out`. It was `Operation canceled`.
- The other errors name their step: `resolve`, `connect`, `handshake`, `write`.
- The timeout covers the protocol bytes too. Before, the timer was cancelled after the
  handshake.
- The TLS handshake, and a verify callback of the application's `ssl::context`, run on the io
  thread of the connection.

## Key decisions

- **One strand, no lock.** The socket already has a strand for its reads and writes. A lock
  around the socket would not help the handshake: the blocking call would hold it while the
  timeout waits for it.
- **The caller still blocks.** The connection manager calls `connect()` and then authenticates
  on the same thread. Making the whole connect asynchronous for the callers is a larger change
  and is not needed to fix this.
- **The timeout fails the attempt itself.** Closing the socket and waiting for the pending step
  to fail was the first version. It reported `Operation canceled`, and it needed every step to
  fail on a closed socket.
- **The name lookup is outside the timeout.** A lookup cannot be stopped once it runs. With the
  lookup inside the timeout, an attempt would end while its lookup still occupies the resolver
  thread of its io context, and a later attempt on that io context would queue behind it. With
  a name server that answers after the timeout, the client would never connect; today it does.
  The Java client keeps the lookup outside the timeout too.
- **The attempt is held by its steps only.** If the io context drops the pending steps, the
  promise breaks and the caller wakes up with an error. It does not wait forever.

## Tests

- `ssl_connect_test.a_handshake_that_gets_no_answer_ends_at_the_connect_timeout` connects with
  TLS to a local listener that accepts and never sends. It needs no cluster. The client has one
  io thread, and the test checks that two attempts reached the listener and that the log names
  the timeout twice. On master the client is still connecting after 30 s.
- `ClientConnectionTest.a_client_without_a_connection_timeout_connects` connects with a timeout
  of 0 and no retry. On master it fails 18 times of 20.
- Two tests connect an `SSLSocket` on an io context that the test runs itself, so the test
  decides when the completion of a step runs:
  - `the_connect_timeout_starts_when_the_address_is_resolved` holds the answer of the lookup
    back for twice the timeout. The connect then still takes the whole timeout.
  - `a_step_that_fails_when_the_timeout_expired_fails_the_attempt_once` lets the handshake fail
    and the timeout expire while the io context does not run.
- The existing connection tests cover the other paths: a refused connection, an address that
  does not answer, TLS with and without client certificates.
- ThreadSanitizer on the whole suite reports nothing on the connect path. On master it reports
  the close against the connect. CI has no ThreadSanitizer job, so this check is a local one.

The tests end an attempt during the handshake. No test ends one during the TCP connect or the
write; these two steps go through the same `unless_finished` helper.

## Risks

- **A connect called on the io thread of its socket would wait forever.** The same was true
  before: the caller waited on futures that this thread completes. No code does it today.
- **The handshake runs on the io thread.** Its CPU work, and a slow verify callback, delay the
  other connections of that io thread for the time of one handshake.
- **A lookup that never returns blocks the connecting thread.** As before, and as in the Java
  client.
