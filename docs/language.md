# Lymar Language Specification (v0.2)

This document provides a formal specification of the Lymar programming language syntax and semantics.

## 1. Lexical Structure

### 1.1 Keywords

```
and, as, break, concurrent, continue, staged, contract, elif, else, enum,
err, false, fn, for, frame, from, hide, if, import, in, iter,
match, module, nil, not, ok, or, parallel, prot, pub, return, self, show,
static, super, task, trait, true, type, unsafe, val, var, const, where,
while, worker
```

**Removed keywords** (now regular identifiers or deleted):
- `this` — use `self` instead.
- `class` — use `frame`.
- `public`, `protected`, `private` — use `pub`/`prot`; declarations are **private by default** (no explicit `private` keyword).
- `open`, `property`, `cache`, `sleep` — removed; `sleep` is now a regular builtin function identifier.
- `loop` — removed; use `for`, `while`, or `iter`.
- `data` — removed; traits cover the same ground.
- `abstract`, `final`, `implements`, `interface` — removed; frame inheritance is eliminated in favor of pure composition using traits (`:`), mixins (`mixin`), and embedding (`embed`).
- `@annotation` — removed; use `pub`/`prot` directly.

`channel` and `atomic` are reserved as type names but are also usable as builtin function identifiers (e.g. `channel()`).

### 1.2 Literals
- **Integer**: `[0-9]+` (e.g., `42`); hex `0x[0-9a-fA-F]+` (e.g., `0xFF`)
- **Float**: `[0-9]+\.[0-9]+` (e.g., `3.14`)
- **Scientific**: `[0-9]+e[+-]?[0-9]+` (e.g., `1e9`)
- **String**: `"[^"]*"` or `'[^']*'` (supports interpolation via `{expression}`)
- **Boolean**: `true`, `false`
- **Nil**: `nil` (represents a null/empty state)

### 1.3 Operators
- **Arithmetic**: `+`, `-`, `*`, `/`, `%`, `**` (power); `+` also concatenates two lists
- **Comparison**: `==`, `!=`, `<`, `>`, `<=`, `>=`
- **Logical**: `and`, `or`, `not`, `!` (not)
- **Bitwise**: `&` (and), `|` (or), `^` (xor), `~` (not), `<<` (left shift), `>>` (right shift)
- **Assignment**: `=`, `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`, `<<=`, `>>=`
- **Access**: `.` (member), `[]` (index), `->` (arrow), `::` (namespace)
- **Optional**: `?` (fallible/optional), `?.` (safe member access)
- **Range**: `..` (range), `...` (ellipsis/rest)

### 1.4 Operator Precedence (tightest to loosest)

1. Postfix: `[]`, `()`, `.`, `?.`, `::`
2. Unary: `!`, `not`, `-`, `~`
3. Power: `**` (right-associative; binds tighter than unary `+`/`-`)
4. Multiplicative: `*`, `/`, `%`
5. Additive: `+`, `-`
6. Comparison: `<`, `>`, `<=`, `>=`, `..` (range), `as`
7. Bitwise shift: `<<`, `>>`
8. Bitwise AND: `&`
9. Bitwise XOR: `^`
10. Bitwise OR: `|`
11. Equality: `==`, `!=`
12. Logical AND: `and`
13. Logical OR: `or`
14. Assignment: `=`, `+=`, `-=`, etc.

So `flags & READ == READ` parses as `(flags & READ) == READ`, and `flags << 1 == 2` parses as `(flags << 1) == 2`. Exponentiation remains right-associative and binds tighter than unary plus/minus: `-2 ** 2` parses as `-(2 ** 2)`, while `2 ** 3 ** 2` parses as `2 ** (3 ** 2)`.

## 2. Type System

### 2.1 Primitive Types
- `int`: Signed 64-bit integer (`i64` range). The VM stores small values as an
  unboxed 61-bit immediate and transparently heap-promotes any value outside that
  range, so the observable range is the full signed 64-bit space. This is a storage
  detail invisible to the language; see [abi.md](abi.md).
- `uint`: Unsigned integer
- `float`: Floating-point number (64-bit)
- `bool`: Boolean value (`true` or `false`)
- `str`: UTF-8 string
- `any`: Top type (can hold any value)
- `nil`: Type of the `nil` literal (also used as the void return type — `void` is not a keyword)

