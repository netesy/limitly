# Concurrent Network Quick Reference

## Imports

```lymar
import std.net.io as net_io;
import std.net.tcp as tcp;
import std.net.udp as udp;
```

There is no `std.net.concurrent` module. TCP, UDP, and HTTP/3 share
`std.net.io` reactor readiness and strip-backed envelopes.

## Envelope flow

```lymar
val arena = net_io.new_strip_arena()?;
val incoming = channel(Bounded(64), Reject);
val envelope = listener.accept_envelope(arena);

if (envelope != nil) {
    val connection = envelope as tcp.ConnectionEnvelope;
    // Process the connection while this envelope owns its socket and strip.
    connection.close();
}
```

Use `Reject` for channels carrying owning lease envelopes. Close a rejected
envelope immediately; do not use `DropOldest` for owning envelopes because it
does not return the evicted value to the sender for cleanup.

## Transport frames

| Module | Frames | Purpose |
|---|---|---|
| `std.net.io` | `Reactor`, `ReadyEvent`, `StripArena`, `Strip` | Readiness and leased byte ranges |
| `std.net.tcp` | `SocketLease`, `ListenerLease`, `ConnectionEnvelope` | TCP ownership and accepted streams |
| `std.net.udp` | `DatagramSocketLease`, `DatagramEnvelope` | UDP ownership and borrowed packet payload |
| `std.http.server` | `Server`, `ServerRequest`, `ServerResponse` | HTTP framing, bounded admission, response handling |

`Strip.release()` invalidates the generation-checked descriptor. Strips are
reclaimed when the acquiring thread/region exits; `Strip.is_alive()` reports
validity and `ConnectionEnvelope.receive()` re-acquires from the arena when
the borrowed strip has been reclaimed. Envelopes release their strips and
close their sockets on `close()` or scope cleanup. Close the `StripArena`
after all consumers finish.

## HTTP server defaults

`Server.concurrent_serve()` is a reactor loop: when the listener reports
readiness, up to four `task` bodies accept connections into a
`channel(Bounded(4), Block)` under `order=Window(4)`; live connections are
then multiplexed on the serve thread with non-blocking envelope reads, so
slow clients cannot head-of-line block later requests. `max_connections`
sheds excess connections with `503 Service Unavailable` and
`Retry-After: 1`. The current path handles one request per connection and
replies with `Connection: close`.

## WSS server

`wss.Server.concurrent_serve(handler, cores, halt)` accepts and performs
the RFC 6455 handshake on concurrent tasks, then pumps buffered frames to
`handler(handle, payload)` on worker threads — only raw socket handles
cross the worker channels. Pass `halt` (a `fn(): bool`) to stop from a
sibling task; `stop()` cannot be called inside a task.

## Guarantees and limits

`parallel` accepts statically bounded `iter` loops with disjoint slice
capabilities. `concurrent` accepts `task` and `worker`, not parallel-style
`iter`; channels are the communication boundary. `Strict`, `Window(k)`, and
`Unordered` affect task effect ordering as documented in
[Concurrency](concurrency.md).

`concurrent`/`parallel` scheduling has AOT parity, but these networking
paths are VM-only: AOT worker threads cannot host managed frame/resource
lifecycles. Do not infer AOT support from VM results. See
[Concurrent Network API](concurrent_network_api.md).
