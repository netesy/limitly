# **Lymar Frame Spec — Modern OOP (Traits + Composition)**

## **Overview**

`frame` is the primary **object-oriented construct** in Lymar, following modern principles:

* [x] **Composition over inheritance** (no frame hierarchies)
* [x] **Trait-based polymorphism** (interfaces)
* [x] **Encapsulation** with visibility modifiers
* [x] **Concurrency integration** (parallel/concurrent)
* [x] **Lifecycle management** (init/deinit)
* [x] **Sequential by default** (opt-in concurrency)

> **Philosophy**: Frames are Rust-style structs + Go-style interfaces + built-in concurrency.

---

## **1. Frame Declaration**

```lymar
frame <FrameName> {
    // Fields (default: private if no modifier, must end with semicolon)
    var <field>: <type>; // private (default)
    prot var <field>: <type>; // protected (trait access)
    pub var <field>: <type>; // public

    // Methods (default: private if no modifier)
    fn <method>(<args>) { ... } // private (default)
    prot fn <method>(<args>) { ... } // protected
    pub fn <method>(<args>) { ... } // public

 // Lifecycle hooks (typically public)
 pub init(<args>) { ... }
 pub deinit() { ... }

 // Optional parallel block (linear slice capability access)
 parallel(<options>) {
 iter(<iterator>) {
 // Direct code - disjoint slice access
 }
 }

 // Optional concurrent block - batch mode (task-based)
 concurrent(<options>, mode=batch) {
 task(<iterator>) {
 // Bounded concurrent tasks
 }
 }

 // Optional concurrent block - stream mode (worker-based)
 concurrent(<options>, mode=stream) {
 worker(<event>) {
 // Unbounded event processing
 }
 }
}
```

**Key Points**:
- **Default visibility is private** - no need to write `private` keyword
- **No inheritance** - frames cannot extend other frames
- **Implements traits** for polymorphism
- **Embeds other frames** for composition
- **Sequential by default** unless concurrency blocks defined

---

## **2. Visibility Rules**

| Modifier | Access Scope | When to Use |
| --------------------- | ----------------------------------------------- | ----------- |
| (none — default) | Only within the declaring frame | Internal implementation |
| `prot` (protected) | Within frame + accessible via trait methods | Trait-accessible state |
| `pub` (public) | Accessible from anywhere | Public API |

**Examples**:

```lymar
frame Service {
 var secret_key: string = "hidden" // private (default)
 prot var config: Config // protected
 pub var status: string = "active" // public
 
 fn internal_check() { ... } // private method (default)
 prot fn validate_config() { ... } // protected method
 pub fn get_status(): string { ... } // public method
}
```

**Enforcement**:
- Compile-time checks for field/method access
- All concurrency blocks can access `pub` and `prot` fields only
- Trait methods can access `prot` and `pub` fields only

---

## **3. Concurrency Models**

> The examples in this document are illustrative. For the implemented syntax
> and guarantees see [concurrency.md](concurrency.md).

### **Parallel Block — Linear Slice Access (CPU-Bound)**

```lymar
parallel(
 cores = Auto, // CPU cores (default: Auto)
 timeout = 30s, // max execution time
 grace = 500ms, // graceful shutdown
 on_error = Stop // Stop | Continue | Partial
) {
 // iter only - "task" and "worker" are compile errors here
 iter(i in 0..999) {
 results[i] = compute(data[i]) // capability-checked slice operations
 }
}
```

**Characteristics**:
- [x] Fork-join parallelism (CPU-bound)
- [x] `iter` over statically bounded ranges only
- [x] Disjoint slice capabilities for mutable access
- [x] No channels required

---

### **Concurrent Block — Tasks (Bounded Jobs)**

```lymar
concurrent(
 ch = ch, // optional channel for task communication
 cores = Auto, // worker threads (default: Auto)
 order = Window(4), // Strict | Window(k) | Unordered
 timeout = 20s, // max execution time
 grace = 500ms, // graceful shutdown
 on_error = Stop, // Stop | Continue | Partial
 on_timeout = Partial // Partial | Stop | Continue
) {
 task(i in 0..100) {
 var result = process(i)
 ch.send(result)
 }
}
ch.close(); // required so iter/worker drain terminates
```

