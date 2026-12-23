#ifndef AST_H
#define AST_H

#include <memory>
#include <vector>
#include <string>
#include <variant>
#include <optional>
#include <unordered_map>
#include <map>
#include <set>
#include <sstream>
#include <algorithm>
#include <stack>
#include <queue>
#include "scanner.hh"
#include "../backend/types.hh"
#include "../memory/ownership.hh"

namespace LM {
namespace Frontend {

// Forward declarations
namespace AST {
    struct Node;
    struct Expression;
    struct Statement;
    struct Program;
    struct ErrorExpr;
    struct BinaryExpr;
    struct UnaryExpr;
    struct LiteralExpr;
    struct VariableExpr;
    struct ThisExpr;
    struct SuperExpr;
    struct CallExpr;
    struct CallClosureExpr;
    struct CastExpr;
    struct AssignExpr;
    struct GroupingExpr;
    struct IndexExpr;
    struct MemberExpr;
    struct ListExpr;
    struct DictExpr;
    struct ObjectLiteralExpr;
    struct FrameInstantiationExpr;
    struct RangeExpr;
    struct ExprStatement;
    struct VarDeclaration;
    struct DestructuringDeclaration;
    struct FunctionDeclaration;
    struct BlockStatement;
    struct IfStatement;
    struct ForStatement;
    struct WhileStatement;
    struct IterStatement;
    struct ReturnStatement;
    struct BreakStatement;
    struct ContinueStatement;
    struct HandleClause;
    struct ParallelStatement;
    struct ConcurrentStatement;
    struct TaskStatement;
    struct WorkerStatement;
    struct ImportStatement;
    struct FallibleExpr;
    struct ErrorConstructExpr;
    struct OkConstructExpr;
    struct SomeConstructExpr;
    struct NoneConstructExpr;
    struct EnumDeclaration;
    struct MatchStatement;
    struct MatchCase;
    struct TypePatternExpr;
    struct BindingPatternExpr;
    struct ListPatternExpr;
    struct DictPatternExpr;
    struct TuplePatternExpr;
    struct TupleExpr;
    struct ValPatternExpr;
    struct ErrPatternExpr;
    struct ErrorTypePatternExpr;
    struct LambdaExpr;
    struct TypeAnnotation;
    struct FunctionTypeAnnotation;
    struct StructuralTypeField;
    struct TypeLiteralExpr;
    struct TypeDeclaration;
    struct TraitDeclaration;
    struct MixinDeclaration;
    struct EmbedStatement;
    struct FrameDeclaration;
    struct FrameField;
    struct FrameMethod;
    struct ModuleDeclaration;
    struct UnsafeStatement;
    struct ContractStatement;
    struct StagedBlockStatement;
    struct StagedExpr;
    struct StagedParam;
    struct StagedStatement;
    
    // Channel operation nodes
    struct ChannelOfferExpr;
    struct ChannelPollExpr;
    struct ChannelSendExpr;
    struct ChannelRecvExpr;
    
    // Memory operation nodes (inserted by type checker)
    struct MakeLinearExpr;
    struct MakeRefExpr;
    struct MoveExpr;
    struct DropExpr;
    struct TypedHoleExpr;
}

// AST Node definitions
namespace AST {
    // Visibility levels for module-level declarations and class members
    enum class VisibilityLevel {
        Private,    // Default - no keyword
        Protected,  // prot
        Public,     // pub
        Const       // const (read-only public)
    };

    inline std::string visibilityToString(VisibilityLevel level) {
        switch (level) {
            case VisibilityLevel::Private: return "private";
            case VisibilityLevel::Protected: return "protected";
            case VisibilityLevel::Public: return "public";
            case VisibilityLevel::Const: return "const";
            default: return "unknown";
        }
    }

    // Memory ownership and lifetime information
    struct MemoryInfo {
        mutable Memory::Identity semantic_id = 0;
        std::size_t region_id = 0;           // Which memory region owns this value
        std::size_t generation = 0;          // Generation for reference validity
        bool is_linear = false;              // Is this a linear (move-only) type
        bool is_moved = false;               // Has this linear value been moved
        bool is_reference = false;           // Is this a reference to a linear type
        std::string target_linear_var;       // For references: which linear var do we reference
        int creation_scope = 0;              // Scope level where this was created
        bool needs_drop = false;             // Does this need explicit cleanup
        
        MemoryInfo() = default;
        MemoryInfo(std::size_t rid, std::size_t gen, bool linear = false) 
            : region_id(rid), generation(gen), is_linear(linear) {}
    };

    // Base node type
    struct Node : public std::enable_shared_from_this<Node> {
        int line;
        
        // Inferred type after type checking (null before type checking)
        // For strictly statically typed language, all nodes should have type info
        mutable TypePtr inferred_type = nullptr;
        
        // Memory safety information (set by type checker)
        mutable MemoryInfo memory_info;
        
        virtual ~Node() = default;
    };

    // Base expression type
    struct Expression : public Node {
        // inferred_type is inherited from Node
        