### 2.2 Fixed-Width Types
- Integers: `i8`, `i16`, `i32`, `i64`, `i128`
- Unsigned: `u8`, `u16`, `u32`, `u64`, `u128`
- Floats: `f32`, `f64`
- Decimals: `d2`, `d4`, `d6`, `decimal` (alias for `d4`). Stored as signed 64-bit integers with fixed scaling.

#### 2.2.1 Decimal Rules
- **Arithmetic**: Operations between decimals promote to the widest scale (e.g., `d2 + d4 -> d4`). Mixed arithmetic between decimals and floats/integers is disallowed.
- **Comparisons**: Require exact scale matches. Comparing `d2` to `d4` is a compile-time error.
- **Modulo**: Requires exact scale matches.
- **Casting**: Narrowing casts (e.g., `d4 as d2`) trigger mandatory runtime traps if precision is lost.

### 2.3 Composite Types
- **List**: `[Type]` — Dynamic array of elements. `list1 + list2` returns a new list with the concatenated elements.
- **Dictionary**: `{KeyType: ValueType}` — Key-value map.
- **Tuple**: `(Type1, Type2, ...)` — Fixed-size collection of heterogeneous types.
- **Union**: `Type1 | Type2` — Value that is either Type1 or Type2.
- **Optional**: `Type | nil` — Union with `nil`; absence is a first-class value. Construct with the value or `nil` directly (`ok()`/`err()` are rejected). `match` must cover `nil` (or a wildcard) — `val` does not match absence. `?`/`? else` propagate absence.
- **Fallible (generic)**: `Type?` — `Type` or an unnamed error. Construct with `ok(value)` / `err()` / `err(payload)`; `nil` is rejected. `?`/`? else` propagate; `match` uses `val`/`err` (or `_`) arms.
- **Fallible (named)**: `Type?Error1,Error2` — `Type` or one of the declared error types; same `ok`/`err` discipline as `Type?`.
- **Function**: `fn(ParamTypes): ReturnType` — First-class function type.
- **Channel**: `channel` — Communication primitive for structured concurrency.
- **Atomic**: `atomic` — Atomic wrapper for thread-safe access.

## 3. Declarations

### 3.1 Variables

```
var name[: Type] = expression;     // mutable
const name[: Type] = expression;   // immutable (requires initializer)
val name[: Type] = expression;     // alias for const
```

Variables and functions are **private by default** when neither `pub` nor `prot` is specified — there is no explicit `private` keyword.

### 3.2 Functions

```
fn name([params])[: ReturnType] { body }
```
- Supports optional parameters: `name: Type = default`
- Function-level modifiers (parallel to visibility, not interchangeable): `static`.

Module-level bindings are **mutable module state**: a module-level `var` can be read and assigned from any function, method, init/deinit, or closure body in the program, including from other modules when the binding is `pub` (`mod.state = x`). The store lands — there is no scoping restriction — while module-level `val`/`const` bindings are immutable everywhere. This is the mechanism behind deliberate module singletons such as lazily-loaded FFI handles and shared caches. Prefer frame-held state (`var _state = State()` with methods mutating `self`) for state that should stay encapsulated — module globals are process-wide and bypass encapsulation, so concurrent tasks should not race on them unsynchronized.

### 3.3 Frames (Objects)

Frames are the primary unit of data encapsulation and behavior.

```lymar
[modifier] frame Name [: Traits] {
    [visibility] [const|val|var] fieldName: Type [= default];
    [visibility] [modifier] fn methodName([params])[: ReturnType] { body }
    [visibility] init([params]) { body }
    [visibility] deinit() { body }
}
```

#### 3.3.1 Modifiers
- `static` (method-level): Method does not receive `self`; callable on the frame type itself.

(The `data` modifier was removed — traits cover the same ground.)

#### 3.3.2 Visibility
- **private** (default): Accessible only within the frame/module. No keyword — declarations are private when neither `pub` nor `prot` is specified.
- `prot`: Accessible within the frame and subframes.
- `pub`: Accessible from any scope.

### 3.4 Composition: Traits, Mixins, Embedding

