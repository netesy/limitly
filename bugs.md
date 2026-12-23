# Known Bugs

## Current compiler repro status

- **Design limitation:** 4 (trait-typed / managed values in dicts).

## Open implementation TODOs (extracted from source)

- `src/backend/types.hh`: `TypeTag::TraitObject` checks are not implemented; `checkType` returns false.
- `src/backend/vm/ops/construction.cpp`: buffer and CString wrapper helpers are pass-through stubs (capacity/size/pointer extraction and wrapping).
- `src/frontend/memory_checker.cpp`: only block and function statements are treated as region boundaries.
- `src/frontend/trait_resolver.hh`: `TraitResolver::resolve_all` is a placeholder; trait resolution happens elsewhere.

## AOT parity gaps

- 65 tests are still listed as `aot-gap` in `scripts/check_vm_aot_parity.py`.
- `tests/loops/match.lm` was fixed (multi-element enum payload extraction in STR_FORMAT).

## 4. Trait-typed / managed values in dicts are unreliable (OPEN, design note)

**Status:** Open — worked around with wrapper frames.

`{str: Policy}` (trait values) fails the checker with a nominal-identity error (`expected Dict<String, Trait<Policy>> but found same`), so `src/framework/auth/policy.lm` uses a `PolicyMap` frame holding the dict instead. Managed dict *arguments* also cannot cross opaque trait dispatch — `AdminResource.save`/`ZumaEngine` pass rows as JSON strings for the same reason. Treat `{str: <trait>}` and managed-dict trait-call params as unsupported until fixed.
