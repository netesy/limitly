# QUIC API Reference

Lymar's production-ready QUIC implementation provides multiplexed, low-latency connections with RFC 9000 compliance, stream-based communication, and congestion control.

---

## Table of Contents

1. [Client API](#client-api)
2. [Server API](#server-api)
3. [Stream API](#stream-api)
4. [Configuration](#configuration)
5. [Error Handling](#error-handling)
6. [Examples](#examples)

---

## Client API

### Overview

The QUIC client initiates connections to QUIC servers and creates streams for communication.

### Types

#### `Connection`
Represents a client-initiated QUIC connection.

```lymar
frame Connection {
  pub var remote_addr: str;
  pub var state: str;              // "open", "draining", "closed"
  pub var config: QuicConfig;
  pub var streams: {int: QuicStream};
  
  pub init(config: QuicConfig) {
    // Initialize connection with config
  }
}
```

#### `QuicStream`
Represents a QUIC stream (bidirectional or unidirectional).

```lymar
frame QuicStream {
  pub var stream_id: int;
  pub var state: str;              // "open", "half-closed-local", "half-closed-remote", "closed", "reset"
  pub var send_window: int;        // Available bytes to send
  pub var recv_window: int;        // Available bytes to receive
  
  pub fn write(data: [u8]): nil?QuicError;
  pub fn read(): [u8]?QuicError;
  pub fn close(): nil?QuicError;
  pub fn reset(error_code: int): nil?QuicError;
}
```

---

### Methods

#### `fn connect(address: str, port: int, config: QuicConfig): Connection?QuicError`

Establish a QUIC connection.

**Parameters:**
- `address: str` — Server address (IP or hostname)
- `port: int` — Server port (typically 443 for QUIC)
- `config: QuicConfig` — Connection configuration

**Returns:**
- `Connection` on success
- `QuicError` on failure (ConnectionRefused, Timeout, etc.)

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;
print("Connected!");
```

---

#### `Connection.open_stream_bidi(): QuicStream?QuicError`

Open a bidirectional stream (can send and receive).

**Returns:**
- `QuicStream` on success
- `QuicError` on failure (StreamLimitExceeded, ConnectionClosed, etc.)

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;

val stream = conn.open_stream_bidi()?;
stream.write([0x48u8, 0x65u8, 0x6cu8, 0x6cu8, 0x6fu8])?; // "Hello"
```

---

#### `Connection.open_stream_uni(): QuicStream?QuicError`

Open a unidirectional stream (can only send, not receive).

**Returns:**
- `QuicStream` on success
- `QuicError` on failure

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;

val stream = conn.open_stream_uni()?;
stream.write("One-way message")?;
```

---

#### `Connection.accept_stream(): QuicStream?QuicError`

Accept an incoming stream initiated by the peer (server-side).

**Returns:**
- `QuicStream` on success
- `QuicError` on failure or connection closed

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val listener = quic.QuicListener(config);

iter (conn in listener.accept_connection()) {
  iter (stream in conn.accept_stream()) {
    val data = stream.read()?;
    print("Received: {data}");
  }
}
```

---

#### `Connection.close(): nil?QuicError`

Close the connection gracefully.

**Returns:**
- `nil` on success
- `QuicError` on failure

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;

// Use connection...

conn.close()?;
```

---

#### `Connection.close_with_code(code: int): nil?QuicError`

Close connection with specific error code.

**Parameters:**
- `code: int` — Application error code (0x00-0xff for HTTP/3, etc.)

---

## Server API

### Overview

The QUIC server accepts incoming connections and manages multiple concurrent streams.

### Types

#### `Listener`
QUIC server listener.

```lymar
frame QuicListener {
  pub var address: str;
  pub var port: int;
  pub var config: QuicConfig;
  pub var is_listening: bool;
  
  pub init(config: QuicConfig) {
    // Initialize listener with config
  }
}
```

#### `Connection` (Server-side)
Accepted incoming connection.

```lymar
frame Connection {
  pub var remote_addr: str;
  pub var state: str;
  pub var config: QuicConfig;
  
  pub fn accept_stream(): QuicStream?QuicError;
  pub fn close(): nil?QuicError;
}
```

---

### Methods

#### `QuicListener.listen(address: str, port: int): nil?QuicError`

Start listening for incoming QUIC connections.

**Parameters:**
- `address: str` — Bind address (e.g., "0.0.0.0" for all interfaces)
- `port: int` — Bind port

**Returns:**
- `nil` on success
- `QuicError` on failure (PortBindFailed, ListenFailed, etc.)

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val listener = quic.QuicListener(config);

listener.listen("0.0.0.0", 443)?;
print("QUIC listener on :443");
```

---

#### `QuicListener.accept_connection(): Connection?QuicError`

Accept next incoming connection (blocking).

**Returns:**
- `Connection` on success
- `QuicError` on failure or listener closed

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val listener = quic.QuicListener(config);

listener.listen("0.0.0.0", 443)?;

iter (conn in listener.accept_connection()) {
  print("New connection: {conn.remote_addr}");
  handle_connection(conn);
}
```

---

#### `QuicListener.close(): nil`

Close the listener (stop accepting new connections).

---

## Stream API

### Overview

Streams are the primary communication unit in QUIC, multiplexed over a single connection.

### Types

#### `QuicStream`

```lymar
frame QuicStream {
  pub var stream_id: int;
  pub var direction: str;          // "bidi" or "uni"
  pub var initiator: str;          // "local" or "remote"
  pub var state: str;              // "open", "half-closed-local", "half-closed-remote", "closed", "reset"
  pub var send_window: int;        // Flow control send limit (bytes)
  pub var recv_window: int;        // Flow control recv limit (bytes)
}
```

---

### Methods

#### `QuicStream.write(data: [u8]): nil?QuicError`

Write data to the stream.

**Parameters:**
- `data: [u8]` — Bytes to send

**Returns:**
- `nil` on success
- `QuicError` on failure (NotOpen, FlowControlBlocked, ConnectionClosed, etc.)

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;

val stream = conn.open_stream_bidi()?;
stream.write([0x01u8, 0x02u8, 0x03u8])?;
```

---

#### `QuicStream.read(): [u8]?QuicError`

Read data from the stream (blocking).

**Returns:**
- Received byte array
- `QuicError` on failure or stream closed

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val listener = quic.QuicListener(config);

listener.listen("0.0.0.0", 443)?;

iter (conn in listener.accept_connection()) {
  iter (stream in conn.accept_stream()) {
    val data = stream.read()?;
    print("Received {len(data)} bytes");
  }
}
```

---

#### `QuicStream.close(): nil?QuicError`

Close the stream (send FIN).

**Returns:**
- `nil` on success
- `QuicError` on failure

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;

val stream = conn.open_stream_bidi()?;
stream.write("Hello")?;
stream.close()?;
```

---

#### `QuicStream.reset(error_code: int): nil?QuicError`

Reset the stream (abort with error code).

**Parameters:**
- `error_code: int` — Error code (0x00 = no error, etc.)

**Returns:**
- `nil` on success
- `QuicError` on failure

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;

val stream = conn.open_stream_bidi()?;

if (error_occurred) {
  stream.reset(1)?; // Error code 1
}
```

---

## Configuration

### Types

#### `QuicConfig`
Configuration for QUIC connections.

```lymar
frame QuicConfig {
  pub var max_idle_timeout: int;           // Milliseconds (default: 30000)
  pub var initial_max_stream_data_bidi: int;  // Bytes (default: 4MB)
  pub var initial_max_stream_data_uni: int;   // Bytes (default: 2MB)
  pub var initial_max_data: int;           // Connection-level limit (default: 16MB)
  pub var max_bidi_streams: int;           // Max concurrent bidi streams (default: 100)
  pub var max_uni_streams: int;            // Max concurrent uni streams (default: 100)
  pub var cc_algorithm: str;               // "reno" or "bbr" (default: "reno")
}
```

---

### Staged Functions

#### `default_quic_config(): QuicConfig`

Default configuration (balanced for general use).

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
// idle_timeout: 30s, max_data: 16MB, max_streams: 100 each
```

---

#### `performance_tuned_quic_config(): QuicConfig`

Tuned for high performance (larger limits, BBR congestion control).

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.performance_tuned_quic_config();
// idle_timeout: 60s, max_data: 100MB, max_streams: 1000, cc: bbr
```

---

#### `conservative_quic_config(): QuicConfig`

Conservative configuration (smaller limits for resource-constrained environments).

**Example:**
```lymar
import std.net.quic as quic;

val config = quic.conservative_quic_config();
// idle_timeout: 10s, max_data: 1MB, max_streams: 10 each, cc: reno
```

---

## Error Handling

### QuicError Types

```lymar
enum QuicError {
  NoError,
  InternalError,
  ConnectionRefused,
  FlowControlError,
  StreamLimitExceeded,
  StreamStateError,
  ConnectionClosed,
  ProtocolViolation,
  InvalidAddress,
  Timeout,
  PortBindFailed,
  ListenFailed,
}
```

### Error Propagation

Use `?` for automatic error propagation:

```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)?;
val stream = conn.open_stream_bidi()?;
stream.write([0x01u8])?;
```

### Error Handling with `? else`

Handle errors inline:

```lymar
import std.net.quic as quic;

val config = quic.default_quic_config();
val conn = quic.connect("localhost", 443, config)? else {
  print("Connection failed: {err}");
  return nil;
};
```

---

## Examples

### Simple QUIC Client

```lymar
import std.net.quic as quic;

pub fn main(): nil {
  val config = quic.default_quic_config();
  val conn = quic.connect("localhost", 443, config)?;
  
  val stream = conn.open_stream_bidi()?;
  stream.write([0x48u8, 0x65u8, 0x6cu8, 0x6cu8, 0x6fu8])?; // "Hello"
  
  val response = stream.read()?;
  print("Response: {response}");
  
  stream.close()?;
  conn.close()?;
}
```

---

### QUIC Server with Multiple Streams

```lymar
import std.net.quic as quic;

frame QuicEchoServer {
  pub var listener: quic.QuicListener;
  
  pub init() {
    val config = quic.default_quic_config();
    self.listener = quic.QuicListener(config);
  }
  
  pub fn start(): nil {
    self.listener.listen("0.0.0.0", 443)?;
    print("QUIC server listening on :443");
    
    iter (conn in self.listener.accept_connection()) {
      self.handle_connection(conn);
    }
  }
  
  pub fn handle_connection(conn: quic.Connection): nil {
    // Handle multiple streams on one connection
    iter (stream in conn.accept_stream()) {
      self.handle_stream(stream);
    }
  }
  
  pub fn handle_stream(stream: quic.QuicStream): nil {
    iter (data in stream.read()) {
      // Echo back
      stream.write(data)?;
    }
    
    stream.close()?;
  }
}

pub fn main(): nil {
  val server = QuicEchoServer();
  server.start();
}
```

---

### High-Performance QUIC Connection

```lymar
import std.net.quic as quic;

pub fn main(): nil {
  // Use performance-tuned config
  val config = quic.performance_tuned_quic_config();
  val conn = quic.connect("api.example.com", 443, config)?;
  
  // Open multiple parallel streams for pipelining
  val stream1 = conn.open_stream_bidi()?;
  val stream2 = conn.open_stream_bidi()?;
  val stream3 = conn.open_stream_bidi()?;
  
  // Send requests in parallel
  stream1.write("GET /data1 HTTP/3\r\n\r\n")?;
  stream2.write("GET /data2 HTTP/3\r\n\r\n")?;
  stream3.write("GET /data3 HTTP/3\r\n\r\n")?;
  
  // Receive responses
  val resp1 = stream1.read()?;
  val resp2 = stream2.read()?;
  val resp3 = stream3.read()?;
  
  stream1.close()?;
  stream2.close()?;
  stream3.close()?;
  
  conn.close()?;
}
```

---

### Multiplexed QUIC Streams

```lymar
import std.net.quic as quic;

pub fn main(): nil {
  val config = quic.default_quic_config();
  val conn = quic.connect("localhost", 443, config)?;
  
  // Create multiple bidirectional streams
  var streams: [quic.QuicStream] = [];
  
  iter (i in 0..10) {
    val stream = conn.open_stream_bidi()?;
    streams = append(streams, stream);
  }
  
  // Send data on all streams
  iter (stream in streams) {
    stream.write("Hello from stream {stream.stream_id}")?;
  }
  
  // Receive from all streams
  iter (stream in streams) {
    val data = stream.read()?;
    print("Stream {stream.stream_id}: {data}");
    stream.close()?;
  }
  
  conn.close()?;
}
```

---

## Stream State Diagram

```
                        OPEN
                       /    \
                      /      \
            send FIN /        \ recv FIN
                    /          \
      HALF-CLOSED- - - - - - - HALF-CLOSED-
         LOCAL               REMOTE
              \              /
               \            /
            both FIN        / recv FIN
               \          /
                \        /
                 CLOSED
                 
If RESET_STREAM: → RESET
```

---

## Flow Control

Stream-level flow control limits bytes sent/received:
- **Initial send window**: Configured in QuicConfig
- **Initial receive window**: Configured in QuicConfig
- **Window updates**: Sent automatically when receiving data

Connection-level flow control limits total bytes across all streams.

---

## See Also

- [HTTP API](http_api.md)
- [WebSocket API](wss_api.md)
- [RFC 9000: QUIC: A UDP-Based Multiplexed and Secure Transport](https://tools.ietf.org/html/rfc9000)
