# Known Bugs

## 1. `continue` inside `iter` breaks LIR region tracking (OPEN)

**Status:** Open — worked around in lyvel by rewriting `continue` as nested
`if` blocks.

`iter (x in coll) { ... continue; ... }` fails LIR generation with:

`Invalid canonical memory contract in function <fn> — control-flow
predecessors disagree on active regions`

Repro: `examples/lyvel/dbg_fq.lm`-era `model._eager_load` (children loop
with `if (fk == nil) { continue; }`). Rewriting the guard as a nested `if`
compiles cleanly. `break` inside `iter` is untested and may share the issue.

## 2. `self.` calls inside `? else { }` fallible-else blocks (OPEN)

**Status:** Open — worked around by hoisting the fallible call into a
`match` or moving `self` usage out of the else arm.

Pattern that fails at LIR with `Unresolved method: append` (or the called
method name):

```lymar
val parsed = json.parse(line)? else {
    var flines = self._read_lines(path);   // self.* inside else arm
    flines.append(line);                    // -> Unresolved method: append
    self._write_lines(path, flines);
    return;
};
```

The ownership/provenance tracking loses `self` (and apparently the list
receiver derived from it) inside the `?`-else lowering. Same file,
`src/framework/queue/queue.lm` `_fail_line` — fixed by matching on
`json.parse(line)` with `val`/`err` arms instead.

## 3. Nested `iter` + union fn-call return trips ownership check (OPEN)

**Status:** Open — worked around by extracting the loop into a module fn.

Two nested `iter` loops where the inner body calls a union-typed function
pointer and casts the result (`val early = h(req); if (early != nil)
{ res = early as Response; }`) fails in larger functions with:

`Invalid canonical memory contract — ownership read is unavailable or has
stale alias provenance`

Seen in `src/app/http/kernel.lm` `_route_dispatch` (named route middleware
loop); extracting `_run_named_mw()` as a separate module function compiled
cleanly. Same bug family as concurrency provenance loss — provenance is lost
through the `Response | nil` union return across the nested-loop boundary.

## 4. Trait-typed / managed values in dicts are unreliable (OPEN, design note)

**Status:** Open — worked around with wrapper frames.

`{str: Policy}` (trait values) fails the checker with a nominal-identity
error (`expected Dict<String, Trait<Policy>> but found same`), so
`src/framework/auth/policy.lm` uses a `PolicyMap` frame holding the dict
instead. Managed dict *arguments* also cannot cross opaque trait dispatch —
`AdminResource.save`/`ZumaEngine` pass rows as JSON strings for the same
reason. Treat `{str: <trait>}` and managed-dict trait-call params as
unsupported until fixed.

## 5. String interpolation is identifier-only (LIMITATION)

`"{obj.field}"` and `"{expr + expr}"` do not interpolate — only bare
identifiers work. Hit repeatedly in lyvel views/kernel (`{page - 1}`,
`{req.method}`). If unintended, the template/lexer should reject these at
parse time with a clear error instead of emitting literal `{...}` text.

## 6. Trait default method bodies do not dispatch at runtime (VM)

**Symptom:** `zuma.register(BlogPostResource())` fails with
`VM: TraitCallMethod: unresolved function <frame>.<method>` for every
trait method that has a *default body* in the trait (`tenant_key`,
`parent_slug`, `bulk_actions`, `form_sections` on `AdminResource`).

**Reality:** implementing frames must redeclare EVERY trait method,
including ones with default implementations — the defaults are ignored
by TraitCallMethod dispatch (interpreted VM). `UserResource` already
does this, which is why the app works.

**Workaround:** implement all trait methods explicitly, even trivial
`{ return ""; }` / `{ return []; }` ones.

**Root cause:** likely the trait-default lowering never emits a vtable/
dispatch entry for defaulted methods.

## 7. Module-level `Frame | nil` vars + `as` narrowing -> stale alias provenance (LIR)

**Symptom:** `ERROR in LIR generate_program: Invalid canonical memory
contract in function <mod>.fn — ownership read is unavailable or has
stale alias provenance` when a module-level `var _x: SomeFrame | nil`
is read and narrowed with `as` inside a function (plugin controller
singleton pattern).

**Workaround:** declare concrete-typed module vars with cheap default
constructors (`var _db: Database = Database();`) and reassign real
instances in a `setup()` — avoids the union narrow entirely. Same
family as concurrency provenance loss.

## 8. NULL database values decode as the literal string "nil"

**Symptom:** `row["deleted_at"]` returns `"nil"` (4 chars), not `""`,
for NULL columns — `== ""` checks silently exclude rows.

**Workaround:** treat `""` and `"nil"` as empty (see
`blog_posts.is_deleted`). Arguably `model.lm`'s row decoder should
normalize NULL -> `""` for `{str: str}` rows.

## 9. Optimized AOT comparisons over concurrent task indices (OPEN)

**Status:** Open — VM and AOT `-O0` behave as expected, but AOT `-O1` and
`-O2` produce incorrect equality/inequality results for a task's loop index.

Minimal shape:

```lymar
concurrent(cores=1) {
    task(i in 1..4) {
        print(i, i == 1, i == 2, i != 2);
    }
}
```

The VM and AOT `-O0` print the expected results. At `-O1`/`-O2`, comparisons
against the task parameter are inconsistent even though the printed index is
correct. `assert(i != 2)` can therefore stop after the first task, causing
the optimized `test_partial_failure_runs_destructors` parity case to clean
only one item instead of two. The precise optimizer/backend cause is not yet
isolated; do not rely on optimized AOT comparisons or failure-prefix behavior
inside concurrent task bodies until fixed.
