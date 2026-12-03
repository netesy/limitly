#ifndef SCANNER_H
#define SCANNER_H

#include <iostream>
#include <string>
#include <variant>
#include <vector>

namespace LM {
namespace Frontend {

enum class TokenType {
    // Group: Delimiters
    LEFT_PAREN,    // (
    RIGHT_PAREN,   // )
    LEFT_BRACE,    // {
    RIGHT_BRACE,   // }
    LEFT_BRACKET,  // [
    RIGHT_BRACKET, // ]
    COMMA,         // ,
    DOT,           // .
    COLON,         // :
    SEMICOLON,     // ;
    QUESTION,      // ?
    SAFE,          // ?.
    ARROW,         // ->
    RANGE,         // ..
    ELLIPSIS,      // ...
    COLON_COLON,   // ::
    UNDERSCORE,    // _

    // Group: Operators
    PLUS,          // +
    PLUS_EQUAL,    // +=
    MINUS,         // -
    MINUS_EQUAL,   // -=
    SLASH,         // /
    SLASH_EQUAL,   // /=
    MODULUS,       // %
    MODULUS_EQUAL, // %=
    STAR,          // *
    STAR_EQUAL,    // *=
    BANG,          // !
    BANG_EQUAL,    // !=
    EQUAL,         // =
    EQUAL_EQUAL,   // ==
    GREATER,       // >
    GREATER_EQUAL, // >=
    LESS,          // <
    LESS_EQUAL,    // <=
    LESS_LESS,     // <<
    LESS_LESS_EQUAL, // <<=
    GREATER_GREATER, // >>
    GREATER_GREATER_EQUAL, // >>=
    AMPERSAND,     // &
    AMPERSAND_EQUAL, // &=
    AMPERSAND_AMPERSAND, // &&
    PIPE,          // |
    PIPE_EQUAL,      // |=
    PIPE_PIPE,     // ||
    CARET,         // ^
    CARET_EQUAL,     // ^=
    TILDE,         // ~
    POWER,         // **

    // Group: Literals
    IDENTIFIER,         // variable/function names
    STRING,             // string literals
    INTERPOLATION,      // interpolation expression within strings (legacy)
    INTERPOLATION_START,// { for starting interpolation
    INTERPOLATION_END,  // } for ending interpolation
    INT_LITERAL,        // integer literals (123, -456)
    HEX_LITERAL,        // hexadecimal literals (0x123)
    FLOAT_LITERAL,      // floating-point literals (1.23, 3.14159)
    SCIENTIFIC_LITERAL, // scientific notation literals (1e9, 2.5e-3)

    // Group: Types
    INT_TYPE,      // int
    INT8_TYPE,     // i8
    INT16_TYPE,    // i16
    INT32_TYPE,    // i32
    INT64_TYPE,    // i64
    INT128_TYPE,   // i128
    UINT_TYPE,     // uint
    UINT8_TYPE,    // u8
    UINT16_TYPE,   // u16
    UINT32_TYPE,   // u32
    UINT64_TYPE,   // u64
    UINT128_TYPE,  // u128
    FLOAT_TYPE,    // float
    FLOAT32_TYPE,  // f32
    FLOAT64_TYPE,  // f64
    D2_TYPE,       // d2
    D4_TYPE,       // d4
    D6_TYPE,       // d6
    DECIMAL_TYPE,  // decimal
    STR_TYPE,      // str
    BOOL_TYPE,     // bool
    USER_TYPE,     // user-defined types
    FUNCTION_TYPE, // function
    // LIST_TYPE, DICT_TYPE, ARRAY_TYPE removed - collection syntax uses [int], {str:int}, (int,str)
    ENUM_TYPE,     // enum
    SUM_TYPE,      //sum type
    UNION_TYPE,    //union type
    OPTION_TYPE,   // option
    RESULT_TYPE,   // result
    ANY_TYPE,      //any type
    NIL_TYPE,      //nil type
    CHANNEL_TYPE,  // channel
    ATOMIC_TYPE,   // atomic

