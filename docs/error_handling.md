# Lymar Error Handling & Diagnostic Architecture



Lymar approaches error handling at two distinct, tightly coordinated levels:

1. **Language-Level Error Unions (`Type?`)**: A zero-overhead, type-safe system for handling fallible operations and optional values without exceptions or null pointers.

2. **Compiler-Level Diagnostics (`ErrorCatalog`)**: A rich diagnostic catalog providing structured error codes (E100–E400), contextual suggestions, and formatting across compiler phases.



---



## Part 1: Language-Level Error Handling (`Type?`)



### 1.1 The Unified Fallible System



Lymar does not use exceptions, runtime panics, or generic `Result<T, E>` / `Option<T>` wrappers. Instead, the type system features native **ErrorUnions** denoted by the `Type?` syntax:



```lymar

// Optional / fallible return where absence is an error condition

fn find_user(id: int): str? {

    if (id == 1) {

        return ok("Alice");

    }

    return err(); // Absent / not found condition

}



// Function with specific error tag

fn divide(a: int, b: int): int?DivisionByZero {

    if (b == 0) {

        return err(DivisionByZero);

    }

    return ok(a / b);

}

```



### 1.2 Error Constructors



The parser accepts exactly three shapes:



- `ok(value)`: Wraps a successful result.

- `err()`: Generic error or absent value. Carries no payload.

- `err(ErrorType)`: Typed error for a specific domain. `ErrorType` must be a **bare identifier**; it is checked statically against a `T?ErrorType` return annotation and carries no runtime payload.

- `err(ErrorType(arg))`: Same, plus a runtime payload. The arguments are **positional** — the first one is carried as the error value.



```lymar

fn load_config(path: str): str? {

    if (len(path) == 0) {

        return err(InvalidPath("path must not be empty")); // positional payload

    }

    return ok(read_all(path)?);

}

```



> [!WARNING]

> These three spellings are **rejected** and must not be used:

> - `err("ErrorType", "Message")` — a string literal cannot name an error type. The parser reports `Expected error type name.`

> - `err(ErrorType { field = value })` — error constructors take parentheses, not braces.

> - `err(ErrorType(field = value))` — `name = expr` is a named argument only in an ordinary *call*. Inside `err(...)` it parses as an assignment expression, which is not an error payload.



The `ErrorType` name is a static-only annotation: it lets a `T?ErrorType` return type be validated against the `err(...)` sites a function actually returns. Nothing about the name reaches runtime, so `err(DivisionByZero)` and `err()` produce equivalent values.



### 1.3 Propagation with the `?` Operator

Suffixing any fallible expression with `?` automatically propagates errors up the call stack:



```lymar

fn process_user(id: int): str? {

    var user: str = find_user(id)?; // Returns err() immediately if find_user fails

    return ok("Processed: " + user);

}

```



### 1.4 Inline Handling with `? else`

Provide immediate fallback defaults or recovery blocks without deep nesting:



```lymar

var count: int = divide(10, 0)? else {

    print("Division failed; defaulting to 0");

    return 0;

};

```



### 1.5 Pattern Matching on Fallible Results

Match statements branch cleanly on success and error variants:



```lymar

match (divide(10, 2)) {

    val result => {

        print("Success: {result}");

    },

    err => {

        print("Encountered division failure");

    }

}

```



---



## Part 2: Compiler Diagnostics & Error Catalog



The compiler diagnostic engine (`src/error/error_catalog.hh` / `error_catalog.cpp`) manages stable error codes, error reporting, pattern matching, and contextual suggestions across compiler phases.



Every compiler error receives a stable code from `LM::Error::ErrorCatalog`. Codes depend on the error category and phase, not on source line, column, or reporting order. Unclassified errors in a phase receive that phase's `x99` fallback code, so every diagnostic has a non-empty code. Ownership/move/borrow diagnostics use the `E5xx` memory codes even when the semantic pass reports them.



### 2.1 Diagnostic Stages & Code Ranges



| Stage | Code Range | Description | Example |

|---|---|---|---|

| **Lexical** | `E100` – `E199` | Tokenization and scanner errors | `E101` Unterminated string, `E105` Unexpected character |

| **Parsing** | `E200` – `E299` | Grammar, CST, and AST construction | `E201` Expected expression, `E202` Missing semicolon |

| **Semantic** | `E300` – `E399` | Type checking, declarations, verification | `E301` Undefined variable, `E302` Type mismatch, `E306` Immutable reassignment |

| **Runtime** | `E400` – `E499` | VM/execution traps | `E401` Division by zero, `E402` Index/bounds error |

| **Memory** | `E500` – `E599` | Compile-time memory, ownership, concurrency safety | `E501` Use before initialization, `E509` Data race |

| **Compilation** | `E600` – `E699` | Bytecode/LIR lowering, serialization/cache, AOT/backend | `E601` Lowering error, `E602` Cache/serialization error |



### 2.2 Diagnostic Catalog Reference



| Code | Category | Meaning |

|---|---|---|

| `E101` | Lexical | Unterminated string literal |

