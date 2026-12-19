#include "error_catalog.hh"

#include <algorithm>
#include <cctype>
#include <initializer_list>

namespace LM {
namespace Error {

namespace {

int groupForStage(InterpretationStage stage) {
    switch (stage) {
    case InterpretationStage::SCANNING:
        return 1;
    case InterpretationStage::PARSING:
    case InterpretationStage::SYNTAX:
        return 2;
    case InterpretationStage::SEMANTIC:
        return 3;
    case InterpretationStage::INTERPRETING:
        return 4;
    case InterpretationStage::MEMORY:
        return 5;
    case InterpretationStage::BYTECODE:
    case InterpretationStage::COMPILING:
        return 6;
    }
    return 6;
}

std::string toLower(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool containsAny(const std::string& lowerMessage,
                 const std::vector<std::string>& patterns) {
    for (const auto& pattern : patterns) {
        if (!pattern.empty() && lowerMessage.find(pattern) != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

const ErrorCatalog& ErrorCatalog::getInstance() {
    static ErrorCatalog instance;
    return instance;
}

void ErrorCatalog::add(int group, const char* code, const char* category,
                       const char* title, const char* help,
                       std::initializer_list<const char*> patterns) {
    Rule rule;
    rule.info.code = code;
    rule.info.category = category;
    rule.info.title = title;
    rule.info.help = help;
    rule.group = group;
    for (const char* pattern : patterns) {
        rule.patterns.push_back(toLower(pattern));
    }
    rules_.push_back(std::move(rule));
}

ErrorCatalog::ErrorCatalog() {
    // ---------------------------------------------------------------------
    // Lexical diagnostics: E100-E199
    // ---------------------------------------------------------------------
    add(1, "E101", "lexical", "Unterminated string literal",
        "Add the closing quote for the string literal.", {
        "unterminated string", "unterminated string interpolation"
    });
    add(1, "E102", "lexical", "Unterminated block comment",
        "Close the block comment with `*/`.", {
        "unterminated block comment"
    });
    add(1, "E103", "lexical", "Invalid numeric literal",
        "Use a valid numeric literal for this base and format.", {
        "invalid number", "malformed number", "invalid numeric", "invalid digit"
    });
    add(1, "E104", "lexical", "Invalid escape sequence",
        "Use a valid escape sequence in the string literal.", {
        "invalid escape", "unknown escape", "escape sequence"
    });
    add(1, "E105", "lexical", "Unexpected character or annotation",
        "Remove the unexpected character, or use pub/prot instead of annotations.", {
        "unexpected character", "annotations are no longer supported",
        "annotations removed"
    });
    add(1, "E199", "lexical", "Lexical error",
        "Fix the malformed token in the source file.");

    // ---------------------------------------------------------------------
    // Parsing diagnostics: E200-E299
    // ---------------------------------------------------------------------
    add(2, "E201", "parsing", "Expected expression",
        "Provide a valid expression at this position.", {
        "expected expression", "expected pattern in match case",
        "expected string, number, or identifier as parameter value",
        "expected a type after", "expected type definition after"
    });
    add(2, "E202", "parsing", "Missing semicolon",
        "Add `;` to terminate the statement.", {
        "expected ';'", "expected `;`", "missing semicolon"
    });
    add(2, "E203", "parsing", "Unclosed block or brace mismatch",
        "Add the missing `}` or remove the unexpected closing brace.", {
        "expected '}'", "expected `}`", "unexpected closing brace",
        "unclosed", "unexpected eof", "unexpected end of file",
        "expected '}' after"
    });
    add(2, "E204", "parsing", "Mismatched parenthesis or bracket",
        "Close the parenthesis or bracket that was opened earlier.", {
        "expected ')'", "expected `)`", "expected ']'", "expected `]`",
        "expected ',' or ')'", "expected ',' or '}'", "expected ',' or ']'"
    });
    add(2, "E205", "parsing", "Expected identifier or name",
        "Provide a valid identifier where a name is required.", {
        "expected identifier", "expected variable name", "expected field name",
        "expected alias", "expected module path", "expected error type",
        "expected type name", "expected parameter", "expected method declaration",
        "expected frame member declaration", "expected field or method declaration",
        "expected kind bound", "expected type name component"
    });
    add(2, "E206", "parsing", "Unexpected token",
        "Check the syntax around this token and remove or replace it.", {
        "unexpected token", "reserved keyword", "unexpected symbol"
    });
    add(2, "E207", "parsing", "Expected type annotation or separator",
        "Add the missing `:`, `=`, or type/container delimiter.", {
        "expected ':'", "expected `:`", "expected '=' or ':'",
        "expected '='", "expected '[' or '{'", "expected ':' after"
    });
    add(2, "E208", "parsing", "Invalid assignment target",
        "Assign to a variable, field, or index instead of this expression.", {
        "invalid assignment target", "invalid left-hand side",
        "cannot assign to expression", "assignment target"
    });
    add(2, "E209", "parsing", "Malformed control-flow header",
        "Check the loop, import, or async header syntax.", {
        "expected 'in' after loop variable",
        "expected variable name or identifier after 'iter'",
        "expected 'task' or 'worker'", "expected 'from'",
        "expected alias identifier after 'as'"
    });
    add(2, "E210", "parsing", "Malformed frame or following delimiter",
        "Check the following syntax and separate items correctly.", {
        "expected ',' or ')' after parameter",
        "expected ',' or ')' after type annotation",
        "expected rest parameter", "expected ':' after field name"
    });
    add(2, "E299", "parsing", "Syntax error",
        "Fix the syntax error near the highlighted token.");

    // ---------------------------------------------------------------------
    // Semantic diagnostics: E300-E399
    // ---------------------------------------------------------------------
    add(3, "E321", "semantic", "Staged evaluation error",
        "Use only compile-time-safe values and constructs in staged code.", {
        "staged ", "stage 0 vm", "stage-0", "compile-time", "meta type"
    });
    add(3, "E320", "semantic", "GPU declaration error",
        "Check GPU declarations, dimensions, and task arguments.", {
        "gpu "
    });
    add(3, "E324", "semantic", "Circular module dependency",
        "Break the import cycle between the involved modules.", {
        "circular dependency"
    });
    add(3, "E323", "semantic", "Module or import error",
        "Check the module name, import path, and exported symbols.", {
        "cannot find module", "module was not found", "module could not be loaded",
        "failed to resolve c: import", "import filter references unknown symbol",
        "failed to load module", "module not found", "module '"
    });
    add(3, "E325", "semantic", "Module type-check failure",
        "Fix the reported errors in the imported module.", {
        "failed to type check module"
    });
    add(3, "E304", "semantic", "Unknown type, frame, or parent type",
        "Declare or import the type, frame, trait, or mixin before use.", {
        "unknown type", "cannot find type", "unknown frame type",
        "unknown parent trait", "unknown mixin", "type not found",
        "cannot extend frame", "cannot find frame", "ambiguous variant",
        "failed to resolve type for alias"
    });
    add(3, "E301", "semantic", "Undefined variable",
        "Declare the variable in this scope or check its spelling.", {
        "cannot find variable", "undefined variable", "undeclared variable",
        "unknown variable", "unknown identifier", "cannot find value",
        "not defined"
    });
    add(3, "E303", "semantic", "Undefined function or callable",
        "Declare/import the function or check its spelling.", {
        "cannot find function", "unknown function", "undefined function",
        "cannot execute closure", "function name is empty",
        "cannot call non-function"
    });
    add(3, "E306", "semantic", "Immutable reassignment",
        "Declare the binding with `var` if it must change, or remove the reassignment.", {
        "cannot reassign to immutable", "cannot assign to immutable",
        "immutable variable", "read-only across module boundaries"
    });
    add(3, "E307", "semantic", "Invalid assignment",
        "Assign to a mutable, assignable location.", {
        "cannot assign to", "invalid assignment"
    });
    add(3, "E316", "semantic", "Contract, refinement, or assertion error",
        "Satisfy the contract/refinement condition and result type.", {
        "contract", "refinement", "strict verification", "assert()",
        "assertion"
    });
    add(3, "E308", "semantic", "Argument count or signature mismatch",
        "Pass the exact number and kind of arguments required by the declaration.", {
        "argument count", "missing argument", "too many arguments",
        "too few arguments", "callback arity", "callback parameter count",
        "builtin argument count", "expects 1", "expects 2", "expects 3",
        "expects 4", "expects ", "arguments but got", "argument type mismatch",
        "parameter '", "function '", "method '"
    });
    add(3, "E309", "semantic", "Generic type argument error",
        "Provide explicit or inferable type arguments that satisfy constraints.", {
        "conflicting inferred type arguments", "cannot infer type parameter",
        "invalid type argument", "generic function", "failed to instantiate generic",
        "generic method", "failed to instantiate generic method",
        "type arguments"
    });
    add(3, "E310", "semantic", "Trait implementation error",
        "Implement every required trait method with a matching signature.", {
        "trait", "does not implement required trait", "missing trait method",
        "signature doesn't match", "invalid trait type", "staged trait"
    });
    add(3, "E311", "semantic", "Pattern or fallible type error",
        "Make patterns exhaustive and match the value/error union type.", {
        "non-exhaustive", "not exhaustive", "pattern_exhaustive", "val pattern",
        "err pattern", "error type pattern", "literal pattern", "list pattern",
        "tuple pattern", "type pattern", "pattern ", "match guard",
        "cannot destructure", "destructuring", "tuple size mismatch",
        "failed to determine type of ok()", "ok() value type",
        "failed to determine type of fallible", "? operator",
        "? cannot propagate", "failed to extract payload",
        "cannot return ok()/err()", "cannot find staged", "unit variant"
    });
    add(3, "E312", "semantic", "Frame or type declaration error",
        "Fix the frame/type declaration or constructor signature.", {
        "frame declaration", "frame instantiation", "frame field",
        "frame template", "frame '", "deinit() method", "unknown frame",
        "invalid frame", "can only be used inside frame", "this used outside"
    });
    add(3, "E305", "semantic", "Unknown member or field",
        "Check the member/field name and the receiver's type.", {
        "has no member", "unknown member", "unknown field", "no such field",
        "unknown channel method", "member not found", "field not found",
        "structural type has no member"
    });
    add(3, "E313", "semantic", "Duplicate or conflicting declaration",
        "Rename or remove the duplicate declaration.", {
        "already declared", "duplicate", "redefinition", "already exists",
        "conflicts with", "redeclared"
    });
    add(3, "E322", "semantic", "Closure or capture error",
        "Use a lambda or capture only values with valid lifetime.", {
        "closure_capture", "nested function cannot capture", "capture variable"
    });
    add(3, "E319", "semantic", "Invalid visibility or access",
        "Remove the invalid visibility modifier or access the member legally.", {
        "visibility modifier", "private/protected", "cannot access",
        "not accessible"
    });
    add(3, "E314", "semantic", "Invalid control flow or return",
        "Place return/break/continue inside the correct construct and return the declared type.", {
        "return statement outside", "return statement not allowed",
        "break statement outside", "continue statement outside",
        "function body", "missing return", "does not return",
        "must return"
    });
    add(3, "E315", "semantic", "Unsafe, FFI, or capability requirement",
        "Use a safe alternative or explicitly satisfy the required capability/FFI rule.", {
        "raw memory / ffi", "requires unsafe", "unsafe operation",
        "capability", "ffi ", "parallel dispatch"
    });
    add(3, "E318", "semantic", "Compile-time arithmetic error",
        "Check the operands and avoid the invalid or overflowing operation.", {
        "division or modulo by zero", "divide by zero", "modulo by zero",
        "negative shift", "shift amount exceeds", "arithmetic overflow",
        "underflow", "overflow", "decimal modulo requires exact"
    });
    add(3, "E317", "semantic", "Invalid operation on type",
        "Use an operation supported by the operand type and value.", {
        "cannot index", "cannot iterate", "index must be", "out of bounds",
        "unsupported binary operator", "unsupported unary operator",
        "in' operator requires", "cannot determine type of iter",
        "iteration", "iter statement",
        "logical operations require", "bitwise operations require",
        "invalid cast", "cannot cast"
    });
    add(3, "E302", "semantic", "Type mismatch",
        "Adjust the value or annotation so the types match.", {
        "type mismatch", "incompatible type", "incompatible operations",
        "cannot assign value of type", "cannot concatenate string",
        "mixed decimal", "decimal comparisons require", "inconsistent key types",
        "dictionary key type mismatch", "invalid ffi",
        "function field expects", "type mismatch: refinement",
        "invalid operand types", "return type mismatch",
        "variable declaration without type", "type '"
    });
    add(3, "E399", "semantic", "Semantic error",
        "Fix the semantic error reported by the type checker.");

    // ---------------------------------------------------------------------
    // Runtime diagnostics: E400-E499
    // ---------------------------------------------------------------------
    add(4, "E401", "runtime", "Division by zero",
        "Check the divisor and handle the zero case before dividing.", {
        "division by zero", "divide by zero", "division or modulo by zero",
        "modulo by zero"
    });
    add(4, "E402", "runtime", "Index or bounds error",
        "Keep the index within the valid bounds of the collection.", {
        "bounds", "out of bounds", "index error"
    });
    add(4, "E403", "runtime", "Null or nil dereference",
        "Check that the value is not nil before using it.", {
        "null", "nil pointer", "dereference", "nil value"
    });
    add(4, "E404", "runtime", "Arithmetic overflow",
        "Use a wider type or avoid the overflowing operation.", {
        "overflow", "underflow"
    });
    add(4, "E405", "runtime", "Runtime type or cast error",
        "Use a compatible type or check the cast before applying it.", {
        "type mismatch", "invalid cast", "cannot cast", "type error"
    });
    add(4, "E406", "runtime", "Stack or recursion limit exceeded",
        "Reduce recursion depth or convert the recursion to a loop.", {
        "stack overflow", "recursion", "call depth"
    });
    add(4, "E407", "runtime", "Channel or concurrency error",
        "Check channel capacity, task isolation, and parallel block rules.", {
        "channel", "parallel", "data race", "concurrent", "timeout",
        "worker", "task"
    });
    add(4, "E408", "runtime", "Fallible value handling error",
        "Handle or propagate the error union before using its payload.", {
        "unhandled error", "error union", "cannot unwrap", "unwrap",
        "nil propagation"
    });
    add(4, "E409", "runtime", "Runtime assertion or contract failure",
        "Fix the condition or the runtime state that violated it.", {
        "assertion failed", "contract", "assert"
    });
    add(4, "E410", "runtime", "FFI, native, or GPU runtime error",
        "Check the foreign call, native library, or GPU runtime requirements.", {
        "ffi", "foreign", "native", "gpu", "capability"
    });
    add(4, "E411", "runtime", "Allocation or capacity error",
        "Reduce the allocation or increase the available capacity.", {
        "allocation", "out of memory", "capacity", "memory"
    });
    add(4, "E499", "runtime", "Runtime error",
        "Fix the runtime trap reported by the interpreter.");

    // ---------------------------------------------------------------------
    // Memory-safety diagnostics: E500-E599
    // ---------------------------------------------------------------------
    add(0, "E501", "memory", "Use before initialization or after move",
        "Initialize the binding before use and do not use moved values.", {
        "use before initialization", "uninitialized", "use after move",
        "use of moved", "moved value", "not initialized", "not been initialized"
    });
    add(0, "E502", "memory", "Double move or invalid move",
        "Move an owned value only once, or clone/borrow it instead.", {
        "double move", "already moved", "move of", "cannot move"
    });
    add(0, "E503", "memory", "Use after drop or free",
        "Do not use a value after it has been dropped or freed.", {
        "use after free", "use-after-free", "after drop", "dropped value"
    });
    add(0, "E504", "memory", "Memory or resource leak",
        "Drop or clean up the resource on every path.", {
        "memory leak", "resource leak", "leak", "without cleanup"
    });
    add(5, "E505", "memory", "Bounds error",
        "Keep the index within the valid bounds of the allocation or collection.", {
        "bounds_error", "bounds error", "out of bounds", "bounds"
    });
    add(5, "E506", "memory", "Division by zero",
        "Check the divisor and handle the zero case before dividing.", {
        "divide_by_zero", "division by zero", "division or modulo by zero",
        "modulo by zero"
    });
    add(5, "E507", "memory", "Arithmetic overflow",
        "Use a wider type or avoid the overflowing operation.", {
        "overflow", "underflow"
    });
    add(5, "E508", "memory", "Invalid shift operation",
        "Use a non-negative shift amount within the bit width.", {
        "shift_error", "shift error", "shift amount", "negative shift"
    });
    add(5, "E509", "memory", "Capability, isolation, or data-race violation",
        "Respect capability tokens, slice isolation, and task/region boundaries.", {
        "capability violation", "capability", "data race", "parallel slice",
        "parallel block", "parallel dispatch", "concurrent", "channel capacity",
        "timeout", "isolation"
    });
    add(0, "E510", "memory", "Borrow, ownership, or reference error",
        "Respect ownership, borrow, region, and reference lifetime rules.", {
        "borrow", "consume", "aot ", "reference", "region", "lifetime",
        "ownership", "dangling", "stale"
    });
    add(5, "E511", "memory", "Raw memory or FFI safety error",
        "Check the raw memory/FFI operation and its safety requirements.", {
        "raw memory / ffi", "ffi", "memoryload", "raw memory"
    });
    add(5, "E599", "memory", "Memory safety error",
        "Fix the memory-safety violation reported by the checker.");

    // ---------------------------------------------------------------------
    // Compilation/backend diagnostics: E600-E699
    // ---------------------------------------------------------------------
    add(6, "E601", "compilation", "Bytecode or LIR lowering error",
        "Fix the construct that could not be lowered to LIR/bytecode.", {
        "lir", "bytecode", "lowering", "flatten", "cfg", "opcode",
        "encode", "emit", "basic block"
    });
    add(6, "E602", "compilation", "Serialization or cache error",
        "Clear stale caches and rebuild, or check serializer version compatibility.", {
        "unsupported ast", "unsupported typestate", "unsupported type extra",
        "trailing ast", "trailing typestate", "out-of-order type id",
        "type-state", "serializer", "cache", "checksum", "corrupt"
    });
    add(6, "E603", "compilation", "AOT or native build error",
        "Check the AOT build, native toolchain, and runtime libraries.", {
        "aot", "host native", "native module", "runtime directory",
        "foreign native", "c++ compilation"
    });
    add(6, "E604", "compilation", "Configuration or environment error",
        "Check compiler options, environment variables, and file paths.", {
        "could not open file", "configuration", "environment",
        "unknown option", "cannot locate compiler runtime"
    });
    add(6, "E605", "compilation", "Internal compiler error or unsupported construct",
        "Report this diagnostic with the source that triggered it.", {
        "internal error", "not implemented", "unsupported", "failed to determine",
        "invalid memory", "null lir", "outside of a function context"
    });
    add(6, "E699", "compilation", "Compilation error",
        "Fix the compiler error reported for this phase.");
}

const DiagnosticInfo* ErrorCatalog::lookupByCode(const std::string& code) const {
    for (const auto& rule : rules_) {
        if (rule.info.code == code) {
            return &rule.info;
        }
    }
    return nullptr;
}

const DiagnosticInfo* ErrorCatalog::classify(const std::string& message,
                                             InterpretationStage stage) const {
    const int group = groupForStage(stage);
    const std::string lower = toLower(message);
    const DiagnosticInfo* fallback = nullptr;

    for (const auto& rule : rules_) {
        if (rule.group != 0 && rule.group != group) continue;
        if (rule.patterns.empty()) {
            if (!fallback) fallback = &rule.info;
            continue;
        }
        if (containsAny(lower, rule.patterns)) {
            return &rule.info;
        }
    }
    return fallback;
}

std::string ErrorCatalog::codeFor(const std::string& message,
                                  InterpretationStage stage) const {
    const DiagnosticInfo* info = classify(message, stage);
    return info ? info->code : std::string("E699");
}

} // namespace Error
} // namespace LM