        virtual ~Expression() = default;
    };

    // Error expression for graceful error recovery
    struct ErrorExpr : public Expression {
        std::string message;
        int line = 0;
        int column = 0;
        int endColumn = 0;
        std::string lexeme;
    };

    // Base statement type
    struct Statement : public Node {
        std::vector<LM::Frontend::Token> annotations;
        // Module/frame-level visibility. Default private per language.md §3.3.2
        // (no explicit 'private' keyword — vars/fns are private when neither
        // pub nor prot is specified).
        VisibilityLevel visibility = VisibilityLevel::Private;
        bool hasExplicitVisibility = false;

        // inferred_type is inherited from Node
        // For statements, this typically represents the type of value produced by the statement
        // (e.g., return type for return statements, declaration type for var declarations)

        virtual ~Statement() = default;
    };

    // Type annotation structure - forward declaration
    struct TypeAnnotation;
    
    // Field in a structural type
    struct StructuralTypeField {
        std::string name;
        std::shared_ptr<TypeAnnotation> type;
    };
    
    // Function parameter for function type annotations
    struct FunctionParameter {
        std::string name;                                      // Parameter name (optional)
        std::shared_ptr<TypeAnnotation> type;                  // Parameter type
        bool hasDefaultValue = false;                          // Whether parameter has default value
        
        FunctionParameter() = default;
        FunctionParameter(const std::string& n, std::shared_ptr<TypeAnnotation> t) 
            : name(n), type(t) {}
        FunctionParameter(std::shared_ptr<TypeAnnotation> t) 
            : type(t) {}
    };

    // Type annotation structure
    struct TypeAnnotation {
        virtual ~TypeAnnotation() = default;                  // Make polymorphic for dynamic_cast
        
        std::string typeName;                                  // The name of the type (e.g., "int", "str", "Person")
        bool isOptional = false;                               // Whether this is an optional type (e.g., int?)
        bool isPrimitive = false;                              // Whether this is a primitive type (e.g., int, str, bool)
        bool isUserDefined = false;                            // Whether this is a user-defined type (e.g., Person, Vehicle)
        bool isStructural = false;                             // Whether this is a structural type (e.g., { name: str, age: int })
        bool isUnion = false;                                  // Whether this is a union type (e.g., int | str)
        bool isIntersection = false;                           // Whether this is an intersection type (e.g., HasName and HasAge)
        bool isList = false;                                   // Whether this is a list type (e.g., [int], ListOfString)
        bool isDict = false;                                   // Whether this is a dictionary type (e.g., {str: int}, DictOfStrToInt)
        bool isFunction = false;                               // Whether this is a function type
        bool isTuple = false;
        bool isDeferred = false;                                  // Whether this is a tuple type (e.g., (int, str))
        bool isRefined = false;                                // Whether this is a refined type (e.g., int where value > 0)
        bool hasRest = false;                                  // Whether this structural type has a rest parameter (...)
        
        std::string baseRecord = "";                           // Name of the base record for extensible records
        std::vector<std::string> baseRecords;                  // Multiple base records for extensible records
        
        // Enhanced function type support
        std::vector<FunctionParameter> functionParameters;              // Named function parameters with types
        std::vector<std::shared_ptr<TypeAnnotation>> functionParams;    // Legacy function parameters (for backward compatibility)
        std::vector<std::shared_ptr<TypeAnnotation>> unionTypes;        // Types in a union (e.g., int | str)
        std::vector<std::shared_ptr<TypeAnnotation>> tupleTypes;        // Types in a tuple (e.g., (int, str))
        std::vector<std::shared_ptr<TypeAnnotation>> associatedTypes;   // Associated types for type constructors (e.g., Success(str))
        std::vector<StructuralTypeField> structuralFields;              // Fields in a structural type
        
        std::shared_ptr<Expression> refinementCondition = nullptr;      // For refined types (e.g., int where value > 0)
        int line = 0;                                                    // Source line of the annotation's first token
        std::shared_ptr<TypeAnnotation> returnType = nullptr;           // Return type for function types
        std::shared_ptr<TypeAnnotation> elementType = nullptr;          // Element type for list types (e.g., [int])
        std::shared_ptr<TypeAnnotation> keyType = nullptr;              // Key type for dictionary types (e.g., {str: int})
        std::shared_ptr<TypeAnnotation> valueType = nullptr;            // Value type for dictionary types (e.g., {str: int})
        
        // Error handling support
        bool isFallible = false;                                         // Whether this type can fail (Type?)
        std::vector<std::string> errorTypes;                             // Specific error types (Type?Error1, Error2)

        // Stage-0 type constructor call (e.g., `nullable(int)` in a type position).
        // Resolved by the staged evaluator to a concrete type during type checking.
        bool isStagedCall = false;
        std::string stagedCallName;                                      // staged fn name
        std::vector<std::shared_ptr<TypeAnnotation>> stagedCallArgs;     // type arguments
        // A literal value supplied as a staged-call argument in type position, e.g.
        // `vector(8, int)`. Type annotations cannot carry constants, so the expression
        // is kept here and folded into the staged environment as a value parameter.
        std::shared_ptr<Expression> stagedCallValueArg = nullptr;
    };

