# Concurrent Network API

The VM networking path shares reactor readiness, generation-checked strips,
leases, and bounded admission. `concurrent`/`parallel` scheduling itself now
has AOT parity (ordered channel effects, failure policies), but networking
inside AOT worker threads is not implemented: managed frame/resource
lifecycles crash on worker threads, so all networking tests remain VM-only.
There is no `std.net.concurrent` module.

## Shared I/O

Import the shared primitives directly:

```lymar
import std.net.io as net_io;
import std.net.tcp as tcp;
import std.net.udp as udp;
```

`net_io.Reactor` registers resource handles and reports readiness as
`ReadyEvent` values. `StripArena` leases bounded byte ranges; each `Strip`
carries slab, offset, capacity, and generation metadata. Reads and writes
validate the live lease and its bounds. Release a strip when its consumer is
finished; closing the arena invalidates its remaining strips.

## TCP

`tcp.Server` and `tcp.ListenerLease` expose reactor-backed readiness and
non-blocking accept. `accept_envelope(arena)` returns a `ConnectionEnvelope`
that owns the accepted `SocketLease` and an input `Strip`. The envelope reads
into the strip, sends all bytes, and closes both resources on `close()` or
scope cleanup.

Strips are flight-scoped: the runtime reclaims a strip when the thread and
region that acquired it exit, so an envelope drained after a `concurrent`
join holds an invalidated strip. `ConnectionEnvelope.receive()` detects this
and acquires a fresh strip from the still-open arena, so envelopes remain
usable on the draining thread. `Strip.is_alive()` reports whether a strip's
generation token is still valid.

`ListenerLease.serve_channel(output, arena)` accepts into a caller-provided
channel and closes the channel when the listener stops. If `offer` rejects a
connection, it closes that envelope rather than leaking its socket or strip.
Use a bounded channel with `Reject` when the caller must observe each rejected
connection.

## UDP and HTTP/3

`udp.Socket` and `udp.Server` can transfer ownership into
`DatagramSocketLease`. `recv_envelope(arena)` receives the source address,
source port, and payload into a leased strip. Release the `DatagramEnvelope`
after decoding or forwarding its payload.

`std.http.h3` uses the UDP lease/envelope path for both client exchanges and
server endpoints. The server decodes the peer address from the envelope and
uses the same endpoint to send its response.

## HTTP server

`std.http.server.Server.listen()` creates the TCP listener and strip arena.
`concurrent_serve()` is a reactor loop: whenever the listener reports
readiness it runs a `concurrent` block with four accept tasks
(`channel(Bounded(4), Block)`, `order=Window(4)`) that each accept one
connection envelope, then multiplexes every live connection on the serve
thread with non-blocking `ConnectionEnvelope.receive()` drains. Completed
requests are parsed, routed through `handle_request`, and answered
inline; connections that exceed `request_timeout_ms` are closed. Because
reads are multiplexed rather than batched, a slow or trickling client
cannot head-of-line block later requests. `max_connections` admits only
the first N live connections per check and sheds the rest with
`503 Service Unavailable` and `Retry-After: 1`.

`handle_request` and the envelope bookkeeping run on the serve thread:
managed frames cannot be borrowed into `task`/`worker` bodies, so only
the accept tasks run concurrently. The current concurrent HTTP path
handles one request per connection and sends `Connection: close`;
keep-alive and pipelined HTTP/1 requests are not supported by this path.
`stop()`/`close()` stop admission and release the arena. `std.http`
framing remains VM-only.

## WebSocket server

`std.wss.server.Server.concurrent_serve(handler, cores, halt)` serves
WebSocket connections concurrently on the VM backend:

- `accept_pending_into(out, max_accept, cores)` runs four accept tasks
  per round; each polls the listener, accepts the TCP connection, and
  performs the RFC 6455 upgrade handshake on its own worker, so slow
  handshakes do not serialize. Upgraded `Connection` frames are sent
  into `out`.
- `pump_round(in_handles, out_handles, handler)` drains a closed channel
  of raw websocket handles with four workers. Each worker rebuilds a
  local `Connection(handle=h)` wrapper, dispatches every buffered frame
  to `handler(handle, payload)`, and returns survivors as handle ints.
  Managed frames never cross into worker bodies — the runtime cannot
  materialize them there — so only scalar handles are exchanged, and the
  serve thread reduces `Connection` frames to ints between rounds.
- `concurrent_serve` loops accept+pump rounds until `stop()` is observed
  or the optional `halt: fn(): bool` predicate returns true (`halt`
  exists because `stop()` mutates `self` and cannot be called from
  inside a concurrent task). Live connections migrate between rounds
  entirely through channels; they are closed on exit.

The accepted socket is non-blocking end to end: the native
`WebSocketResource` sets the accepted fd non-blocking, performs the
upgrade handshake under a poll deadline, and its frame reader is a
buffered incremental parser that reports WouldBlock (`false`) instead of
stalling a worker. `Connection.recv()` maps that to a `WouldBlock`
error, so callers must poll `has_message()` first — the same contract
`std.wss.client.Client` already follows.

## Validation boundary

VM tests cover channel policy accounting, lease scope cleanup, strip reuse and
generation checks, UDP envelope delivery, HTTP request/response over the
concurrent accept path, and listener release while unwinding a failed task.
`tests/net/http_server_smoke.py` and `tests/net/wss_server_smoke.py` drive the
serve-forever smoke programs with real socket/WebSocket clients and assert
that trickling clients cannot head-of-line block concurrent requests or that
per-connection message handlers run in parallel. A complete leaked-FD audit
across every panic path is still outstanding. AOT worker threads cannot host
managed frame/resource lifecycles, so networking remains VM-only; do not
infer AOT support from VM results.
