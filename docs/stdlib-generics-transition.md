# Standard Library Generics & Trait Transition Guide

This guide describes how to migrate `std/` modules to Lymar's completed `(T: type)` generics and trait model (see [docs/staged.md](staged.md) and [docs/zen.md](zen.md)).

---

## 1. Core Decision Rule

Choose the abstraction based on whether the code needs **homogeneous static specialization** or **heterogeneous runtime polymorphism**:

| Need | Use | Avoid |
|---|---|---|
| Container / wrapper (`Vector`, `Option`, `Rc`) | `staged frame Name(T: type)` | `any` fields or wrapper boilerplate |
| Generic algorithm (`sort`, `filter`, `reduce`, `binary_search`) | `fn algo(T: type, items: [T])` | `any` lists or per-type copy-paste (`sort_int`, `sort_str`) |
| Cross-type method (`Option(T).map_to`, `Vector(T).map_to`) | `pub fn map_to(U: type, f: fn(T): U)` | Restricting to `T -> T` or returning `any` |
| Polymorphic behavior (widgets, comparators, renderables, serializers) | `trait Contract` | `{str: any}` bags or untyped `any` callbacks |
| Plain absence or error return | `T \| nil` / `T?` / `T?ErrorType` | Sentinel `-1` / `nil` or custom `Result` frames |

---

## 2. Migration Patterns

### A. Direct Staged Frame Construction
Prefer direct constructor calls when `val` inference is cleaner than repeating a type annotation:

```lymar
// Before
var opt: core.Option(int) = core.Option(true, 42);
var vec: collections.Vector(str) = collections.Vector();

// After
val opt = core.Option(int)(true, 42);
val vec = collections.Vector(str)();
```

### B. Converting `std/algorithm` from `any` to `(T: type)`
Replace untyped `[any]` / `any` helpers with explicit `(T: type)` parameters:

```lymar
// Before
pub fn contains(items: [any], target: any): bool { ... }

// After
pub fn contains(T: type, items: [T], target: T): bool {
    iter (item in items) {
        if (item == target) { return true; }
    }
    return false;
}
```
Callers pass the type explicitly: `algo.contains(int, ids, 42)`.

### C. Cross-Type Combinators on `staged frame`s
Add `(U: type)` methods to `Option(T)` and `std/collections/` containers so transformations can change element types without `any`:

```lymar
// Inside staged frame Option(T: type):
pub fn map_to(U: type, f: fn(T): U): Option(U) {
    if (self.present) {
        return Option(U)(true, f(self.value as T));
    }
    return Option(U)(false, nil);
}
```

### D. Using `const` Bindings in Stage-0 Type Constructors
Module-level `pub const` flags can now be passed directly into stage-0 type constructors (`pick(FLAG, A, B)`) instead of duplicating magic literals.

### E. Replacing `{str: any}` Models with `frame` + `trait`
In `std/ui`, `std/gui`, and `std/d3`:
- Model component state as nominal `frame`s (using `embed` / `mixin` for shared fields).
- Model shared capabilities (`Drawable`, `Serializable`, `Comparable`) as `trait`s.

---

## 3. Rollout Checklist per Module

1. **Audit `any` usage**: Search the module for `: any`, `[any]`, `{str: any}`.
2. **Classify**: Convert homogeneous data/algorithms to `staged frame(T: type)` / `(T: type)` functions; convert heterogeneous interfaces to `trait`.
3. **Deduplicate**: Remove type-suffixed duplicates where a single `(T: type)` function or `staged frame` covers all types cleanly.
4. **Verify VM & AOT parity**: Compile and run both `bin\lymar <test>.lm` and `bin\lymar build <test>.lm` to confirm monomorphized code runs identically on both backends.