    // Type-as-value expression: `type { field: T, ... }` or `T | nil` inside a staged fn
    // body whose return annotation is `type`. Evaluated at stage 0; carries the resolved
    // type after folding. Never reaches codegen outside a staged context.
    struct TypeLiteralExpr : public Expression {
        std::shared_ptr<TypeAnnotation> annotation;
        TypePtr resolvedType = nullptr;                                  // filled by the staged fold
    };

    // Function type annotation with specific signature (e.g., fn(a: int, b: str): bool)
    struct FunctionTypeAnnotation : public TypeAnnotation {
        std::vector<FunctionParameter> parameters;                       // Named parameters with types
        std::shared_ptr<TypeAnnotation> returnType;                      // Return type
        bool isVariadic = false;                                         // Whether function accepts variable arguments
        
        FunctionTypeAnnotation() {
            typeName = "function";
            isFunction = true;
        }
        
        // Helper methods
        size_t getParameterCount() const { return parameters.size(); }
        
        bool hasNamedParameters() const {
            return std::any_of(parameters.begin(), parameters.end(),
                             [](const FunctionParameter& param) { return !param.name.empty(); });
        }
        
        std::vector<TypePtr> getParameterTypes() const;  // Convert to TypePtr vector
        
        // Type compatibility checking
        bool isCompatibleWith(const FunctionTypeAnnotation& other) const;
        
        // String representation
        std::string toString() const;
    };

    // Program - the root of our AST
    struct Program : public Node {
        std::shared_ptr<Memory::SemanticFacts> ownership_facts;
        std::vector<std::shared_ptr<Statement>> statements;
        
        // Map of imported symbols: "alias.name" or "name" -> original function/frame declaration
        std::unordered_map<std::string, std::shared_ptr<Statement>> imported_symbols;
    };

    // Binary expression (e.g., a + b, x == y)
    struct BinaryExpr : public Expression {
        std::shared_ptr<Expression> left;
        LM::Frontend::TokenType op;
        std::shared_ptr<Expression> right;
    };

    // Unary expression (e.g., !x, -y)
    struct UnaryExpr : public Expression {
        LM::Frontend::TokenType op;
        std::shared_ptr<Expression> right;
    };

    // Interpolated string expression (e.g., "Hello, {name}!")
    struct InterpolatedStringExpr : public Expression {
        // Each part is either a string literal or an expression
        std::vector<std::variant<std::string, std::shared_ptr<Expression>>> parts;
        
        // Add a string part
        void addStringPart(const std::string& str) {
            parts.push_back(str);
        }
        
        // Add an expression part
        void addExpressionPart(std::shared_ptr<Expression> expr) {
            parts.push_back(expr);
        }
    };

    // Literal values (numbers, strings, booleans, nil)
    struct LiteralExpr : public Expression {
        std::variant<std::string, bool, std::nullptr_t> value;
        LM::Frontend::TokenType literalType = LM::Frontend::TokenType::STRING; // Store the original token type for type inference
    };

    // Variable reference
    struct VariableExpr : public Expression {
        std::string name;
    };

    // 'self' reference in methods
    struct ThisExpr : public Expression {
        // No additional fields needed, just represents 'self'
    };

    // 'super' reference for parent class access
    struct SuperExpr : public Expression {
        // No additional fields needed, just represents 'super'
    };

    // Function call
    struct CallExpr : public Expression {
        std::shared_ptr<Expression> callee;
        std::vector<std::shared_ptr<Expression>> arguments;
        std::unordered_map<std::string, std::shared_ptr<Expression>> namedArgs;
        std::vector<std::pair<size_t, size_t>> argumentSpans;
        std::unordered_map<std::string, std::pair<size_t, size_t>> namedArgumentSpans;
        // When set, the call was folded to a compile-time constant (e.g. a staged fn
        // call). The generator emits this literal instead of a runtime call.
        std::shared_ptr<Expression> foldedConst = nullptr;
    };

    // Closure call (for calling closure variables)
    struct CallClosureExpr : public Expression {
        std::shared_ptr<Expression> closure;  // The closure expression to call
        std::vector<std::shared_ptr<Expression>> arguments;
        std::unordered_map<std::string, std::shared_ptr<Expression>> namedArgs;
    };

    // Cast expression (e.g., x as int)
    struct CastExpr : public Expression {
        std::shared_ptr<Expression> expression;
        std::shared_ptr<TypeAnnotation> targetType;
    };

    // Assignment expression
    struct AssignExpr : public Expression {
        std::string name;
    // For member or index assignment
    std::shared_ptr<Expression> object;
    std::optional<std::string> member; // for member assignment
    std::shared_ptr<Expression> index; // for index assignment


        std::shared_ptr<Expression> value;
        // Source span (character offsets) for the assigned value, when available.
        size_t valueStart = 0;
        size_t valueEnd = 0;
        LM::Frontend::TokenType op = LM::Frontend::TokenType::EQUAL; // Default is simple assignment, but can be +=, -=, etc.
    };

