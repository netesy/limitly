# Concurrent Network API Status

This document describes the current networking surface and distinguishes it
from the structured-concurrency transport design that is still in progress.
There is no `std.net.concurrent` module or `ConcurrentTCPServer` facade.

## Current modules

`std.net.tcp` provides `Socket` and `Server` frames backed by
`std.resource.Resource`, plus opt-in `SocketLease` and `ListenerLease` wrappers.
`Socket.into_lease()` and `Server.into_lease()` transfer the resource into a
lease wrapper; `ListenerLease.accept()` returns a `SocketLease`. The wrappers
provide explicit `close()` methods and `deinit()` delegates to `close()`.
Backend-enforced linear ownership and automatic region-exit cleanup for real
socket resources are partially verified: normal lexical-scope exit closes
bound resources on the VM and AOT backends. Panic/timeout cleanup and compiler-
enforced linear ownership remain unverified.
`std.net.udp` provides `Socket` and `Server` frames for datagram operations,
also backed by resources. Their resource fields are private and they close
owned resources at scope exit. `Socket.into_lease()` and `Server.into_lease()`
provide `DatagramSocketLease` values with `deinit()` cleanup methods. As with
TCP, normal lexical-scope cleanup is tested on VM and AOT; panic/timeout cleanup
and compiler-enforced linear ownership remain unverified.

`std.http.server` owns accepted client resources in its request-processing
paths and closes them explicitly. Its listener and HTTP/3 endpoint are closed
by `deinit()` at normal scope exit. The single-request `serve()` path holds
its accepted client in an internal deinitializing lease. The multiplexed
`concurrent_serve()` path uses a scoped client-set lease to close tracked
handles on scope exit and removes handles from that owner when clients close.
Its I/O helpers remain handle-based; compiler-enforced linear socket leases
are still pending.

## Using the existing APIs

Import the transport modules directly:

```lymar
import std.net.tcp as tcp;
import std.net.udp as udp;

val server = tcp.Server();
```

The TCP `Server` API includes `bind`, `listen`, `has_pending`, `accept`,
`close`, `is_open`, and `into_lease`; `accept()` returns `SocketLease | nil`.
The TCP `Server` resource field is private; its listener is closed at scope
exit. `Socket` also closes at scope exit, while its resource field remains
available to existing protocol adapters. `ListenerLease` exposes `bind`,
`listen`, `has_pending`, `accept`, `close`, and `is_open`. Lease constructors
are internal so callers obtain leases through ownership transfer or accept.
The UDP `Socket` and `Server` APIs include non-blocking receive/send methods
and explicit `close`; their lease wrappers expose the same operations.

These are low-level non-blocking primitives, not a concurrent server
abstraction. A caller that dispatches accepted connections to tasks must
manage channel bounds, shutdown, and resource closure itself. Do not infer
automatic socket cleanup from `concurrent` block scope.

## Structured-concurrency transport work still in progress

The planned migration requires bounded channels, reactor-fed strip descriptors,
backend-enforced scoped socket leases, and deterministic cleanup when
a worker fails or times out. The LIR names `StripAcquire`, `StripRelease`,
`OrderBarrier`, and `LeaseClose` exist, but the VM does not implement these
operations and network modules do not yet use them. VM/AOT conformance for
generation checks, ordering/failure prefixes, and zero-leak cleanup is also
outstanding.

Do not treat examples from earlier drafts of this document as working APIs:
they referenced a nonexistent `std.net.concurrent` module, used `iter` inside
`concurrent`, and claimed throughput improvements that were not measured.
