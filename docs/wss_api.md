# WebSocket API Reference

> **Status:** This reference describes an aspirational API and does not match
> the current `std.wss` implementation (`client.Client().connect(url)`,
> `server.Server(host_=..., port_=...).start()/.accept()/.concurrent_serve()`
> with `Connection`/`Room` frames in `std/wss/server.lm` and `client.lm`).
> Treat the snippets below as design intent, not callable code. For the
> implemented concurrent serving contract see
> [concurrent_network_api.md](concurrent_network_api.md).

Lymar's production-ready WebSocket implementation provides bidirectional, full-duplex communication over HTTP/1.1 connections with RFC 6455 compliance, binary/text frame support, and automatic reconnection.

---

## Table of Contents

1. [Client API](#client-api)
2. [Server API](#server-api)
3. [Frame Types](#frame-types)
4. [Error Handling](#error-handling)
5. [Examples](#examples)

---

## Client API

### Overview

The WebSocket client initiates connections to WebSocket servers and sends/receives frames.

### Types

#### `Connection`
Represents an active WebSocket connection (client-side).

```lymar
frame Connection {
  pub var url: str;
  pub var state: str;              // "connecting", "open", "closing", "closed"
  pub var is_connected: bool;
  
  pub init(url: str) {
    // Initialize connection with server URL
  }
}
```

---

### Methods

#### `fn connect(url: str): Connection?WSSError`

Establish a WebSocket connection to the specified URL.

**Parameters:**
- `url: str` — WebSocket URL (e.g., `ws://localhost:8080/chat` or `wss://api.example.com/stream`)

**Returns:**
- `Connection` on success
- `WSSError` on failure (EmptyURL, InvalidURL, HandshakeFailed, ConnectionFailed, etc.)

**Example:**
```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080/chat")?;
print("Connected!");
```

---

#### `Connection.send(message: str): nil?WSSError`

Send a text message.

**Parameters:**
- `message: str` — Text to send

**Returns:**
- `nil` on success
- `WSSError` on failure (NotConnected, SendFailed, ConnectionClosed, etc.)

**Example:**
```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080/chat")?;
conn.send("Hello, WebSocket!")?;
```

---

#### `Connection.send_binary(data: [u8]): nil?WSSError`

Send binary data.

**Parameters:**
- `data: [u8]` — Binary data

**Returns:**
- `nil` on success
- `WSSError` on failure

**Example:**
```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080/binary")?;
val bytes = [0x00u8, 0x01u8, 0x02u8, 0x03u8];
conn.send_binary(bytes)?;
```

---

#### `Connection.receive(): str?WSSError`

Receive a text message (blocking).

**Returns:**
- Received message string
- `WSSError` on failure or connection closed

**Example:**
```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080/chat")?;

iter (msg in conn) {
  print("Received: {msg}");
}
```

---

#### `Connection.receive_binary(): [u8]?WSSError`

Receive binary data (blocking).

**Returns:**
- Received byte array
- `WSSError` on failure

---

#### `Connection.ping(): nil?WSSError`

Send a ping frame (keep-alive).

**Returns:**
- `nil` on success
- `WSSError` on failure

**Example:**
```lymar
import std.wss as wss;
import std.time as time;

val conn = wss.connect("ws://localhost:8080")?;

// Ping every 30 seconds
var last_ping = time.now();
iter (msg in conn) {
  val now = time.now();
  if (now - last_ping > 30000) {
    conn.ping()?;
    last_ping = now;
  }
  
  print("Received: {msg}");
}
```

---

#### `Connection.close(): nil?WSSError`

Close the WebSocket connection gracefully.

**Returns:**
- `nil` on success
- `WSSError` on failure

**Example:**
```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080")?;
conn.send("bye")?;
conn.close()?;
print("Connection closed");
```

---

#### `Connection.close_with_code(code: int): nil?WSSError`

Close with a specific status code (RFC 6455).

**Parameters:**
- `code: int` — Close code (1000 = normal, 1001 = away, 1002 = protocol error, 1003 = unsupported, etc.)

**Returns:**
- `nil` on success
- `WSSError` on failure

---

## Server API

### Overview

The WebSocket server accepts client connections and broadcasts messages to multiple clients.

### Types

#### `Connection` (Server-side)
Represents an accepted WebSocket connection.

```lymar
frame Connection {
  pub var state: str;
  pub var remote_addr: str;
  
  pub fn receive(): str?WSSError;
  pub fn receive_binary(): [u8]?WSSError;
  pub fn send(message: str): nil?WSSError;
  pub fn send_binary(data: [u8]): nil?WSSError;
  pub fn close(): nil?WSSError;
}
```

#### `Server`
WebSocket server listener.

```lymar
frame Server {
  pub var port: int;
  pub var is_running: bool;
  pub var clients: [Connection];
  
  pub init(port: int) {
    // Initialize server on specified port
  }
  
  pub fn listen(): nil?WSSError {
    // Start listening for connections
  }
  
  pub fn accept(): Connection?WSSError {
    // Accept next incoming connection
  }
  
  pub fn broadcast(message: str): nil {
    // Send message to all connected clients
  }
  
  pub fn shutdown(): nil {
    // Shutdown server and close all connections
  }
}
```

---

### Methods

#### `Server.listen(): nil?WSSError`

Start listening for incoming WebSocket connections.

**Returns:**
- `nil` on success
- `WSSError` on failure (PortBindFailed, ListenFailed, etc.)

**Example:**
```lymar
import std.wss as wss;

val server = wss.Server(8080);
server.listen()?;
print("WebSocket server listening on :8080");
```

---

#### `Server.accept(): Connection?WSSError`

Accept next incoming client connection (blocking).

**Returns:**
- `Connection` on success
- `WSSError` on failure or server shutdown

**Example:**
```lymar
import std.wss as wss;

frame ChatServer {
  pub var server: wss.Server;
  pub var clients: [wss.Connection];
  
  pub fn run(): nil {
    self.server.listen()?;
    
    iter (conn in self.server.accept()) {
      self.clients = append(self.clients, conn);
      self.handle_client(conn);
    }
  }
  
  pub fn handle_client(conn: wss.Connection): nil {
    iter (msg in conn.receive()) {
      self.broadcast(msg);
    }
  }
  
  pub fn broadcast(message: str): nil {
    iter (client in self.clients) {
      client.send(message)?;
    }
  }
}
```

---

#### `Server.broadcast(message: str): nil`

Send a message to all connected clients.

**Parameters:**
- `message: str` — Message to broadcast

**Example:**
```lymar
import std.wss as wss;

val server = wss.Server(8080);
server.listen()?;

// Accept connections and broadcast
// ...

server.broadcast("Hello, all clients!");
```

---

#### `Server.shutdown(): nil`

Shutdown the server and close all client connections.

**Example:**
```lymar
import std.wss as wss;

val server = wss.Server(8080);
server.listen()?;

// ... handle connections ...

server.shutdown();
print("Server shutdown");
```

---

## Frame Types

RFC 6455 defines the following frame types:

### Text Frame (0x1)
Text message encoded as UTF-8.

```lymar
conn.send("Hello, World!")?;
```

---

### Binary Frame (0x2)
Binary data.

```lymar
val data = [0x48u8, 0x65u8, 0x6cu8, 0x6cu8, 0x6fu8]; // "Hello"
conn.send_binary(data)?;
```

---

### Close Frame (0x8)
Close connection with optional status code and reason.

```lymar
conn.close()?;                      // Normal close
conn.close_with_code(1000)?;        // Close with code
```

---

### Ping Frame (0x9)
Keep-alive ping (server should respond with pong).

```lymar
conn.ping()?;
```

---

### Pong Frame (0xa)
Response to ping (usually handled automatically).

---

## Error Handling

### WSSError Types

```lymar
enum WSSError {
  EmptyURL,
  InvalidURL,
  HandshakeFailed,
  NotConnected,
  SendFailed,
  ReceiveFailed,
  ConnectionClosed,
  PortBindFailed,
  ListenFailed,
  ProtocolError,
  UnsupportedVersion,
}
```

### Error Propagation

Use `?` for automatic error propagation:

```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080")?;
conn.send("Hello")?;
val msg = conn.receive()?;
```

### Error Handling with `? else`

Handle errors inline:

```lymar
import std.wss as wss;

val conn = wss.connect("ws://localhost:8080")? else {
  print("Connection failed: {err}");
  return nil;
};

conn.send("Hello")? else {
  print("Send failed: {err}");
  return nil;
};
```

---

## Examples

### Simple Client

```lymar
import std.wss as wss;

pub fn main(): nil {
  val conn = wss.connect("ws://echo.websocket.org")?;
  
  conn.send("Hello, Echo Server!")?;
  
  val response = conn.receive()?;
  print("Echo: {response}");
  
  conn.close()?;
}
```

---

### Chat Server

```lymar
import std.wss as wss;

frame ChatServer {
  pub var server: wss.Server;
  pub var clients: [wss.Connection];
  
  pub init(port: int) {
    self.server = wss.Server(port);
    self.clients = [];
  }
  
  pub fn start(): nil {
    self.server.listen()?;
    print("Chat server listening on :{self.server.port}");
    
    iter (client_conn in self.server.accept()) {
      print("New client: {client_conn.remote_addr}");
      self.clients = append(self.clients, client_conn);
      self.handle_client(client_conn);
    }
  }
  
  pub fn handle_client(conn: wss.Connection): nil {
    iter (msg in conn.receive()) {
      print("[{conn.remote_addr}] {msg}");
      self.broadcast("{conn.remote_addr}: {msg}");
    }
    
    self.remove_client(conn);
  }
  
  pub fn broadcast(message: str): nil {
    iter (client in self.clients) {
      client.send(message)?;
    }
  }
  
  pub fn remove_client(conn: wss.Connection): nil {
    // Remove disconnected client
    var new_clients: [wss.Connection] = [];
    iter (client in self.clients) {
      if (client.remote_addr != conn.remote_addr) {
        new_clients = append(new_clients, client);
      }
    }
    self.clients = new_clients;
  }
}

pub fn main(): nil {
  val server = ChatServer(8080);
  server.start();
}
```

---

### Client with Keep-Alive

```lymar
import std.wss as wss;
import std.time as time;

pub fn main(): nil {
  val conn = wss.connect("ws://localhost:8080/stream")?;
  
  var last_ping = time.now();
  
  iter (msg in conn.receive()) {
    val now = time.now();
    
    // Ping every 30 seconds
    if (now - last_ping > 30000) {
      conn.ping()?;
      last_ping = now;
    }
    
    print("Received: {msg}");
  }
  
  conn.close()?;
}
```

---

### Bi-directional Communication

```lymar
import std.wss as wss;

pub fn main(): nil {
  val conn = wss.connect("ws://localhost:8080/bidirect")?;
  
  // Send initial message
  conn.send("Hello, Server!")?;
  
  // Receive response
  val response = conn.receive()?;
  print("Response: {response}");
  
  // Send another message
  conn.send("Got your response!")?;
  
  conn.close()?;
}
```

---

## Status Codes (RFC 6455)

| Code | Meaning |
|------|---------|
| 1000 | Normal Closure |
| 1001 | Going Away |
| 1002 | Protocol Error |
| 1003 | Unsupported Data |
| 1005 | No Status Rcvd |
| 1006 | Abnormal Closure |
| 1007 | Invalid Frame Payload Data |
| 1008 | Policy Violation |
| 1009 | Message Too Big |
| 1010 | Missing Extension |
| 1011 | Internal Error |
| 1012 | Service Restart |
| 1013 | Try Again Later |
| 3000-3999 | Reserved for libraries |
| 4000-4999 | Reserved for applications |

---

## See Also

- [HTTP API](http_api.md)
- [QUIC API](quic_api.md)
- [RFC 6455: WebSocket Protocol](https://tools.ietf.org/html/rfc6455)