    // Grouping expression (parenthesized expressions)
    struct GroupingExpr : public Expression {
        std::shared_ptr<Expression> expression;
    };

    // Array/list indexing (arr[idx])
    struct IndexExpr : public Expression {
        std::shared_ptr<Expression> object;
        std::shared_ptr<Expression> index;
    };

    // Member access (obj.member or obj?.member)
    struct MemberExpr : public Expression {
        std::shared_ptr<Expression> object;
        std::string name;
        bool isSafeAccess = false;
    };

    // List literal [1, 2, 3]
    struct ListExpr : public Expression {
        std::vector<std::shared_ptr<Expression>> elements;
    };

    // Tuple literal (1, 2, 3)
    struct TupleExpr : public Expression {
        std::vector<std::shared_ptr<Expression>> elements;
    };

    // Dictionary literal {'a': 1, 'b': 2}
    struct DictExpr : public Expression {
        std::vector<std::pair<std::shared_ptr<Expression>, std::shared_ptr<Expression>>> entries;
    };
    
    // Object literal with constructor name (e.g., Some { kind: "Some", value: 42 })
    struct ObjectLiteralExpr : public Expression {
        std::string constructorName;
        std::unordered_map<std::string, std::shared_ptr<Expression>> properties;
    };
    
    // Frame instantiation expression (e.g., Point() or Point(x=1, y=2))
    struct FrameInstantiationExpr : public Expression {
        std::string frameName;
        std::vector<std::shared_ptr<Expression>> positionalArgs;  // For positional arguments
        std::unordered_map<std::string, std::shared_ptr<Expression>> namedArgs;  // For named arguments (field=value)
    };
    
    // Range expression (e.g., 1..10)
    struct RangeExpr : public Expression {
        std::shared_ptr<Expression> start;
        std::shared_ptr<Expression> end;
        std::shared_ptr<Expression> step; // Optional step value
        bool inclusive; // Whether the range includes the step value
    };

    // Expression statement
    struct ExprStatement : public Statement {
        std::shared_ptr<Expression> expression;
    };

    // Variable declaration
    struct VarDeclaration : public Statement {
        std::string name;
        std::optional<std::shared_ptr<TypeAnnotation>> type;
        std::shared_ptr<Expression> initializer;

        // Module-level visibility (for module-level variables)
        VisibilityLevel visibility = VisibilityLevel::Private;  // Default to private
        bool isStatic = false;                                  // For static variables
        bool isConst = false;                                   // True for const/val bindings (immutable after init)
        bool gpuShared = false;                                 // True for `gpu.shared` workgroup-local bindings
    };

    // Destructuring assignment (e.g., var (x, y, z) = tuple)
    struct DestructuringDeclaration : public Statement {
        std::vector<std::string> names;  // Variable names to destructure into
        std::shared_ptr<Expression> initializer;  // The tuple/array expression to destructure
        bool isTuple = true;  // Whether destructuring a tuple (true) or array (false)
    };

    // GPU shader stage for `gpu task|vertex|pixel|mesh` declarations.
    enum class GpuStage : uint8_t { None, Task, Vertex, Pixel, Mesh };

    // Function declaration
    struct FunctionDeclaration : public Statement {
        std::string name;
        std::vector<std::pair<std::string, std::shared_ptr<TypeAnnotation>>> params;
        std::vector<std::pair<std::string, std::pair<std::shared_ptr<TypeAnnotation>, std::shared_ptr<Expression>>>> optionalParams;
        std::optional<std::shared_ptr<TypeAnnotation>> returnType;
        std::shared_ptr<BlockStatement> body;
        std::vector<std::string> genericParams;
        bool throws = false;
        
        // Effect tracking: inferred purity (no observable side effects).
        bool isPure = false;
        // Named effects (e.g. "io", "mutates", "allocates", "concurrency",
        // "unsafe", "nondeterministic"). Empty for pure functions.
        std::vector<std::string> effects;
        // Capabilities required by this function (e.g. "filesystem", "network").
        std::vector<std::string> capabilities;
        
        // GPU stage metadata (GpuStage::None for ordinary functions).
        GpuStage gpuStage = GpuStage::None;
        std::vector<std::shared_ptr<Expression>> gpuThreads;      // threads(x, y, z)
        std::shared_ptr<Expression> gpuMaxVertices;               // limits(vertices = n)
        std::shared_ptr<Expression> gpuMaxPrimitives;             // limits(primitives = m)
        
        // Error type annotations for function signature
        bool canFail = false;                                    // Whether function can return errors
        std::vector<std::string> declaredErrorTypes;             // Specific error types function can return
        
        // Module-level visibility (for module-level functions)
        VisibilityLevel visibility = VisibilityLevel::Private;  // Default to private
        bool isStatic = false;                                  // For static functions
        bool isStaged = false;                                  // For staged functions
        std::vector<bool> stagedParams;                         // For staged parameters
        bool isGenericTemplate = false;                         // True when any param has type `type`/`enum`/`frame`
        bool isGenerated = false;                               // Synthesized monomorphized instance
        std::vector<LM::Frontend::Token> templateTokens;        // Tokens from '(' through '}'
    };