    // Group: Keywords
    AND,        // and
    AS,         // as
    FRAME,      // frame
    FALSE,      // false
    FN,         // fn
    ELIF,       // else if
    ELSE,       // else
    FOR,        // for
    WHILE,      // while
    MATCH,      // match
    IF,         // if
    IN,         // in
    NIL,        // nil
    ENUM,       // enum
    NOT,        // not
    OR,         // or
    DEFAULT,    // default (also produced by standalone _)
    PRINT,      // print
    RETURN,     // return
    SHOW,       // show
    HIDE,       // hide
    SUPER,      // super
    SELF,       // self (canonical; 'this' is no longer a keyword)
    TRUE,       // true
    VAR,        // var
    PARALLEL,   // parallel
    CONCURRENT, // concurrent
    TASK,       // task
    WORKER,     // worker
    BREAK,      // break
    CONTINUE,   // continue
    IMPORT,     // import
    TYPE,       // type
    TRAIT,      // trait
    MIXIN,      // mixin
    EMBED,      // embed
    MODULE,     // module

    CONTRACT,   // contract
    STAGED,     // staged
    UNSAFE,     // unsafe
    ITER,       // iter
    WHERE,      // where
    ERR,        // err
    OK,         // ok
    VAL,        // val (immutable local)
    CONST,      // const (immutable binding, parallel to var)
    FROM,       // from (for `from X import Y`)
    
    // Visibility keywords (only pub/prot — vars/fns are private by default
    // when neither is specified; no explicit 'private' keyword).
    PUB,        // pub
    PROT,       // prot

    // Method / frame modifiers (not visibility).
    // 'data' was removed — traits cover the same ground.
    STATIC,     // static

    // CST Support - Trivia tokens
    WHITESPACE,     // spaces, tabs
    NEWLINE,        // line breaks
    COMMENT_LINE,   // // comments
    COMMENT_BLOCK,  // /* */ comments
    ERROR,          // invalid/unrecognized input
    ILLEGAL,        // Internal illegal token marker

    // Other
    UNDEFINED, // undefined token
    EOF_TOKEN  // end of file token
};

struct Token {
    TokenType type;
    std::string lexeme;
    size_t line;
    size_t start = 0;
    
    // CST enhancements (backward compatible)
    size_t end = 0;                           // End position for precise spans
    std::vector<Token> leadingTrivia;         // Optional trivia attachment
    std::vector<Token> trailingTrivia;        // Optional trivia attachment
    
    // Default constructors for backward compatibility
    Token() : type(TokenType::UNDEFINED), lexeme(""), line(0), start(0), end(0) {}
    
    Token(TokenType t, const std::string& lex, size_t ln, size_t st = 0, size_t en = 0)
        : type(t), lexeme(lex), line(ln), start(st), end(en) {}
    
    Token(TokenType t, const std::string& lex, size_t ln, size_t st, size_t en,
          const std::vector<Token>& leading, const std::vector<Token>& trailing)
        : type(t), lexeme(lex), line(ln), start(st), end(en), 
          leadingTrivia(leading), trailingTrivia(trailing) {}
    
    // Accessor methods for trivia
    const std::vector<Token>& getLeadingTrivia() const { return leadingTrivia; }
    const std::vector<Token>& getTrailingTrivia() const { return trailingTrivia; }
    
    // Method to reconstruct original source text with trivia
    std::string reconstructSource() const {
        std::string result;
        
        // Add leading trivia
        for (const auto& trivia : leadingTrivia) {
            result += trivia.lexeme;
        }
        
        // Add the token itself
        result += lexeme;
        
        // Add trailing trivia
        for (const auto& trivia : trailingTrivia) {
            result += trivia.lexeme;
        }
        
        return result;
    }
};

// Scan mode enumeration for backward compatibility
enum class ScanMode {
    LEGACY,     // No trivia collection (original behavior)
    CST         // Collect and attach trivia to tokens
};

// Configuration for CST trivia preservation
struct CSTConfig {
    bool preserveWhitespace = true;
    bool preserveComments = true;
    bool emitErrorTokens = true;
    bool attachTrivia = false;      // Attach trivia to meaningful tokens
    bool detailedExpressionNodes = false;  // Create detailed CST nodes for complex expressions
};

class Scanner {
public:
    explicit Scanner(const std::string& source, const std::string& filePath = "") 
        : source(normalizeLineEndings(source)), filePath(filePath), start(0), current(0), line(1) {}
    