| `E102` | Lexical | Unterminated block comment |

| `E103` | Lexical | Invalid numeric literal |

| `E104` | Lexical | Invalid escape sequence |

| `E105` | Lexical | Unexpected character or removed annotation syntax |

| `E199` | Lexical | Lexical fallback code |

| `E201` | Parsing | Expected expression |

| `E202` | Parsing | Missing semicolon |

| `E203` | Parsing | Unclosed block or brace mismatch |

| `E204` | Parsing | Mismatched parenthesis or bracket |

| `E205` | Parsing | Expected identifier or name |

| `E206` | Parsing | Unexpected token |

| `E207` | Parsing | Expected type annotation or separator |

| `E208` | Parsing | Invalid assignment target |

| `E209` | Parsing | Malformed control-flow header |

| `E210` | Parsing | Malformed frame or following delimiter |

| `E299` | Parsing | Parsing fallback code |

| `E301` | Semantic | Undefined variable |

| `E302` | Semantic | Type mismatch |

| `E303` | Semantic | Undefined function or callable |

| `E304` | Semantic | Unknown type, frame, trait, or mixin |

| `E305` | Semantic | Unknown member or field |

| `E306` | Semantic | Immutable reassignment |

| `E307` | Semantic | Invalid assignment |

| `E308` | Semantic | Argument count/arity mismatch |

| `E309` | Semantic | Generic type argument or inference error |

| `E310` | Semantic | Trait implementation error |

| `E311` | Semantic | Pattern, exhaustiveness, or fallible-type error |

| `E312` | Semantic | Frame or type declaration error |

| `E313` | Semantic | Duplicate or conflicting declaration |

| `E314` | Semantic | Invalid control flow or return |

| `E315` | Semantic | Unsafe, FFI, or capability requirement |

| `E316` | Semantic | Contract, refinement, or assertion error |

| `E317` | Semantic | Invalid operation on a type |

| `E318` | Semantic | Compile-time arithmetic error |

| `E319` | Semantic | Invalid visibility or access |

| `E320` | Semantic | GPU declaration error |

| `E321` | Semantic | Staged evaluation error |

| `E322` | Semantic | Closure or capture error |

| `E323` | Semantic | Module or import error |

| `E324` | Semantic | Circular module dependency |

| `E325` | Semantic | Module type-check failure |

| `E399` | Semantic | Semantic fallback code |

| `E401` | Runtime | Division by zero |

| `E402` | Runtime | Index or bounds error |

| `E403` | Runtime | Null or nil dereference |

| `E404` | Runtime | Arithmetic overflow |

| `E405` | Runtime | Runtime type or cast error |

| `E406` | Runtime | Stack or recursion limit exceeded |

| `E407` | Runtime | Channel or concurrency error |

| `E408` | Runtime | Fallible value handling error |

| `E409` | Runtime | Assertion or contract failure |

| `E410` | Runtime | FFI, native, or GPU runtime error |

| `E411` | Runtime | Allocation or capacity error |

| `E499` | Runtime | Runtime fallback code |

| `E501` | Memory | Use before initialization or after move |

| `E502` | Memory | Double move or invalid move |

| `E503` | Memory | Use after drop or free |

| `E504` | Memory | Memory or resource leak |

| `E505` | Memory | Bounds error |

| `E506` | Memory | Division by zero |

| `E507` | Memory | Arithmetic overflow |

| `E508` | Memory | Invalid shift operation |

| `E509` | Memory | Capability, isolation, or data-race violation |

| `E510` | Memory | Borrow, ownership, or reference error |

| `E511` | Memory | Raw memory or FFI safety error |

| `E599` | Memory | Memory fallback code |

| `E601` | Compilation | Bytecode or LIR lowering error |

| `E602` | Compilation | Serialization or cache error |

| `E603` | Compilation | AOT or native build error |

| `E604` | Compilation | Configuration or environment error |

| `E605` | Compilation | Internal compiler error or unsupported construct |

| `E699` | Compilation | Compilation fallback code |



Console, log, and LSP diagnostics all expose the same code. LSP `publishDiagnostics` items include a string `code` field.



### 2.3 Diagnostic Architecture in C++ Core



```cpp

#include "error/error_catalog.hh"



const auto& catalog = LM::Error::ErrorCatalog::getInstance();



// Classify a message for a compiler phase (never empty)

std::string code = catalog.codeFor(message, InterpretationStage::PARSING);



// Look up diagnostic definition by stable code

const auto* def = catalog.lookupByCode("E201");

if (def) {
    // Use the definition's general remediation hint.
    std::string hint = def->help;
}

```



### 2.4 Diagnostic Formatting

Diagnostics follow modern compiler standards (code, file path, line, column, snippet highlight, explanation, and fix suggestions):



```text

error[E302]: Type mismatch in variable assignment

  --> src/main.lm:12:5

   |

12 |     var x: int = "hello";

   |     ^^^^^^^^^^^^^^^^^^^^^ expected `int`, found `str`

   |

   = help: cast explicitly using `as int` or adjust variable type annotation

```