    // Block statement (sequence of statements)
    struct BlockStatement : public Statement {
        std::vector<std::shared_ptr<Statement>> statements;
    };

    // If statement
    struct IfStatement : public Statement {
        std::shared_ptr<Expression> condition;
        std::shared_ptr<Statement> thenBranch;
        std::shared_ptr<Statement> elseBranch;
        // Set by the type checker when the condition folds to a compile-time
        // constant: 1 = always true, 0 = always false, -1 = runtime condition.
        // The LIR generator emits only the live branch so dead platform
        // dispatch arms never reach the backend.
        int const_branch = -1;
    };

    // For statement
    struct ForStatement : public Statement {
        // Traditional C-style for loop: for (var i = 0; i < 5; i++)
        std::shared_ptr<Statement> initializer;
        std::shared_ptr<Expression> condition;
        std::shared_ptr<Expression> increment;
        std::shared_ptr<Statement> body;
    };

    // While statement
    struct WhileStatement : public Statement {
        std::shared_ptr<Expression> condition;
        std::shared_ptr<Statement> body;
    };

    // Break statement
    struct BreakStatement : public Statement {};

    // Continue statement
    struct ContinueStatement : public Statement {};

    // Return statement
    struct ReturnStatement : public Statement {
        std::shared_ptr<Expression> value;
    };

    // A compile-time proof that a parallel iterator owns an exclusive,
    // half-open portion of a linear collection.  This is frontend metadata;
    // backends consume it but must not invent their own capability model.
    struct ParallelSliceCapability {
        std::string collection;
        std::string index_variable;
        int64_t begin = 0;
        int64_t end = 0;
        bool mutable_access = false;
        TypePtr capability_type;
    };

    // Concurrency constructs
    struct ParallelStatement : public Statement {
        std::string cores;     // Number of cores to use (or "auto")
        std::string timeout;   // Timeout duration
        std::string grace;     // Grace period for cleanup
        std::string on_error;  // Error handling strategy (Stop, Continue, Partial)
        std::shared_ptr<BlockStatement> body;
        std::vector<ParallelSliceCapability> slice_capabilities;
    };

    struct ConcurrentStatement : public Statement {
        std::string channel;  // Channel name for communication
        std::string channelParam; // Parameter name for channel (e.g., "ch" in "ch=counts")
        std::string mode;     // Execution mode (batch, stream)
        std::string cores;    // Number of cores to use (or "auto")
        std::string onError;  // Error handling strategy
        std::string timeout;  // Timeout duration
        std::string on_error;  // Error handling strategy (Stop, Continue, Partial)
        std::string grace;    // Grace period for cleanup
        std::string onTimeout; // Action on timeout
        std::string order = "Strict"; // Task commit order: Strict, Window(k), or Unordered
        std::shared_ptr<BlockStatement> body;
    };

    // Concurrent task statement - for I/O-bound event processing with channels
    struct TaskStatement : public Statement {
        std::string loopVar;
        std::shared_ptr<Expression> iterable;
        std::shared_ptr<BlockStatement> body;
        std::string task_function_name; // Name of the compiled task function
        
        // Channel information for this task (concurrent only)
        std::string channel_param; // Channel parameter name (e.g., "ch")
    };

    // Worker statement inside a concurrent block
    struct WorkerStatement : public Statement {
        std::string param;
        std::string paramName; // Name of the parameter variable
        std::shared_ptr<Expression> iterable; // Source iterable (array, channel, etc.)
        std::shared_ptr<BlockStatement> body;
        std::string worker_function_name; // Generated function name for LIR
        std::string channel_param; // Channel parameter name (e.g., "ch" in "ch=counts")
    };

    // Channel offer expression - non-blocking send
    struct ChannelOfferExpr : public Expression {
        std::shared_ptr<Expression> value;          // value being sent
        std::shared_ptr<Expression> channel;        // channel expression
    };

    // Channel poll expression - non-blocking receive
    struct ChannelPollExpr : public Expression {
        std::shared_ptr<Expression> channel;        // channel expression
        std::string target;                       // variable to assign
    };

    // Channel send expression - blocking send
    struct ChannelSendExpr : public Expression {
        std::shared_ptr<Expression> value;          // value being sent
        std::shared_ptr<Expression> channel;        // channel expression
    };

    // Channel receive expression - blocking receive
    struct ChannelRecvExpr : public Expression {
        std::shared_ptr<Expression> channel;        // channel expression
        std::string target;                       // variable to assign
    };

    // Import statement filter type
    enum class ImportFilterType {
        Show,
        Hide
    };

    // Import statement filter
    struct ImportFilter {
        ImportFilterType type;
        std::vector<std::string> identifiers;
        std::map<std::string, std::string> renames;
    };