**Characteristics**:
- [x] `task(i in range)` creates one job per item in a bounded range
- [x] Channel-based output; channels are **not** auto-closed — call `close()`
- [x] Shared frame/scalar mutation is rejected; use channels or `atomic`
- [x] `order` controls commit visibility and failure prefixes

**Example**:

```lymar
var result_channel = channel(Bounded(100), Block);
var shared_counter: atomic = 0;

concurrent(ch=result_channel, cores=4, order=Window(4),
 timeout=20s, on_error=Stop) {
 task(i in 1..100) {
 var computed = heavy_io_operation(i) // I/O bound
 shared_counter += 1 // atomic increment
 result_channel.send(computed)
 }
}
result_channel.close();

iter(result in result_channel) {
 results.push(result)
}
```

---

### **Concurrent Block — Workers (Stream Drain)**

There is no `mode=stream` or `events:` parameter. Unbounded input is a
channel that a `worker` drains until it closes:

```lymar
concurrent(
 ch = out_ch, // optional output channel
 cores = Auto,
 order = Unordered,
 timeout = 60s,
 on_error = Continue,
 on_timeout = Partial
) {
 worker(event from in_ch) {
 var result = handle(event)
 out_ch.send(result)
 }
}
```

**Characteristics**:
- [x] `worker(item from source)` drains a channel or iterable
- [x] The source must be closed for the worker to terminate
- [x] Channel-based input/output
- [x] Good for continuous I/O streams

---

## **4. Trait System**

### **Trait Definition**

```lymar
trait <TraitName> {
 fn <method_signature>(<args>): <return_type>
 fn <method_with_default>(<args>) { 
 // default implementation
 }
}
```

### **Trait Implementation**

```lymar
frame MyFrame : TraitA, TraitB {
 // Must implement all required trait methods
 pub fn required_method() { ... }
}
```

**Example**:

```lymar
trait Processor {
 fn process(data: array[int]): array[int]
 fn validate(): bool
}

trait Logger {
 fn log(msg: string)
 fn log_error(msg: string) {
 // default implementation
 self.log("ERROR: " + msg)
 }
}

frame DataProcessor : Processor, Logger {
 pub var results: array[int] = []
 var log_file: File // private by default
 
 pub init(path: string) {
 log_file = open(path)
 }
 
 // Implement Processor trait
 pub fn process(data: array[int]): array[int] {
 for val in data {
 results.push(compute(val))
 }
 return results
 }
 
 pub fn validate(): bool {
 return results.len > 0
 }
 
 // Implement Logger trait
 pub fn log(msg: string) {
 log_file.write(msg + "\n")
 }
 
 pub deinit() {
 log_file.close()
 }
}
```

---

## **5. Composition**

```lymar
frame Engine {
    pub var rpm: int = 0;

    pub fn start() {
        self.rpm = 1000;
    }

    pub deinit() {
        print("Engine stopped");
    }
}

frame Transmission {
    pub var gear: int = 1;

    pub fn shift_up() {
        self.gear = self.gear + 1;
    }
}

frame Car {
    // Composition: embed components directly. Each embed is flattened into Car --
    // there is no `self.engine` or `self.transmission` sub-object.
    embed Engine;
    embed Transmission;

    pub var speed: int = 0;

    pub fn drive() {
        self.start();      // promoted method from embedded Engine
        self.shift_up();   // promoted method from embedded Transmission
        self.speed = self.rpm / 100;  // promoted field, shared storage
    }

    pub deinit() {
        print("Car destroyed");
    }
}
```

**Composition Rules**:
- [x] `embed` inlines the component's fields into the host and promotes its methods onto the host
- [x] Promoted fields are the host's own storage -- host and component method see and write the same slot
- [x] Embedding is anonymous: no accessor name is introduced. Declare a field (`pub engine: Engine;`) when you need to name the component
- [x] `embed` takes no visibility modifier -- write `embed Engine;`, not `pub embed Engine;`. A `pub`/`prot` prefix is meaningless on an embed statement (it is discarded). Flattened fields and promoted methods keep the visibility they declared inside the component
- [x] On a name collision the host's own member wins; a promoted member never overwrites it
- [x] Promoted members count as real members, so they can satisfy a trait the host conforms to
- [ ] Embedded components are **not** auto-destroyed: the component's `deinit()` is neither promoted nor called when the host is destroyed. Forward it from the host's own `deinit()` if cleanup is required.
- [x] Embedded components' `init()` is **not** run: `embed` flattens field declarations only. Give embedded fields field-level defaults (`pub var x: T = <default>;`) or assign the promoted fields in the host's `init()` — otherwise they stay `nil`/zero until set.
- [x] A host may embed several components, and may embed a mixin as well as a frame

