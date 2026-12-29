# Runtime memory ownership

Current ABI/version rules are in [abi.md](abi.md); measured costs, builtin paths,
proof conditions and unfinished optimizations are in
[native-optimization.md](native-optimization.md). The dated results below are
historical observations, not proof of current full memory safety or performance.

The VM identifies each region entry by a fresh invocation ID. Lexical IDs remain
in the existing LIR `imm` operand: recursion cannot reuse an active region's
allocation bucket. `RegionMove` promotes a reachable object graph to an active
ancestor; target zero denotes the caller's region. Promotion never shortens a
lifetime. Stores promote children to the container's lifetime, permitting the
VM to skip traversal of graphs already owned by an older region.

Allocation membership and type information live in VM sidecars. The public
`ObjHeader` remains eight bytes and lists and tuples remain 32 bytes, with
data, size and capacity at offsets 8, 16 and 24. Adding intrusive pointers to
the public header would change this ABI. Region cleanup visits its own bucket
and frees each allocation shallowly, so aliases and cycles do not cause recursive
double frees. Frame destructors run before physical reclamation and are
idempotent. Raw payloads, callbacks and resources have separate ownership records.
VM reset and destruction revoke callbacks and release the remaining allocations.

Compiler heap constants have process ownership. Executing VMs cache independent
copies of supported constants in region zero; reset discards those copies.
Unsupported heap constant kinds fail explicitly. Worker VMs borrow parent
objects and publish escaping graphs to parent ownership. Published objects
remain alive until parent teardown; this is deliberately conservative.

Native modules use the existing host helper table for allocation registration
and region operations. The `runtime_semantics=lymar-0.0.1-abi1-lir1-ownership-nullable` metadata marker prevents
reuse of modules emitted with the old region convention. Object layout and
native API versions are unchanged.

## Standalone Fyra regions

Executables lower `RegionEnter`, `RegionExit`, `RegionMove`
and `FrameCallDeinit` to a private standalone ownership runtime. Fyra emits the
machine code; a target linker adds `liblymar_aot.a` and normal process teardown.
The executable does not contain a VM executor. The installer copies this archive
beside the compiler. Object/static-library consumers must link the archive too.
`LYMAR_AOT_CXX` selects the linker driver and `LYMAR_AOT_RUNTIME` selects an
alternate, target-built or instrumented runtime archive.

Dynamic region instances distinguish recursive entries with the same lexical ID.
A typed shadow map records pointer-bearing stack/heap slots without changing
public headers or tagging the standalone backend's existing raw scalar values.
Stores into older containers and globals promote reachable allocation graphs.
A dirty-container write barrier (`dirty_containers` in `SharedHeap`) limits
`lymar_aot_region_exit` scanning to mutated containers rather than the entire
live heap, and small single-threaded allocations ($\le 512$ bytes) use a
64 KB thread-local bump-pointer slab (`Heap::bump_alloc`) before falling back to
`DefaultAllocator`. Loop-body regions eligible for scratch rewinding lower to
`lymar_aot_region_mark` / `lymar_aot_region_rewind` / `lymar_aot_region_exit_scratch`,
and `region_lowering.cpp` elides region/frame-root calls in proven-safe leaves.
Copy/resize preserve outgoing edges; overwriting a pointer with a scalar clears
its metadata. Region cleanup calls frame destructors before shallow reclamation,
handles cycles, and finalizes each frame once. Return and explicit process exit
release remaining ownership through C++ thread-local teardown.

Fyra's x64 object path now preserves incoming arguments across helper calls,
passes mixed floating/integer and stack arguments correctly, materializes spill
addresses, and uses the native stack for IR local allocations. ELF relocations
retain their source sections. Optimizations retain external side effects and
capability metadata, and only promote stack addresses that do not escape. SSA
renaming observes loads and stores in program order.

Runtime selection and driver linking use the target architecture/OS rather than
a Linux/x86_64 host gate. `scripts/build_aot_runtime.py --target ARCH-OS --cxx
TARGET_CXX --ar TARGET_AR` builds `bin/runtimes/ARCH-OS/liblymar_aot.a`; repeated
`--cxx-arg` options supply SDK/sysroot flags. The native archive beside the compiler
is used only for a matching host target. Cross targets require their own archive.
`LYMAR_AOT_RUNTIME` and `LYMAR_AOT_CXX` override the archive and driver/wrapper.
Windows builds now also build the private archive, and the installer copies
target runtime directories when present.