    // Import statement
    struct ImportStatement : public Statement {
        std::string modulePath;
        bool isStringLiteralPath = false;
        std::optional<std::string> alias;
        std::optional<ImportFilter> filter;
        std::optional<std::string> fromLibrary;  // `from "..."` for c: scheme
    };

    // Enum declaration
    struct EnumDeclaration : public Statement {
        std::string name;
        std::vector<std::pair<std::string, std::vector<std::shared_ptr<TypeAnnotation>>>> variants;
    };

    // Pattern matching
    struct BindingPatternExpr;
    struct ListPatternExpr;
    struct OrPatternExpr;  // forward-declare

    struct MatchCase {
        std::shared_ptr<Expression> pattern;
        std::shared_ptr<Expression> guard;
        std::shared_ptr<Statement> body;
    };

    struct MatchStatement : public Statement {
        std::shared_ptr<Expression> value;
        std::vector<MatchCase> cases;
    };

    // Type pattern in a match statement
    struct TypePatternExpr : public Expression {
        std::shared_ptr<TypeAnnotation> type;
    };

    // Or-pattern: A | B | C — matches if any of the inner patterns matches.
    struct OrPatternExpr : public Expression {
        std::vector<std::shared_ptr<Expression>> patterns;
    };

    // Binding pattern in a match statement (e.g., Some(x))
    struct BindingPatternExpr : public Expression {
        std::string typeName;
        std::vector<std::shared_ptr<Expression>> patterns;
    };

    // List pattern in a match statement (e.g., [x, ...xs])
    struct ListPatternExpr : public Expression {
        std::vector<std::shared_ptr<Expression>> elements;
        std::optional<std::string> restElement;
    };

    // Dictionary/Record destructuring pattern (e.g., {name, age} or {name: x, age: y})
    struct DictPatternExpr : public Expression {
        struct Field {
            std::string key;
            std::shared_ptr<Expression> pattern; // If empty, use key as binding name
        };
        std::vector<Field> fields;
        bool hasRestElement = false;
        std::optional<std::string> restBinding;
    };

    // Tuple destructuring pattern (e.g., (x, y, z))
    struct TuplePatternExpr : public Expression {
        std::vector<std::shared_ptr<Expression>> elements;
    };

    // Error pattern matching expressions
    
    // Success value pattern (val identifier)
    struct ValPatternExpr : public Expression {
        std::string variableName;
    };

    // Error pattern (err identifier)
    struct ErrPatternExpr : public Expression {
        std::string variableName;
        std::optional<std::string> errorType;  // Optional specific error type
    };

    // Specific error type pattern (ErrorType or ErrorType(params))
    struct ErrorTypePatternExpr : public Expression {
        std::string errorType;
        std::vector<std::string> parameterNames;  // For extracting error parameters
    };
    
    // Type declaration (type aliases)
    struct TypeDeclaration : public Statement {
        std::string name;
        std::shared_ptr<TypeAnnotation> type;
    };
    
    // Trait declaration
    struct TraitDeclaration : public Statement {
        std::string name;
        std::vector<std::shared_ptr<FunctionDeclaration>> methods;
        std::vector<std::string> extends;  // Trait inheritance
        bool isOpen = false;
        struct TemplateParam {
            std::string name;
            std::shared_ptr<TypeAnnotation> bound;
        };
        bool isStaged = false;
        bool isGenerated = false;
        std::vector<TemplateParam> templateParams;
        std::vector<LM::Frontend::Token> templateBodyTokens;
        
        // JIT Focus: Dynamic dispatch info
        std::vector<std::string> method_names;
    };
    
    // Frame field with visibility and default values
    struct FrameField {
        std::string name;
        std::shared_ptr<TypeAnnotation> type;
        VisibilityLevel visibility;
        std::shared_ptr<Expression> defaultValue;  // Optional default value
        bool isConst = false;                      // True for const/val fields (immutable after init)
        int line = 0;                              // Source line number

        FrameField() : visibility(VisibilityLevel::Private), defaultValue(nullptr), isConst(false), line(0) {}
        FrameField(const std::string& n, std::shared_ptr<TypeAnnotation> t,
                   VisibilityLevel v = VisibilityLevel::Private, int l = 0)
            : name(n), type(t), visibility(v), defaultValue(nullptr), isConst(false), line(l) {}
    };

    // Frame method with visibility
    struct FrameMethod : public Statement {
        std::string name;
        std::shared_ptr<TypeAnnotation> returnType;
        std::vector<std::pair<std::string, std::shared_ptr<TypeAnnotation>>> parameters;
        std::vector<std::pair<std::string, std::pair<std::shared_ptr<TypeAnnotation>, std::shared_ptr<Expression>>>> optionalParams;
        VisibilityLevel visibility;
        std::shared_ptr<BlockStatement> body;
        bool isInit = false;  // Special marker for init() method
        bool isDeinit = false;  // Special marker for deinit() method
        bool isStatic = false;   // Static method (no self binding)
        bool isGenericTemplate = false;
        bool isPure = false;      // inferred purity
        std::vector<std::string> effects;
        std::vector<std::string> capabilities;
        bool isGenerated = false;
        std::vector<LM::Frontend::Token> templateTokens;

