// debugger.cpp

#include "debugger.hh"
#include "error_catalog.hh"
#include <string>
#include <vector>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iostream>
#include <ostream>
#include <sstream>
#include <iomanip>
#include <map>

namespace LM {
namespace Error {

std::vector<std::string> Debugger::sourceCodeLines;
bool Debugger::hadError = false;
std::set<std::string> Debugger::reportedErrors;

void Debugger::error(const std::string &errorMessage,
                     int line,
                     int column,
                     InterpretationStage stage,
                     const std::string &code,
                     const std::string &lexeme,
                     const std::string &expectedValue)
{
    error(errorMessage, line, column, stage, code, std::string(), lexeme, expectedValue);
}

void Debugger::error(const std::string &errorMessage,
                     int line,
                     int column,
                     InterpretationStage stage,
                     const std::string &code,
                     const std::string &filePath,
                     const std::string &lexeme,
                     const std::string &expectedValue)
{
    // Create a unique key for this error to prevent duplicates
    const std::string errorKey = errorMessage + ":" + std::to_string(line) + ":" +
                                 std::to_string(column) + ":" + filePath;
    if (!reportedErrors.insert(errorKey).second) {
        return;
    }

    hadError = true;

    // Create enhanced error message with file path
    Message enhancedError = createEnhancedErrorMessage(
        errorMessage, line, column, stage, code, filePath, lexeme, expectedValue
    );
    debugConsole(enhancedError);
    debugLog(enhancedError);
}

void Debugger::error(const std::string &errorMessage,
                     int line,
                     int column,
                     InterpretationStage stage,
                     const std::string &code,
                     const std::string &filePath,
                     const std::optional<BlockContext> &blockContext,
                     const std::string &lexeme,
                     const std::string &expectedValue)
{
    hadError = true;
    
    // Create enhanced error message with block context
    Message enhancedError = createEnhancedErrorMessage(
        errorMessage, line, column, stage, code, filePath, lexeme, expectedValue, blockContext
    );
    debugConsole(enhancedError);
    debugLog(enhancedError);
}

void Debugger::error(const Message &errorMessage)
{
    hadError = true;
    Message normalized = errorMessage;
    if (normalized.errorCode.empty()) {
        const auto& catalog = ErrorCatalog::getInstance();
        normalized.errorCode = catalog.codeFor(normalized.description, normalized.stage);
        if (normalized.errorType.empty()) {
            normalized.errorType = stageToString(normalized.stage);
        }
    }
    debugConsole(normalized);
    debugLog(normalized);
}

void Debugger::debugConsole(const Message &errorMessage)
{
    // Modern compiler-style diagnostics output
    std::string reset = "\033[0m";
    std::string bold = "\033[1m";
    std::string red = "\033[1;31m";      // Bold red for errors
    
    // Check if the description contains the new multi-line format with reason/help
    bool hasMultiLineFormat = errorMessage.description.find("\n\n= reason:") != std::string::npos;
    
    if (hasMultiLineFormat) {
        // Parse the multi-line format
        std::string mainDesc = errorMessage.description;
        std::string reason;
        std::string help;
        
        size_t reasonPos = mainDesc.find("\n\n= reason:");
        if (reasonPos != std::string::npos) {
            reason = mainDesc.substr(reasonPos + 12); // Skip "\n\n= reason: "
            mainDesc = mainDesc.substr(0, reasonPos);
            
            size_t helpPos = reason.find("\n= help:");
            if (helpPos != std::string::npos) {
                help = reason.substr(helpPos + 9); // Skip "\n= help: "
                reason = reason.substr(0, helpPos);
            }
        }
        
        // Format: error[E302]: `int` cannot be used as a variable name
        std::cerr << red << bold << "error";
        if (!errorMessage.errorCode.empty()) {
            std::cerr << "[" << errorMessage.errorCode << "]";
        }
        std::cerr << reset << ": " << mainDesc << "\n";
        
        // Location: file:line:column
        std::cerr << "  " << bold << "-->" << reset << " " << errorMessage.filePath << ":"
                  << errorMessage.line << ":" << errorMessage.column << "\n";
        
        // Source code snippet with line number and caret
        if (!errorMessage.contextLines.empty()) {
            size_t error_index = (errorMessage.line > 1 && errorMessage.contextLines.size() >= 2) ? 1 : 0;
            for (size_t i = 0; i < errorMessage.contextLines.size(); ++i) {
                int lineNum = errorMessage.line - (int)error_index + (int)i;
                std::cerr << "   " << std::setw(4) << lineNum
                          << " | " << errorMessage.contextLines[i] << "\n";
                if (i == error_index) {
                    std::cerr << "       | ";
                    for (int c = 1; c < errorMessage.column; ++c) {
                        std::cerr << " ";
                    }
                    {
                        int _span = computeSpan(errorMessage);
                        std::cerr << std::string(_span, '^') << "\n";
                    }
                }
            }
        }
        
        // Reason section
        if (!reason.empty()) {
            std::cerr << "   |\n";
            std::cerr << "   " << bold << "= reason:" << reset << " " << reason << "\n";
        }
        
        // Help section
        if (!help.empty()) {
            std::cerr << "   " << bold << "= help:" << reset << " " << help << "\n";
        }
        
        // Additional hint/suggestion from the message structure
        if (!errorMessage.suggestion.empty()) {
            std::cerr << "   " << bold << "help:" << reset << " " << errorMessage.suggestion << "\n";
        }
        
        if (!errorMessage.hint.empty()) {
            std::cerr << "   " << bold << "note:" << reset << " " << errorMessage.hint << "\n";
        }
        
        if (!errorMessage.causedBy.empty()) {
            std::cerr << "   " << bold << "caused by:" << reset << " " << errorMessage.causedBy << "\n";
        }
        
        std::cerr << "\n";
    } else {
        // Original format for backward compatibility
        // Format: error[E002]: Expected expression.
        std::cerr << red << bold << "error";
        if (!errorMessage.errorCode.empty()) {
            std::cerr << "[" << errorMessage.errorCode << "]";
        }
        std::cerr << ": " << errorMessage.description << reset << "\n";
        
        // Location: file:line:column
        std::cerr << "  " << bold << "-->" << reset << " " << errorMessage.filePath << ":"
                  << errorMessage.line << ":" << errorMessage.column << "\n";
        
        // Source code snippet with line number and caret
        if (!errorMessage.contextLines.empty()) {
            size_t error_index = (errorMessage.line > 1 && errorMessage.contextLines.size() >= 2) ? 1 : 0;
            for (size_t i = 0; i < errorMessage.contextLines.size(); ++i) {
                int lineNum = errorMessage.line - (int)error_index + (int)i;
                std::cerr << "   " << std::setw(4) << lineNum
                          << " | " << errorMessage.contextLines[i] << "\n";
                if (i == error_index) {
                    std::cerr << "       | ";
                    for (int c = 1; c < errorMessage.column; ++c) {
                        std::cerr << " ";
                    }
                    {
                        int _span = computeSpan(errorMessage);
                        std::cerr << std::string(_span, '^') << "\n";
                    }
                }
            }
        }
        
        // Hint/suggestion
        if (!errorMessage.suggestion.empty()) {
            std::cerr << "   " << bold << "help:" << reset << " " << errorMessage.suggestion << "\n";
        }
        
        if (!errorMessage.hint.empty()) {
            std::cerr << "   " << bold << "note:" << reset << " " << errorMessage.hint << "\n";
        }
        
        if (!errorMessage.causedBy.empty()) {
            std::cerr << "   " << bold << "caused by:" << reset << " " << errorMessage.causedBy << "\n";
        }
        
        std::cerr << "\n";
    }
}

void Debugger::debugLog(const Message &errorMessage)
{
    std::ofstream logfile("debug_log.log", std::ios_base::app);
    if (!logfile.is_open()) {
        std::cerr << "Failed to open log file." << std::endl;
        return;
    }

    // Check if the description contains the new multi-line format with reason/help
    bool hasMultiLineFormat = errorMessage.description.find("\n\n= reason:") != std::string::npos;
    
    if (hasMultiLineFormat) {
        // Parse the multi-line format
        std::string mainDesc = errorMessage.description;
        std::string reason;
        std::string help;
        
        size_t reasonPos = mainDesc.find("\n\n= reason:");
        if (reasonPos != std::string::npos) {
            reason = mainDesc.substr(reasonPos + 12); // Skip "\n\n= reason: "
            mainDesc = mainDesc.substr(0, reasonPos);
            
            size_t helpPos = reason.find("\n= help:");
            if (helpPos != std::string::npos) {
                help = reason.substr(helpPos + 9); // Skip "\n= help: "
                reason = reason.substr(0, helpPos);
            }
        }
        
        // Modern compiler-style diagnostics (without colors for log file)
        logfile << "error";
        if (!errorMessage.errorCode.empty()) {
            logfile << "[" << errorMessage.errorCode << "]";
        }
        logfile << ": " << mainDesc << "\n";
        
        // Location: file:line:column
        logfile << "  --> " << errorMessage.filePath << ":"
                << errorMessage.line << ":" << errorMessage.column << "\n";
        
        // Source code snippet with line number and caret
        if (!errorMessage.contextLines.empty()) {
            size_t error_index = (errorMessage.line > 1 && errorMessage.contextLines.size() >= 2) ? 1 : 0;
            for (size_t i = 0; i < errorMessage.contextLines.size(); ++i) {
                int lineNum = errorMessage.line - (int)error_index + (int)i;
                logfile << "   " << std::setw(4) << lineNum
                        << " | " << errorMessage.contextLines[i] << "\n";
                if (i == error_index) {
                    logfile << "       | ";
                    for (int c = 1; c < errorMessage.column; ++c) {
                        logfile << " ";
                    }
                    {
                        int _span = computeSpan(errorMessage);
                        logfile << std::string(_span, '^') << "\n";
                    }
                }
            }
        }
        
        // Reason section
        if (!reason.empty()) {
            logfile << "   |\n";
            logfile << "   = reason: " << reason << "\n";
        }
        
        // Help section
        if (!help.empty()) {
            logfile << "   = help: " << help << "\n";
        }
        
        // Additional hint/suggestion from the message structure
        if (!errorMessage.suggestion.empty()) {
            logfile << "   help: " << errorMessage.suggestion << "\n";
        }
        
        if (!errorMessage.hint.empty()) {
            logfile << "   note: " << errorMessage.hint << "\n";
        }
        
        if (!errorMessage.causedBy.empty()) {
            logfile << "   caused by: " << errorMessage.causedBy << "\n";
        }
        
        logfile << "\n";
    } else {
        // Original format for backward compatibility
        // Modern compiler-style diagnostics (without colors for log file)
        logfile << "error";
        if (!errorMessage.errorCode.empty()) {
            logfile << "[" << errorMessage.errorCode << "]";
        }
        logfile << ": " << errorMessage.description << "\n";
        
        // Location: file:line:column
        logfile << "  --> " << errorMessage.filePath << ":"
                << errorMessage.line << ":" << errorMessage.column << "\n";
        
        // Source code snippet with line number and caret
        if (!errorMessage.contextLines.empty()) {
            size_t error_index = (errorMessage.line > 1 && errorMessage.contextLines.size() >= 2) ? 1 : 0;
            for (size_t i = 0; i < errorMessage.contextLines.size(); ++i) {
                int lineNum = errorMessage.line - (int)error_index + (int)i;
                logfile << "   " << std::setw(4) << lineNum
                        << " | " << errorMessage.contextLines[i] << "\n";
                if (i == error_index) {
                    logfile << "       | ";
                    for (int c = 1; c < errorMessage.column; ++c) {
                        logfile << " ";
                    }
                    {
                        int _span = computeSpan(errorMessage);
                        logfile << std::string(_span, '^') << "\n";
                    }
                }
            }
        }
        
        // Hint/suggestion
        if (!errorMessage.suggestion.empty()) {
            logfile << "   help: " << errorMessage.suggestion << "\n";
        }
        
        if (!errorMessage.hint.empty()) {
            logfile << "   note: " << errorMessage.hint << "\n";
        }
        
        if (!errorMessage.causedBy.empty()) {
            logfile << "   caused by: " << errorMessage.causedBy << "\n";
        }
        
        logfile << "\n";
    }
    
    logfile.close();
}

std::vector<std::string> Debugger::splitLines(const std::string &sourceCode)
{
    std::vector<std::string> lines;
    std::stringstream ss(sourceCode);
    std::string line;
    while (std::getline(ss, line)) {
        lines.push_back(line);
    }
    return lines;
}

std::string Debugger::getSuggestion(const std::string &errorMessage,
                                    const std::string &expectedValue,
                                    const std::string &errorCode)
{
    // Messages with built-in reason/help sections already carry their hint.
    if (errorMessage.find("\n\n= reason:") != std::string::npos ||
        errorMessage.find("\n= help:") != std::string::npos) {
        return "";
    }
    
    // Custom hints and corrections for enhanced error handling
    if (errorMessage.find("cannot find variable") != std::string::npos) {
        return "Check the spelling of the variable name, or make sure it has been declared in this scope.";
    } else if (errorMessage.find("cannot find function") != std::string::npos) {
        return "Check the spelling of the function name, or make sure it has been declared or imported before use.";
    } else if (errorMessage.find("cannot find type") != std::string::npos) {
        return "Check that the type is declared, imported, or spelled correctly.";
    } else if (errorMessage.find("cannot find module") != std::string::npos) {
        return "Check that the module is installed, exists in your import path, or spelled correctly.";
    } else if (errorMessage.find("pattern_exhaustive") != std::string::npos ||
               errorMessage.find("Match statement is not exhaustive") != std::string::npos) {
        return "Match statements must be exhaustive. Add the missing patterns or a wildcard catch-all (`_ => { ... }`) case.";
    } else if (errorMessage.find("Mixed decimal and non-decimal") != std::string::npos) {
        return "Disallow mixing decimal scales or decimal and non-decimal types. Cast the values explicitly using `as`.";
    }

    // Provide suggestions based on the error message and expected value
    
    // === PARSER ERRORS ===
    if (errorMessage.find("Expected method declaration") != std::string::npos) {
        return "Methods in traits/interfaces must have a name, parameters, and return type. Example: fn method(param: type): returnType;";
    } else if (errorMessage.find("Expected 'in' after loop variable") != std::string::npos) {
        return "Iterator syntax is: iter (variable in collection) { ... }. Make sure 'in' is present.";
    } else if (errorMessage.find("Expected variable name or identifier after 'iter'") != std::string::npos) {
        return "Iterator syntax is: iter (variable in collection) { ... }. Provide a variable name.";
    } else if (errorMessage.find("Expected 'task' or 'worker' after 'async'") != std::string::npos) {
        return "Use 'async task' or 'async worker' for concurrent operations.";
    } else if (errorMessage.find("Expected ',' or ')' after type annotation") != std::string::npos) {
        return "Separate parameters with commas or close the parameter list with ')'.";
    } else if (errorMessage.find("Expected '=' or ':' after parameter name") != std::string::npos) {
        return "Parameters need a type annotation (name: type) or default value (name = value).";
    } else if (errorMessage.find("Expected string, number, or identifier as parameter value") != std::string::npos) {
        return "Parameter values must be literals (strings, numbers) or identifiers.";
    } else if (errorMessage.find("Expected ',' or ')' after parameter") != std::string::npos) {
        return "Separate parameters with commas or close the parameter list with ')'.";
    } else if (errorMessage.find("deinit() method cannot have parameters") != std::string::npos) {
        return "The deinit() method takes no parameters. Use: deinit() { ... }";
    } else if (errorMessage.find("Expected ':' after field name in frame member declaration") != std::string::npos) {
        return "Frame fields need a type annotation. Use: fieldName: type";
    } else if (errorMessage.find("Expected frame member declaration") != std::string::npos) {
        return "Frame members must be fields (name: type) or methods (fn name(...): type).";
    } else if (errorMessage.find("Expected module path component") != std::string::npos) {
        return "Module paths should be dot-separated identifiers. Example: import module.submodule;";
    } else if (errorMessage.find("Expected module path or string literal after 'import'") != std::string::npos) {
        return "Import syntax: import module; or import \"path/to/module\";";
    } else if (errorMessage.find("Expected identifier in filter list") != std::string::npos) {
        return "Filter lists contain identifiers. Example: import module show func1, func2;";
    } else if (errorMessage.find("Expected pattern in match case") != std::string::npos) {
        return "Match cases need patterns. Example: match (value) { pattern => { ... }, _ => { ... } }";
    } else if (errorMessage.find("Invalid assignment target") != std::string::npos) {
        return "Assignment targets must be variables or member expressions. Example: x = 5; or obj.field = value;";
    } else if (errorMessage.find("Expected ',' or '}' after rest parameter") != std::string::npos) {
        return "Rest parameters must be followed by a comma or closing brace.";
    } else if (errorMessage.find("Expected field name") != std::string::npos) {
        return "Field declarations need a name. Example: fieldName: type";
    } else if (errorMessage.find("Expected type definition after '='") != std::string::npos) {
        return "Type aliases need a definition. Example: type MyType = int;";
    } else if (errorMessage.find("Expected '[' or '{' for container type") != std::string::npos) {
        return "Container types use brackets: [elementType] for lists or {keyType: valueType} for dicts.";
    } else if (errorMessage.find("Expected identifier after 'err'") != std::string::npos) {
        return "Error types need an identifier. Example: err(ErrorType) or err()";
    } else if (errorMessage.find("Expected expression") != std::string::npos) {
        return "An expression is required here. Provide a value, variable, function call, or operation.";
    } else if (errorMessage.find("Invalid tuple index") != std::string::npos) {
        return "Tuple indices must be numeric literals. Example: tuple[0]";
    }
    
    // === TYPE CHECKER ERRORS ===
    else if (errorMessage.find("Undefined function") != std::string::npos) {
        // Extract function name from error message
        size_t pos = errorMessage.find("Undefined function: ");
        if (pos != std::string::npos) {
            std::string func_name = errorMessage.substr(pos + 20);
            return "Function '" + func_name + "' is not defined. Make sure it's declared before use or imported from a module.";
        }
        return "Check that the function is declared and spelled correctly.";
    } else if (errorMessage.find("Undefined variable") != std::string::npos) {
        // Extract variable name from error message
        size_t pos = errorMessage.find("Undefined variable: ");
        if (pos != std::string::npos) {
            std::string var_name = errorMessage.substr(pos + 20);
            return "Variable '" + var_name + "' is not defined. Declare it before use.";
        }
        return "Check that the variable is declared before use.";
    } else if (errorMessage.find("Type mismatch") != std::string::npos) {
        return "Ensure the value type matches the expected type. Check type annotations and assignments.";
    } else if (errorMessage.find("Division or modulo by zero") != std::string::npos) {
        return "Use a non-zero divisor, or guard the division with a check.";
    } else if (errorMessage.find("Unknown frame type") != std::string::npos) {
        return "Check the frame name spelling and imports.";
    } else if (errorMessage.find("Cannot assign value of type") != std::string::npos) {
        return "Convert the value or change the variable type.";
    } else if (errorMessage.find("Invalid operand types for arithmetic operation") != std::string::npos) {
        return "Use matching types or cast one operand.";
    } else if (errorMessage.find("Cannot call non-function") != std::string::npos) {
        return "Only functions can be called. Check that the expression evaluates to a function.";
    } else if (errorMessage.find("assert() expects exactly 2 arguments") != std::string::npos) {
        return "Use assert(condition, message) with a boolean condition and string message.";
    } else if (errorMessage.find("assert() first argument must be boolean") != std::string::npos) {
        return "The first argument to assert() must be a boolean expression.";
    } else if (errorMessage.find("assert() second argument must be string") != std::string::npos) {
        return "The second argument to assert() must be a string message.";
    }
    
    // === MEMORY SAFETY ERRORS ===
    else if (errorMessage.find("Use of moved linear type") != std::string::npos) {
        return "Linear types can only be used once. After moving a value, it's no longer accessible.";
    } else if (errorMessage.find("Use after move") != std::string::npos) {
        return "The variable was moved and is no longer accessible. Create a new binding or use a reference.";
    } else if (errorMessage.find("Use after drop") != std::string::npos) {
        return "The variable was dropped and is no longer accessible. Ensure proper lifetime management.";
    } else if (errorMessage.find("Use-after-free") != std::string::npos) {
        return "The variable was freed and is no longer accessible. Check memory management and lifetimes.";
    } else if (errorMessage.find("Memory leak") != std::string::npos) {
        return "Memory was allocated but not freed. Ensure all allocated memory is properly released.";
    } else if (errorMessage.find("Dangling pointer") != std::string::npos) {
        return "The pointer references invalid memory. Ensure the referenced object outlives the pointer.";
    } else if (errorMessage.find("Double free") != std::string::npos) {
        return "Memory was freed twice. Ensure each allocation is freed exactly once.";
    } else if (errorMessage.find("Race condition") != std::string::npos) {
        return "Concurrent access to shared data detected. Use synchronization primitives or thread-local storage.";
    } else if (errorMessage.find("Buffer overflow") != std::string::npos) {
        return "Array access may exceed bounds. Check array indices and use bounds checking.";
    } else if (errorMessage.find("Cannot create reference to moved linear type") != std::string::npos) {
        return "Cannot reference a moved value. Create the reference before moving the value.";
    } else if (errorMessage.find("Double move of linear type") != std::string::npos) {
        return "Linear types can only be moved once. After the first move, the value is no longer accessible.";
    } else if (errorMessage.find("Reference invalidated") != std::string::npos) {
        return "The reference became invalid due to changes to the referenced value. Ensure the value remains stable.";
    } else if (errorMessage.find("Use of invalid reference") != std::string::npos) {
        return "The reference is no longer valid. Check that the referenced value still exists.";
    } else if (errorMessage.find("Use of stale reference") != std::string::npos) {
        return "The reference is stale (outdated). References are generation-scoped and become invalid after changes.";
    } else if (errorMessage.find("Cannot create mutable reference") != std::string::npos) {
        return "Mutable references require exclusive access. Ensure no other references exist to the same value.";
    } else if (errorMessage.find("Multiple mutable references") != std::string::npos) {
        return "Only one mutable reference is allowed per value. Ensure exclusive access.";
    } else if (errorMessage.find("Cannot create immutable reference") != std::string::npos) {
        return "Cannot create an immutable reference while a mutable reference exists. Mutable references are exclusive.";
    } else if (errorMessage.find("would escape its creation scope") != std::string::npos) {
        return "References cannot outlive their creation scope. This would create a dangling reference.";
    } else if (errorMessage.find("Mutable reference cannot escape scope") != std::string::npos) {
        return "Mutable references have stricter lifetime requirements and cannot escape their scope.";
    } else if (errorMessage.find("Use before initialization") != std::string::npos) {
        return "The variable is used before being initialized. Assign a value before use.";
    } else if (errorMessage.find("Uninitialized use") != std::string::npos) {
        return "The variable is used before initialization. Ensure all variables are initialized before use.";
    } else if (errorMessage.find("Invalid type") != std::string::npos) {
        return "Type mismatch detected. Ensure the value type matches the expected type.";
    } else if (errorMessage.find("Misalignment") != std::string::npos) {
        return "Pointer alignment issue detected. Ensure proper alignment in memory allocation.";
    } else if (errorMessage.find("Heap corruption") != std::string::npos) {
        return "Heap corruption detected. Check memory operations and bounds.";
    } else if (errorMessage.find("Multiple owners") != std::string::npos) {
        return "Multiple ownership detected. Ensure single ownership of values.";
    }
    
    // === RUNTIME ERRORS ===
    else if (errorMessage.find("Division by zero") != std::string::npos) {
        return "Cannot divide by zero. Ensure the divisor is not zero before performing division.";
    } else if (errorMessage.find("Modulo by zero") != std::string::npos) {
        return "Cannot perform modulo with zero. Ensure the divisor is not zero.";
    }
    
    // === FALLBACK ===
    else if (errorMessage.find("Variable/function not found") != std::string::npos) {
        return "Check the spelling of the variable or function name, or make sure it has been declared or defined before use.";
    } else if (errorMessage.find("Invalid factor") != std::string::npos) {
        return "Check the expression to ensure it follows the correct syntax.";
    } else if (errorMessage.find("Unexpected token") != std::string::npos) {
        if (!expectedValue.empty()) {
            return "Expected '" + expectedValue + "'. Ensure the syntax matches the expected pattern.";
        }
        return "Check your code for syntax errors.";
    } else if (errorMessage.find("Expected") != std::string::npos) {
        return "Ensure the correct syntax is followed. " + errorMessage;
    } else if (errorMessage.find("Ownership error") != std::string::npos) {
        return "Fix the ownership violation: do not use or reassign moved bindings; clone or borrow instead.";
    } else if (errorMessage.find("Frame instantiation missing required field") != std::string::npos) {
        return "Provide a value for every required field without a default when constructing the frame.";
    } else if (errorMessage.find("does not implement required trait method") != std::string::npos) {
        return "Add the missing trait method to the frame with a matching signature.";
    } else if (errorMessage.find("Cannot access private") != std::string::npos) {
        return "The member is private; access it only within the declaring frame or mark it pub/prot.";
    } else if (errorMessage.find("Cannot access protected") != std::string::npos) {
        return "The member is protected; access it from the declaring frame or a subtype.";
    } else if (errorMessage.find("Cannot concatenate string") != std::string::npos) {
        return "Convert the non-string operand to str before concatenating.";
    } else if (errorMessage.find("Tuple index out of bounds") != std::string::npos) {
        return "Use an index within the tuple's valid range.";
    } else if (errorMessage.find("Variable declaration without type") != std::string::npos) {
        return "Add a type annotation or an initializer to the variable.";
    } else if (errorMessage.find("cannot find staged type constructor") != std::string::npos) {
        return "Check the staged frame name and provide the required type arguments.";
    } else if (errorMessage.find("frame template") != std::string::npos && errorMessage.find("is not constructible") != std::string::npos) {
        return "Request an instantiation in a type position, e.g. 'Box(int)', before constructing.";
    } else if (errorMessage.find("parallel dispatch") != std::string::npos) {
        return "Make the called function pure, or remove it from the parallel block.";
    } else if (errorMessage.find("return statement not allowed at global scope") != std::string::npos) {
        return "Move the return statement inside a function.";
    } else if (errorMessage.find("stage 0 VM") != std::string::npos) {
        return "Rewrite the staged code to use only compile-time-safe operations.";
    } else if (errorMessage.find("Arithmetic overflow") != std::string::npos || errorMessage.find("underflow") != std::string::npos) {
        return "Use a wider type or avoid the overflowing operation.";
    } else if (errorMessage.find("Bitwise operations require integer operands") != std::string::npos) {
        return "Cast both operands to an integer type before the bitwise operation.";
    } else if (errorMessage.find("Negative shift") != std::string::npos || errorMessage.find("Shift amount") != std::string::npos) {
        return "Use a non-negative shift amount within the bit width.";
    } else if (errorMessage.find("cannot return ok()") != std::string::npos) {
        return "Return the value or nil directly instead of ok()/err().";
    } else if (errorMessage.find("closure_capture") != std::string::npos) {
        return "Use a lambda instead of a nested function.";
    } else if (errorMessage.find("Type pattern type") != std::string::npos) {
        return "Adjust the pattern type to match the scrutinee.";
    } else {
        const auto& catalog = ErrorCatalog::getInstance();
        if (const auto* info = catalog.lookupByCode(errorCode)) {
            if (!info->help.empty()) {
                return info->help;
            }
        }
        return "Check your code for errors.";
    }
}

int Debugger::computeSpan(const Message &m) {
    if (m.spanLength > 0) return m.spanLength;
    if (m.endColumn > m.column) return m.endColumn - m.column;
    if (!m.problematicToken.empty()) return static_cast<int>(m.problematicToken.size());
    return 1;
}

std::string Debugger::stageToString(InterpretationStage stage)
{
    switch (stage) {
    case InterpretationStage::SCANNING:
        return "Lexical Error";
    case InterpretationStage::PARSING:
        return "Syntax Error";
    case InterpretationStage::SYNTAX:
        return "Syntax Parsing";
    case InterpretationStage::SEMANTIC:
        return "Semantic Parsing";
    case InterpretationStage::MEMORY:
        return "Memory Safety";
    case InterpretationStage::BYTECODE:
        return "Bytecode Generation";
    case InterpretationStage::INTERPRETING:
        return "Interpreting";
    case InterpretationStage::COMPILING:
        return "Compiling";
    default:
        return "Unknown stage";
    }
}

Message Debugger::createEnhancedErrorMessage(
    const std::string &errorMessage,
    int line,
    int column,
    InterpretationStage stage,
    const std::string &code,
    const std::string &filePath,
    const std::string &lexeme,
    const std::string &expectedValue,
    const std::optional<BlockContext> &blockContext)
{
    // Assign the stable diagnostic code from the central catalog.
    const auto& catalog = ErrorCatalog::getInstance();
    std::string errorCode = catalog.codeFor(errorMessage, stage);

    // Create error type based on stage
    std::string errorType = stageToString(stage);

    // Create error message
    Message msg(errorCode, errorType, errorMessage, filePath, line, column, lexeme, stage);
    
    // Add suggestion
    msg.suggestion = getSuggestion(errorMessage, expectedValue, errorCode);
    
    // Set end column and span length for exact highlighted ranges
    int span = lexeme.empty() ? 1 : static_cast<int>(lexeme.size());
    msg.spanLength = span;
    msg.endColumn = (column > 0 ? column + span : 0);
    
    // Add block context if available
    if (blockContext.has_value()) {
        msg.causedBy = "Unclosed " + blockContext->blockType + " block starting at line " + 
                      std::to_string(blockContext->startLine);
    }

    // Split source code into lines for context
    sourceCodeLines = splitLines(code);
    if (line > 0 && line <= int(sourceCodeLines.size())) {
        // Add context lines
        if (line > 1) {
            msg.contextLines.push_back(sourceCodeLines[line - 2]);
        }
        msg.contextLines.push_back(sourceCodeLines[line - 1]);
        if (line < int(sourceCodeLines.size())) {
            msg.contextLines.push_back(sourceCodeLines[line]);
        }
    }

    return msg;
}

} // namespace Error
} // namespace LM
