#ifndef LYMAR_LINTER_HH
#define LYMAR_LINTER_HH

#include <string>
#include <vector>
#include <memory>
#include <unordered_map>
#include "frontend/ast.hh"
#include "error/message.hh"

namespace LM {

using Edit = LM::Error::Edit;

struct AstDeclarations {
    std::unordered_map<int, std::vector<std::shared_ptr<LM::Frontend::AST::VarDeclaration>>> vars_by_line;
    std::unordered_map<int, std::vector<std::shared_ptr<LM::Frontend::AST::FunctionDeclaration>>> funcs_by_line;
    std::unordered_map<int, std::vector<std::shared_ptr<LM::Frontend::AST::FrameMethod>>> methods_by_line;
};

struct LintDiagnostic {
    std::string file;
    int line = 0;
    int column = 0;
    std::string severity = "warning"; // "warning" or "error"
    std::string rule;
    std::string message;
    std::string help;
    std::vector<Edit> edits;
};

class Linter {
public:
    struct Options {
        bool deny_warnings = false;
        bool json_output = false;
        bool no_color = false;
        bool verbose = false;
        bool style_rules = false; // opt-in AGENTS.md convention warnings (--style)
        std::vector<std::string> target_paths;
    };

    struct FixOptions {
        bool dry_run = false;
        bool verbose = false;
        bool no_color = false;
        std::vector<std::string> target_paths;
    };

    static int run(int argc, char** argv);
    static int runFix(int argc, char** argv);
    static int runBrute(int argc, char** argv);
    // Applies fix mutations to `lines` in place. Returns number of fixes. Records edits if edits_out != nullptr.
    static int applyFixes(std::vector<std::string>& lines, std::vector<LintDiagnostic>& diags,
                         struct AstDeclarations& decls, const FixOptions& opts,
                         bool dry_run, std::vector<Edit>* edits_out);
    // Apply machine-applicable range edits to in-memory lines.
    // Returns the number of edits applied, or -1 on failure (error_out set).
    static int applyEdits(std::vector<std::string>& lines,
                          const std::vector<LM::Error::Edit>& edits,
                          std::string* error_out = nullptr);
    static std::vector<LintDiagnostic> lintFile(const std::string& filepath, const Options& opts);
    static std::vector<LintDiagnostic> lintSource(const std::string& filename, const std::string& source, const Options& opts);
};

} // namespace LM

#endif // LYMAR_LINTER_HH
