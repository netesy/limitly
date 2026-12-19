#pragma once

#include <string>
#include <vector>
#include <optional>

// Forward declaration to avoid circular dependency
enum class InterpretationStage { 
    SCANNING, PARSING, SYNTAX, SEMANTIC, MEMORY, BYTECODE, INTERPRETING, COMPILING 
};

namespace LM {
namespace Error {

/**
 * @brief Represents context information about a block structure (function, if, while, etc.)
 * Used for tracking unclosed constructs and providing "Caused by" messages
 */
struct BlockContext {
    std::string blockType;      // "function", "if", "while", "for", "class", etc.
    int startLine;              // Line where the block starts
    int startColumn;            // Column where the block starts
    std::string startLexeme;    // The opening token/keyword that started the block
    
    BlockContext() = default;
    BlockContext(const std::string& type, int line, int column, const std::string& lexeme)
        : blockType(type), startLine(line), startColumn(column), startLexeme(lexeme) {}
};

/**
 * @brief Complete structured error message with all enhanced information
 * This is the main data structure that contains all the information needed
 * for generating both human-readable and machine-readable error output
 */
/**
 * @brief A machine-applicable edit for a diagnostic.
 */
struct Edit {
    std::string file;
    int startLine = 0;
    int startColumn = 1;
    int endLine = 0;
    int endColumn = 1;
    std::string replacement;
    bool safe = false;
    int confidence = 0;
};

struct Message {
    std::string errorCode;                          // Unique error code (e.g., "E102")
    std::string errorType;                          // Error type (e.g., "SyntaxError")
    std::string description;                        // Main error description
    std::string filePath;                           // Source file path
    int line;                                       // Line number
    int column;                                     // Column number
    int endColumn;                                  // End column (exclusive)
    int spanLength;                                 // Span length in characters
    std::string problematicToken;                   // The specific token causing the issue
    std::string hint;                               // Contextual hint about the error
    std::string suggestion;                         // Actionable suggestion for fixing
    std::string causedBy;                           // Root cause information (for block errors)
    std::vector<std::string> contextLines;          // Source code context lines
    std::vector<Edit> edits;                       // Machine-applicable edits, if any
    InterpretationStage stage;                      // Stage where error occurred
    
    // Constructor with all required fields
    Message(const std::string& code, const std::string& type, const std::string& desc,
                const std::string& file, int ln, int col, const std::string& token,
                InterpretationStage errorStage, int endCol = 0, int span = 0)
        : errorCode(code), errorType(type), description(desc), filePath(file),
          line(ln), column(col), endColumn(endCol), spanLength(span), problematicToken(token), stage(errorStage) {}
    
    // Default constructor
    Message() : line(0), column(0), endColumn(0), spanLength(0), stage(InterpretationStage::SCANNING) {}
    
    // Method to check if this is a complete error message
    bool isComplete() const {
        return !errorCode.empty() && !errorType.empty() && !description.empty() && 
               line > 0 && column > 0;
    }
    
    // Method to check if enhanced information is available
    bool hasEnhancedInfo() const {
        return !hint.empty() || !suggestion.empty() || !causedBy.empty() || !contextLines.empty();
    }
};

} // namespace Error
} // namespace LM
