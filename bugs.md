# Known Bugs

## 1. Frame constructor calls misresolve across modules (FIXED)

**Status:** Fixed in `src/frontend/type_checker/expressions.cpp`.

Bare-name frame mirrors in `frame_declarations`/`function_signatures` are
first-come-first-served across ALL modules during type checking. When two
modules declare a same-named frame (e.g. lyvel's `Request` vs
`std.http.client.Request`), whichever dependency checker ran first claimed
the bare name. `check_call_expr` then resolved `Request(...)` to the wrong
frame's `.init` signature, and `resolve_call_arguments` truncated the argument
list to that signature's parameter count — silently dropping arguments.

**Symptoms:** constructor-built frames had default/empty fields; sporadic
"Invalid frame field index" and "canonical memory contract" errors when the
wrong frame's layout was read through the right frame's fields. In lyvel this
broke `request.from_server`, emptying `body`/`headers`/`query_string` and
causing `POST /lycan/update` 400s.

**Fix:** both constructor call sites now use `lookup_frame_info` (prefers the
current module's canonical `module.Frame` name) and build `.init` names from
`FrameInfo.name`. `.init` targets are exempt from the `std.ffi.` unsafe-guard.

## 2. `concurrent`/`worker` lowering broken inside nested functions

**Status:** Open. Blocks in-process parallel job workers.

`worker(x in ch)` inside a `concurrent` block works correctly ONLY when the
block sits directly in `main()`/top-level. Inside any other function:

- Calling a module function from the worker body fails LIR generation:
  `Invalid canonical memory contract in function worker_N — ownership read is
  unavailable or has stale alias provenance`.
- Additional captured bindings (channels, globals, frames) are misbound at
  runtime: e.g. a second captured channel receives the sends meant for the
  first (worker `results.send()` delivered into the jobs channel).
- Mutating fields of objects obtained from globals/dicts is rejected by the
  ownership checker ("concurrent callable mutates captured owner").
- `parallel { iter (i in 0..N) { ... } }` compiles and runs but does NOT
  actually parallelize — measured ~sequential (16 x 100ms sleeps = 1743ms).
- `channel.send()` of any managed frame value is rejected outright
  ("opaque callable has no proven ownership contract for managed argument"),
  in any context — only unmanaged payloads (int/str) cross channels in
  user code.

**Workarounds used:** queue drains ship job *indices* over the channel and
resolve items via a module-global table; `work_batch_parallel` currently
degrades to a sequential drain until this is fixed. Real parallelism today
comes from N `artisan queue:work` OS processes.

**Repros:** `C:\msys64\tmp\lymtest\proof7.lm` (fn call in worker -> LIR
error), `proof8.lm` (captured channel misbind -> lost results),
`proof9.lm` (global write rejected), `proof5/6.lm` (parallel not threaded).

**Likely area:** `src/lir/generator/concurrency.cpp`
(`create_and_register_worker_function`, `remap_task_captures`) — captured
register provenance (fields 5+/11+) is not correctly re-established in the
generated worker function.
