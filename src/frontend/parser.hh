#ifndef PARSER_H
#define PARSER_H

#include <memory>
#include <vector>
#include <string>
#include <variant>
#include <optional>
#include <unordered_map>
#include <stack>
#include "scanner.hh"
#include "error/message.hh"
#include "ast.hh"
#include "cst.hh"
#include "../error/message.hh"

namespace LM {
namespace Frontend {

// CST parser class - responsible for parsing tokens into AST (copied from legacy parser)
class Parser {
public:
    Parser(Scanner &scanner, bool cstMode = true) : scanner(scanner), current(0), cstMode(cstMode) {}

    std::shared_ptr<LM::Frontend::AST::Program> parse();
    
    // Public accessor for testing
    bool isCSTMode() const { return cstMode; }
    size_t getCSTNodeCount() const { return cstNodeCount; }
    size_t getTriviaAttachmentCount() const { return triviaAttachmentCount; }
    
    // CST configuration methods
    void setCSTConfig(const CSTConfig& cfg) { config = cfg; }
    const CSTConfig& getCSTConfig() const { return config; }
    void enableDetailedExpressionNodes(bool enable = true) { config.detailedExpressionNodes = enable; }
    bool isDetailedExpressionNodesEnabled() const { return config.detailedExpressionNodes; }

private:
    Scanner &scanner;
    size_t current;
    bool cstMode; // CST mode flag - default true for CST mode
    
    // Statistics for testing
    mutable size_t cstNodeCount = 0;
    mutable size_t triviaAttachmentCount = 0;
    CSTConfig config; // CST configuration
    bool in_concurrent_block = false;
    
    // Block context tracking for enhanced error messages
    std::stack<LM::Error::BlockContext> blockStack;

    struct ParseError {
        std::string message;
        std::string code;
        int line;
        int column;
        int endColumn = 0;
        int spanLength = 0;
        std::string codeContext;
        bool isMajorError = false;  // Track if this is a major structural error
        std::vector<LM::Error::Edit> edits;
    };
    std::vector<ParseError> errors;
    static constexpr size_t MAX_ERRORS = 20;
    bool inBrokenState = false;  // Track if parser is in a broken state due to major error

public:
    const std::vector<ParseError>& getErrors() const { return errors; }
    bool hadError() const { return !errors.empty(); }

    // Helper to create an error expression for recovery
    std::shared_ptr<LM::Frontend::AST::ErrorExpr> makeErrorExpr(const std::string& message = "Expected expression.");

    // Unified node creation helper - creates CST::Node or LM::Frontend::AST::Node based on cstMode
    template<typename ASTNodeType>
    auto createNode() -> std::conditional_t<std::is_same_v<ASTNodeType, LM::Frontend::AST::Program>, 
                                           std::shared_ptr<LM::Frontend::AST::Program>,
                                           std::shared_ptr<ASTNodeType>>;
    
    // Enhanced node creation with context management
    template<typename ASTNodeType>
    auto createNodeWithContext() -> std::conditional_t<std::is_same_v<ASTNodeType, LM::Frontend::AST::Program>, 
                                                      std::shared_ptr<LM::Frontend::AST::Program>,
                                                      std::shared_ptr<ASTNodeType>>;
    
    // AST to CST NodeKind mapping
    CST::NodeKind mapASTNodeKind(const std::string& astNodeType);
    
    // Token consumption with trivia tracking
    Token consumeWithTrivia(TokenType type, const std::string &message);
    Token advanceWithTrivia();
    
    // Trivia attachment helpers
    void attachTriviaFromToken(const Token& token);
    void attachTriviaFromTokens(const std::vector<Token>& tokens);
    
    // Current node being built (for trivia attachment in CST mode)
    std::variant<std::shared_ptr<LM::Frontend::AST::Node>, std::unique_ptr<CST::Node>> currentNode;
    
    // CST root node (when in CST mode)
    std::unique_ptr<CST::Node> cstRoot;
    
    // CST context stack for parent-child relationship management
    std::stack<CST::Node*> cstContextStack;
    