---

## **6. Complete Concurrency Examples**

### **Parallel: Matrix Multiplication**

```lymar
frame MatrixMultiplier {
 pub var result: array[array[float]] = []
 var matrix_a: array[array[float]] // private
 var matrix_b: array[array[float]] // private
 
 pub init(a: array[array[float]], b: array[array[float]]) {
 matrix_a = a
 matrix_b = b
 result = allocate_matrix(a.len, b[0].len)
 }
 
 parallel(cores=8, timeout=30s) {
 iter(i in 0..matrix_a.len-1) {
 iter(j in 0..matrix_b[0].len-1) {
 var sum: float = 0.0
 iter(k in 0..matrix_a[0].len-1) {
 sum += self.matrix_a[i][k] * self.matrix_b[k][j]
 }
 self.result[i][j] = sum // exclusive slice write
 }
 }
 }
 
 pub fn multiply(): array[array[float]] {
 self.parallel.run()
 return result
 }
}
```

---

### **Concurrent (Batch): Database Batch Queries**

```lymar
trait DatabaseProcessor {
 fn process_batch(ids: array[int]): array[Result]
}

frame BatchQueryProcessor : DatabaseProcessor {
 var db: Database // private
 pub var results: array[Result] = []
 pub var processed_count: int = 0
 
 pub init(db_conn: Database) {
 db = db_conn
 }
 
 concurrent(ch=result_channel, mode=batch, cores=10,
 timeout=30s, on_error=Continue) {
 task(id in user_ids) {
 // Each task performs I/O-bound database query
 var user = self.db.query("SELECT * FROM users WHERE id = ?", id)
 self.processed_count += 1 // atomic increment
 result_channel.send(user)
 }
 } // result_channel auto-closes
 
 pub fn process_batch(ids: array[int]): array[Result] {
 user_ids = ids
 self.concurrent.run()
 
 // Collect all results
 iter(user in result_channel) {
 results.push(user)
 }
 
 return results
 }
 
 pub deinit() {
 db.close()
 }
}
```

---

### **Concurrent (Stream): WebSocket Handler**

```lymar
trait WebSocketHandler {
 fn handle_connections()
}

frame RealtimeServer : WebSocketHandler {
 pub var connections_handled: int = 0
 pub var messages_sent: int = 0
 var websocket_stream: Stream // private
 
 pub init(ws: Stream) {
 websocket_stream = ws
 }
 
 concurrent(events: websocket_stream, ch=response_channel,
 mode=stream, cores=16, timeout=3600s, on_error=Continue) {
 worker(message) {
 // Process each incoming WebSocket message
 var response = self.process_message(message)
 self.connections_handled += 1 // atomic
 response_channel.send(response)
 }
 } // response_channel auto-closes
 
 fn process_message(msg: Message): Response { // private method
 self.messages_sent += 1
 return Response { data: "Echo: " + msg.data }
 }
 
 pub fn handle_connections() {
 self.concurrent.start()
 
 // Send responses back to clients
 iter(response in response_channel) {
 broadcast(response)
 }
 }
 
 pub deinit() {
 print("Handled " + connections_handled + " connections")
 }
}
```

---

### **Mixed Concurrency: Complete Pipeline**