        FrameMethod() : visibility(VisibilityLevel::Private), body(nullptr), isInit(false), isDeinit(false),
                        isStatic(false) {}
    };

    // Mixin declaration - reusable blocks of state fields & default methods
    struct MixinDeclaration : public Statement {
        std::string name;
        std::vector<std::shared_ptr<FrameField>> fields;
        std::vector<std::shared_ptr<FrameMethod>> methods;
    };

    // Anonymous field embedding statement
    struct EmbedStatement : public Statement {
        std::string typeName;
    };

    // Frame declaration - modern OOP construct.
    struct FrameDeclaration : public Statement {
        std::string name;
        std::vector<std::shared_ptr<FrameField>> fields;
        std::vector<std::shared_ptr<FrameMethod>> methods;
        std::vector<std::string> implements;  // Trait names this frame implements
        std::vector<std::shared_ptr<TypeAnnotation>> implementsAnnotations; // Staged trait applications (e.g. Iterator(int))
        std::vector<std::shared_ptr<EmbedStatement>> embeds; // Embedded components
        std::vector<std::string> mixins;       // Mixins injected into frame
        std::shared_ptr<FrameMethod> init;    // Optional init() method
        std::shared_ptr<FrameMethod> deinit;  // Optional deinit() method

        // --- staged frame template (roadmaps.md item 1b) ---
        // `staged frame Name(T: type) { ... }` declares a template, not a frame. The parser
        // keeps the raw body tokens; the type checker substitutes type arguments for the
        // meta-parameters and re-parses them into a plain FrameDeclaration (isGenerated),
        // which every downstream consumer treats exactly like a hand-written frame.
        struct TemplateParam {
            std::string name;                          // meta-parameter name (e.g. "T")
            std::shared_ptr<TypeAnnotation> bound;     // kind bound: `type` / `enum` / `frame`
        };
        bool isStaged = false;                         // template declaration (skipped by codegen)
        bool isGenerated = false;                      // synthesized instance; body already checked
        std::vector<TemplateParam> templateParams;
        std::vector<LM::Frontend::Token> templateBodyTokens;  // body tokens between the braces

        FrameDeclaration() : init(nullptr), deinit(nullptr) {}
    };
    
    // Module declaration
    struct ModuleDeclaration : public Statement {
        std::string name;
        std::vector<std::shared_ptr<Statement>> publicMembers;
        std::vector<std::shared_ptr<Statement>> protectedMembers;
        std::vector<std::shared_ptr<Statement>> privateMembers;
    };
    
    // Iter statement (for modern iteration)
    struct IterStatement : public Statement {
        std::vector<std::string> loopVars;
        std::shared_ptr<Expression> iterable;
        std::shared_ptr<Statement> body;
    };
    
    // Unsafe block
    struct UnsafeStatement : public Statement {
        std::shared_ptr<BlockStatement> body;
    };
    
    enum class ContractVerificationState {
        RuntimeRequired,
        StaticallyProven,
        Counterexample,
        UnsupportedOrUnknown
    };

    // Contract statement
    struct ContractStatement : public Statement {
        std::shared_ptr<Expression> condition;
        std::shared_ptr<Expression> message;
        ContractVerificationState verification_state = ContractVerificationState::RuntimeRequired;
    };
    
    // Staged AST nodes
    struct StagedBlockStatement : public Statement {
        std::shared_ptr<BlockStatement> body;
    };

    struct StagedExpr : public Expression {
        std::shared_ptr<Expression> expression;
        std::shared_ptr<BlockStatement> block;
        // Set by the stream_fusion pass when it rewrites a `.iter().map(...).fold(...)`
        // pipeline into a synthesized while-loop block. The LIR generator uses this
        // marker to emit ListIndex with a bound-proven hint (`imm & 0x1`), letting
        // the Fyra backend lower a straight-line, vectorizable loop body instead of
        // the safety CFG. Hand-written `staged { ... }` blocks leave it false and
        // keep the checked path unchanged.
        bool synthesized = false;
    };

    struct StagedParam {
        std::string name;
        std::shared_ptr<TypeAnnotation> type;
        bool isStaged = true;
    };

    struct StagedStatement : public Statement {
        std::shared_ptr<Statement> declaration;
        std::shared_ptr<BlockStatement> block;
        std::shared_ptr<Expression> expression;
    };

    // Error handling expressions
    
    // Fallible expression with ? operator
    struct FallibleExpr : public Expression {
        std::shared_ptr<Expression> expression;
        std::shared_ptr<Statement> elseHandler;  // Optional else block
        std::string elseVariable;                // Optional error variable name
    };

    // Error construction expression (err() calls)
    struct ErrorConstructExpr : public Expression {
        std::string errorType;                   // Error type name (inferred for diagnostics)
        std::vector<std::shared_ptr<Expression>> arguments;  // Constructor arguments (legacy)
        // `err(<expr>)` value form: the evaluated expression becomes the error
        // union's payload verbatim -- typically an `Error(...)`/`BindError(...)`
        // frame construction or an already-bound error value for propagation.
        std::shared_ptr<Expression> payload;
    };

