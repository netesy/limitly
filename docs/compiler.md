# Lymar Compiler & Standard Library Architecture

For current hosted/standalone boundaries, see [ABI](abi.md),
[native optimization](native-optimization.md), and [compiler updates](installation.md).

## 1. Compiler Driver & CLI Interface

The compiler entry point is implemented in `src/main.cpp` and `src/lymar.cpp`.

### Execution Subcommands

- **`lymar run [options] <source_file>`**:
  Parses, type-checks, lowers to LIR, and executes the program using the internal bytecode Register VM.
  - `-debug`: Enables diagnostic tracing during execution.
  - `--verify=strict`: Enforces strict static verification for all contracts and refinement types.
  - `--verify=hybrid`: Retains dynamic runtime assertions for unproven contracts (default).

- **`lymar build [options] <source_file>`**:
  Compiles the program into native object code or standalone executables via the Fyra AOT backend.
  - `-target <windows|linux|macos|wasm>`: Target platform.
  - `-o <output_path>`: Specifies output binary name.
  - `-O <0|1|2|3>`: Optimization level.
  - `-s` or `--strip`: Strips debug symbols and metadata.

### Tooling & Debugging Commands

- `lymar -tokens <file>`: Prints the lexical token stream produced by `Scanner`.
- `lymar -cst <file>`: Prints the Concrete Syntax Tree produced by `Parser`.
- `lymar -ast <file>`: Prints the Abstract Syntax Tree using `ASTPrinter`.
- `lymar -lir <file>`: Prints disassembled LIR instructions.
- `lymar -fyra-ir <file>`: Prints the Fyra intermediate representation.
- `lymar -format <file>`: Runs the built-in source code formatter.
- `lymar -lsp`: Spawns the Language Server Protocol background daemon.

### Build Cache & Incremental Compilation

Lymar keeps persistent compiler caches under `.cache/lymar` (override with `LYMAR_CACHE_DIR`):

- **Build cache**: `lymar build` stores each AOT artifact with a manifest of the entry source, every loaded module, native sources, and bind headers. A rebuild restores the artifact without recompiling when all dependency content hashes, compiler binary, target/arch, optimization level, artifact type, strip/debug settings, and native/import options are unchanged. A hit prints `Build cache hit: restored <output>`.
- **Module cache (incremental compilation)**: imported modules are cached as parsed, optimized ASTs with source and dependency hashes. Unchanged modules are reused between compiles instead of being re-parsed. Target OS and graphics-backend specialization are part of the cache key.
- **Program cache**: `lymar run` reuses the compiled LIR program when all dependencies and the compiler binary are unchanged.

Use `--no-cache` to bypass the build, program, and module caches for one invocation. Use `--no-incremental` (or `--incremental` to re-enable) to bypass only the module AST cache. `lymar cache` clears the package caches and the Lymar compiler/build caches. Set `LYMAR_TRACE_CACHE=1` for cache hit/miss diagnostics on stderr; `lymar run --profile` reports module-cache hits and misses.

### Inferred Effects and Capabilities

The compiler infers the side effects and required capabilities of every function and frame method. Set `LYMAR_DEBUG_PURITY=1` and run with `--no-cache` to print them:

```
PURITY: name = impure effects=[io] capabilities=[filesystem]
```

- **Effects**: `pure`, `io`, `mutates`, `concurrency`, `nondeterministic`, `unsafe`, `control`, `impure`.
- **Capabilities** (coarser, derived from effects): `filesystem`, `network`, `concurrency`, `unsafe`.
- The doc generator prints `// effects: ...` and `// capabilities: ...` in function signatures.

---

## 2. Standard-Library Boundary & Type Ownership

### Compiler-Owned Types
Type definitions are strictly owned by the compiler and cannot be redefined in userland or standard library code:
- Primitives (`int`, `uint`, `float`, `bool`, `str`, `nil`, fixed-width scalars).
- Decimals (`d2`, `d4`, `d6`).
- Collection primitives: `[Type]` (lists), `{Key: Val}` (dictionaries), `(T1, T2)` (tuples).
- Fallible types: `Type?` and `Type?Error1,Error2`.

### Stdlib-Owned Behavior
The standard library in `std/` provides algorithms and userland data structures using compiler-owned types:
- `std/collections/`: Implements vectors, queues, stacks, and sets wrapping `[T]`.
- `std/math/`: Trigonometry, logarithms, and arithmetic algorithms.
- `std/string/`: Text manipulations, builders, and encodings.
- `std/crypto/`, `std/archive/`, `std/net/`: Wrappers delegating to low-level native libraries via the C ABI FFI adapter boundary.