```lymar
trait DataPipeline {
 fn run(input: array[int])
}

// Step 1: Parallel CPU-intensive preprocessing
frame Preprocessor : Processor {
 pub var processed: array[int] = []
 var input: array[int] // private
 
 parallel(cores=8) {
 iter(i in 0..input.len-1) {
 // Heavy CPU computation
 self.processed[i] = normalize(self.input[i])
 }
 }
 
 pub fn process(data: array[int]): array[int] {
 input = data
 processed = array[int](data.len)
 self.parallel.run()
 return processed
 }
}

// Step 2: Concurrent batch I/O operations
frame DatabaseWriter : DataSink {
 var db: Database // private
 pub var written_count: int = 0
 
 pub init(database: Database) {
 db = database
 }
 
 concurrent(ch=write_channel, mode=batch, cores=10) {
 task(record in records) {
 // I/O-bound database writes
 self.db.insert(record)
 self.written_count += 1
 write_channel.send(record.id)
 }
 }
 
 pub fn write(data: array[int]) {
 records = data
 self.concurrent.run()
 
 iter(id in write_channel) {
 log("Wrote record: " + id)
 }
 }
}

// Step 3: Concurrent stream event logging
frame EventLogger : Logger {
 var log_file: File // private
 var log_stream: Stream // private
 
 pub init(path: string) {
 log_file = open(path)
 log_stream = create_stream()
 }
 
 concurrent(events: log_stream, ch=log_channel, mode=stream, cores=2) {
 worker(event) {
 self.log_file.write(event.message + "\n")
 log_channel.send(event.id)
 }
 }
 
 pub fn log(msg: string) {
 log_stream.send(LogEvent { message: msg })
 }
 
 pub deinit() {
 log_file.close()
 }
}

// Composition: Complete pipeline
frame CompleteDataPipeline : DataPipeline {
 pub var preprocessor: Preprocessor = Preprocessor()
 pub var writer: DatabaseWriter
 pub var logger: EventLogger
 
 pub init(db: Database, log_path: string) {
 writer = DatabaseWriter(db)
 logger = EventLogger(log_path)
 }
 
 pub fn run(input: array[int]) {
 logger.log("Starting pipeline...")
 
 // Step 1: Parallel CPU work
 var processed = preprocessor.process(input)
 logger.log("Preprocessing complete: " + processed.len + " items")
 
 // Step 2: Concurrent batch I/O
 writer.write(processed)
 logger.log("Database writes complete: " + writer.written_count)
 
 logger.log("Pipeline complete")
 }
 
 pub deinit() {
 // All child frames auto-destroyed
 print("Pipeline shutdown complete")
 }
}
```

---

## **7. Lifecycle Management**

### **Constructor (init)**

```lymar
frame Database : Connectable {
 var connection: Connection // private
 pub var is_connected: bool = false
 
 pub init(host: string, port: int) {
 connection = connect(host, port)
 is_connected = true
 print("Connected to " + host)
 }
}
```

### **Destructor (deinit)**

```lymar
frame ResourcePool {
 var resources: array[Resource] = [] // private
 
 pub init(count: int) {
 iter(i in 0..count-1) {
 resources.push(allocate_resource())
 }
 }
 
 pub deinit() {
 for res in resources {
 res.cleanup()
 }
 print("All resources released")
 }
}
```

**Guarantees**:
- `init` called automatically on creation
- `deinit` called automatically on destruction
- `deinit` **guaranteed to run**, even if concurrency blocks panic
- Cascades to composed frames (children first)
- Channels are **not** auto-closed; close them explicitly so drains terminate

---

## **8. Trait Objects & Polymorphism**

### **Static Dispatch (Compile-Time)**

```lymar
fn process_data<T: Processor>(proc: T, data: array[int]) {
 var result = proc.process(data) // static dispatch, no vtable
}
```

### **Dynamic Dispatch (Runtime)**

```lymar
trait Processor {
 fn process(data: array[int]): array[int]
}

frame ParallelProcessor : Processor {
 pub var results: array[int] = []
 var data: array[int] // private
 
 parallel(cores=4) {
 iter(i in 0..data.len-1) {
 self.results[i] = compute(self.data[i])
 }
 }
 
 pub fn process(input: array[int]): array[int] {
 data = input
 results = array[int](input.len)
 self.parallel.run()
 return results
 }
}

frame ConcurrentProcessor : Processor {
 pub var results: array[int] = []
 var data: array[int] // private
 
 concurrent(ch=result_ch, mode=batch, cores=4) {
 task(i in 0..data.len-1) {
 var res = compute(self.data[i])
 result_ch.send(res)
 }
 }
 
 pub fn process(input: array[int]): array[int] {
 data = input
 self.concurrent.run()
 
 iter(res in result_ch) {
 results.push(res)
 }
 return results
 }
}

// Trait object - runtime polymorphism
fn run_processor(proc: &Processor, data: array[int]) {
 var result = proc.process(data) // dynamic dispatch via vtable
}

var processors: array[&Processor] = [
 &ParallelProcessor(),
 &ConcurrentProcessor()
]
```

---

