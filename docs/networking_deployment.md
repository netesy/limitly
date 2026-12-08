# Networking Deployment Guide

Production deployment best practices for Lymar HTTP/1.1, WebSocket, QUIC, and middleware services.

---

## Table of Contents

1. [Server Setup](#server-setup)
2. [TLS/HTTPS Configuration](#tlshttps-configuration)
3. [Middleware Configuration](#middleware-configuration)
4. [Performance Tuning](#performance-tuning)
5. [Monitoring & Metrics](#monitoring--metrics)
6. [Security Checklist](#security-checklist)
7. [Troubleshooting](#troubleshooting)

---

## Server Setup

### Port Binding (Privileged Ports)

On Linux/Unix, binding to ports <1024 requires root privileges. It's recommended to run the server as an unprivileged user and use a reverse proxy.

**Setup with nginx reverse proxy:**

```nginx
upstream lymar_backend {
  server 127.0.0.1:8080;
}

server {
  listen 80;
  server_name api.example.com;
  
  location / {
    proxy_pass http://lymar_backend;
    proxy_set_header Host $host;
    proxy_set_header X-Real-IP $remote_addr;
  }
}
```

**Lymar server setup:**

```lymar
import std.http as http;

pub fn main(): nil {
  val server = http.Server(8080);  // Unprivileged port
  server.listen()?;
  print("Server listening on :8080");
}
```

---

### Process Management

Use a process manager (systemd, supervisord, etc.) for automatic restart and logging.

**systemd service file** (`/etc/systemd/system/lymar-server.service`):

```ini
[Unit]
Description=Lymar HTTP Server
After=network.target

[Service]
Type=simple
User=lymar
WorkingDirectory=/opt/lymar
ExecStart=/opt/lymar/bin/server
Restart=on-failure
RestartSec=10

StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
```

**Enable and start:**

```bash
systemctl daemon-reload
systemctl enable lymar-server
systemctl start lymar-server
```

---

### File Descriptor Limits

For high-concurrency servers, increase file descriptor limits.

**Check current limits:**

```bash
ulimit -n  # Current limit
```

**Set per-process** (`/etc/security/limits.conf`):

```
lymar soft nofile 65536
lymar hard nofile 65536
```

**Apply to running process:**

```bash
# In Lymar code, check at startup:
# import std.system; val fds = system.getrlimit().nofile;
```

---

## TLS/HTTPS Configuration

### Certificate Generation

For development/testing:

```bash
openssl req -x509 -newkey rsa:4096 -keyout key.pem -out cert.pem -days 365
```

For production, use a certificate authority (Let's Encrypt, etc.):

```bash
certbot certonly --standalone -d api.example.com
```

---

### TLS in Lymar

Enable TLS via reverse proxy (nginx/Apache) rather than in-application to avoid Lymar dependency on OpenSSL bindings.

**nginx TLS config:**

```nginx
server {
  listen 443 ssl http2;
  server_name api.example.com;
  
  ssl_certificate /etc/letsencrypt/live/api.example.com/fullchain.pem;
  ssl_certificate_key /etc/letsencrypt/live/api.example.com/privkey.pem;
  
  ssl_protocols TLSv1.2 TLSv1.3;
  ssl_ciphers HIGH:!aNULL:!MD5;
  ssl_prefer_server_ciphers on;
  
  location / {
    proxy_pass http://127.0.0.1:8080;
    proxy_set_header X-Forwarded-For $remote_addr;
    proxy_set_header X-Forwarded-Proto $scheme;
  }
}
```

**Lymar server receives headers:**

```lymar
pub fn get_request_scheme(req: http.ServerRequest): str {
  val scheme = req.headers["X-Forwarded-Proto"];
  return scheme | "http"; // Default to http if header missing
}
```

---

### QUIC/HTTP3 TLS

QUIC requires TLS 1.3 at the transport layer. This is handled automatically by the QUIC implementation; ensure certificates are valid.

---

## Middleware Configuration

### Request Logging

Production logging should go to structured logs (JSON format for log aggregation).

```lymar
import std.http as http;

frame StructuredLogger {
  pub var request_id: str;
  
  pub fn log_request(req: http.ServerRequest): nil {
    print("{\"timestamp\": \"{time}\", \"request_id\": \"{self.request_id}\", \"method\": \"{req.method}\", \"path\": \"{req.path}\", \"remote_addr\": \"{req.remote_addr}\"}");
  }
}
```

---

### CORS Configuration

Production CORS should explicitly allow specific origins, not `*`.

```lymar
import std.http as http;

frame StrictCORSMiddleware {
  pub var allowed_origins: [str];
  
  pub init() {
    self.allowed_origins = [
      "https://app.example.com",
      "https://www.example.com",
    ];
  }
  
  pub fn get_cors_header(origin: str): str {
    iter (allowed in self.allowed_origins) {
      if (origin == allowed) {
        return origin;
      }
    }
    
    return "";  // No CORS header if not allowed
  }
}
```

---

### Rate Limiting

Configure rate limits based on use case:
- **Public API**: 100-1000 req/min per IP
- **Authenticated API**: 10000+ req/min per user
- **WebSocket**: Lower limits (message rate, not request rate)

```lymar
import std.http as http;

pub fn main(): nil {
  val server = http.Server(8080);
  
  // Conservative: 100 req/min per IP
  val rate_limiter = http.RateLimitMiddleware();
  server.use_middleware(rate_limiter);
  
  server.listen()?;
}
```

---

### Security Headers

Enable security headers on all responses:

```lymar
import std.http as http;

pub fn main(): nil {
  val server = http.Server(8080);
  
  server.use_middleware(http.SecurityHeadersMiddleware());
  
  server.listen()?;
}
```

Headers added:
```
X-Frame-Options: DENY
X-Content-Type-Options: nosniff
Content-Security-Policy: default-src 'self'
Strict-Transport-Security: max-age=31536000
Referrer-Policy: strict-origin-when-cross-origin
X-XSS-Protection: 1; mode=block
```

---

## Performance Tuning

### Connection Pool Size

Configure HTTP client connection pooling for concurrent outbound requests:

```lymar
import std.http as http;

frame APIClient {
  pub var pool: http.ConnectionPool;
  
  pub init(base_url: str, pool_size: int) {
    self.pool = http.ConnectionPool(base_url, pool_size);
  }
  
  pub fn get(path: str): http.Response?http.HTTPError {
    val client = self.pool.get_or_create()?;
    val response = client.get(path)?;
    self.pool.release(client);
    return response;
  }
}
```

**Recommended pool sizes:**
- Small API: 10-50 connections
- Medium API: 50-200 connections
- Large API: 200-1000 connections

---

### Keep-Alive Configuration

Enable HTTP keep-alive for connection reuse:

```lymar
pub fn send_keep_alive_response(res: http.ServerResponse): nil {
  res.headers["Connection"] = "keep-alive";
  res.headers["Keep-Alive"] = "timeout=65, max=1000";
}
```

**nginx keep-alive:**

```nginx
keepalive_timeout 65;
keepalive_requests 1000;
```

---

### QUIC Connection Limits

Configure max concurrent streams based on server resources:

```lymar
import std.net.quic as quic;

pub fn main(): nil {
  // High-performance config for production
  val config = quic.performance_tuned_quic_config();
  
  val listener = quic.QuicListener(config);
  listener.listen("0.0.0.0", 443)?;
}
```

Configuration presets:
- **default_quic_config**: Balanced (100 bidi, 100 uni streams)
- **performance_tuned_quic_config**: High throughput (1000 bidi, 1000 uni streams, BBR CC)
- **conservative_quic_config**: Resource-constrained (10 bidi, 10 uni streams)

---

### Buffer Sizing

Tune buffer sizes for throughput vs. memory:

```lymar
// For high-throughput, increase buffers
val config = quic.QuicConfig();
config.initial_max_stream_data_bidi = 16_000_000; // 16MB per stream
config.initial_max_data = 100_000_000;            // 100MB connection total
```

---

## Monitoring & Metrics

### Key Metrics to Track

1. **Request rate** (req/sec): HTTP requests, WebSocket connections
2. **Response latency** (p50, p95, p99): 95th percentile should be <100ms
3. **Error rate** (%): 4xx and 5xx responses, connection failures
4. **Connection count**: Active HTTP, WebSocket, QUIC connections
5. **Memory usage** (MB): Heap size, peak allocation
6. **CPU usage** (%): Per-process, per-core

---

### Logging Integration

Export logs to centralized logging system:

```lymar
// Send structured logs to logging service
frame LogCollector {
  pub var endpoint: str;
  
  pub fn log_event(event: str): nil {
    val client = http.Client(self.endpoint);
    client.post("/logs", event)?;
  }
}
```

**Common log aggregators:**
- ELK Stack (Elasticsearch, Logstash, Kibana)
- Splunk
- DataDog
- Cloudwatch

---

### Health Checks

Expose a health check endpoint:

```lymar
pub fn handle_health_check(req: http.ServerRequest): http.ServerResponse {
  val res = http.ServerResponse();
  
  // Check database, cache, external dependencies...
  val is_healthy = check_all_dependencies();
  
  if (is_healthy) {
    res.status = http.STATUS_OK;
    res.body = "{\"status\": \"ok\"}";
  } else {
    res.status = http.STATUS_SERVICE_UNAVAILABLE;
    res.body = "{\"status\": \"degraded\"}";
  }
  
  return res;
}
```

**Load balancer health check:**

```nginx
# Check /health every 10 seconds
upstream backend {
  server 127.0.0.1:8080;
  check interval=10000 rise=2 fall=5 timeout=1000 type=http;
  check_http_send "GET /health HTTP/1.0\r\n\r\n";
  check_http_expect_alive http_2xx;
}
```

---

## Security Checklist

### Authentication & Authorization

- [ ] Validate `Authorization` header on all protected endpoints
- [ ] Use strong token (JWT, OAuth2) with expiration
- [ ] Implement role-based access control (RBAC)
- [ ] Log failed authentication attempts

**Example:**

```lymar
pub fn require_auth(req: http.ServerRequest): str | nil {
  val auth_header = req.headers["Authorization"];
  
  if (auth_header == nil or auth_header == "") {
    return nil;
  }
  
  // Validate token (e.g., JWT)
  val token = auth_header; // Extract from "Bearer <token>"
  val user_id = validate_token(token)?;
  
  return user_id;
}
```

---

### Input Validation

- [ ] Validate all query parameters and request bodies
- [ ] Reject requests with invalid Content-Length
- [ ] Sanitize HTML/JS to prevent XSS
- [ ] Validate file uploads (size, type, content)

---

### Rate Limiting

- [ ] Enable rate limiting on all public endpoints
- [ ] Use token bucket or sliding window algorithm
- [ ] Return 429 Too Many Requests on limit exceeded
- [ ] Provide Retry-After header

---

### TLS/HTTPS

- [ ] Use TLS 1.2+ only (disable SSLv3, TLS 1.0, 1.1)
- [ ] Use strong ciphers (avoid DES, RC4)
- [ ] Implement HSTS with long max-age
- [ ] Use certificates from trusted CA

---

### Headers Security

- [ ] Add X-Frame-Options: DENY (prevent clickjacking)
- [ ] Add X-Content-Type-Options: nosniff (prevent MIME sniffing)
- [ ] Add Content-Security-Policy (prevent inline scripts)
- [ ] Add Strict-Transport-Security (force HTTPS)
- [ ] Remove Server header to avoid revealing software version

---

### Logging & Monitoring

- [ ] Log all authentication failures
- [ ] Log all permission denials
- [ ] Log error responses (5xx)
- [ ] Monitor for unusual patterns (DDoS, brute force)
- [ ] Alert on high error rates

---

### CORS

- [ ] Only allow specific origins (not `*`)
- [ ] Explicitly list allowed methods
- [ ] Restrict to necessary headers
- [ ] Consider preflight request overhead

---

## Troubleshooting

### High Connection Count

**Symptom:** Too many connections, file descriptor limit reached

**Diagnosis:**

```bash
# Check open connections
netstat -an | grep ESTABLISHED | wc -l

# Check per-process limits
cat /proc/$(pidof server)/limits | grep open
```

**Solution:**
1. Increase ulimit (see [File Descriptor Limits](#file-descriptor-limits))
2. Tune keep-alive timeouts
3. Implement connection draining during shutdown

---

### High Latency

**Symptom:** Response times >100ms for local requests

**Diagnosis:**

```lymar
// Add timing to request handler
val start = time.now();
// ... handle request ...
val elapsed = time.now() - start;
print("[TIMING] Request took {elapsed}ms");
```

**Solutions:**
1. Profile middleware chain (logging, CORS, security headers)
2. Check database query performance
3. Reduce buffer sizes if memory pressure is high
4. Use QUIC instead of HTTP/1.1 for multiplexing

---

### Memory Growth

**Symptom:** Memory usage grows over time

**Diagnosis:**

```bash
# Monitor memory over time
watch -n 1 'ps aux | grep server | grep -v grep'
```

**Solutions:**
1. Check for connection pool leaks (not releasing clients)
2. Verify middleware doesn't hold references to requests
3. Use streaming responses for large bodies
4. Implement connection timeouts

---

### WebSocket Connection Drops

**Symptom:** WebSocket connections close unexpectedly

**Diagnosis:**

```lymar
// Add connection lifecycle logging
pub fn handle_connection(conn: wss.Connection): nil {
  print("Client connected: {conn.remote_addr}");
  
  iter (msg in conn.receive()) {
    // ...
  }
  
  print("Client disconnected: {conn.remote_addr}");
}
```

**Solutions:**
1. Implement ping/pong keep-alive
2. Check for proxy timeouts (increase upstream timeout)
3. Verify network stability (packet loss, MTU issues)
4. Implement automatic reconnect on client side

---

### QUIC Connection Errors

**Symptom:** QUIC connections fail or timeout

**Diagnosis:**

```lymar
val conn = quic.connect("server", 443, config)? else {
  print("Connection error: {err}");
};
```

**Solutions:**
1. Check firewall rules (allow UDP port 443)
2. Verify server certificate validity
3. Test with conservative config first, then upgrade
4. Check for MTU issues (try smaller initial_max_data)

---

## Best Practices Summary

1. ✅ Use reverse proxy (nginx) for TLS/HTTPS
2. ✅ Enable all security middleware (CORS, security headers, rate limit)
3. ✅ Implement structured logging
4. ✅ Monitor key metrics (latency, error rate, connections)
5. ✅ Set connection/request timeouts
6. ✅ Enable keep-alive for connection reuse
7. ✅ Validate all inputs
8. ✅ Use QUIC for high-concurrency, low-latency use cases
9. ✅ Implement graceful shutdown
10. ✅ Test failure scenarios (circuit breaker, timeout, rate limit)

---

## See Also

- [HTTP API Reference](http_api.md)
- [WebSocket API Reference](wss_api.md)
- [QUIC API Reference](quic_api.md)
- [Networking Examples](networking_examples.md)