    // Success value construction (ok() calls)
    struct OkConstructExpr : public Expression {
        std::shared_ptr<Expression> value;
    };

    // Option type construction expressions
    struct SomeConstructExpr : public Expression {
        std::shared_ptr<Expression> value;
    };

    struct NoneConstructExpr : public Expression {
        // None takes no arguments, but may have type annotation context
    };

    // Lambda expression (e.g., fn(x, y) {x + y})
    struct LambdaExpr : public Expression {
        std::vector<std::pair<std::string, std::shared_ptr<TypeAnnotation>>> params;
        std::shared_ptr<BlockStatement> body;  // Block body
        std::optional<std::shared_ptr<TypeAnnotation>> returnType;
        
        // Captured variables (determined during analysis)
        std::vector<std::string> capturedVars;
    };
    
    // Memory operation expressions (inserted by type checker)
    
    // Create a linear (move-only) value
    struct MakeLinearExpr : public Expression {
        std::shared_ptr<Expression> value;      // The value to make linear
        std::size_t region_id;                  // Target memory region
        std::size_t generation;                 // Initial generation
        
        MakeLinearExpr(std::shared_ptr<Expression> val, std::size_t rid, std::size_t gen)
            : value(val), region_id(rid), generation(gen) {}
    };
    
    // Create a reference to a linear value
    struct MakeRefExpr : public Expression {
        std::string target_var;                 // Name of linear variable to reference
        bool is_mutable;                        // Is this a mutable reference
        std::size_t creation_scope;             // Scope level where reference is created
        
        MakeRefExpr(const std::string& target, bool mutable_ref, std::size_t scope)
            : target_var(target), is_mutable(mutable_ref), creation_scope(scope) {}
    };
    
    // Move a linear value (invalidates original)
    struct MoveExpr : public Expression {
        std::shared_ptr<Expression> value;      // The linear value to move
        std::string source_var;                 // Name of source variable (for tracking)
        
        MoveExpr(std::shared_ptr<Expression> val, const std::string& src)
            : value(val), source_var(src) {}
    };
    
    // Explicitly drop a linear value
    struct DropExpr : public Expression {
        std::shared_ptr<Expression> value;      // The linear value to drop
        std::string target_var;                 // Name of variable being dropped
        
        DropExpr(std::shared_ptr<Expression> val, const std::string& target)
            : value(val), target_var(target) {}
    };

    // Typed hole expression (e.g. ? or _ or ?hole)
    struct TypedHoleExpr : public Expression {
        std::string name;
        TypePtr expected_type = nullptr;
        std::vector<std::pair<std::string, TypePtr>> lexical_bindings;
    };

}

// FunctionTypeAnnotation method implementations
namespace AST {
    inline std::vector<TypePtr> FunctionTypeAnnotation::getParameterTypes() const {
        std::vector<TypePtr> types;
        for (const auto& param : parameters) {
            if (param.type) {
                // This would need to be converted from AST::TypeAnnotation to TypePtr
                // For now, we'll return empty vector as this requires TypeSystem integration
            }
        }
        return types; // Placeholder - needs TypeSystem integration
    }

    inline bool FunctionTypeAnnotation::isCompatibleWith(const FunctionTypeAnnotation& other) const {
        // Check parameter count
        if (parameters.size() != other.parameters.size()) {
            return false;
        }
        
        // For now, do basic comparison - full implementation needs TypeSystem
        for (size_t i = 0; i < parameters.size(); ++i) {
            if (!parameters[i].type || !other.parameters[i].type) {
                return false;
            }
            
            // Basic type name comparison (would need proper type checking)
            if (parameters[i].type->typeName != other.parameters[i].type->typeName) {
                return false;
            }
        }
        
        // Check return types
        if (returnType && other.returnType) {
            return returnType->typeName == other.returnType->typeName;
        }
        
        return returnType == other.returnType; // Both null or both non-null
    }

    inline std::string FunctionTypeAnnotation::toString() const {
        std::ostringstream oss;
        oss << "fn(";
        
        for (size_t i = 0; i < parameters.size(); ++i) {
            if (i > 0) oss << ", ";
            
            // Add parameter name if available
            if (!parameters[i].name.empty()) {
                oss << parameters[i].name << ": ";
            }
            
            // Add parameter type
            if (parameters[i].type) {
                oss << parameters[i].type->typeName;
            } else {
                oss << "unknown";
            }
            
            // Add default indicator if applicable
            if (parameters[i].hasDefaultValue) {
                oss << "?";
            }
        }
        
        if (isVariadic) {
            if (!parameters.empty()) oss << ", ";
            oss << "...";
        }
        
        oss << ")";
        
        // Add return type
        if (returnType) {
            oss << ": " << returnType->typeName;
        }
        
        return oss.str();
    }
}

} // namespace Frontend
} // namespace LM

#endif // AST_H
