# Structured Concurrency in Lymar

Lymar has two deliberately separate structured-concurrency models:

- `parallel` is CPU-oriented, fork/join data parallelism. Iterations run on
  real OS threads and mutable collections require compiler-proven linear
  slice capabilities.
- `concurrent` is task-oriented structured concurrency. Tasks and workers
  communicate through channels. Shared global frames, dicts, and scalars
  cannot be mutated by concurrent tasks.

Neither construct exposes backend-specific threading primitives.

---

## Architectural Evaluation: `async` / `await` vs. Lymar's Model

Factual evaluation of function-level `async`/`await` primitives against Lymar's memory, region, safety, and uniformity model reveals fundamental conflicts:

### 1. Function Coloring ("Function Poisoning")
In traditional `async`/`await` models (Node.js, C#, Python), declaring a function `async` changes its return type into a `Future`/`Promise`/`Task`. Callers must either become `async` themselves or explicitly `await`. This fractures the language into two incompatible function ecosystems ("colored functions"), destroying code composability and inflating standard library API signatures.

### 2. Region Memory Invalidation & Task Leaks
Lymar employs a **deterministic, region-based memory model** where allocations are scope-bound and destroyed in reverse declaration order upon scope exit.
Function-level `async` tasks return handle objects (`Promise`/`Future`) that can escape their enclosing lexical scope. If an escaping `async` task outlives its spawning region, it retains dangling pointers to destroyed scope variables. This directly violates Lymar's region safety invariants.

### 3. Redundancy with the Channel Architecture
Concurrent tasks execute on a real OS-thread pool sized by `cores`, not on a
fiber substrate. Legacy `channel()` and explicit
`channel(Unbounded)` create unbounded queues. Bounded queues use
`channel(Bounded(n), Block | Reject | DropOldest)` and require a positive
compile-time capacity.
Prefer bounded channels for new code so queue growth is an explicit resource
decision. Keep unbounded channels only when an unbounded queue is intentional;
`channel()` remains unbounded for compatibility.

`send` waits for space only for a full bounded `Block` channel. `offer` is
non-blocking and returns `false` when a bounded queue cannot accept the item;
`rejected_count()` and `dropped_count()` expose policy accounting.
`drain_batch(max)` is restricted to code after the enclosing `concurrent`
block joins; it non-blockingly removes up to `max` queued items in FIFO order.
`recv` blocks until a message arrives or the channel is closed and
drained (returning `nil`), and `iter (x in ch)` blocks until close and drain;
`poll` and `drain_batch(max)` are non-blocking. Close a channel to let a
blocking iterator finish.
`close()` wakes blocked receivers. A `worker(item from ch)` therefore
requires `ch` to be closed for the worker to terminate.

`Reject` on a full channel does not block; use `offer` when the caller must
observe acceptance. `send` has a `nil` return type, so a rejected `send` is
observable through `rejected_count()`, not its return value.

Choose capacity and policy together. A bounded `Block` channel can deadlock if
producers fill it while the parent waits for the concurrent block to join
before draining it. For post-join drains, size the channel for the maximum
number of produced items. For streaming pipelines, run a consumer concurrently
or use `offer` with an explicit reject/drop policy and account for its counters.

### Structured-concurrency implementation status

The VM path supports bounded and unbounded channels, the three overflow
policies, non-blocking `drain_batch(max)`, and blocking channel iteration until
close and drain. `Strict` runs finite task bodies sequentially; `Window(k)`
runs bounded batches and commits task `send`/`close` effects in source order;
`Unordered` publishes effects immediately. A task's effects before a failure
are part of the committed prefix. `offer` remains an immediate admission
operation because its return value must report acceptance at the call site.
Streaming workers drain until their input closes, and VM cancellation or
timeout wakes channel waiters before joining.

The VM structured-concurrency runtime now allocates reusable slab ranges for
strips, validates descriptor generation and bounds on resolution, and recycles
released ranges. `LeaseClose` registers region-exit cleanup; region teardown
closes leases in reverse acquisition order, waits up to the configured grace
period for strips, and continues unwinding even when a cleanup action fails.
`ParallelSync` is reached only after scheduler workers have joined. The focused
VM tests cover channel policy accounting, ordered prefixes, drain modes,
stale-strip traps, grace drains/forced close, and region cleanup.

AOT parity for `concurrent`/`parallel` scheduling is implemented: ordered
modes defer channel sends/closes per task and commit them in declaration
order per window-sized batch, `Partial` retains completed-prefix effects while
`Stop`/`Continue` follow their policies, and cancellation only interrupts
blocking channel receives — matching the VM scheduler. The full
`tests/concurrency/` suite passes VM-vs-AOT parity at `-O0`/`-O1`/`-O2`.
The networking migration remains VM-only: TCP, UDP, and HTTP/3 use the shared
reactor/strip API, and the HTTP server uses bounded admission. AOT worker
threads still cannot host managed frame/resource lifecycles (socket binds
inside tasks crash), so network tests are VM-only; see
[`concurrent_network_api.md`](concurrent_network_api.md).

### Conclusion: Rejection of Unstructured `async`/`await`
Lymar rejects function-level `async`/`await`. Asynchronous execution remains strictly **structured, scope-bound, and block-based** via `concurrent` and `parallel` blocks communicating through typed `channel` instances.

---

## `parallel`

```lm
parallel(
    cores = Auto | Int,
    timeout = Duration?,
    grace = Duration?,
    on_error = Stop | Continue | Partial
) {
    iter(i in 0..4) {
        output[i] = transform(input[i]);
    }
}
```

### Configuration

| Option | Meaning |
|---|---|
| `cores` | `Auto` uses the host concurrency level; an integer must be 1–256. |
| `timeout` | Maximum duration for the structured operation. Durations accept `ns`, `us`, `ms`, or `s`. Zero disables the deadline. |
| `grace` | Cleanup window after cancellation. Durations use the same units. |
| `on_error=Stop` | Cancel remaining work and surface the first failure. |
| `on_error=Continue` | Continue independent work and report failures at the join. |
| `on_error=Partial` | Stop scheduling new work, join completed work, and retain completed results. |

Names are case-insensitive. Invalid values are compile errors rather than silent
fallbacks.

### Execution model

A `parallel` block contains one or more `iter` statements. Each iteration item
is lowered into a generated worker function and a scheduler task. The scheduler
runs those tasks on real OS worker threads, then `ParallelSync` joins them
before the enclosing scope continues. Capability tokens are acquired before
scheduling and released after the join.

A parallel `iter` must have one loop variable, a block body, and a
statically bounded range without a step. Dynamic bounds and stepped ranges are
compile errors. The current lowering creates one task per item in the range.

`task` and `worker` are not legal inside `parallel`; use `iter` so the compiler
can prove the mapping between iterations and owned slices.

### Linear slice capability rules

For every mutable collection accessed by a parallel iterator, the compiler
creates a capability:

```text
(collection identity, iterator, begin, end, mutable)
```

The range is half-open. The capability is valid only when:

1. its bounds are compile-time integers;
2. `0 <= begin < end`;
3. every write is indexed by that iterator's own index variable; and
4. no simultaneously active mutable capability overlaps the collection.

Thus `output[i] = ...` is accepted, while `output[0] = ...` is rejected because
every iteration would receive authority to mutate the same element. Read-only
iterations do not need an exclusive capability, but current parallel lowering
still requires a statically bounded range.

Capabilities are frontend-owned metadata on `ParallelStatement`. Lowering
validates them again, preserves collection identity, emits the common
`ParallelInit`/`ParallelSync` LIR boundary, and rejoins ownership at the end of
the block. There is no implicit shared-memory box or copy-back step.

### Shared-global and mutation rules

A parallel iteration may mutate only values it owns:

- An iteration-local object declared inside the iteration body may be mutated.
- A shared collection may be written only through a compiler-proven disjoint
  slice indexed by the iteration variable.
- A direct write to an outer scalar is rejected unless the scalar is declared
  `atomic`.
- A write to a field of an outer frame or other shared object is rejected.
- Shared global frames, dicts, and scalars cannot be mutated from parallel
  iterations. Read them, or send results through a channel.
- Local declarations follow lexical scope. A declaration inside a nested block
  shadows an outer binding only inside that block. After the block ends, or
  after the declaration's scope ends, a write resolves to the outer binding
  and is rejected. A write before a local declaration in the same block also
  targets the outer binding.

Atomic scalars are synchronization primitives, not deterministic reductions.
For a deterministic result, send one value per iteration to a channel, join
the block, then fold the channel in source order.

## `concurrent`

```lm
var events = channel();
var results = channel();

concurrent(
    ch = events,
    cores = Auto,
    order = Window(4),
    timeout = 30s,
    grace = 250ms,
    on_error = Stop,
    on_timeout = Partial
) {
    worker(event from events) {
        results.send(handle(event));
    }
}
```

### Why concurrent uses a different guarantee

A linear slice proof relies on a finite index space and a one-to-one mapping
from an iteration index to an element. Concurrent tasks may be created from
channels, timers, network events, and unbounded streams, so that proof does not
exist in general.

Instead, `concurrent` guarantees isolation by ownership transfer and channel
communication:

- task-local values may be mutated by their owning task;
- immutable values may be read by multiple tasks;
- channels may be shared for communication;
- an outer mutable collection may not be mutated by multiple tasks;
- shared global frames, dicts, and scalars may not be mutated by concurrent
  tasks; the ownership checker rejects these writes at compile time;
- a value sent through a channel crosses the task boundary explicitly.

**Managed-frame receive limitation (VM):** a `task`/`worker` body cannot
materialize a managed `frame` received through a channel — receiving one
hangs the worker. Tasks and workers may *send* frames into channels, and
the thread that spawned the `concurrent` block may receive them back.
Design pipelines so worker bodies exchange scalars, strings, tuples, and
resource handles (`int`) only, and keep frame materialization on the
spawning thread. Captured frames may be read (read-only method calls,
immutable field access) but not have managed fields extracted or
mutating methods invoked — the ownership checker rejects writes at
compile time and the runtime borrow check (`RefCreate`) rejects managed
field extraction.

Use `parallel` for finite indexed mutation and `concurrent` for asynchronous
message processing. The guarantees are complementary rather than weaker and
stronger versions of one mechanism.

### Tasks and workers

- `task(i in 1..10)` creates discrete scheduled jobs.
- `worker(item from source)` drains a channel or iterable.
- A worker with no input source does not receive a synthetic `nil` item.
- The structured block joins its scheduled work before the enclosing scope
  continues.

Resource-backed and pointer-backed channels have identical send, receive,
poll, and close semantics in the VM.

## Examples

### Valid parallel mutation

```lm
var output = [0, 0, 0, 0];
parallel(cores=2) {
    iter(i in 0..4) {
        output[i] = i * i;
    }
}
```

### Rejected parallel races

```lm
var output = [0, 0, 0, 0];
parallel(cores=2) {
    iter(i in 0..4) {
        output[0] = i; // error: all iterations target the same element
    }
}
```

```lm
var total = 0;
parallel(cores=2) {
    iter(i in 0..4) {
        if (i == 0) {
            var total = 99; // shadows only inside this block
        }
        total = total + 1; // error: writes the outer shared variable
    }
}
```

### Concurrent channel pipeline

```lm
val output = channel(Bounded(10), Block);
concurrent(ch=output, cores=4, on_error=Continue) {
    task(i in 0..10) {
        output.send(process(i));
    }
}

val processed = output.drain_batch(10);
iter (value in processed) {
    consume(value);
}
```

The task range is half-open, so this creates ten jobs. The bounded capacity
matches their maximum output count, allowing the parent to drain after the
structured join without blocking producers.

## Backend contract

The LIR concurrency instructions are backend-neutral. Every backend must
preserve:

1. structured join behavior;
2. channel ordering and ownership transfer;
3. configured deadlines and error policy;
4. capability-approved collection identity; and
5. absence of data races for accepted programs.

A backend may use native threads, a work-stealing pool, fibers, or a cooperative
scheduler, but it may not weaken these observable semantics or introduce a
backend-only capability instruction.

## Determinism

Parallel mutation is restricted to compiler-proven disjoint indexed writes.
With `order=Strict`, finite task bodies run one at a time in source iteration
order. `Window(k)` bounds how many finite task bodies run concurrently but does
not order arrivals within a window. `Unordered` leaves arrival order to runtime
scheduling. Streaming `worker` blocks remain concurrent to their producers;
their channel arrival order is therefore scheduler-dependent. Atomic scalars
remain synchronization primitives, not deterministic reductions.
