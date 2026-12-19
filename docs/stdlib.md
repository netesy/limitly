# Lymar Standard Library Reference

This document describes the built-in functions and core modules available in the Lymar standard library.

Builtin recognition does not imply inlining or allocation-free execution. See
[native operation paths and stdlib inventory](native-optimization.md#what-a-builtin-means).

See the [standard-library FFI delegation architecture](ffi.md#6-standard-library-delegation-architecture) for the
policy, validation rules, and migration order for native-backed system modules.

## 1. Global Built-in Functions

### 1.1 I/O and System
- `print(args...)`: Prints arguments to standard output followed by a newline. Supports variable arguments of types: int (all variants), float, decimal (d2, d4, d6), bool, string, nil, any.
- `input(prompt: str): str`: Displays a prompt and reads a line from standard input.
- `clock(): float`: Returns the current CPU time in seconds.
- `time(): int`: Returns the current system time in seconds since the epoch.
- `sleep(seconds: float)`: Suspends execution for the specified duration. (`sleep` is a regular identifier, not a keyword.)

### 1.2 File Operations
- `file_open(path: str, mode: str): int64`: Opens a file and returns a handle. Modes: `r`, `w`, `a`, `r+`, `w+`, `a+`.
- `file_read(handle: int64): str`: Reads the entire content of a file.
- `file_write(handle: int64, content: str)`: Writes content to a file.
- `file_close(handle: int64)`: Closes the file handle.
- `file_exists(path: str): bool`: Checks if a file exists.
- `file_delete(path: str): bool`: Deletes a file.

### 1.3 Resource System
- `resource_create(type_id: int, args: any): int64`: Creates a resource handle of the given type. Returns `-1` when the type is unknown or creation fails.
- `resource_call(handle: int64, op: int [, data: any]): any`: Invokes an operation on a resource. Passing a list in `data` **flattens** it into individual arguments: `resource_call(h, op, [a, b])` reaches the handler as `args[0] = a, args[1] = b`. The RegisterVM and the standalone AOT backends flatten identically, so an operation that takes several values must be called with one list of them, not with a nested list.
- `resource_destroy(handle: int64): nil`: Releases a resource handle.

All resource access is gated behind `unsafe`; the standard library exposes it through `std/internal/runtime.lm`, which mirrors the C++ enum. `src/backend/vm/resource_types.hh` is the source of truth, and `src/lir/lir.hh` carries the same numbering.

Resource type ids: `0`=FILE, `1`=SOCKET (TCP), `4`=PROCESS, `5`=CHANNEL, `9`=STDOUT, `10`=STDERR, `11`=MEMORY, `12`=ENTROPY, `13`=DNS_RESOLVER, `14`=UDP_SOCKET, `15`=WEBSOCKET, `16`=HASH_ENGINE, `17`=GRAPHICS, `18`=OS.

`OS` (18) operations, answered by the shared `LM::Runtime::OS` layer, so both backends behave identically:

| Op | Code | Returns |
|---|---|---|
| `OP_ENV_GET` | 49 | `str` value, or `nil` when the variable is unset |
| `OP_ENV_SET` | 50 | `bool` |
| `OP_ENV_UNSET` | 51 | `bool` |
| `OP_ENV_LIST` | 52 | `[str]` of `KEY=VALUE` |
| `OP_CWD` | 53 | `str` |
| `OP_CHDIR` | 54 | `bool` |
| `OP_HOME_DIR` | 55 | `str` |
| `OP_TEMP_DIR` | 56 | `str` |
| `OP_EXE_PATH` | 57 | `str` |
| `OP_OS_NAME` | 58 | `str`: `windows`, `linux`, `darwin`, `android`, `freebsd`, `wasi`, `unknown` |
| `OP_ARCH` | 59 | `str`: `x86_64`, `aarch64`, `riscv64`, `i686`, `arm`, `wasm32`, `unknown` |
| `OP_HOSTNAME` | 60 | `str` |
| `OP_NUM_CPU` | 61 | `int`, at least 1 |

`PROCESS` (4) operations:

| Op | Code | Returns |
|---|---|---|
| `OP_PROC_ARGS` | 62 | `[str]` program arguments, excluding the program name |
| `OP_PROC_EXIT` | 63 | does not return: flushes streams and exits with `code & 0xff` |
| `OP_PROC_ID` | 64 | `int` |
| `OP_PROC_RSS` | 65 | `int` kilobytes of resident memory |
| `OP_PROC_PEAK_RSS` | 66 | `int` kilobytes of peak resident memory |
| `OP_PROC_COMMAND` | 67 | `str` program name (argv[0]) |
| `OP_SPAWN` | 9 | `int` child exit code, or `-1` if it could not start. Arguments are the flattened argv, so `resource_call(h, OP_SPAWN, ["cmd.exe", "/c", "exit", "3"])` returns 3 |

The `MEMORY` (11) resource is a byte buffer with measurement: `OP_OPEN` (0) allocates or resizes to a byte count, `OP_WRITE` (3) and `OP_READ` (2) move bytes in and out, `OP_CLOSE` (1) releases the buffer while keeping the handle valid, and `OP_SIZE` (48) reports the bytes currently allocated. `std.resource.create_memory(size)` returns a `Memory` frame that owns the handle.

### 1.4 Utilities
- `assert(condition: bool, message: str)`: Throws a runtime error if the condition is false.
- `typeof(value: any): str`: Returns a string representation of the value's type.
- `len(value: any): int`: Returns the length of strings, lists, dicts, and other collections.

## 2. Core Module (`std/core.lm`)

The core module defines the fundamental error frame, the staged `Option(T)` template, and the marker traits. Fallibility itself is a language feature, not a library type: declare `T?` / `T?Error` and construct with `ok(value)` / `err(Error(code=..., message=...))`; unwrap with `?`, `? else { return ...; }` or `match (v) { val x => ..., err e => ... }`. `std/core/index.lm` carries the migration map for the retired `OptionInt` / `ResultInt` / `Ok` / `Err` wrappers.

### 2.1 `Error`
A basic frame for error representation.
- `pub var code: str`
- `pub var message: str`

### 2.2 `Option(T)` — staged frame template
`staged frame Option(T: type)` mints a real nominal frame per type argument. Use it
in a type position and construct through that annotation (the bare template name is
not constructible):

```lymar
var found: Option(int) = Option(true, 42);
var empty: Option(int) = Option(false, nil);
var doubled = found.map(fn(x: int): int { return x * 2; });
```

- `pub fn is_some(): bool` / `pub fn is_none(): bool`
- `pub fn unwrap(): T`
- `pub fn unwrap_or(default_value: T): T`
- `pub fn map(f: fn(T): T): Option(T)`
- `pub fn filter(predicate: fn(T): bool): Option(T)`

Plain absence prefers `T | nil`; reach for `Option(T)` when you want the
typed combinators. (Known defect: `map`/`filter` mis-behave under AOT because of a
pre-existing indirect-call backend bug — see `docs/roadmaps.md` item 1b notes.)

### 2.3 Marker traits
`Comparable`, `Disposable`, `Cloneable`, `Hashable` — behavioural contracts for
frames; see `std/core/index.lm`.

## 3. Communication

### `channel(): Channel`
Creates a communication channel for structured concurrency. `channel` is a regular identifier — it's a builtin function, not a keyword.
- `channel()`: Unbounded channel (compatibility default).
- `channel(Unbounded)`: Explicit unbounded channel.
- `channel(Bounded(n), Block | Reject | DropOldest)`: Bounded channel with overflow policy.
- `.send(value)` / `.push(value)`: Blocking send.
- `.offer(value): bool`: Non-blocking send.
- `.recv()` / `.pop()`: Blocking receive (`nil` after close and drain).
- `.poll()`: Non-blocking receive.
- `.has_data()`: Non-blocking availability check.
- `.drain_batch(max)`: Non-blocking bounded drain after the `concurrent` join.
- `.close()`: Wake receivers; `iter (x in ch)` finishes once the queue drains.
- `.rejected_count()` / `.dropped_count()`: Overflow accounting.

## 4. String Module (`std/string.lm`)

The string module provides comprehensive string manipulation functions using only built-in operations.

### String Functions
- `fn length(value: str): int`: Returns the length of the string (wraps `len()`).
- `fn contains(value: str, needle: str): bool`: Checks if needle is in value.
- `fn starts_with(value: str, prefix: str): bool`: Checks if value starts with prefix.
- `fn ends_with(value: str, suffix: str): bool`: Checks if value ends with suffix.
- `fn split(value: str, delymarer: str): [str]`: Splits string by delymarer into list.
- `fn join(values: [str], delymarer: str): str`: Joins list of strings with delymarer.
- `fn trim(value: str): str`: Removes whitespace from both ends.
- `fn replace(value: str, old: str, replacement: str): str`: Replaces all occurrences of old with replacement.
- `fn substring(value: str, start: int, end: int): str`: Built-in function to extract substring.
- `fn lowercase(value: str): str`: Converts to lowercase.
- `fn uppercase(value: str): str`: Converts to uppercase.
- `fn to_lower(value: str): str`: Alias for lowercase.
- `fn to_upper(value: str): str`: Alias for uppercase.
- `fn compare(left: str, right: str): int`: Compares two strings (-1, 0, 1).
- `fn format_pair(key: str, value: str): str`: Formats as "key=value".
- `fn is_empty(value: str): bool`: Checks if string is empty.
- `fn reverse(value: str): str`: Reverses the string.
- `fn index_of(value: str, needle: str): int`: Returns first index of needle, or -1.
- `fn last_index_of(value: str, needle: str): int`: Returns last index of needle, or -1.
- `fn repeat(value: str, count: int): str`: Repeats string count times.
- `fn pad_left(value: str, total_length: int, pad_char: str): str`: Pads string on left.
- `fn pad_right(value: str, total_length: int, pad_char: str): str`: Pads string on right.
- `fn count_occurrences(value: str, needle: str): int`: Counts non-overlapping occurrences.
- `fn is_palindrome(value: str): bool`: Checks if string is a palindrome.

## 5. Parsing (`std/parse.lm`)

### `Parse` frame
Pure-Lymar string parsers.
- `Parse.int(s: str): int?Error`: Parses a base-10 integer with optional leading `+`/`-`; returns `err` on invalid input.
- `Parse.float(s: str): str?Error`: Returns the input string wrapped in `ok` (placeholder).
- `Parse.bool(s: str): bool`: Recognises `"true"`/`"1"` as true; everything else is false.

## 6. Encoding (`std/encoding.lm`)

### `Encoding` frame
Static-method namespace for encoding conversions.
- `Encoding.base64_encode(data: str): str`
- `Encoding.base64_decode(data: str): str`
- `Encoding.hex_encode(data: str): str`
- `Encoding.hex_decode(data: str): str`
- `Encoding.byte_to_hex(b: int): str`
- `Encoding.hex_to_byte(h: str): int`

## 7. I/O (`std/io.lm`)

### `File` frame
- `pub fn read(): str?IOError`
- `pub fn write(content: str): nil?IOError`
- `pub fn close(): nil?IOError`

### `Console` frame
- `pub fn write_line(msg: str): nil`
- `pub fn read_line(): str`

### Free functions
- `open(path: str, mode: str): File?IOError`
- `exists(path: str): bool`: Wraps the native `file_exists` builtin.
- `delete(path: str): bool`: Wraps the native `file_delete` builtin.
- `create_directory(path: str): nil?IOError`: Not yet natively backed; returns a real error rather than silently succeeding.
- `list_directory(path: str): [str]?IOError`: Not yet natively backed; returns a real error.

## 8. FFI (`std/ffi.lm`)

The FFI module provides typed wrappers around the libffi-based native call infrastructure. See the module source for the full API surface (memory allocation, pointer load/store, library loading, typed ccall helpers).

Struct-by-value arguments are supported: a `param_types` entry that is itself a list `[ffi.TYPE_STRUCT, e1, e2, ...]` declares a struct argument whose value is a pointer to packed native-layout bytes. Build the buffer with `ffi.struct_alloc(elem_types)`, write fields at `ffi.struct_offset(elem_types, i)`, and describe the argument with `ffi.struct_param(elem_types)`. Used by `std.native.macos` for `NSRect`/`NSSize` arguments to `objc_msgSend`.

## 8a. Native Windowing (`std/native/`)

`std.native` is a pure-Lymar platform windowing layer — no sokol, no C glue. It implements the shared `Window`/`Event`/`EventKind` contract from `std.native.types` over `std.ffi` on each OS:

- `std.native.win32` — Win32 `user32`/`kernel32` via `WNDCLASSEXA`, a Lymar `WndProc` trampoline (`ffi.create_callback`), and raw-memory event rings. Native callbacks touch only `ffi.alloc`'d memory — never Lymar heap objects.
- `std.native.linux` — X11 via `libX11.so` (`XOpenDisplay`/`XNextEvent`/`XLookupString`). Works under XWayland; native Wayland is a separate future backend.
- `std.native.macos` — Cocoa via `libobjc`/`AppKit` `objc_msgSend` FFI, including struct-by-value `NSRect` args and a Lymar-defined `NSWindowDelegate` class (`windowShouldClose:`/`windowDidResize:`).
- `std.native.android` — JNI (`JNI_GetCreatedJavaVMs`) + `ANativeWindow` + `ALooper`/`AInputQueue` from `libart`/`libandroid`. Requires a Lymar host Activity that supplies the `Surface` via `std.native.android.set_native_surface(env, surface)`.

`std.native` (index) dispatches on `std.os.identity.os_name()`; use `native.backend_name()` / `native.create_window(...)` / `native.poll_event(win)` etc. Individual backends can also be imported directly (`import std.native.win32 as w32`).

Tests: `tests/native_win32.lm` (Windows desktop), `tests/native_linux.lm` (needs `DISPLAY` + `libX11`; self-skips otherwise).

## 8b. Graphics & UI Architecture

The graphics/UI packages form a strict five-layer stack. Dependencies flow downward only — each layer consumes the layers below and never imports upward:

```
std.ui (retained widgets)   std.gui (immediate-mode)
        \                     /
         \                   /
          v                 v
        std.widget  — stateless skins + draw lists
              |
        std.gg / std.text / std.color   (2D canvas, text, color)
              |
        std.d3 — 3D scene graph, meshes, materials, cameras, GPU pipelines
```

- **Layer 1 — Rendering & scene engines:** `std.gg` (2D vector graphics: paths, fills, strokes, text rendering, software/GPU canvas primitives) and `std.d3` (3D scene graph: meshes, materials, cameras, lighting, GPU render pipelines).
- **Layer 2 — Stateless visual skins (`std/widget`):** pure draw emitters (`draw_list.lm`, `skins.lm`, `replay.lm`) and intrinsic size calculators (`skin.lm`, `math.lm`) built solely on `std.gg`, `std.text`, and `std.color` — zero UI state or mode coupling. `std.widget` never imports `std.ui` or `std.gui`.
- **Layer 3 — Stateful UI paradigms (both backed by `std/widget`):**
  - `std/ui` — retained-mode widget tree (`Node`, layout solver, event bubbling, stateful controls in `widgets/`, `containers/`) for application layouts.
  - `std/gui` — immediate-mode UI (`GuiState`, hot/active ID tracking, frame-by-frame layout cursor in `layout.lm`/`state.lm`, `widgets/`) for tool overlays, inspectors, and game HUDs.

Choose `std/ui` for retained application UI and `std/gui` for immediate-mode overlays; both render through the same `std.widget` skins so visuals stay consistent.

## 9. Other Modules

The standard library also includes: `math`, `random`, `time`, `collections` (with submodules `vector`, `list`, `stack`, `queue`, `hashmap`, `set`, `tree`), `data_structures`, `parsers` (`json`, `toml`, `yaml`), `net` (`tcp`, `udp`, `dns`), `http` (`client`, `server`), `crypto` (`hash`, `hmac`, `random`), `fs`, `log`, `path`, `format`, `regex`, `bytes`, `color`, `cli`, `env`, `process`, `validation`, `statistics`, `geometry`, `sort`, `search`, `algorithm`, `functional`, `iter`, `debug`, `url`, `serialization`, `app`, `archive`, `image`, `config`.

Each subsystem exposes an `index.lm` facade (e.g. `std/collections/index.lm`, `std/net/index.lm`) that re-exports its public types; import the subsystem directly. There is no umbrella `std/std.lm` — it was an early-period convenience that has been removed, since the module system resolves `std.<subsystem>` paths on its own. Note that some modules are stubs (process, env, archive, net/dns, http/*) — they return real errors rather than silently succeeding.

### Canonical Primitive Types

Shared geometric and graphics primitives have a single canonical home; other modules re-export or consume them rather than redefine them:

- `Vector2` / `Vector3` / `Vector4` / `Matrix` / `Quaternion` → `std.math` (`std.math.vector2`, `vector3`, `vector4`, `matrix`, `quaternion`)
- `Rect`, `Circle` → `std.geometry`
- `Color` and all color constructors/constants → `std.color` (implementation in `std.color.core`; `std.color.index` is a facade)
- `Camera2D` / `Camera3D` → `std.camera`
- `sqrt`, `sin`, `cos`, `clamp`, `min`, `max` → `std.math`

`std.widget.geometry` re-exports `Rect` and `Vector2` and adds only the widget-local `Insets` frame — the old duplicate `Point` frame was removed (use `Vector2`). `std.graphics` consumes `Rect`, `Vector2`/`Vector3`, and `Matrix` directly from `std.geometry`/`std.math` — its duplicate primitive modules were removed. `std.linear_algebra` is now a thin facade over `std.math` vector/matrix types. Thin re-export shims were removed where a canonical module already exists: `std.d3.camera` (use `std.camera`), `std.graphics.color` (use `std.color`), and `std.iterator.iterable` (use `std.traits`). Client libraries (`std.ui`, `std.game`) intentionally do not re-export these primitives — import them from their canonical modules.

## 10. Group 2 Standard Library Modules

The standard library Group 2 modules use parser-supported statement syntax only: control flow is expressed with `if (...) { ... } else { ... }`, `while (...) { ... }`, and `for (...) { ... }`; method receivers use `self`; and collection type annotations use concrete shorthand such as `[int]`, `[any]`, `{str: int}`, and tuple types.

### `std.sort`

`std.sort` provides in-place sorting over `[any]` plus integer counting/radix helpers:

- `insertion_sort(items, descending = false, cmp = nil)`
- `quicksort(items, descending = false, cmp = nil)`
- `mergesort(items, descending = false, cmp = nil)`
- `heapsort(items, descending = false, cmp = nil)`
- `counting_sort(items: [int], descending = false)`
- `radix_sort(items: [int], descending = false)`
- `timsort(items, descending = false, cmp = nil)`
- `stable_sort(items, descending = false, cmp = nil)`
- `partial_sort(items, count, descending = false, cmp = nil)`

Comparators have type `fn(any, any): int` and return a negative value, zero, or a positive value.

### `std.search`

`std.search` provides `linear_search`, `binary_search`, `interpolation_search`, `lower_bound`, `upper_bound`, and `equal_range`.

### `std.algorithm`

`std.algorithm` provides `map`, `filter`, `reduce`, `fold`, `transform`, `zip`, `unzip`, `partition`, `reverse`, `rotate`, `unique`, `count`, `find`, `find_if`, `any`, `all`, `none`, and `remove_if`.

### `std.iterator`

`std.iterator` provides iterator frames and adapters for `iter`, `map`, `filter`, `enumerate`, `zip`, `chain`, `flatten`, `skip`, `take`, `step_by`, `chunk`, `cycle`, `peekable`, and `collect`.

### `std.range`

`std.range` provides `exclusive`, `inclusive`, `stepped`, `reverse`, and `infinite` range constructors. Each range creates a `RangeIterator` through `iter()`.

### `std.collections`

The collections index re-exports `Vector`, `ArrayList`, `LinkedList`, `Deque`, `RingBuffer`, `Queue`, `Stack`, `PriorityQueue`, `BitSet`, `TreeMap`, `TreeSet`, and `BTree` from pure standard-library modules.

## 11. Additional Core Modules

### `std.core.option`

`std.core.option` provides the staged frame template `Option(T: type)` (see §2.2).
`Some(value)` / `None()` constructors do not exist — construct through a type-
position request: `var x: Option(int) = Option(true, 5);` or `Option(false, nil)`.

There is no `std.core.result`: the library `Result` / `Ok` / `Err` frames duplicated
the language's native fallible machinery with a weaker, non-propagating mechanism and
were deleted. Fallible code uses `T?` / `T?Error` with `ok(value)` /
`err(Error(code=..., message=...))`; `std/core/index.lm` documents the migration map
(`r.is_ok()` → `match`, `r.unwrap()` → `r?`, `r.unwrap_or(d)` → `r? else { return d; }`).
The old `std.option` and `std.result` module paths, the monomorphic `OptionInt` /
`OptionStr` / `ResultInt` / `ResultStr` frames and the `ok_int` / `err_int` /
`ok_str` / `err_str` / `ok_bool` helpers remain removed.


## 12. Standard Library Test Layout

New standard-library regression tests live under `tests/stdlib/` with `.lm` source files grouped by module area: `collections`, `sort`, `search`, `algorithm`, `iterator`, `range`, and `core`.
