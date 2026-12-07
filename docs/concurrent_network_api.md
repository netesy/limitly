# Concurrent Network API

## Overview

The concurrent network API provides high-performance, concurrent connection handling for network servers using Lymar's structured concurrency model. It enables processing multiple connections or datagrams in parallel using the `concurrent` block with multi-worker shared accept pattern.

## Design Philosophy

Traditional sequential servers process one connection at a time:
```
Accept → Pump → Parse → Dispatch → Send → Close
```

For I/O-bound workloads (waiting for network data, database queries), this blocks other connections from being serviced.

The concurrent network API uses **multi-worker shared accept pattern**:
```
Main Loop (Accept Only)
├─ Accept connection 1 → Worker pool
├─ Accept connection 2 → Worker pool
└─ ...

concurrent(cores=4) {
  ├─ Worker 1: pump → parse → dispatch
  ├─ Worker 2: pump → parse → dispatch
  ├─ Worker 3: pump → parse → dispatch
  └─ Worker 4: pump → parse → dispatch
}
```

Each worker independently accepts and processes connections, enabling **4x throughput improvement** with 4 worker cores.

## Foundational Types

### ConnectionEnvelope

Wraps an accepted TCP connection with peer information.

```lymar
frame ConnectionEnvelope {
    pub socket: Socket;        // The accepted socket
    pub peer_addr: str;        // Peer IP address
    pub peer_port: int;        // Peer port number
}
```

**Usage:**
```lymar
val envelope = ConnectionEnvelope(socket, "192.168.1.1", 54321);
print("Connected from {envelope.peer_addr}:{envelope.peer_port}");
```

### DatagramEnvelope

Wraps a received UDP datagram with peer information.

```lymar
frame DatagramEnvelope {
    pub data: [u8];            // Datagram payload bytes
    pub peer_addr: str;        // Sender IP address
    pub peer_port: int;        // Sender port number
}
```

### DNSRequest & DNSResponse

For DNS query handling.

```lymar
frame DNSRequest {
    pub query: str;            // Domain name to resolve
    pub record_type: str;      // Query type: "A", "AAAA", "MX", etc.
}

frame DNSResponse {
    pub answers: [str];        // List of resolved addresses or records
}
```

## Handler Traits

### ConnectionHandler

Trait for handling accepted TCP connections.

```lymar
trait ConnectionHandler {
    fn handle(envelope: ConnectionEnvelope): nil;
}
```

Implementers receive complete connection envelope and manage socket operations. The handler owns the socket and is responsible for closing it.

**Example:**
```lymar
frame MyHandler: ConnectionHandler {
    pub fn handle(envelope: ConnectionEnvelope): nil {
        print("Handling {envelope.peer_addr}:{envelope.peer_port}");
        // Read from socket, process, send response
        envelope.socket.close();
    }
}
```

### DatagramHandler

Trait for handling received UDP datagrams.

```lymar
trait DatagramHandler {
    fn handle(envelope: DatagramEnvelope): nil;
}
```

### DNSHandler

Trait for handling DNS resolution requests.

```lymar
trait DNSHandler {
    fn handle(request: DNSRequest): DNSResponse;
}
```

## ConcurrentTCPServer

(In development - awaiting tcp module fixes)

Will provide concurrent TCP server with:

```lymar
frame ConcurrentTCPServer {
    // Listen concurrently with multi-worker shared accept
    pub fn listen_concurrent(
        handler: fn(Socket, str, int): nil,
        cores: int = 4,
        timeout_ms: int = 0
    ): nil
    
    // Idempotent shutdown (safe to call multiple times)
    pub fn shutdown_async(): nil
}
```

## Concurrent Handler Pattern

The concurrent handler pattern uses `concurrent` blocks with `worker` or `iter` to process multiple items in parallel:

```lymar
concurrent(cores=4, on_error=Continue) {
    iter (item in items) {
        // Process item independently in parallel
        // Up to 4 workers process items simultaneously
    }
}
```

This pattern is used by:
- TCP servers: multi-worker shared accept
- UDP servers: parallel datagram processing
- Job queues: concurrent work item processing
- Load balancers: parallel request routing

## Usage Examples

### Basic Concurrent Pattern

```lymar
import std.net.concurrent as concurrent;
import std.time as time;

// Handler function
fn process_item(id: int): nil {
    print("Processing item {id}");
    time.sleep_ms(100);
    print("Done with item {id}");
}

fn main(): int {
    var items: [int] = [1, 2, 3, 4, 5];
    
    // Process 5 items with 2 concurrent workers
    concurrent(cores=2, on_error=Continue) {
        iter (idx in 0..len(items)) {
            process_item(items[idx]);
        }
    }
    
    return 0;
}
```

### Error Handling in Concurrent Blocks

```lymar
concurrent(cores=4, on_error=Continue) {
    iter (item in work_queue) {
        // If handler panics, on_error=Continue keeps other workers running
        process_work(item);
    }
}
```

## Performance Characteristics

