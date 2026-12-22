# HTTP/1.1 API Reference

> **Status:** This reference describes an aspirational API and does not match
> the current `std.http` implementation (`Server(host_=..., port_=...)`,
> `listen(backlog): int?ServerError`, `serve(handler)`,
> `concurrent_serve()`, `stop_graceful()`). Treat the snippets below as
> design intent, not callable code. For the implemented concurrent server
> contract see [concurrent_network_api.md](concurrent_network_api.md) and
> `std/http/server.lm`.

Lymar's production-ready HTTP/1.1 implementation provides concurrent, non-blocking client and server operations with middleware support, automatic error handling, and RFC 7230 compliance.

---

## Table of Contents

1. [Client API](#client-api)
2. [Server API](#server-api)
3. [Middleware API](#middleware-api)
4. [Error Handling](#error-handling)
5. [Examples](#examples)

---

## Client API

### Overview

The HTTP client provides synchronous, non-blocking request methods for GET, POST, PUT, and DELETE operations. All network I/O is async underneath; the API presents synchronous wrappers for ease of use.

### Types

#### `Request`
Represents an outgoing HTTP request.

```lymar
frame Request {
  pub var method: str;
  pub var url: str;
  pub var headers: {str: str};
  pub var body: str;
  
  pub init(method: str, url: str) {
    // Initialize request with method and URL
  }
}
```

#### `Response`
Represents an incoming HTTP response.

```lymar
frame Response {
  pub var status: int;
  pub var reason: str;
  pub var headers: {str: str};
  pub var body: str;
  
  pub fn body(): str {
    // Return response body
    return self.body;
  }
  
  pub fn header(name: str): str | nil {
    // Get header value by name
    return self.headers[name];
  }
}
```

#### `Client`
HTTP client for making requests.

```lymar
frame Client {
  pub var base_url: str;
  pub var default_headers: {str: str};
  pub var pool: ConnectionPool;
  
  pub init(base_url: str) {
    // Initialize client with base URL
  }
}
```

### Methods

#### `get(url: str): Response?HTTPError`

Performs a GET request.

**Parameters:**
- `url: str` — Full or relative URL (resolved against base_url if set)

**Returns:**
- `Response` on success
- `HTTPError` on failure (EmptyURL, InvalidURL, ConnectionFailed, timeout, etc.)

**Example:**
```lymar
import std.http as http;

val client = http.Client("https://api.example.com");
val response = client.get("/users")?;
print(response.body);
```

---

#### `post(url: str, body: str): Response?HTTPError`

Performs a POST request with a body.

**Parameters:**
- `url: str` — Full or relative URL
- `body: str` — Request body (typically JSON, form data, or plain text)

**Returns:**
- `Response` on success
- `HTTPError` on failure

**Example:**
```lymar
import std.http as http;

val client = http.Client("https://api.example.com");
val request_body = "{\"name\": \"John\", \"email\": \"john@example.com\"}";
val response = client.post("/users", request_body)?;
print("Status: {response.status}");
```

---

#### `put(url: str, body: str): Response?HTTPError`

Performs a PUT request with a body.

**Parameters:**
- `url: str` — Full or relative URL
- `body: str` — Request body

**Returns:**
- `Response` on success
- `HTTPError` on failure

---

#### `delete(url: str): Response?HTTPError`

Performs a DELETE request.

**Parameters:**
- `url: str` — Full or relative URL

**Returns:**
- `Response` on success
- `HTTPError` on failure

---

#### `patch(url: str, body: str): Response?HTTPError`

Performs a PATCH request with a body.

**Parameters:**
- `url: str` — Full or relative URL
- `body: str` — Request body

**Returns:**
- `Response` on success
- `HTTPError` on failure

---

#### `head(url: str): Response?HTTPError`

Performs a HEAD request (no response body).

**Parameters:**
- `url: str` — Full or relative URL

**Returns:**
- `Response` on success (body will be empty)
- `HTTPError` on failure

---

## Server API

### Overview

The HTTP server provides concurrent, non-blocking request handling with middleware support, graceful shutdown, and keep-alive connection management.

### Types

#### `ServerRequest`
Represents an incoming HTTP request.

```lymar
frame ServerRequest {
  pub var method: str;
  pub var path: str;
  pub var query: str;
  pub var http_version: str;
  pub var headers: {str: str};
  pub var body: str;
  pub var remote_addr: str;
  
  pub fn body(): str {
    return self.body;
  }
  
  pub fn query_params(): {str: str} {
    return parse_query_string(self.query);
  }
}
```

#### `ServerResponse`
Represents an outgoing HTTP response.

```lymar
frame ServerResponse {
  pub var status: int;
  pub var reason: str;
  pub var headers: {str: str};
  pub var body: str;
  pub var http_version: str;
}
```

#### `ResponseWriter`
Handles writing responses to the client.

```lymar
frame ResponseWriter {
  pub fn write_response(res: ServerResponse, body: str): nil?HTTPError {
    // Write status line, headers, and body to socket
  }
  
  pub fn write_chunked(chunk: str): nil?HTTPError {
    // Write a single chunk for chunked transfer encoding
  }
  
  pub fn write_headers(res: ServerResponse): nil?HTTPError {
    // Write status line and headers only
  }
}
```

#### `Server`
HTTP server listener.

```lymar
frame Server {
  pub var port: int;
  pub var handlers: [RequestHandler];
  pub var middlewares: [Middleware];
  pub var is_running: bool;
  
  pub init(port: int) {
    // Initialize server on specified port
  }
  
  pub fn listen(): nil?HTTPError {
    // Start listening for connections
  }
  
  pub fn shutdown_graceful(): nil {
    // Gracefully shutdown: drain existing connections, stop accepting new
  }
  
  pub fn use_middleware(m: Middleware): nil {
    // Register middleware
  }
  
  pub fn on_request(handler: RequestHandler): nil {
    // Register request handler
  }
}
```

#### `RequestHandler`
Handles individual requests.

```lymar
trait RequestHandler {
  fn handle(req: ServerRequest): ServerResponse?HTTPError;
  fn try_parse_request(raw: str): ServerRequest?HTTPError;
}
```

---

### Methods

#### `Server.listen(): nil?HTTPError`

Start listening for incoming connections.

**Returns:**
- `nil` on success
- `HTTPError` on failure (PortBindFailed, ListenFailed, etc.)

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.listen()?;
print("Server listening on :8080");
```

---

#### `Server.shutdown_graceful(): nil`

Gracefully shutdown the server: finish processing existing connections, refuse new connections, then shutdown.

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.listen()?;

// ... handle requests ...

server.shutdown_graceful();
print("Server shutdown complete");
```

---

#### `Server.use_middleware(m: Middleware): nil`

Register a middleware to process all requests.

**Parameters:**
- `m: Middleware` — Middleware to register

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.use_middleware(http.RequestLoggingMiddleware());
server.use_middleware(http.CORSMiddleware());
server.use_middleware(http.RateLimitMiddleware());
server.listen()?;
```

---

#### `Server.on_request(handler: RequestHandler): nil`

Register a request handler (or use default routing via `Router`).

**Parameters:**
- `handler: RequestHandler` — Custom request handler

**Example:**
```lymar
import std.http as http;

frame MyHandler: http.RequestHandler {
  pub fn handle(req: http.ServerRequest): http.ServerResponse?http.HTTPError {
    val res = http.ServerResponse();
    res.status = http.STATUS_OK;
    res.reason = "OK";
    res.headers = { "Content-Type": "text/plain" };
    res.body = "Hello, World!";
    return res;
  }
}

val server = http.Server(8080);
server.on_request(MyHandler());
server.listen()?;
```

---

## Middleware API

### Overview

Middleware processes requests and responses in a chain. Each middleware can inspect/modify the request, then pass it to the next middleware. After response generation, middleware can again inspect/modify the response.

### Types

#### `Middleware` (Trait)
Defines the middleware interface.

```lymar
trait Middleware {
  fn process_request(req: ServerRequest): ServerRequest?HTTPError;
  fn process_response(res: ServerResponse): ServerResponse?HTTPError;
}
```

---

### Built-in Middleware

#### `RequestLoggingMiddleware`

Logs all incoming requests (method, path, headers, remote address).

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.use_middleware(http.RequestLoggingMiddleware());
```

Output:
```
[REQUEST] GET /api/users from 192.168.1.1
[HEADERS] User-Agent: curl/7.68.0
[HEADERS] Accept: */*
```

---

#### `CORSMiddleware`

Adds CORS headers to responses, enabling cross-origin requests.

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.use_middleware(http.CORSMiddleware());
```

Response headers added:
```
Access-Control-Allow-Origin: *
Access-Control-Allow-Methods: GET, POST, PUT, DELETE, PATCH, HEAD, OPTIONS
Access-Control-Allow-Headers: Content-Type, Authorization
Access-Control-Max-Age: 86400
```

---

#### `SecurityHeadersMiddleware`

Adds security headers to responses (X-Frame-Options, X-Content-Type-Options, CSP, etc.).

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.use_middleware(http.SecurityHeadersMiddleware());
```

Response headers added:
```
X-Frame-Options: DENY
X-Content-Type-Options: nosniff
Content-Security-Policy: default-src 'self'
Strict-Transport-Security: max-age=31536000; includeSubDomains
Referrer-Policy: strict-origin-when-cross-origin
X-XSS-Protection: 1; mode=block
```

---

#### `RateLimitMiddleware`

Rate-limits requests per remote IP address using token bucket algorithm.

**Example:**
```lymar
import std.http as http;

val server = http.Server(8080);
server.use_middleware(http.RateLimitMiddleware()); // Default: 1000 req/min per IP
```

Response when rate-limited (429 Too Many Requests):
```
HTTP/1.1 429 Too Many Requests
Retry-After: 60
```

---

## Error Handling

### HTTPError Types

```lymar
enum HTTPError {
  EmptyURL,
  InvalidURL,
  ConnectionFailed,
  SendFailed,
  ReceiveFailed,
  Timeout,
  HandshakeFailed,
  NotConnected,
  ConnectionClosed,
  InvalidRequest,
  InvalidResponse,
  PortBindFailed,
  ListenFailed,
}
```

### Error Propagation

Use `?` operator for automatic error propagation:

```lymar
import std.http as http;

val client = http.Client("https://api.example.com");

// Error propagates up
val response = client.get("/users")?;
print(response.body);
```

### Error Handling with `? else`

Handle errors inline:

```lymar
import std.http as http;

val client = http.Client("https://api.example.com");

val response = client.get("/users")? else {
  print("Request failed: {err}");
  return nil;
};

print(response.body);
```

---

## Examples

### Simple GET Request

```lymar
import std.http as http;

pub fn main(): nil {
  val client = http.Client("https://api.github.com");
  
  val response = client.get("/repos/lymar-lang/std")? else {
    print("Failed to fetch repository info");
    return nil;
  };
  
  print("Status: {response.status}");
  print("Body: {response.body}");
}
```

### POST with JSON

```lymar
import std.http as http;

pub fn create_user(name: str, email: str): nil {
  val client = http.Client("https://api.example.com");
  
  val body = "{\"name\": \"{name}\", \"email\": \"{email}\"}";
  
  val response = client.post("/users", body)? else {
    print("Failed to create user");
    return nil;
  };
  
  print("User created: {response.body}");
}
```

### HTTP Server with Middleware

```lymar
import std.http as http;

pub fn main(): nil {
  val server = http.Server(8080);
  
  // Add middleware
  server.use_middleware(http.RequestLoggingMiddleware());
  server.use_middleware(http.CORSMiddleware());
  server.use_middleware(http.SecurityHeadersMiddleware());
  server.use_middleware(http.RateLimitMiddleware());
  
  // Start listening
  server.listen()?;
  
  print("Server running on :8080");
  
  // Shutdown after 60 seconds
  import std.time as time;
  val start = time.now();
  while (time.now() - start < 60000) {
    // Handle requests...
  }
  
  server.shutdown_graceful();
}
```

---

## Status Codes

### Success Codes
- `200` — OK
- `201` — Created
- `202` — Accepted
- `204` — No Content

### Redirection Codes
- `301` — Moved Permanently
- `302` — Found
- `304` — Not Modified
- `307` — Temporary Redirect

### Client Error Codes
- `400` — Bad Request
- `401` — Unauthorized
- `403` — Forbidden
- `404` — Not Found
- `405` — Method Not Allowed
- `429` — Too Many Requests

### Server Error Codes
- `500` — Internal Server Error
- `501` — Not Implemented
- `502` — Bad Gateway
- `503` — Service Unavailable

---

## Content Types

Common MIME types:
- `application/json` — JSON
- `application/xml` — XML
- `text/plain` — Plain text
- `text/html` — HTML
- `text/css` — CSS
- `application/octet-stream` — Binary
- `multipart/form-data` — Form with file upload
- `application/x-www-form-urlencoded` — Form data

---

## See Also

- [WebSocket API](wss_api.md)
- [QUIC API](quic_api.md)
- [RFC 7230: HTTP/1.1 Message Syntax](https://tools.ietf.org/html/rfc7230)
- [RFC 7231: HTTP/1.1 Semantics](https://tools.ietf.org/html/rfc7231)
