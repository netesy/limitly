# Concurrent Network Quick Reference

## Imports

```lymar
import std.net.tcp as tcp;
import std.net.udp as udp;
```

There is no `std.net.concurrent` module. Use the TCP and UDP primitives
directly; socket-owning HTTP code is in `std.http.server`.

## Current transport frames

| Module | Frames | Typical operations |
|---|---|---|
| `std.net.tcp` | `Socket`, `Server`, `SocketLease`, `ListenerLease` | Non-blocking I/O, `into_lease`, lease `accept`/`close` |
| `std.net.udp` | `Socket`, `Server`, `DatagramSocketLease` | Non-blocking `recv`, `send_to`, `into_lease`, `close` |
| `std.http.server` | `Server`, `ServerRequest`, `ServerResponse` | Listen, accept resources, process requests, close resources |

These APIs use `std.resource.Resource` internally. TCP's `Server` keeps its
listener private; both `Socket` and `Server` close owned resources at scope
exit, and `Server.accept()` returns `SocketLease`. `Socket.into_lease()` and
`Server.into_lease()` transfer ownership; lease constructors are internal and
leases expose `close()`. Normal lexical-scope cleanup for bound resources
passes on VM and AOT; panic/timeout cleanup and backend-enforced linear
ownership remain unverified. UDP's `Socket` and `Server` also keep resources
private and close them at scope exit; `into_lease()` transfers ownership into
`DatagramSocketLease` wrappers with `deinit()` delegating to `close()`. The
HTTP server listener closes at normal scope exit, and `serve()` uses an
internal client lease. `concurrent_serve()` tracks accepted handles in a
scoped client-set lease, which closes active clients on scope exit; its I/O
helpers are still handle-based.

## Bounded channels

```lymar
val incoming = channel(Bounded(64), Reject);

if (not incoming.offer(item)) {
    // Rejected because the queue is full.
}
val rejected = incoming.rejected_count();
val dropped = incoming.dropped_count();
val batch = incoming.drain_batch(16);
```

Policies are `Block`, `Reject`, and `DropOldest`. `drain_batch(max)` is a
non-blocking FIFO drain and must be called after the concurrent block joins.
Close channels explicitly when workers should stop.

## Limits

The `concurrent` construct accepts tasks/workers, but not `iter` loops.
`parallel` is for statically bounded `iter` loops and compiler-proven
disjoint indexed mutation. The `order` option is parsed and validated but
does not yet impose ordering semantics. HTTP lease migration, reactor strips,
backend-enforced lease cleanup, and generation checks remain
outstanding work.

See [Concurrency](concurrency.md) and
[Concurrent Network API Status](concurrent_network_api.md).