`LYMAR_AOT_LINKER=auto` tries Fyra's internal linker and records its failure before
using a target compiler driver. `fyra` requires the internal linker; `driver`
selects the compiler driver directly. The internal linker currently rejects the
C++ runtime's TLS relocations, including x64 `R_X86_64_TPOFF32` and ARM64 TLSDESC;
its archive support alone does not supply the missing TLS/CRT semantics.

The runtime archive is self-contained on Windows: `liblymar_aot.a` absorbs the
toolchain's static `libffi.a` members at build time (`scripts/merge_archive_members.py`,
also applied by `scripts/build_aot_runtime.py`), and the internal link contributes
the MinGW C/C++ runtime archives plus the same system DLL import libraries the
driver path passes (`ws2_32`, `gdi32`, `user32`, `shell32`, `opengl32`, `d3d11`,
`dxgi`, `d3dcompiler`). Programs using `std.ffi` therefore link through the
internal linker with no `libffi` shared-library dependency; archives built before
this change still fall back to the driver or to a located `libffi.a`.

`Param` staging and `ConstructError` payload consumption now preserve ownership
and invocation isolation. Error-union tag/payload access uses the correct offsets.
Standalone file resources implement open/close, text and binary reads, writes,
poll/flush and basic filesystem operations; other resource types/operations fail
explicitly. Font static compilation now completes at optimization levels 0 and 2.
This is not an executed full-font standalone benchmark result.

Generated executable parity is verified on Linux x86_64. The private runtime
ownership tests also execute under ARM64 and RISC-V64 Linux QEMU; the Windows x64
runtime archive cross-compiles. A complete ARM64 Lymar program still exposes a
separate Fyra global-string stack-slot failure. Other generated executable targets
and standalone WASM ownership are not established by these runtime-only checks.
Native shared modules continue to use the C++ emitter and VM host ownership machinery.

For the missing linear/generational safety contracts and the unused `src/memory`
implementations, see [the memory safety audit](memory-safety-audit.md). Region
cleanup alone does not establish the full advertised memory model.

## Unified memory model

The compiler and both runtimes share one ownership vocabulary defined in
`src/memory/model.hh` (`Ownership`, `FunctionEffects`) and one effect vocabulary
in `src/memory/ownership.hh` (`ParameterEffect`: Read, Mutate, Consume, Retain,
Opaque). The one shared contract fact is `same_generation` in `model.hh`; all other
ownership facts are derived by the frontend analyzer and propagated as
metadata.

Three mechanisms cooperate, not compete:

1. **Regions** (lexical): `RegionEnter`/`RegionExit`/`RegionMove` create and
tear down per-scope allocation buckets. The VM tracks them on a region stack;
AOT lowers them to `lymar_aot_region_enter`/`exit` calls in `liblymar_aot.a`.
2. **Borrow checking** (compile-time): `eliminate_proven_local_borrows` in
`src/memory/lir_analysis.hh` uses inferred effects (`ParameterEffect`) to drop
proven read-only borrows and invalidate mutating ones. No borrow survives a
mutating callee.
3. **Scratch regions** (loop bodies): `region_mark`/`region_rewind`/
`region_exit_scratch` reclaim dead allocations per iteration without a full
region exit. Used only when the rewind set is provably dead at the boundary.

All three share the same `Ownership`/`ParameterEffect` vocabulary; no backend
introduces a separate one. When adding a memory feature, extend these shared
headers first, then both adapters.

## Validation

`make aot-region-tests` checks private AOT ownership and compares generated
executables against the VM at optimization levels 0, 1 and 2. It covers recursive
returns, indirect calls, strings, nested graphs, cycles, list growth, destructors, mixed argument calls,
and explicit failure/exit behavior.

`make memory-tests` checks recursion, escaping graphs, cycles, globals, constants,
raw allocations, callback revocation, VM reuse and dictionary resizing/order.
`python3 tests/run_tests.py` runs the language regression suite.
`PYTHONPATH=tests/precompiled python3 -m unittest discover -s tests/precompiled -p test_collections_native.py`
checks native collection/font bridging and output parity.