Lymar has **no inheritance between frames**. `frame A : B` where `B` is a frame is a
compile error. The colon `:` is reserved exclusively for trait conformance. The three
composition mechanisms are disjoint — each answers a different question.

| Mechanism | Question it answers | Runtime cost | Dispatch |
|---|---|---|---|
| `trait` | *What behaviour can this call?* | zero (no storage) | dynamic, by trait |
| `mixin` | *Which fields does this share?* | zero (flattened) | static, always concrete |
| `embed` | *Which component's fields and methods does this host own?* | zero (flattened) | static, always concrete |

#### 3.4.1 Traits — behavioural contracts

```lymar
trait Reader {
    fn read(buffer: str, size: int): int;      // requirement: must be implemented
    fn name(): str { return "reader"; }        // default implementation
}

frame File: Reader {
    pub fn read(buffer: str, size: int): int { ... }
}
```

- A trait body contains **methods only**. A field in a trait is a parse error
  (`Expected method declaration in trait.`) — shared state belongs in a mixin.
- `fn sig;` (semicolon) is a requirement. `fn sig { ... }` is a **default
  implementation**: the conforming frame need not redeclare it and may call it
  directly.
- Conformance is declared with `:` and is **strictly checked**: the member must match
  the requirement's name, arity, parameter types and return type. A member that
  merely shares the name does not satisfy the contract. `any` is accepted on either
  side, and a refined type compares equal to its base type.
- Traits may require other traits: `trait Cached: Reader, Disposable { ... }`. Every
  requirement in the graph is verified.
- Traits are public by default; `pub trait` is an error.
- Use traits when a caller needs to accept *any* frame that can do something.

#### 3.4.2 Mixins — shared data fields

```lymar
mixin Identifiable {
    pub id: int;
    pub fn set_id(value: int) { self.id = value; }
}

frame User {
    mixin Identifiable;          // fields and methods are injected, flattened
    pub name: str;
}

var u = User();
u.id = 7;                        // no `u.identifiable` qualifier — there is no sub-object
u.set_id(8);
```

- A mixin is a reusable block of **state**, primarily fields. Methods are permitted so
  a mixin can expose accessors over its own fields, but a mixin is not a contract:
  it never dispatches dynamically.
- Members are copied into the host frame at compile time. A mixin is not a value and
  cannot be instantiated, stored, or passed.
- An unknown mixin name is an error at the including frame.

#### 3.4.3 Embedding — flattened component inlining

```lymar
frame Engine {
    pub rpm: int;
    pub fn start(): str { self.rpm = 1000; return "started"; }
}

frame Car {
    embed Engine;                // anonymous, compile-time flattening
    pub fn drive(): str { self.start(); return "{self.rpm}"; }
}
```

- `embed Type;` inlines another frame's fields into the host and **promotes its
  methods** onto the host. There is no wrapper object, no indirection and no vtable:
  the promoted field is the host's own storage, so `car.rpm` and the `rpm` that
  `Engine.start()` writes are the same slot.
- Embedding is **anonymous**. `embed Engine;` creates no `self.engine` accessor — if
  you need to name the component, declare a field (`pub engine: Engine;`) instead.
- `embed` takes **no visibility modifier**. It is a statement, not a member declaration:
  write `embed Engine;`, never `pub embed Engine;` (a `pub`/`prot` prefix carries no
  meaning there and is discarded). Each flattened field keeps the visibility it declared
  inside the component; promoted methods keep theirs too.
- Name collisions are resolved first-wins: a member the host already declares is never
  overwritten by a promoted one.
- `embed` accepts a mixin name as well as a frame name; an unknown name is an error.
- Promoted members count as real members, so an embedded component's method can
  satisfy a trait requirement declared on the host.
- **`deinit` is not promoted and is not synthesised.** Because flattening leaves no
  embedded sub-object, the embedded frame's `deinit()` does not run when the host is
  destroyed. Forward it explicitly from the host if cleanup is required.
- **`init` is not invoked for embedded frames.** `embed` copies field *declarations*
  into the host — it does not run the component's `pub init(...)`. Any state the
  component's constructor would have set stays at its declared default (or `nil` for
  fields without one). Give embedded fields field-level defaults
  (`pub var bg: Color = Color(0.0, 0.0, 0.0, 1.0);`), or assign the promoted fields
  explicitly inside the host's own `init()`.

