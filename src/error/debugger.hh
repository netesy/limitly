#pragma once

#include <iostream>
#include <ostream>
#include <string>
#include <vector>
#include <optional>
#include <set>

#include "message.hh"

namespace LM {
namespace Error {

/**
 * @brief Debugger class for error reporting and diagnostics
 * Provides centralized error reporting with support for:
 * - Multiple error reporting methods
 * - Duplicate error prevention
 * - Console and log file output
 * - Context-aware error messages
 * - Modern compiler-style diagnostics (Rust/Go/TypeScript style) - internal only
 */
class Debugger {
public:
    /**
     * @brief Report error with source code context
     * @param errorMessage The error message text
     * @param line Line number where error occurred
     * @param column Column number where error occurred
     * @param stage Interpretation stage when error occurred
     * @param code Complete source code for context
     * @param lexeme The specific token causing the error
     * @param expectedValue What was expected (if applicable)
     */
    static void error(const std::string &errorMessage,
                      int line,
                      int column,
                      InterpretationStage stage,
                      const std::string &code,
                      const std::string &lexeme = "",
                      const std::string &expectedValue = "");

    /**
     * @brief Report error with file path
     * @param errorMessage The error message text
     * @param line Line number where error occurred
     * @param column Column number where error occurred
     * @param stage Interpretation stage when error occurred
     * @param code Complete source code for context
     * @param filePath Path to the source file
     * @param lexeme The specific token causing the error
     * @param expectedValue What was expected (if applicable)
     */
    static void error(const std::string &errorMessage,
                      int line,
                      int column,
                      InterpretationStage stage,
                      const std::string &code,
                      const std::string &filePath,
                      const std::string &lexeme = "",
                      const std::string &expectedValue = "");

    /**
     * @brief Report error with block context for unclosed constructs
     * @param errorMessage The error message text
     * @param line Line number where error occurred
     * @param column Column number where error occurred
     * @param stage Interpretation stage when error occurred
     * @param code Complete source code for context
     * @param filePath Path to the source file
     * @param blockContext Context about unclosed block (function, if, while, etc.)
     * @param lexeme The specific token causing the error
     * @param expectedValue What was expected (if applicable)
     */
    static void error(const std::string &errorMessage,
                      int line,
                      int column,
                      InterpretationStage stage,
                      const std::string &code,
                      const std::string &filePath,
                      const std::optional<BlockContext> &blockContext,
                      const std::string &lexeme = "",
                      const std::string &expectedValue = "");

    /**
     * @brief Report pre-built error message
     * @param errorMessage Complete Message structure
     */
    static void error(const Message &errorMessage);

    /**
     * @brief Check if any errors have been reported
     * @return true if errors occurred, false otherwise
     */
    static bool hasError() { return hadError; }

    /**
     * @brief Reset error state for fresh error reporting
     */
    static void resetError() {
        hadError = false;
        reportedErrors.clear();
    }


    /**
     * @brief Split source code into lines
     */
    static std::vector<std::string> splitLines(const std::string &sourceCode);

private:
    static std::vector<std::string> sourceCodeLines;
    static bool hadError;
    static std::set<std::string> reportedErrors;

    // Console and log output methods
    static void debugConsole(const Message &errorMessage);
    static void debugLog(const Message &errorMessage);

    // Shared diagnostic writer. useColor keeps ANSI escapes for the console;
    // the log file passes false so it stays plain text.
    static void writeDiagnostic(std::ostream &out,
                               const Message &errorMessage,
                               bool useColor);

    // Helper methods
    static std::string getSuggestion(const std::string &errorMessage,
                                     const std::string &expectedValue,
                                     const std::string &errorCode = "");
    static std::string stageToString(InterpretationStage stage);
    static int computeSpan(const Message &m);

    // Create enhanced error message from components
    static Message createEnhancedErrorMessage(
        const std::string &errorMessage,
        int line,
        int column,
        InterpretationStage stage,
        const std::string &code,
        const std::string &filePath = "",
        const std::string &lexeme = "",
        const std::string &expectedValue = "",
        const std::optional<BlockContext> &blockContext = std::nullopt);
    
};

} // namespace Error
} // namespace LM