Use separate build directories with `SANITIZERS=address,undefined` to instrument
the compiler, runtime and Fyra dependency. Set `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1`
and `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`; select that compiler with
`LYMAR_EXECUTABLE` and increase runner timeouts using `LYMAR_TEST_TIMEOUT_SCALE`.
The legacy negative-test runner currently has invalid Python indentation and
cannot be used as a validation entry point without repair. Use
`python3 tests/memory/run_negative_validation.py` instead; it rejects crashes
and sanitizer failures and recognizes the intentional nil-bounds success cases.

The 2026-10-07 validation on `dev` passed 102 language regressions, all 84
negative-suite cases, and the C++ runtime lifetime checks under ASan/UBSan/LSan.
All ten collection/font bridging and benchmark-validation tests passed both
regularly and with an instrumented compiler and generated native modules.
Leak detection was enabled. Two null dereferences in type-checker diagnostic
recovery and the regex/font native resource leaks were repaired during this run.
Parser grammar was unchanged; the regex regression's import spelling was fixed.

The 2026-10-08 follow-up passed all 102 language regressions and all ten native
collection/font and benchmark-validation tests, including the latter with an
instrumented compiler and native modules under ASan/UBSan with leak detection.
Standalone VM/AOT output parity
passed at `-O0`, `-O1` and `-O2`, including destructor execution on explicit exit.
The private runtime tests, instrumented compiler, and AOT executables linked to
an instrumented runtime passed ASan/UBSan with leak detection enabled. Fyra's object, multiarchitecture
object, SSA, composition, inliner and new object-execution regressions passed.
The new object-execution regression also passed under ASan/UBSan with leak
detection after repairing SCCP's unchecked downcast of floating constants to
integer constants.
The sanitizer runtime checks instrument the private C++ runtime; generated Fyra
machine-code loads/stores are not themselves ASan/UBSan-instrumented.

## Why the precompiled speed appeared to disappear

Native dispatch still works: the benchmark verifies all 50 precompiled width
calls. The glyph metric and kerning cache builders repeatedly concatenated a
single-element list onto a growing list. These quadratic loops already existed
in the font source; graph ownership tracking amplified the cost of their many
temporary arrays. A phase probe measured roughly 12 seconds loading the font,
while the width loop took less than the probe's one-second clock resolution.
Changing those three growing-list expressions to in-place append removed the
copies without changing results or API/ABI.

The three-run font benchmark (`--runs 3 --skip-aot`) now measures these end-to-end
means with DejaVuSans, 50 iterations and identical total width 23337.500000:

| Mode | Before, milliseconds | After, milliseconds |
| --- | ---: | ---: |
| A: interpreted | 11693.99 | 261.46 |
| B: VM plus native font | 11621.91 | 292.86 |
| D: STB C oracle | 65.53 | 68.61 |

These include startup and font loading. Native B is still slightly slower than A
for this small width workload; native compilation alone does not eliminate module
loading and bridge costs. Earlier benchmark code ignored process failures,
did not validate results or native dispatch, and estimated timing phases, so
its historical numbers cannot establish a valid performance regression.

The runtime-semantics metadata marker deliberately invalidates older precompiled
artifacts whose ownership behavior is incompatible. Rebuild those modules against
the current runtime; reusing old binaries would bypass the memory corrections.

The shared memory contracts, LIR serialization version 1 and native ABI version 1
are documented in [shared-memory-contracts.md](shared-memory-contracts.md).

## Generational Control (Adopted Design)

Generational control unifies generational references and the reverse borrow checker
into one system. The contract:

- Epoch/generation checks are enforced on `Ref*` operations (`RefCreate`,
  `RefResolve`, `RefMove`, `RefRelease`) and on boundary handles. Ordinary
  `ListIndex`, `FrameGetField`, and `Mov` operations do not carry a generation
  check; their safety comes from the checked handles that produced their inputs.
- The reverse-borrow analysis may elide the `Ref*` checks only when it proves
  the borrow's last use. Elision without proof is forbidden.
- Runtime guards remain the safety floor: unproven paths keep the check.
- The LIR verifier (`Verifier::verify_generational_control`) enforces that
  capability-token lifetimes stay balanced, so an elided resolve cannot leave a
  dangling capability unaccounted for.

This keeps the language flexible (`any`, closures, FFI) while pushing cost only
onto paths the analysis cannot prove safe.