## 4. Control Flow

### 4.1 Match Statement

Pattern matching for literals, types, and structures. Supports or-patterns via `|`.

```lymar
match (expression) {
    pattern [where guard] => statement | { block },
    pattern1 | pattern2 | pattern3 => statement,  // or-pattern
    ...
}
```

### 4.2 Iter Loop

Used for ranges and collection iteration.

```
iter (name in iterable) { body }              // list, range, channel, string
iter (key, value in dict) { body }            // dict
```

Two facts that bite in practice:

- **Dictionaries.** `iter (key in dict)` binds the **key** (matching its
  type-check); use the two-variable form `iter (key, value in dict)` to reach
  values. (Earlier builds bound the whole `(key, value)` pair for the
  single-variable form and aborted the compiler when `iter` appeared inside a
  frame method; both defects were fixed on 2026-10-31, verified on VM and AOT.)
- **A string iterates as code points**, not characters: `iter (cp in "AB")`
  yields `65`, `66`. Slice with `substring` when you want characters.
- **A `..` range is exclusive of its end**: `iter (i in 0..n)` yields `0` through
  `n - 1`. To visit every element of a list of length `n`, write `0..n` —
  `0..(n - 1)` silently skips the last element.

`iter` works inside frame methods — list, dict, range and string iteration all
lower correctly in linear (method) mode and match the VM at every opt level.

`in` is an expression operator for membership tests on lists and dictionaries:

```
if (item in items) { ... }
if (key in states) { ... }
```

It also appears in `iter`/`for` clauses. For dictionaries you can alternatively
read a key and compare against `nil`, since a missing key reads back as `nil`:

```
if (states[key] != nil) { ... }
```

### 4.3 Other Loops
- `for (init; condition; step) { body }` — C-style for loop.
- `while (condition) { body }` — while loop.
- `break` / `continue` — loop control (must be inside a loop).

(The `loop` keyword was removed — use `while (true)` for infinite loops.)

### 4.4 Error Handling
- `?`: Propagation operator. If expression returns an error, return error from current function.
- `? else { ... }`: Inline error handling. The fallback block must end in `return <value>;` — its value comes through. A bare trailing expression (`? else { 0 }`) compiles and runs but is discarded, silently binding `nil` where the declared type was `int`.
- `ok(value)`: Construct a success result.
- `err(type)`: Construct an error result.

A function declared `T?Error` must produce that error from its own body: propagating a callee's error with `?` is currently rejected with `Function 'f' declares error type 'Error' but function body cannot produce this error type`, so intermediate layers unwrap with `? else { return ...; }` or `match` and re-throw explicitly.

`T?` is a pure fallible — `T` or an unnamed error — and `return nil` is rejected in its return position. `T | nil` is the pure optional: return the value or `nil` directly, `ok()`/`err()` are rejected there, and `match` must cover `nil` (or a wildcard) because `val` does not match absence. `?` propagates both disciplines — an error through `T?`, absence through `T | nil` — but it cannot turn absence into an error: `x?` on a `T | nil` value inside a `T?` function is a compile error (`? cannot propagate nil ...`); handle it with `? else { ... }` or `match` instead.

## 5. Modules and Imports