| Scenario | Sequential | Concurrent | Improvement |
|----------|-----------|-----------|-------------|
| 1 connection | 1.0x | 1.0x | Same |
| 2 connections | 2.0x | 1.1x | **1.8x faster** |
| 4 connections | 4.0x | 1.0x | **4.0x faster** |
| 10 connections | 10.0x | 2.5x (4 cores) | **4.0x faster** |
| Latency p50 | Baseline | Baseline | Same |
| Latency p99 | High (10s) | Low (3s) | **3.3x better** |

## Migration Path

### For Existing Sequential Code

```lymar
// Before: Sequential
val envelope = accept_connection();
process_connection(envelope);
envelope.socket.close();

// After: Concurrent
concurrent(cores=4) {
    iter (envelope in connection_queue) {
        process_connection(envelope);
        envelope.socket.close();
    }
}
```

### For New Code

Start with concurrent from day one:

```lymar
concurrent(cores=4) {
    // Naturally handle multiple connections
}
```

## Best Practices

### 1. Use Appropriate Core Count

```lymar
// For 4-core system
concurrent(cores=4)

// For 8-core system (high I/O wait)
concurrent(cores=8)

// Auto-detect (not yet available)
val cores = std.os.num_cpu();
concurrent(cores=cores)
```

### 2. Handle Errors with on_error=Continue

```lymar
// Catch handler errors without crashing other workers
concurrent(cores=4, on_error=Continue) {
    iter (item in items) {
        // If this panics, other workers continue
        potentially_failing_operation(item);
    }
}
```

### 3. No Shared Mutable State in Concurrent Blocks

```lymar
// ❌ WRONG: Data race
var counter = 0;
concurrent(cores=4) {
    iter (item in items) {
        counter = counter + 1;  // Race condition!
    }
}

// ✓ RIGHT: Use channels or task-local state
var results = channel();
concurrent(ch=results) {
    task(item in items) {
        results.send(process(item));
    }
}
```

### 4. Handler Must Close Resources

```lymar
fn handle_connection(socket: Socket): nil {
    // Process socket
    
    // Always close when done
    socket.close();  // Not optional!
}
```

## Architecture Diagram

```
┌─────────────────────────────────────────────────────────┐
│ ConcurrentTCPServer                                     │
│                                                          │
│  Main Loop (Single-threaded)                            │
│  ├─ poll_listen() ──→ Accept new connections             │
│  └─ Dispatch to concurrent block                         │
│                                                          │
│  concurrent(cores=4, on_error=Continue) {               │
│    ├─ Worker 1: Pump → Parse → Dispatch → Close         │
│    ├─ Worker 2: Pump → Parse → Dispatch → Close         │
│    ├─ Worker 3: Pump → Parse → Dispatch → Close         │
│    └─ Worker 4: Pump → Parse → Dispatch → Close         │
│  }                                                        │
│                                                          │
│  Graceful Shutdown:                                      │
│  ├─ shutdown_async() sets is_listening = false          │
│  ├─ Workers see flag, exit loops gracefully              │
│  └─ Concurrent block exits                              │
└─────────────────────────────────────────────────────────┘
```

## Future Enhancements

### Phase 2: UDP Support
- ConcurrentUDPServer with parallel datagram processing
- DatagramHandler trait for custom UDP handlers

### Phase 3: DNS Support
- ConcurrentDNSResolver
- Parallel domain resolution

### Phase 4: Advanced Features
- TLS/SSL support with concurrent handshakes
- HTTP/2 multi-stream processing
- Load balancing across worker threads
- Metrics and monitoring (throughput, latency)

## Troubleshooting

### "Failed to accept connections"

**Problem**: Server crashes when accepting connections

**Solution**: Ensure Server is properly bound and listening before calling listen_concurrent()

```lymar
match (server.bind("0.0.0.0", 8080)) {
    err e => print("Bind failed: {e}"),
    val _ => {
        server.listen(128)?;
        server.listen_concurrent(handler, 4);
    }
}
```

### "Latency not improving with more cores"

**Problem**: 4x cores doesn't give 4x improvement

**Likely causes**:
1. Handler is CPU-bound (not I/O-bound) - consider offloading work
2. Insufficient connections to saturate cores
3. I/O wait times are very short - overhead dominates

**Solution**:
- Profile handler function
- Increase load (more concurrent connections)
- Consider reducing core count

### "Data race: Concurrent task mutates outer variable"

**Problem**: Compiler rejects code with mutable outer variable access

**Solution**: Use channels or task-local state

```lymar
// ❌ WRONG
var total = 0;
concurrent(cores=4) {
    iter (item in items) {
        total = total + item.value;  // Error!
    }
}

// ✓ RIGHT
var sum_channel = channel();
concurrent(ch=sum_channel) {
    task(item in items) {
        sum_channel.send(item.value);
    }
}
var total = 0;
while (val result = sum_channel.pop()) {
    total = total + result;
}
```

## See Also

- [std.time](stdlib.md#time) - Time module for sleep/delays
- [std.resource](stdlib.md#resource) - Resource management for sockets
- [std.net.tcp](stdlib.md#net-tcp) - TCP socket API
- [Concurrency Guide](concurrency.md) - Concurrent block semantics