## **9. Worker/Task/Iter Access Rules**

| Context | Can Access | Cannot Access | Syntax |
| ------------------------- | ------------------ | ------------- | ------ |
| `parallel` block | `pub`, `prot` vars | (default) private | `iter()` |
| `concurrent` (tasks) | `pub`, `prot` vars | (default) private | `task()` |
| `concurrent` (workers) | `pub`, `prot` vars | (default) private | `worker()` |

**Example**:

```lymar
frame SecureProcessor : Processor {
 var encryption_key: string = "secret" // private (cannot access)
 prot var temp_buffer: array[int] = [] // protected (can access)
 pub var results: array[int] = [] // public (can access)
 
 parallel(cores=4) {
 iter(i in 0..99) {
 // self.encryption_key // [ ] compile error: private
 self.temp_buffer[i] = compute(i) // [x] OK: protected
 self.results[i] = self.temp_buffer[i] * 2 // [x] OK: public
 }
 }
 
 concurrent(ch=out_ch, mode=batch, cores=4) {
 task(i in 0..99) {
 // self.encryption_key // [ ] compile error: private
 self.temp_buffer[i] = process(i) // [x] OK: protected
 out_ch.send(self.results[i]) // [x] OK: public
 }
 }
}
```

---

## **10. Visibility Examples**

### **Default Private Behavior**

```lymar
frame ConfigManager {
 var config_file: string = "config.json" // private - no modifier
 var loaded_config: Config // private - no modifier
 
 fn load_from_disk(): Config { // private method - no modifier
 return parse_json(read_file(config_file))
 }
 
 pub fn get_config(): Config { // public - explicit modifier
 if loaded_config == null {
 loaded_config = load_from_disk()
 }
 return loaded_config
 }
}
```

### **Protected for Trait Access**

```lymar
trait Configurable {
 fn get_config(): Config
}

frame Service : Configurable {
 var secret_key: string // private - only Service can access
 prot var config: Config // protected - trait methods can access
 pub var status: string // public - anyone can access
 
 pub fn get_config(): Config {
 return self.config // [x] trait method accessing protected field
 }
 
 fn internal_setup() { // private method
 secret_key = generate_key()
 config = load_config()
 }
}
```

---

## **11. Concurrency Model Comparison**

| Model | Syntax | Memory Model | Use Case | Bounded? | Input |
|-------|--------|--------------|----------|----------|-------|
| **Parallel** | `iter(i in range)` | linear slices | CPU-bound computation | [x] Yes | Static range |
| **Concurrent tasks** | `task(i in range)` | Channels + atomic | I/O-bound batch work | [x] Yes | Static range |
| **Concurrent workers** | `worker(item from ch)` | Channels + atomic | Continuous I/O streams | [ ] No | Channel/iterable |

**When to use each:**

- **Parallel**: Heavy CPU computation, data parallelism, matrix operations
 ```lymar
 parallel(cores=Auto) { iter(i in 0..1000000) { compute_pi(i) } }
 ```

- **Concurrent (batch)**: Database queries, file I/O, network requests over known dataset
 ```lymar
 concurrent(mode=batch) { task(id in user_ids) { fetch_user(id) } }
 ```

- **Concurrent (workers)**: WebSocket handlers, message queues, real-time data processing
 ```lymar
 concurrent(ch=out_ch) { worker(msg from ws_ch) { handle_ws(msg) } }
 ```

---

## **12. Summary**

### **Core Principles:**
1. **Composition over inheritance** (no frame hierarchies)
2. **Traits for polymorphism** (flexible contracts)
3. **Default private visibility** (no need for `private` keyword)
4. **Three concurrency forms:**
 - **Parallel**: `iter()` over static bounds with linear slices (CPU-bound)
 - **Concurrent tasks**: `task()` over a bounded range, channel output
 - **Concurrent workers**: `worker()` draining a channel until it closes
5. **Guaranteed cleanup** (deterministic destruction)
6. **Sequential by default** (opt-in concurrency)

### **Production-Ready Features:**
[x] Full encapsulation (default private, `prot`, `pub`) 
[x] Trait-based polymorphism (static + dynamic) 
[x] Automatic resource management 
[x] Compile-time concurrency safety 
[x] Three clear concurrency models 
[x] Cross-mode composition 
[x] Error resilience 
[x] Channel auto-closing 