### 5.1 Import Syntax
- `import module_name;`
- `import module_name as alias;`
- `import module_name show symbol1, symbol2;`
- `import module_name hide symbol3;`
- `import module_name show symbol1, symbol2;` (preferred selective import)
- `from module_name import symbol;` (Python-style)
- `import "c:<header>" [from "<lib>"] [as <ns>] [show idents];` — declarative
 C header binding, generates the FFI module at compile time (see [FFI](ffi.md#declarative-c-imports-recommended)).

### 5.2 Module Blocks

Explicitly group declarations with visibility control. Members use `pub`/`prot` directly (no `@annotation`):

```lymar
module name {
    pub fn shared() { ... }
    prot fn internal_helper() { ... }
    fn private_helper() { ... }   // implicitly private
}
```

## 6. Concurrency

### 6.1 Structured Concurrency

Concurrency is bound to the lifetime of the block.
- `parallel(...) { ... }`: CPU-bound tasks.
- `concurrent(...) { ... }`: I/O-bound tasks.

### 6.2 Tasks and Workers
- `task([name in] iterable) { ... }`: Spawn a unit of work inside `concurrent`. The `name in` part is optional; `task(iterable) { ... }` is valid. `parallel` blocks use `iter` instead — `task`/`worker` are compile errors there.
- `worker([param from] source) { ... }`: Drain a channel or iterable until it closes. The `param from` part is optional; `worker(source) { ... }` is valid.

### 6.3 Channels
- `channel()`: Unbounded channel (compatibility default).
- `channel(Unbounded)`: Explicit unbounded channel.
- `channel(Bounded(n), Block | Reject | DropOldest)`: Bounded channel with a positive compile-time capacity and overflow policy.
- `.send(value)` / `.push(value)`: Blocking send (waits only on a full bounded `Block` channel).
- `.offer(value): bool`: Non-blocking send; `false` when a bounded queue cannot accept the item.
- `.recv()` / `.pop()`: Blocking receive; `nil` once the channel is closed and drained.
- `.poll()`: Non-blocking receive.
- `.has_data()`: Non-blocking check for a queued item.
- `.drain_batch(max)`: Non-blocking bounded drain after the enclosing `concurrent` block joins.
- `iter (x in ch)`: Blocking receive until close and drain.
- `.close()`: Wake blocked receivers; required for `iter`/`worker` termination.
- `.rejected_count()` / `.dropped_count()`: Overflow-policy accounting.

## 7. GPU Stages

GPU work is declared with stage-specific function syntax. The shared LIR carries
the stage metadata to every backend; the register VM executes dispatches as
single-pass emulation, and hardware backends lower the same functions later.
See **`docs/gpu.md`** for the complete programming model: stage declarations,
`gpu.shared` workgroup-local storage, thread intrinsics, the
`Device`/`Queue`/`Encoder`/`CommandBuffer`/`Fence` host API, pipeline
descriptors, emulation semantics, and the current implementation status.

```lymar
gpu task integrate(particles: [Particle], dt: float) threads(64, 1, 1) {
    val tid = gpu.thread_id();
    // ... per-thread work ...
}

gpu vertex transform(in position: Vector3) : VertexOut { ... }
gpu pixel shade(in input: VertexOut) : Vector4 { ... }
gpu mesh emit(vertices: [Vector3]) threads(1, 1, 1)
    limits(vertices = 4, primitives = 2) { ... }
```

- `gpu task` — compute kernel; requires `threads(x, y, z)` workgroup size.
- `gpu vertex` / `gpu pixel` — vertex and fragment stages; require a return type.
- `gpu mesh` — mesh stage; requires `threads(...)` and `limits(vertices = n, primitives = m)`.
- `gpu.shared var name: Type;` — workgroup-local storage declaration inside a GPU body.

Thread-space intrinsics (via `std.gpu`): `thread_id()`, `local_id()`,
`group_id()`, `num_groups()`, `sync(scope)`, `set_mesh_counts(v, p)`.
Host code drives execution through `std.gpu`: `Device` → `default_queue()` →
`encoder()` → `dispatch(kernel, extent, args)` → `finish()` → `queue.submit(cmd)`.

## 8. Self

`self` is the canonical keyword for the current instance inside a frame method. `this` is no longer a keyword.

```lymar
frame Counter {
    pub var count: int;
    pub fn increment(): nil {
        self.count = self.count + 1;
    }
}
```

## Standard-library syntax conformance

The compiler parser is the source of truth for Lymar syntax. Standard-library modules use supported statement-level control flow (`if (...) { ... } else { ... }`), `self` for frame receivers, concrete collection shorthand types such as `[int]` and `[any]`, and function types such as `fn(any): any`. Expression-level conditional forms and `this` are not part of the standard-library style.

## 9. Inferred Effects and Capabilities

The compiler infers, not annotates, the side effects and required capabilities of every function and frame method.

- **Effects**: `pure`, `io`, `mutates`, `concurrency`, `nondeterministic`, `unsafe`, `control`, `impure`.
- **Capabilities** (coarser, derived from effects): `filesystem`, `network`, `concurrency`, `unsafe`.

Set `LYMAR_DEBUG_PURITY=1` and run with `--no-cache` to print them. The doc generator prints `// effects: ...` and `// capabilities: ...` in function signatures.