    // RAII guard that guarantees a matching pop for every pushCSTContext,
    // even on early returns and exceptions.
    struct CSTContextGuard {
        Parser* parser = nullptr;
        bool active = false;
        CSTContextGuard() = default;
        CSTContextGuard(Parser* p, CST::Node* node);
        ~CSTContextGuard();
        CSTContextGuard(const CSTContextGuard&) = delete;
        CSTContextGuard& operator=(const CSTContextGuard&) = delete;
        CSTContextGuard(CSTContextGuard&& o) noexcept;
        CSTContextGuard& operator=(CSTContextGuard&& o) noexcept;
    };
    
    // Raw pointer to the CST node most recently created by createNodeWithContext
    // when it was a container node; used to construct a CSTContextGuard.
    CST::Node* lastContainerCSTNode = nullptr;
    
    // Method to get the CST root (for printing/analysis)
    const CST::Node* getCST() const { return cstRoot.get(); }
    
    // CST context management methods
    void pushCSTContext(CST::Node* parent);
    void popCSTContext();
    CST::Node* getCurrentCSTParent();
    void addChildToCurrentContext(std::unique_ptr<CST::Node> child);
    bool isContainerNode(CST::NodeKind kind);

    // Helper methods
    Token peek();
    Token previous();
    Token advance();
    bool check(TokenType type);
    bool match(std::initializer_list<TokenType> types);
    bool isAtEnd();
    Token consume(TokenType type, const std::string &message);
    void synchronize();
    void error(const std::string &message, bool suppressException = false);
    std::vector<Token> collectAnnotations();
    void skipTrivia(); // Skip trivia tokens in CST mode
    
    // String parsing helper
    std::string parseStringLiteral(const std::string& tokenLexeme);
    
    // Block context tracking methods
    void pushBlockContext(const std::string& blockType, const Token& startToken);
    void popBlockContext();
    // Definition-time syntax validation for captured template token streams:
    // re-parses `payload` inside a synthetic wrapper declaration so syntax
    // errors inside never-instantiated generic functions, staged frames, and
    // staged traits/traits-methods are rejected when the template is defined.
    // The sub-scanner shares this parser's source text and file path, so
    // diagnostics point at the template's real file/line and dedup against
    // the instantiation-time re-parse of the same tokens.
    void validateTemplateSyntax(const std::vector<Token>& wrapperPrefix,
                                const std::vector<Token>& payload,
                                const std::vector<Token>& wrapperSuffix);
    // Re-entrancy guard: the validation sub-parse re-parses payload tokens that
    // may themselves contain generic templates, which would recurse forever.
    // Shared across Parser instances because each sub-parse constructs a new
    // Parser; a depth counter stops nested validation (the outermost sub-parse
    // already validates the same token stream).
    static thread_local int templateValidationDepth_;
    std::optional<LM::Error::BlockContext> getCurrentBlockContext() const;
    std::string generateCausedByMessage(const LM::Error::BlockContext& context) const;
    std::shared_ptr<LM::Frontend::AST::Statement> parseStatementWithContext(const std::string& blockType, const Token& contextToken);

    // Parsing methods for statements
    std::shared_ptr<LM::Frontend::AST::Statement> declaration();
    std::shared_ptr<LM::Frontend::AST::Statement> varDeclaration();
    std::shared_ptr<LM::Frontend::AST::Statement> statement();
    std::shared_ptr<LM::Frontend::AST::Statement> expressionStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> printStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> ifStatement();
    std::shared_ptr<LM::Frontend::AST::BlockStatement> block();
    std::shared_ptr<LM::Frontend::AST::Statement> forStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> whileStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> breakStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> continueStatement();
    std::shared_ptr<LM::Frontend::AST::FunctionDeclaration> function(const std::string &kind, LM::Frontend::AST::GpuStage gpuStage = LM::Frontend::AST::GpuStage::None);
    std::shared_ptr<LM::Frontend::AST::Statement> gpuSharedDeclaration();
    std::shared_ptr<LM::Frontend::AST::Statement> returnStatement();
    std::shared_ptr<LM::Frontend::AST::FrameDeclaration> frameDeclaration(bool staged = false);
    std::shared_ptr<LM::Frontend::AST::MixinDeclaration> mixinDeclaration();
    std::shared_ptr<LM::Frontend::AST::Statement> parallelStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> concurrentStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> taskStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> workerStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> importStatement();
    std::shared_ptr<LM::Frontend::AST::EnumDeclaration> enumDeclaration();
    std::shared_ptr<LM::Frontend::AST::Statement> matchStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> typeDeclaration();
    std::shared_ptr<LM::Frontend::AST::Statement> traitDeclaration(bool is_staged = false);
    std::shared_ptr<LM::Frontend::AST::Statement> moduleDeclaration();
    std::shared_ptr<LM::Frontend::AST::Statement> iterStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> unsafeBlock();
    std::shared_ptr<LM::Frontend::AST::Statement> contractStatement();
    std::shared_ptr<LM::Frontend::AST::Statement> stagedStatement();

