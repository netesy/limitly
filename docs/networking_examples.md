# Lymar Networking Examples

Practical examples for HTTP/1.1, WebSocket, QUIC, and middleware usage in production scenarios.

---

## Table of Contents

1. [HTTP Client Examples](#http-client-examples)
2. [HTTP Server Examples](#http-server-examples)
3. [WebSocket Examples](#websocket-examples)
4. [QUIC Examples](#quic-examples)
5. [Advanced Patterns](#advanced-patterns)

---

## HTTP Client Examples

### Basic GET Request

```lymar
import std.http as http;

pub fn fetch_user(user_id: int): nil {
  val client = http.Client("https://api.example.com");
  
  val response = client.get("/users/{user_id}")? else {
    print("Failed to fetch user");
    return nil;
  };
  
  if (response.status == http.STATUS_OK) {
    print("User: {response.body}");
  } else {
    print("Error: {response.status} {response.reason}");
  }
}
```

---

### POST with JSON

```lymar
import std.http as http;

frame User {
  pub var id: int;
  pub var name: str;
  pub var email: str;
}

pub fn create_user(name: str, email: str): User | nil {
  val client = http.Client("https://api.example.com");
  
  val body = "{\"name\": \"{name}\", \"email\": \"{email}\"}";
  
  val response = client.post("/users", body)? else {
    print("Failed to create user");
    return nil;
  };
  
  if (response.status == http.STATUS_CREATED) {
    print("User created: {response.body}");
    return User(id=1, name=name, email=email);
  } else {
    print("Creation failed: {response.status}");
    return nil;
  }
}
```

---

### Retry Logic with Exponential Backoff

```lymar
import std.http as http;
import std.time as time;

pub fn fetch_with_retries(url: str, max_retries: int): str | nil {
  val client = http.Client("");
  
  var retry_count = 0;
  var backoff_ms = 100;
  
  while (retry_count < max_retries) {
    val response = client.get(url)? else {
      retry_count = retry_count + 1;
      
      if (retry_count < max_retries) {
        print("Retry {retry_count} after {backoff_ms}ms");
        // Sleep for backoff_ms (pseudo-code)
        backoff_ms = backoff_ms * 2;
      }
      
      continue;
    };
    
    if (response.status == http.STATUS_OK) {
      return response.body;
    } else if (response.status == 429 or response.status == 503) {
      // Rate limited or service unavailable
      retry_count = retry_count + 1;
      continue;
    } else {
      print("Error: {response.status}");
      return nil;
    }
  }
  
  print("All retries exhausted");
  return nil;
}
```

---

### Parallel Requests

```lymar
import std.http as http;

pub fn fetch_multiple_users(user_ids: [int]): nil {
  val client = http.Client("https://api.example.com");
  
  var responses: [http.Response] = [];
  
  iter (user_id in user_ids) {
    val response = client.get("/users/{user_id}")?;
    responses = append(responses, response);
  }
  
  iter (response in responses) {
    print("User: {response.body}");
  }
}
```

---

## HTTP Server Examples

### Simple Static Server

```lymar
import std.http as http;

frame StaticServer {
  pub var server: http.Server;
  
  pub init(port: int) {
    self.server = http.Server(port);
  }
  
  pub fn start(): nil {
    self.server.listen()?;
    print("Static server on :{self.server.port}");
  }
}

pub fn main(): nil {
  val server = StaticServer(8080);
  server.start();
}
```

---

### API Server with Middleware

```lymar
import std.http as http;

frame APIServer {
  pub var server: http.Server;
  pub var users: {int: str};
  
  pub init(port: int) {
    self.server = http.Server(port);
    
    // Add middleware
    self.server.use_middleware(http.RequestLoggingMiddleware());
    self.server.use_middleware(http.CORSMiddleware());
    self.server.use_middleware(http.SecurityHeadersMiddleware());
    self.server.use_middleware(http.RateLimitMiddleware());
    
    self.users = { 1: "Alice", 2: "Bob", 3: "Charlie" };
  }
  
  pub fn handle_get_users(req: http.ServerRequest): http.ServerResponse {
    val res = http.ServerResponse();
    res.status = http.STATUS_OK;
    res.reason = "OK";
    res.headers = { "Content-Type": "application/json" };
    
    // Build JSON response
    var users_json = "[";
    iter (key, value in self.users) {
      users_json = users_json + "{\"id\": {key}, \"name\": \"{value}\"},";
    }
    users_json = users_json + "]";
    
    res.body = users_json;
    return res;
  }
  
  pub fn handle_post_users(req: http.ServerRequest): http.ServerResponse {
    val res = http.ServerResponse();
    
    if (req.body == nil or req.body == "") {
      res.status = http.STATUS_BAD_REQUEST;
      res.reason = "Bad Request";
      res.body = "Missing body";
      return res;
    }
    
    // Parse user from body (simplified)
    val next_id = len(self.users) + 1;
    self.users[next_id] = req.body;
    
    res.status = http.STATUS_CREATED;
    res.reason = "Created";
    res.body = "{\"id\": {next_id}}";
    return res;
  }
  
  pub fn start(): nil {
    self.server.listen()?;
    print("API server on :{self.server.port}");
  }
}

pub fn main(): nil {
  val server = APIServer(8080);
  server.start();
}
```

---

### Request Routing

```lymar
import std.http as http;

frame Router {
  pub var routes: {str: fn(http.ServerRequest): http.ServerResponse};
  
  pub init() {
    self.routes = {};
  }
  
  pub fn register(path: str, handler: fn(http.ServerRequest): http.ServerResponse): nil {
    self.routes[path] = handler;
  }
  
  pub fn route(req: http.ServerRequest): http.ServerResponse {
    val handler = self.routes[req.path];
    
    if (handler != nil) {
      return handler(req);
    } else {
      val res = http.ServerResponse();
      res.status = http.STATUS_NOT_FOUND;
      res.reason = "Not Found";
      res.body = "404 Not Found";
      return res;
    }
  }
}

pub fn main(): nil {
  val router = Router();
  
  router.register("/", fn (req: http.ServerRequest): http.ServerResponse {
    val res = http.ServerResponse();
    res.status = http.STATUS_OK;
    res.body = "Home page";
    return res;
  });
  
  router.register("/about", fn (req: http.ServerRequest): http.ServerResponse {
    val res = http.ServerResponse();
    res.status = http.STATUS_OK;
    res.body = "About page";
    return res;
  });
}
```

---

### Graceful Shutdown

```lymar
import std.http as http;
import std.time as time;

pub fn main(): nil {
  val server = http.Server(8080);
  
  server.listen()?;
  print("Server started. Shutdown in 60 seconds...");
  
  val start = time.now();
  while (time.now() - start < 60000) {
    // Handle requests...
  }
  
  print("Shutting down gracefully...");
  server.shutdown_graceful();
  print("Server stopped");
}
```

---

## WebSocket Examples

### Chat Server

```lymar
import std.wss as wss;

frame ChatRoom {
  pub var name: str;
  pub var clients: [wss.Connection];
  
  pub init(name: str) {
    self.name = name;
    self.clients = [];
  }
  
  pub fn add_client(conn: wss.Connection): nil {
    self.clients = append(self.clients, conn);
    self.broadcast("User joined {conn.remote_addr}");
  }
  
  pub fn remove_client(addr: str): nil {
    var new_clients: [wss.Connection] = [];
    
    iter (client in self.clients) {
      if (client.remote_addr != addr) {
        new_clients = append(new_clients, client);
      }
    }
    
    self.clients = new_clients;
  }
  
  pub fn broadcast(message: str): nil {
    iter (client in self.clients) {
      client.send(message)?;
    }
  }
  
  pub fn handle_message(sender_addr: str, message: str): nil {
    self.broadcast("{sender_addr}: {message}");
  }
}

pub fn main(): nil {
  val server = wss.Server(8080);
  val chat_room = ChatRoom("General");
  
  server.listen()?;
  print("WebSocket server on :8080");
  
  iter (client_conn in server.accept()) {
    chat_room.add_client(client_conn);
    
    iter (msg in client_conn.receive()) {
      chat_room.handle_message(client_conn.remote_addr, msg);
    }
    
    chat_room.remove_client(client_conn.remote_addr);
  }
}
```

---

### Client with Auto-Reconnect

```lymar
import std.wss as wss;
import std.time as time;

pub fn connect_with_retry(url: str, max_retries: int): wss.Connection | nil {
  var retry_count = 0;
  var backoff_ms = 1000;
  
  while (retry_count < max_retries) {
    val conn = wss.connect(url)? else {
      retry_count = retry_count + 1;
      
      if (retry_count < max_retries) {
        print("Reconnecting in {backoff_ms}ms...");
        // Sleep for backoff_ms (pseudo-code)
        backoff_ms = (backoff_ms * 2) as int;
      }
      
      continue;
    };
    
    print("Connected!");
    return conn;
  }
  
  print("Failed to connect after {max_retries} retries");
  return nil;
}

pub fn main(): nil {
  val conn = connect_with_retry("ws://localhost:8080", 5)?;
  
  iter (msg in conn.receive()) {
    print("Received: {msg}");
  }
}
```

---

### Live Data Stream

```lymar
import std.wss as wss;
import std.time as time;

frame DataStreamClient {
  pub var conn: wss.Connection;
  
  pub fn connect(url: str): nil {
    self.conn = wss.connect(url)?;
  }
  
  pub fn start_streaming(): nil {
    iter (data in self.conn.receive()) {
      self.process_data(data);
    }
  }
  
  pub fn process_data(data: str): nil {
    print("Data: {data}");
    // Process streaming data
  }
}

pub fn main(): nil {
  val client = DataStreamClient();
  client.connect("ws://api.example.com/stream")?;
  client.start_streaming();
}
```

---

## QUIC Examples

### Simple Echo Client

```lymar
import std.net.quic as quic;

pub fn main(): nil {
  val config = quic.default_quic_config();
  val conn = quic.connect("localhost", 443, config)?;
  
  val stream = conn.open_stream_bidi()?;
  
  stream.write("Hello, QUIC!")?;
  val response = stream.read()?;
  
  print("Echo: {response}");
  
  stream.close()?;
  conn.close()?;
}
```

---

### High-Performance Multiplexed Streams

```lymar
import std.net.quic as quic;

pub fn main(): nil {
  val config = quic.performance_tuned_quic_config();
  val conn = quic.connect("api.example.com", 443, config)?;
  
  // Open 10 parallel streams
  var streams: [quic.QuicStream] = [];
  
  iter (i in 0..10) {
    val stream = conn.open_stream_bidi()?;
    streams = append(streams, stream);
    
    // Send request on each stream
    val request = "GET /data/{i} HTTP/3\r\n\r\n";
    stream.write(request)?;
  }
  
  // Receive responses
  iter (stream in streams) {
    val response = stream.read()?;
    print("Response from stream {stream.stream_id}: {len(response)} bytes");
    stream.close()?;
  }
  
  conn.close()?;
}
```

---

### QUIC Server

```lymar
import std.net.quic as quic;

frame QuicServer {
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
    iter (stream in conn.accept_stream()) {
      self.handle_stream(stream);
    }
  }
  
  pub fn handle_stream(stream: quic.QuicStream): nil {
    iter (data in stream.read()) {
      print("Received {len(data)} bytes from {stream.stream_id}");
      
      // Echo back
      stream.write(data)?;
    }
    
    stream.close()?;
  }
}

pub fn main(): nil {
  val server = QuicServer();
  server.start();
}
```

---

## Advanced Patterns

### Request/Response with Correlation IDs

```lymar
import std.http as http;

frame RequestLogger {
  pub var request_id: str;
  
  pub init(request_id: str) {
    self.request_id = request_id;
  }
  
  pub fn log(message: str): nil {
    print("[{self.request_id}] {message}");
  }
}

pub fn handle_request_with_logging(req: http.ServerRequest): http.ServerResponse {
  val request_id = req.headers["X-Request-ID"] | "unknown";
  val logger = RequestLogger(request_id);
  
  logger.log("Request: {req.method} {req.path}");
  
  val res = http.ServerResponse();
  res.status = http.STATUS_OK;
  res.headers = { "X-Request-ID": request_id };
  
  logger.log("Response: {res.status}");
  
  return res;
}
```

---

### Connection Pooling

```lymar
import std.http as http;

frame ConnectionPool {
  pub var base_url: str;
  pub var connections: [http.Client];
  pub var pool_size: int;
  
  pub init(base_url: str, pool_size: int) {
    self.base_url = base_url;
    self.pool_size = pool_size;
    self.connections = [];
  }
  
  pub fn get_client(): http.Client {
    if (len(self.connections) > 0) {
      val client = self.connections[0];
      var new_connections: [http.Client] = [];
      
      iter (i in 1..len(self.connections)) {
        new_connections = append(new_connections, self.connections[i]);
      }
      
      self.connections = new_connections;
      return client;
    } else {
      return http.Client(self.base_url);
    }
  }
  
  pub fn release_client(client: http.Client): nil {
    if (len(self.connections) < self.pool_size) {
      self.connections = append(self.connections, client);
    }
  }
}
```

---

### Rate-Limited Request Queue

```lymar
import std.http as http;
import std.time as time;

frame RateLimitedQueue {
  pub var client: http.Client;
  pub var requests_per_second: int;
  pub var last_request_time: int;
  pub var request_queue: [str];
  
  pub init(client: http.Client, requests_per_second: int) {
    self.client = client;
    self.requests_per_second = requests_per_second;
    self.last_request_time = time.now();
    self.request_queue = [];
  }
  
  pub fn enqueue(url: str): nil {
    self.request_queue = append(self.request_queue, url);
  }
  
  pub fn process_queue(): nil {
    iter (url in self.request_queue) {
      val now = time.now();
      val delay_ms = 1000 / self.requests_per_second;
      
      if (now - self.last_request_time < delay_ms) {
        // Sleep for remaining time (pseudo-code)
      }
      
      val response = self.client.get(url)?;
      self.last_request_time = time.now();
    }
    
    self.request_queue = [];
  }
}
```

---

### Circuit Breaker Pattern

```lymar
import std.http as http;
import std.time as time;

frame CircuitBreaker {
  pub var state: str;              // "closed", "open", "half-open"
  pub var failure_count: int;
  pub var failure_threshold: int;
  pub var last_failure_time: int;
  pub var reset_timeout_ms: int;
  
  pub init(failure_threshold: int, reset_timeout_ms: int) {
    self.state = "closed";
    self.failure_count = 0;
    self.failure_threshold = failure_threshold;
    self.last_failure_time = 0;
    self.reset_timeout_ms = reset_timeout_ms;
  }
  
  pub fn can_execute(): bool {
    if (self.state == "closed") {
      return true;
    } else if (self.state == "open") {
      val now = time.now();
      if (now - self.last_failure_time > self.reset_timeout_ms) {
        self.state = "half-open";
        return true;
      } else {
        return false;
      }
    } else {
      // half-open
      return true;
    }
  }
  
  pub fn record_success(): nil {
    if (self.state == "half-open") {
      self.state = "closed";
      self.failure_count = 0;
    }
  }
  
  pub fn record_failure(): nil {
    self.failure_count = self.failure_count + 1;
    self.last_failure_time = time.now();
    
    if (self.failure_count >= self.failure_threshold) {
      self.state = "open";
    }
  }
}

pub fn main(): nil {
  val breaker = CircuitBreaker(5, 30000); // 5 failures, 30s timeout
  val client = http.Client("https://api.example.com");
  
  if (breaker.can_execute()) {
    val response = client.get("/data")? else {
      breaker.record_failure();
      print("Request failed, circuit now: {breaker.state}");
      return nil;
    };
    
    breaker.record_success();
    print("Request succeeded");
  } else {
    print("Circuit breaker is open, skipping request");
  }
}
```

---

## See Also

- [HTTP API Reference](http_api.md)
- [WebSocket API Reference](wss_api.md)
- [QUIC API Reference](quic_api.md)
- [Networking Deployment Guide](networking_deployment.md)
