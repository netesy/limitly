#pragma once

#include "message.hh"

#include <initializer_list>
#include <string>
#include <vector>

namespace LM {
namespace Error {

/**
 * @brief Stable description of one compiler diagnostic code.
 *
 * Codes are grouped by phase and are independent of source position or
 * message incidence order, so tools and documentation can rely on them.
 */
struct DiagnosticInfo {
    std::string code;      // Stable code, for example "E302"
    std::string category;  // lexical, parsing, semantic, runtime, memory, compilation
    std::string title;     // Short human-readable title
    std::string help;      // General remediation hint
};

/**
 * @brief Central registry that assigns stable diagnostic codes to errors.
 */
class ErrorCatalog {
public:
    static const ErrorCatalog& getInstance();

    /** Look up a diagnostic definition by its stable code. */
    const DiagnosticInfo* lookupByCode(const std::string& code) const;

    /** Classify an error message in the context of a compiler stage. */
    const DiagnosticInfo* classify(const std::string& message,
                                   InterpretationStage stage) const;

    /** Return the stable diagnostic code for a message. Never empty. */
    std::string codeFor(const std::string& message,
                        InterpretationStage stage) const;

private:
    struct Rule {
        DiagnosticInfo info;
        int group;
        std::vector<std::string> patterns; // lower-case substring patterns
    };

    ErrorCatalog();

    void add(int group, const char* code, const char* category,
             const char* title, const char* help,
             std::initializer_list<const char*> patterns = {});

    std::vector<Rule> rules_;
};

} // namespace Error
} // namespace LM