    // Concurrency parsing helper
    void parseConcurrencyParams(
        std::string& channel,
        std::string& mode,
        std::string& cores,
        std::string& onError,
        std::string& timeout,
        std::string& grace,
        std::string& onTimeout,
        std::string& order
    );

    // Type parsing methods
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseTypeAnnotation();
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseUnionType();
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseBasicType();
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseBraceType();
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseDictionaryType();
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseStructuralType(const std::string& typeName = "");
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseContainerType();
    bool isPrimitiveType(TokenType type);
    bool isKnownTypeName(const std::string& name);
    std::string tokenTypeToString(TokenType type);
    
    bool isIdentifierLike(const Token& token) {
        if (token.lexeme.empty()) return false;
        char first = token.lexeme[0];
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
            return false;
        }
        for (size_t i = 1; i < token.lexeme.size(); ++i) {
            char c = token.lexeme[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) {
                return false;
            }
        }
        return true;
    }

    // Helper functions for improved error messages
    bool isReservedKeyword(TokenType type);
    bool isBuiltInType(TokenType type);
    std::string getIdentifierCategory(const Token& token);
    std::string generateIdentifierError(const std::string& context, const Token& token);
    
    // Function type parsing methods
    std::shared_ptr<LM::Frontend::AST::FunctionTypeAnnotation> parseFunctionTypeAnnotation();
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> parseLegacyFunctionType();
    LM::Frontend::AST::FunctionParameter parseFunctionParameter();
    bool isValidParameterName(const std::string& name);

    // Parsing methods for expressions
    std::shared_ptr<LM::Frontend::AST::Expression> expression();
    std::shared_ptr<LM::Frontend::AST::Expression> assignment();
    std::shared_ptr<LM::Frontend::AST::Expression> logicalOr();
    std::shared_ptr<LM::Frontend::AST::Expression> logicalAnd();
    std::shared_ptr<LM::Frontend::AST::Expression> equality();
    std::shared_ptr<LM::Frontend::AST::Expression> bitwiseOr();
    std::shared_ptr<LM::Frontend::AST::Expression> bitwiseXor();
    std::shared_ptr<LM::Frontend::AST::Expression> bitwiseAnd();
    std::shared_ptr<LM::Frontend::AST::Expression> bitwiseShift();
    std::shared_ptr<LM::Frontend::AST::Expression> comparison();
    std::shared_ptr<LM::Frontend::AST::Expression> term();
    std::shared_ptr<LM::Frontend::AST::Expression> factor();
    std::shared_ptr<LM::Frontend::AST::Expression> power();
    std::shared_ptr<LM::Frontend::AST::Expression> unary();
    std::shared_ptr<LM::Frontend::AST::Expression> call();
    std::shared_ptr<LM::Frontend::AST::Expression> primary();
    std::shared_ptr<LM::Frontend::AST::Expression> finishCall(std::shared_ptr<LM::Frontend::AST::Expression> callee);
    std::shared_ptr<LM::Frontend::AST::LambdaExpr> lambdaExpression();

    // Pattern parsing methods for match statements
    std::shared_ptr<LM::Frontend::AST::Expression> parsePattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseSinglePattern();  // one pattern, no or-pattern
    std::shared_ptr<LM::Frontend::AST::Expression> parseBindingPattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseListPattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseDictPattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseTuplePattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseValPattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseErrPattern();
    std::shared_ptr<LM::Frontend::AST::Expression> parseErrorTypePattern();
    
    // Helper methods for error pattern matching
    std::shared_ptr<LM::Frontend::AST::TypeAnnotation> createTypeAnnotationFromToken(const Token& token);
    bool isErrorType(const std::string& name);
};

} // namespace Frontend
} // namespace LM
#endif // CST_PARSER_H