    // Constructor that takes pre-scanned tokens (for use in string interpolation
    // and template re-parsing). Optional source/filePath let diagnostics on the
    // token stream resolve real file/line/column context: token `start` offsets
    // and `line` fields index into the original normalized source.
    explicit Scanner(const std::vector<Token>& preScannedTokens,
                     const std::string& src = "", const std::string& path = "")
        : source(src),
          filePath(path),
          start(0),
          current(0),
          line(1) {
        tokens = preScannedTokens;  // Assign tokens after initialization
    }
    

    std::vector<Token> scanTokens();
    std::vector<Token> scanTokens(ScanMode mode);  // Enhanced with mode parameter
    void scanToken();
    
    // CST-enhanced methods (purely additive)
    std::vector<Token> scanAllTokens(const CSTConfig& config = {});
    void scanTokenCST(const CSTConfig& config);
    bool isAtEnd() const;

    std::string toString() const;
    char advance();
    char peek() const;
    char peekNext() const;
    char peekPrevious() const;
    std::string tokenTypeToString(TokenType type) const;
    size_t getLine() const { return line; }
    size_t getCurrent() const { return current; }
    std::string getLexeme() const { return source.substr(start, current - start); }
    const std::string& getSource() const { return source; }
    const std::string& getFilePath() const { return filePath; }

    Token getToken();
    Token peekToken() const { return tokens.empty() ? Token{TokenType::EOF_TOKEN, "", line, 0, 0, {}, {}} : tokens[current]; }
    Token previousToken() const { return current > 0 ? tokens[current - 1] : Token{TokenType::EOF_TOKEN, "", line, 0, 0, {}, {}}; }
    Token getNextToken();
    Token getPrevToken();
    
    // Token access methods
    const std::vector<Token>& getTokens() const { return tokens; }
    size_t getCurrentTokenIndex() const { return current; }
    Token getTokenAt(size_t index) const { 
        return index < tokens.size() ? tokens[index] : Token{TokenType::EOF_TOKEN, "", line, 0, 0, {}, {}}; 
    }

private:
    std::string source;
    std::string filePath;
    size_t start;
    size_t current;
    size_t line;
    Token currentToken;
    std::vector<Token> tokens;

    bool inStringInterpolation = false;
    char stringQuoteType = 0;
    
    // CST support
    CSTConfig cstConfig;
    ScanMode scanMode = ScanMode::LEGACY;  // Current scanning mode
    std::vector<Token> triviaBuffer;       // Buffer for collecting trivia before meaningful tokens

    // Helper method to normalize line endings (CRLF -> LF)
    static std::string normalizeLineEndings(const std::string& input);

    void addToken(TokenType type);
    void addToken(TokenType type, const std::string& text);
    bool match(char expected);
    bool isDigit(char c) const;
    bool isAlpha(char c) const;
    bool isAlphaNumeric(char c) const;
    void string();
    void number();
    void identifier();
    void annotation();
    void error(const std::string& message, const std::string& expectedValue = "");
    TokenType checkKeyword(size_t start,
                           size_t length,
                           const std::string &rest,
                           TokenType type) const;
    Token getTokenFromChar(char c);
    
    // CST-specific methods
    void scanWhitespace();
    void scanComment();
    Token createErrorToken(const std::string& message);
    void attachTrivia(Token& token, const CSTConfig& config);
    void collectTrivia(TokenType triviaType);  // Collect trivia into buffer
    void attachTriviaToToken(Token& token);    // Attach buffered trivia to token
};
} // namespace Frontend
} // namespace LM
#endif // SCANNER_H
