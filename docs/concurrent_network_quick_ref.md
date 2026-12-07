# Concurrent Network API - Quick Reference

## Import

```lymar
import std.net.concurrent as concurrent;
import std.net.tcp as tcp;
```

## Core Types

| Type | Purpose |
|------|---------|
| `ConnectionEnvelope` | Wraps accepted TCP connection |
| `DatagramEnvelope` | Wraps UDP datagram |
| `DNSRequest` | DNS query |
| `DNSResponse` | DNS response |

## Handler Traits

| Trait | Method |
|-------|--------|
| `ConnectionHandler` | `fn handle(envelope: ConnectionEnvelope): nil` |
| `DatagramHandler` | `fn handle(envelope: DatagramEnvelope): nil` |
| `DNSHandler` | `fn handle(request: DNSRequest): DNSResponse` |

## ConcurrentTCPServer (In Development)

```lymar
// Create server
var server = concurrent.ConcurrentTCPServer();

// Bind to address/port
server.bind("0.0.0.0", 8080)?;
server.listen(128)?;

// Define handler
fn handle_conn(socket: tcp.Socket, addr: str, port: int): nil {
    print("Connected: {addr}:{port}");
    socket.close();
}

// Start concurrent listening
server.listen_concurrent(handle_conn, 4);  // 4 worker cores

// Shutdown
server.shutdown_async();
```

## Concurrent Handler Pattern

```lymar
concurrent(cores=4, on_error=Continue) {
    iter (item in items) {
        // Process in parallel
        handler(item);
    }
}
```

## Common Parameters

| Parameter | Type | Purpose |
|-----------|------|---------|
| `cores` | `int` | Number of worker threads (default 4) |
| `timeout_ms` | `int` | Auto-shutdown after delay (0 = no timeout) |
| `on_error` | enum | Error handling (Continue = skip, Stop = halt) |

## Performance Tips

1. **Set cores to CPU count**
   ```lymar
   concurrent(cores=4)  // For 4-core system
   ```

2. **Use on_error=Continue for resilience**
   ```lymar
   concurrent(cores=4, on_error=Continue)
   ```

3. **Handler must close resources**
   ```lymar
   socket.close();
   ```

4. **No shared mutable state in concurrent block**
   ```lymar
   // ❌ WRONG: counter = counter + 1;
   // ✓ RIGHT: Use channels for data passing
   ```

## Example: Echo Server Pattern

```lymar
import std.net.tcp as tcp;
import std.net.concurrent as concurrent;

fn echo_handler(socket: tcp.Socket, addr: str, port: int): nil {
    print("Echo client: {addr}:{port}");
    
    // Read data
    match (socket.recv()) {
        err e => print("Error: {e}"),
        val data => {
            // Echo back
            socket.send(data)?;
        }
    }
    
    socket.close();
}

fn main(): int {
    var server = tcp.Server();
    server.bind("0.0.0.0", 9999)?;
    server.listen(128)?;
    
    // Listen concurrently with 4 workers
    concurrent(cores=4) {
        while (server.poll_listen()) {
            match (server.try_accept()?) {
                nil => {},
                val socket => {
                    echo_handler(socket, socket.peer_addr, socket.peer_port);
                }
            }
        }
    }
    
    return 0;
}
```

## Troubleshooting Quick Links

- **Connection refused** → Check bind/listen
- **Slow performance** → Profile handler, check I/O-bound vs CPU-bound
- **Data race error** → Use channels, not outer variable mutation
- **Handler timeout** → Implement timeout_ms parameter
- **Memory leak** → Ensure resources closed in handlers

## See Also

- Full documentation: `docs/concurrent_network_api.md`
- Examples: `examples/concurrent_handler_pattern.lm`
- TCP API: `std/net/tcp`
- Concurrency guide: `docs/concurrency.md`
