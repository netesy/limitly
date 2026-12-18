# LSP Memory Behavior

This document describes the actual memory controls used by `lymar -lsp`. It is
a lightweight set of safeguards, not per-revision arena isolation and not an
indexed-AST storage layer.

## Process cap

At server startup, `apply_lsp_memory_cap()` applies a best-effort 4 GiB limit:

- **Windows:** creates a job object with `JOB_OBJECT_LIMIT_PROCESS_MEMORY` and
  assigns the server process to it. If the host already runs the server inside a
  job that does not allow this, setup fails silently and the server keeps running
  without the cap.
- **Linux/macOS:** lowers the `RLIMIT_AS` soft limit to 4 GiB when the current
  limit is higher or unlimited.

The cap limits process memory/address space. It is not a memory budget or a
recovery mechanism; the editor restarts the server if it exits.

## Snapshot state and release

`DocumentSnapshot` stores the document text, current parsed AST, last valid AST,
optional type-check result, diagnostics, and flags. It no longer stores token
vectors.

Before parsing a new revision, `release_previous_revision()` clears the previous
diagnostics, drops `last_check_result`, resets the `ast` pointer, and resets the
validity flags. `last_valid_ast` is kept so features can still use the last good
tree when the current text does not parse. On `didClose`, the snapshot is erased,
which releases its text, both AST pointers, and check result.

AST nodes are still allocated with `std::shared_ptr`; there are no per-revision
arenas and no indexed AST handle table. Old trees are freed by reference
counting once no snapshot, type result, or module cache entry owns them.

## Shared module cache

The language server keeps the shared `ModuleManager` parsed-module cache across
document revisions and `didClose` so all open documents retain cross-module
definition and reference lookup. During type checking, `check_program` resets
per-check state, parks cached modules that are not reachable from the current
root, and restores them before returning. The temporary `"root"` module for the
current snapshot is removed after the check so it does not retain the snapshot
AST.

Imported module entries stay cached by module path for the life of the server.
They are not unloaded when a document closes.

## Heap trimming cadence

`trim_lsp_heap()` returns freed allocator pages to the OS:

- **Windows:** `HeapCompact(GetProcessHeap(), 0)` and
  `SetProcessWorkingSetSize(..., -1, -1)`.
- **Linux:** `malloc_trim(0)`.
- **macOS:** `malloc_zone_pressure_relief(nullptr, 0)`.

Per-revision edits do not trim on every `didChange`. Trimming runs only after at
least 32 revisions and at least 5 seconds since the last trim. It is forced on
`didClose` and on deleted watched files. This keeps typing latency low while
still returning memory periodically.

## Weak refinement condition

`RefinedType::condition` is a `std::weak_ptr` to its AST expression. A
refinement type must not keep AST nodes alive, because type graphs and syntax
trees can otherwise form `shared_ptr` cycles across rechecks. Callers such as
the LSP completion path use `.lock()` and skip the refinement when the
expression is already gone.
