#include "serializer.hh"
#include "scanner.hh"
#include "ast.hh"
#include "../backend/types.hh"
#include <stdexcept>
#include <cstring>
#include <variant>

namespace LM {
namespace Frontend {

// ---------- Binary helpers ----------
namespace {
struct Writer {
    std::vector<uint8_t> buf;
    void u8(uint8_t v){ buf.push_back(v); }
    void u16(uint16_t v){ buf.push_back(v&0xff); buf.push_back((v>>8)&0xff); }
    void u32(uint32_t v){ for(int i=0;i<4;i++) buf.push_back((v>>(i*8))&0xff); }
    void i32(int32_t v){ u32((uint32_t)v); }
    void i64(int64_t v){ for(int i=0;i<8;i++) buf.push_back((uint8_t)((v>>(i*8))&0xff)); }
    void dbl(double v){ uint64_t u; std::memcpy(&u,&v,8); i64((int64_t)u); }
    void boolean(bool v){ u8(v?1:0); }
    void str(const std::string& s){ u32((uint32_t)s.size()); for(char c: s) buf.push_back((uint8_t)c); }
    void bytes(const std::vector<uint8_t>& b){ u32((uint32_t)b.size()); buf.insert(buf.end(), b.begin(), b.end()); }
};

struct Reader {
    const std::vector<uint8_t>& buf;
    size_t pos = 0;
    Reader(const std::vector<uint8_t>& b): buf(b){}
    uint8_t u8(){ if(pos>=buf.size()) throw std::runtime_error("unexpected eof"); return buf[pos++]; }
    uint16_t u16(){ uint16_t v = u8(); v |= (uint16_t)u8()<<8; return v; }
    uint32_t u32(){ uint32_t v=0; for(int i=0;i<4;i++) v |= (uint32_t)u8()<<(i*8); return v; }
    int32_t i32(){ return (int32_t)u32(); }
    int64_t i64(){ int64_t v=0; for(int i=0;i<8;i++) v |= (int64_t)buf[pos+i]<<(i*8); pos+=8; return v; }
    double dbl(){ uint64_t u=(uint64_t)i64(); double v; std::memcpy(&v,&u,8); return v; }
    bool boolean(){ return u8()!=0; }
    std::string str(){ uint32_t n=u32(); if(pos+n>buf.size()) throw std::runtime_error("str eof"); std::string s((const char*)&buf[pos], n); pos+=n; return s; }
    std::vector<uint8_t> bytes(){ uint32_t n=u32(); if(pos+n>buf.size()) throw std::runtime_error("bytes eof"); std::vector<uint8_t> v(buf.begin()+pos, buf.begin()+pos+n); pos+=n; return v; }
};

// Node kind tags
enum Kind : uint16_t {
    K_PROGRAM=1,
    // Statements
    K_EXPR_STMT, K_VAR_DECL, K_DESTRUCT, K_FUNC_DECL, K_BLOCK, K_IF, K_FOR, K_WHILE, K_ITER,
    K_RETURN, K_BREAK, K_CONTINUE, K_PARALLEL, K_CONCURRENT, K_TASK, K_WORKER, K_IMPORT,
    K_ENUM, K_MATCH, K_TYPE_DECL, K_TRAIT, K_MIXIN, K_EMBED, K_FRAME, K_MODULE, K_UNSAFE,
    K_CONTRACT, K_STAGED_BLOCK, K_STAGED, K_STAGED_STMT,
    // Expressions
    K_BINARY, K_UNARY, K_INTERP_STR, K_LITERAL, K_VARIABLE, K_THIS, K_SUPER, K_CALL, K_CALLCLOSURE,
    K_CAST, K_ASSIGN, K_GROUPING, K_INDEX, K_MEMBER, K_LIST, K_TUPLE, K_DICT, K_OBJLIT,
    K_FRAMEINST, K_RANGE, K_CHANNEL_OFFER, K_CHANNEL_POLL, K_CHANNEL_SEND, K_CHANNEL_RECV,
    K_TYPE_PATTERN, K_OR_PATTERN, K_BINDING_PATTERN, K_LIST_PATTERN, K_DICT_PATTERN, K_TUPLE_PATTERN,
    K_VAL_PATTERN, K_ERR_PATTERN, K_ERRTYPE_PATTERN, K_LAMBDA, K_TYPE_LITERAL, K_FALLIBLE, K_ERROR_CONSTRUCT,
    K_OK_CONSTRUCT, K_SOME, K_NONE, K_MAKE_LINEAR, K_MAKE_REF, K_MOVE, K_DROP, K_TYPED_HOLE,
    K_ERROR_EXPR, K_STAGED_EXPR,
    // TypeAnnotation handled separately
    K_TYPE_ANNOT,
    K_NULL_NODE
};

// Forward decls
std::vector<uint8_t> serNode(const std::shared_ptr<AST::Node>& n, Writer& w);
void serExpr(const std::shared_ptr<AST::Expression>& e, Writer& w);
void serStmt(const std::shared_ptr<AST::Statement>& s, Writer& w);
void serTypeAnn(const std::shared_ptr<AST::TypeAnnotation>& t, Writer& w);

std::shared_ptr<AST::Node> deserNode(Reader& r);
std::shared_ptr<AST::Expression> deserExpr(Reader& r);
std::shared_ptr<AST::Statement> deserStmt(Reader& r);
std::shared_ptr<AST::TypeAnnotation> deserTypeAnn(Reader& r);

// Token helpers
static void serToken(const LM::Frontend::Token& t, Writer& w);
static LM::Frontend::Token deserToken(Reader& r);

// --- Token ---
void serToken(const LM::Frontend::Token& t, Writer& w) {
    w.u32(static_cast<uint32_t>(t.type));
    w.str(t.lexeme);
    w.i64(static_cast<int64_t>(t.line));
    w.i64(static_cast<int64_t>(t.start));
    w.i64(static_cast<int64_t>(t.end));
}
LM::Frontend::Token deserToken(Reader& r) {
    LM::Frontend::Token t;
    t.type = static_cast<LM::Frontend::TokenType>(r.u32());
    t.lexeme = r.str();
    t.line = static_cast<size_t>(r.i64());
    t.start = static_cast<size_t>(r.i64());
    t.end = static_cast<size_t>(r.i64());
    return t;
}

// --- TypeAnnotation ---
void serTypeAnn(const std::shared_ptr<AST::TypeAnnotation>& t, Writer& w) {
    if(!t){ w.u8(0); return; }
    w.u8(1);
    w.str(t->typeName);
    w.boolean(t->isOptional); w.boolean(t->isPrimitive); w.boolean(t->isUserDefined); w.boolean(t->isStructural);
    w.boolean(t->isUnion); w.boolean(t->isIntersection); w.boolean(t->isList); w.boolean(t->isDict);
    w.boolean(t->isFunction); w.boolean(t->isTuple); w.boolean(t->isDeferred); w.boolean(t->isRefined);
    w.boolean(t->hasRest);
    w.str(t->baseRecord);
    w.u32((uint32_t)t->baseRecords.size()); for(auto&s:t->baseRecords) w.str(s);
    w.u32((uint32_t)t->associatedTypes.size()); for(auto&x:t->associatedTypes) serTypeAnn(x,w);
    // vectors of TypeAnnotation
    w.u32((uint32_t)t->unionTypes.size()); for(auto&x:t->unionTypes) serTypeAnn(x,w);
    w.u32((uint32_t)t->tupleTypes.size()); for(auto&x:t->tupleTypes) serTypeAnn(x,w);
    w.u32((uint32_t)t->structuralFields.size());
    for(auto&f:t->structuralFields){ w.str(f.name); serTypeAnn(f.type,w); }
    // refinement condition expr
    if(t->refinementCondition){ w.u8(1); serExpr(t->refinementCondition,w);} else w.u8(0);
    w.i32(t->line);
    if(t->returnType){ w.u8(1); serTypeAnn(t->returnType,w);} else w.u8(0);
    if(t->elementType){ w.u8(1); serTypeAnn(t->elementType,w);} else w.u8(0);
    if(t->keyType){ w.u8(1); serTypeAnn(t->keyType,w);} else w.u8(0);
    if(t->valueType){ w.u8(1); serTypeAnn(t->valueType,w);} else w.u8(0);
    w.boolean(t->isFallible);
    w.u32((uint32_t)t->errorTypes.size()); for(auto&s:t->errorTypes) w.str(s);
    w.boolean(t->isStagedCall); w.str(t->stagedCallName);
    w.u32((uint32_t)t->stagedCallArgs.size()); for(auto&x:t->stagedCallArgs) serTypeAnn(x,w);
    if(t->stagedCallValueArg){ w.u8(1); serExpr(t->stagedCallValueArg,w);} else w.u8(0);
    // legacy function params (TypeAnnotation list)
    w.u32((uint32_t)t->functionParams.size()); for(auto&fp:t->functionParams) serTypeAnn(fp,w);
    // function parameters (FunctionParameter)
    w.u32((uint32_t)t->functionParameters.size()); for(auto&fp:t->functionParameters){ w.str(fp.name); serTypeAnn(fp.type,w); w.boolean(fp.hasDefaultValue);}
    w.str(t->stagedCallName);
}

std::shared_ptr<AST::TypeAnnotation> deserTypeAnn(Reader& r) {
    if(r.u8()==0) return nullptr;
    auto t = std::make_shared<AST::TypeAnnotation>();
    t->typeName = r.str();
    t->isOptional=r.boolean(); t->isPrimitive=r.boolean(); t->isUserDefined=r.boolean(); t->isStructural=r.boolean();
    t->isUnion=r.boolean(); t->isIntersection=r.boolean(); t->isList=r.boolean(); t->isDict=r.boolean();
    t->isFunction=r.boolean(); t->isTuple=r.boolean(); t->isDeferred=r.boolean(); t->isRefined=r.boolean();
    t->hasRest=r.boolean();
    t->baseRecord=r.str();
    uint32_t n=r.u32(); t->baseRecords.resize(n); for(auto&s:t->baseRecords) s=r.str();
    n=r.u32(); t->associatedTypes.resize(n); for(auto&x:t->associatedTypes) x=deserTypeAnn(r);
    n=r.u32(); t->unionTypes.resize(n); for(auto&x:t->unionTypes) x=deserTypeAnn(r);
    n=r.u32(); t->tupleTypes.resize(n); for(auto&x:t->tupleTypes) x=deserTypeAnn(r);
    n=r.u32(); t->structuralFields.resize(n); for(auto&f:t->structuralFields){ f.name=r.str(); f.type=deserTypeAnn(r); }
    if(r.u8()) t->refinementCondition=deserExpr(r);
    t->line=r.i32();
    if(r.u8()) t->returnType=deserTypeAnn(r);
    if(r.u8()) t->elementType=deserTypeAnn(r);
    if(r.u8()) t->keyType=deserTypeAnn(r);
    if(r.u8()) t->valueType=deserTypeAnn(r);
    t->isFallible=r.boolean();
    n=r.u32(); t->errorTypes.resize(n); for(auto&s:t->errorTypes) s=r.str();
    t->isStagedCall=r.boolean(); t->stagedCallName=r.str();
    n=r.u32(); t->stagedCallArgs.resize(n); for(auto&x:t->stagedCallArgs) x=deserTypeAnn(r);
    if(r.u8()) t->stagedCallValueArg=deserExpr(r);
    n=r.u32(); t->functionParams.resize(n); for(auto&fp:t->functionParams) fp=deserTypeAnn(r);
    n=r.u32(); t->functionParameters.resize(n); for(auto&fp:t->functionParameters){ fp.name=r.str(); fp.type=deserTypeAnn(r); fp.hasDefaultValue=r.boolean();}
    t->stagedCallName=r.str(); // duplicate read ok
    return t;
}

// --- Expression serialization helpers ---
void serExpr(const std::shared_ptr<AST::Expression>& e, Writer& w) {
    if(!e){ w.u16(K_NULL_NODE); return; }
    // dispatch via dynamic_cast
    if(auto x=std::dynamic_pointer_cast<AST::BinaryExpr>(e)){ w.u16(K_BINARY); serExpr(x->left,w); w.u32((uint32_t)x->op); serExpr(x->right,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::UnaryExpr>(e)){ w.u16(K_UNARY); w.u32((uint32_t)x->op); serExpr(x->right,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::InterpolatedStringExpr>(e)){ w.u16(K_INTERP_STR); w.u32((uint32_t)x->parts.size()); for(auto&p:x->parts){ if(std::holds_alternative<std::string>(p)){w.u8(0);w.str(std::get<std::string>(p));}else{w.u8(1);serExpr(std::get<std::shared_ptr<AST::Expression>>(p),w);} } return;}
    if(auto x=std::dynamic_pointer_cast<AST::LiteralExpr>(e)){ w.u16(K_LITERAL); // variant
        if(std::holds_alternative<std::string>(x->value)){ w.u8(0); w.str(std::get<std::string>(x->value));}
        else if(std::holds_alternative<bool>(x->value)){ w.u8(1); w.boolean(std::get<bool>(x->value));}
        else { w.u8(2); }
        w.u32((uint32_t)x->literalType); return;}
    if(auto x=std::dynamic_pointer_cast<AST::VariableExpr>(e)){ w.u16(K_VARIABLE); w.str(x->name); return;}
    if(std::dynamic_pointer_cast<AST::ThisExpr>(e)){ w.u16(K_THIS); return;}
    if(std::dynamic_pointer_cast<AST::SuperExpr>(e)){ w.u16(K_SUPER); return;}
    if(auto x=std::dynamic_pointer_cast<AST::CallExpr>(e)){ w.u16(K_CALL); serExpr(x->callee,w); w.u32((uint32_t)x->arguments.size()); for(auto&a:x->arguments) serExpr(a,w); w.u32((uint32_t)x->namedArgs.size()); for(auto&[k,v]:x->namedArgs){w.str(k);serExpr(v,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::CallClosureExpr>(e)){ w.u16(K_CALLCLOSURE); serExpr(x->closure,w); w.u32((uint32_t)x->arguments.size()); for(auto&a:x->arguments) serExpr(a,w); w.u32((uint32_t)x->namedArgs.size()); for(auto&[k,v]:x->namedArgs){w.str(k);serExpr(v,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::CastExpr>(e)){ w.u16(K_CAST); serExpr(x->expression,w); serTypeAnn(x->targetType,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::AssignExpr>(e)){ w.u16(K_ASSIGN); w.str(x->name); if(x->object){w.u8(1);serExpr(x->object,w);}else w.u8(0); if(x->member){w.u8(1);w.str(*x->member);}else w.u8(0); if(x->index){w.u8(1);serExpr(x->index,w);}else w.u8(0); serExpr(x->value,w); w.u32((uint32_t)x->op); return;}
    if(auto x=std::dynamic_pointer_cast<AST::GroupingExpr>(e)){ w.u16(K_GROUPING); serExpr(x->expression,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::IndexExpr>(e)){ w.u16(K_INDEX); serExpr(x->object,w); serExpr(x->index,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::MemberExpr>(e)){ w.u16(K_MEMBER); serExpr(x->object,w); w.str(x->name); w.boolean(x->isSafeAccess); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ListExpr>(e)){ w.u16(K_LIST); w.u32((uint32_t)x->elements.size()); for(auto&e:x->elements) serExpr(e,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TupleExpr>(e)){ w.u16(K_TUPLE); w.u32((uint32_t)x->elements.size()); for(auto&e:x->elements) serExpr(e,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::DictExpr>(e)){ w.u16(K_DICT); w.u32((uint32_t)x->entries.size()); for(auto&[k,v]:x->entries){serExpr(k,w);serExpr(v,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::ObjectLiteralExpr>(e)){ w.u16(K_OBJLIT); w.str(x->constructorName); w.u32((uint32_t)x->properties.size()); for(auto&[k,v]:x->properties){w.str(k);serExpr(v,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::FrameInstantiationExpr>(e)){ w.u16(K_FRAMEINST); w.str(x->frameName); w.u32((uint32_t)x->positionalArgs.size()); for(auto&a:x->positionalArgs) serExpr(a,w); w.u32((uint32_t)x->namedArgs.size()); for(auto&[k,v]:x->namedArgs){w.str(k);serExpr(v,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::RangeExpr>(e)){ w.u16(K_RANGE); serExpr(x->start,w); serExpr(x->end,w); if(x->step){w.u8(1);serExpr(x->step,w);}else w.u8(0); w.boolean(x->inclusive); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ChannelOfferExpr>(e)){ w.u16(K_CHANNEL_OFFER); serExpr(x->value,w); serExpr(x->channel,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ChannelPollExpr>(e)){ w.u16(K_CHANNEL_POLL); serExpr(x->channel,w); w.str(x->target); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ChannelSendExpr>(e)){ w.u16(K_CHANNEL_SEND); serExpr(x->value,w); serExpr(x->channel,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ChannelRecvExpr>(e)){ w.u16(K_CHANNEL_RECV); serExpr(x->channel,w); w.str(x->target); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TypePatternExpr>(e)){ w.u16(K_TYPE_PATTERN); serTypeAnn(x->type,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::OrPatternExpr>(e)){ w.u16(K_OR_PATTERN); w.u32((uint32_t)x->patterns.size()); for(auto&p:x->patterns) serExpr(p,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::BindingPatternExpr>(e)){ w.u16(K_BINDING_PATTERN); w.str(x->typeName); w.u32((uint32_t)x->patterns.size()); for(auto&p:x->patterns) serExpr(p,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ListPatternExpr>(e)){ w.u16(K_LIST_PATTERN); w.u32((uint32_t)x->elements.size()); for(auto&e:x->elements) serExpr(e,w); if(x->restElement){w.u8(1);w.str(*x->restElement);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::DictPatternExpr>(e)){ w.u16(K_DICT_PATTERN); w.u32((uint32_t)x->fields.size()); for(auto&f:x->fields){w.str(f.key); if(f.pattern){w.u8(1);serExpr(f.pattern,w);}else w.u8(0);} w.boolean(x->hasRestElement); if(x->restBinding){w.u8(1);w.str(*x->restBinding);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TuplePatternExpr>(e)){ w.u16(K_TUPLE_PATTERN); w.u32((uint32_t)x->elements.size()); for(auto&e:x->elements) serExpr(e,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ValPatternExpr>(e)){ w.u16(K_VAL_PATTERN); w.str(x->variableName); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ErrPatternExpr>(e)){ w.u16(K_ERR_PATTERN); w.str(x->variableName); if(x->errorType){w.u8(1);w.str(*x->errorType);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ErrorTypePatternExpr>(e)){ w.u16(K_ERRTYPE_PATTERN); w.str(x->errorType); w.u32((uint32_t)x->parameterNames.size()); for(auto&s:x->parameterNames) w.str(s); return;}
    if(auto x=std::dynamic_pointer_cast<AST::LambdaExpr>(e)){ w.u16(K_LAMBDA); w.u32((uint32_t)x->params.size()); for(auto&p:x->params){w.str(p.first); serTypeAnn(p.second,w);} if(x->body){w.u8(1);}else w.u8(0); // body serialized as block below
        // serialize body statements by reusing stmt serializer if present
        if(x->body){ w.u32((uint32_t)x->body->statements.size()); for(auto&s:x->body->statements) serStmt(s,w); }
        if(x->returnType){w.u8(1);serTypeAnn(*x->returnType,w);}else w.u8(0);
        w.u32((uint32_t)x->capturedVars.size()); for(auto&s:x->capturedVars) w.str(s); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TypeLiteralExpr>(e)){ w.u16(K_TYPE_LITERAL); serTypeAnn(x->annotation,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::FallibleExpr>(e)){ w.u16(K_FALLIBLE); serExpr(x->expression,w); if(x->elseHandler){w.u8(1); serStmt(x->elseHandler,w);}else w.u8(0); w.str(x->elseVariable); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ErrorConstructExpr>(e)){ w.u16(K_ERROR_CONSTRUCT); w.str(x->errorType); w.u32((uint32_t)x->arguments.size()); for(auto&a:x->arguments) serExpr(a,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::OkConstructExpr>(e)){ w.u16(K_OK_CONSTRUCT); if(x->value){w.u8(1);serExpr(x->value,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::SomeConstructExpr>(e)){ w.u16(K_SOME); if(x->value){w.u8(1);serExpr(x->value,w);}else w.u8(0); return;}
    if(std::dynamic_pointer_cast<AST::NoneConstructExpr>(e)){ w.u16(K_NONE); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TypedHoleExpr>(e)){ w.u16(K_TYPED_HOLE); w.str(x->name); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ErrorExpr>(e)){ w.u16(K_ERROR_EXPR); w.str(x->message); w.i32(x->line); w.i32(x->column); w.i32(x->endColumn); w.str(x->lexeme); return;}
    if(auto x=std::dynamic_pointer_cast<AST::StagedExpr>(e)){ w.u16(K_STAGED_EXPR); if(x->expression){w.u8(1);serExpr(x->expression,w);}else w.u8(0); if(x->block){w.u8(1);}else w.u8(0); if(x->block){ w.u32((uint32_t)x->block->statements.size()); for(auto&s:x->block->statements) serStmt(s,w);} w.boolean(x->synthesized); return;}
    // MakeLinear/MakeRef/Move/Drop (memory ops) - serialize fields best-effort
    if(auto x=std::dynamic_pointer_cast<AST::MakeLinearExpr>(e)){ w.u16(K_MAKE_LINEAR); serExpr(x->value,w); w.i64((int64_t)x->region_id); w.i64((int64_t)x->generation); return;}
    if(auto x=std::dynamic_pointer_cast<AST::MakeRefExpr>(e)){ w.u16(K_MAKE_REF); w.str(x->target_var); w.boolean(x->is_mutable); w.i64((int64_t)x->creation_scope); return;}
    if(auto x=std::dynamic_pointer_cast<AST::MoveExpr>(e)){ w.u16(K_MOVE); serExpr(x->value,w); w.str(x->source_var); return;}
    if(auto x=std::dynamic_pointer_cast<AST::DropExpr>(e)){ w.u16(K_DROP); serExpr(x->value,w); w.str(x->target_var); return;}
    // fallback: null
    w.u16(K_NULL_NODE);
}

// --- Statement serialization ---
void serStmt(const std::shared_ptr<AST::Statement>& s, Writer& w) {
    if(!s){ w.u16(K_NULL_NODE); return; }
    if(auto x=std::dynamic_pointer_cast<AST::ExprStatement>(s)){ w.u16(K_EXPR_STMT); serExpr(x->expression,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::VarDeclaration>(s)){ w.u16(K_VAR_DECL); w.str(x->name); if(x->type){w.u8(1);serTypeAnn(*x->type,w);}else w.u8(0); if(x->initializer){w.u8(1);serExpr(x->initializer,w);}else w.u8(0); w.u32((uint32_t)x->visibility); w.boolean(x->isStatic); w.boolean(x->isConst); w.boolean(x->gpuShared); return;}
    if(auto x=std::dynamic_pointer_cast<AST::DestructuringDeclaration>(s)){ w.u16(K_DESTRUCT); w.u32((uint32_t)x->names.size()); for(auto&s:x->names) w.str(s); if(x->initializer){w.u8(1);serExpr(x->initializer,w);}else w.u8(0); w.boolean(x->isTuple); return;}
    if(auto x=std::dynamic_pointer_cast<AST::FunctionDeclaration>(s)){ w.u16(K_FUNC_DECL); w.str(x->name); w.u32((uint32_t)x->params.size()); for(auto&p:x->params){w.str(p.first);serTypeAnn(p.second,w);} w.u32((uint32_t)x->stagedParams.size()); for(auto b:x->stagedParams) w.boolean(b); w.u32((uint32_t)x->optionalParams.size()); for(auto&op:x->optionalParams){w.str(op.first); serTypeAnn(op.second.first,w); if(op.second.second){w.u8(1);serExpr(op.second.second,w);}else w.u8(0);} if(x->returnType){w.u8(1);serTypeAnn(*x->returnType,w);}else w.u8(0); if(x->body){w.u8(1); w.u32((uint32_t)x->body->statements.size()); for(auto&s:x->body->statements) serStmt(s,w);}else w.u8(0); w.boolean(x->throws); w.boolean(x->isPure); w.u32((uint32_t)x->genericParams.size()); for(auto&s:x->genericParams) w.str(s); w.boolean(x->isStaged); w.boolean(x->canFail); w.boolean(x->isGenericTemplate); w.u32((uint32_t)x->templateTokens.size()); for(auto&t:x->templateTokens) serToken(t,w); w.u32((uint32_t)x->declaredErrorTypes.size()); for(auto&s:x->declaredErrorTypes) w.str(s); w.u32((uint32_t)x->visibility); w.boolean(x->isStatic); return;}
    if(auto x=std::dynamic_pointer_cast<AST::BlockStatement>(s)){ w.u16(K_BLOCK); w.u32((uint32_t)x->statements.size()); for(auto&s:x->statements) serStmt(s,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::IfStatement>(s)){ w.u16(K_IF); serExpr(x->condition,w); if(x->thenBranch){w.u8(1);serStmt(x->thenBranch,w);}else w.u8(0); if(x->elseBranch){w.u8(1);serStmt(x->elseBranch,w);}else w.u8(0); w.i32(x->const_branch); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ForStatement>(s)){ w.u16(K_FOR); if(x->initializer){w.u8(1);serStmt(x->initializer,w);}else w.u8(0); if(x->condition){w.u8(1);serExpr(x->condition,w);}else w.u8(0); if(x->increment){w.u8(1);serExpr(x->increment,w);}else w.u8(0); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::WhileStatement>(s)){ w.u16(K_WHILE); serExpr(x->condition,w); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::IterStatement>(s)){ w.u16(K_ITER); w.u32((uint32_t)x->loopVars.size()); for(auto&s:x->loopVars) w.str(s); serExpr(x->iterable,w); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ReturnStatement>(s)){ w.u16(K_RETURN); if(x->value){w.u8(1);serExpr(x->value,w);}else w.u8(0); return;}
    if(std::dynamic_pointer_cast<AST::BreakStatement>(s)){ w.u16(K_BREAK); return;}
    if(std::dynamic_pointer_cast<AST::ContinueStatement>(s)){ w.u16(K_CONTINUE); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ParallelStatement>(s)){ w.u16(K_PARALLEL); w.str(x->cores); w.str(x->timeout); w.str(x->grace); w.str(x->on_error); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ConcurrentStatement>(s)){ w.u16(K_CONCURRENT); w.str(x->channel); w.str(x->channelParam); w.str(x->mode); w.str(x->cores); w.str(x->onError); w.str(x->timeout); w.str(x->on_error); w.str(x->grace); w.str(x->onTimeout); w.str(x->order); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TaskStatement>(s)){ w.u16(K_TASK); w.str(x->loopVar); if(x->iterable){w.u8(1);serExpr(x->iterable,w);}else w.u8(0); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); w.str(x->task_function_name); w.str(x->channel_param); return;}
    if(auto x=std::dynamic_pointer_cast<AST::WorkerStatement>(s)){ w.u16(K_WORKER); w.str(x->param); w.str(x->paramName); if(x->iterable){w.u8(1);serExpr(x->iterable,w);}else w.u8(0); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); w.str(x->worker_function_name); w.str(x->channel_param); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ImportStatement>(s)){ w.u16(K_IMPORT); w.str(x->modulePath); w.boolean(x->isStringLiteralPath); if(x->alias){w.u8(1);w.str(*x->alias);}else w.u8(0); if(x->filter){w.u8(1);}else w.u8(0); if(x->filter){ w.u32((uint32_t)x->filter->type); w.u32((uint32_t)x->filter->identifiers.size()); for(auto&s:x->filter->identifiers) w.str(s); w.u32((uint32_t)x->filter->renames.size()); for(auto&[k,v]:x->filter->renames){w.str(k);w.str(v);} } if(x->fromLibrary){w.u8(1);w.str(*x->fromLibrary);}else w.u8(0); w.u32((uint32_t)x->visibility); w.boolean(x->hasExplicitVisibility); return;}
    if(auto x=std::dynamic_pointer_cast<AST::EnumDeclaration>(s)){ w.u16(K_ENUM); w.str(x->name); w.u32((uint32_t)x->variants.size()); for(auto&v:x->variants){ w.str(v.first); w.u32((uint32_t)v.second.size()); for(auto&a:v.second) serTypeAnn(a,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::MatchStatement>(s)){ w.u16(K_MATCH); serExpr(x->value,w); w.u32((uint32_t)x->cases.size()); for(auto&c:x->cases){ serExpr(c.pattern,w); if(c.guard){w.u8(1);serExpr(c.guard,w);}else w.u8(0); if(c.body){w.u8(1);serStmt(c.body,w);}else w.u8(0);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::TypeDeclaration>(s)){ w.u16(K_TYPE_DECL); w.str(x->name); serTypeAnn(x->type,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::TraitDeclaration>(s)){ w.u16(K_TRAIT); w.str(x->name); w.u32((uint32_t)x->methods.size()); for(auto&m:x->methods) serStmt(m,w); w.u32((uint32_t)x->extends.size()); for(auto&s:x->extends) w.str(s); w.boolean(x->isOpen); w.boolean(x->isStaged); w.boolean(x->isGenerated); return;}
    if(auto x=std::dynamic_pointer_cast<AST::MixinDeclaration>(s)){ w.u16(K_MIXIN); w.str(x->name); return;}
    if(auto x=std::dynamic_pointer_cast<AST::EmbedStatement>(s)){ w.u16(K_EMBED); w.str(x->typeName); return;}
    if(auto x=std::dynamic_pointer_cast<AST::FrameDeclaration>(s)){ w.u16(K_FRAME); w.str(x->name); w.u32((uint32_t)x->fields.size()); for(auto&f:x->fields){ w.str(f->name); serTypeAnn(f->type,w); w.u32((uint32_t)f->visibility); if(f->defaultValue){w.u8(1);serExpr(f->defaultValue,w);}else w.u8(0); w.boolean(f->isConst); w.i32(f->line);} w.u32((uint32_t)x->methods.size()); for(auto&m:x->methods) serStmt(m,w); w.u32((uint32_t)x->implements.size()); for(auto&s:x->implements) w.str(s); w.u32((uint32_t)x->embeds.size()); for(auto&e:x->embeds) serStmt(e,w); w.u32((uint32_t)x->mixins.size()); for(auto&s:x->mixins) w.str(s);
    w.u32((uint32_t)x->implementsAnnotations.size()); for(auto&a:x->implementsAnnotations) serTypeAnn(a,w);
    if(x->init){w.u8(1);serStmt(x->init,w);}else w.u8(0);
    if(x->deinit){w.u8(1);serStmt(x->deinit,w);}else w.u8(0);
    w.u32((uint32_t)x->templateBodyTokens.size()); for(auto&t:x->templateBodyTokens) serToken(t,w);
    w.u32((uint32_t)x->visibility); w.boolean(x->hasExplicitVisibility); w.boolean(x->isStaged); w.boolean(x->isGenerated); w.u32((uint32_t)x->templateParams.size()); for(auto&tp:x->templateParams){w.str(tp.name); serTypeAnn(tp.bound,w);} return;}
    if(auto x=std::dynamic_pointer_cast<AST::ModuleDeclaration>(s)){ w.u16(K_MODULE); w.str(x->name); w.u32((uint32_t)x->publicMembers.size()); for(auto&s:x->publicMembers) serStmt(s,w); w.u32((uint32_t)x->protectedMembers.size()); for(auto&s:x->protectedMembers) serStmt(s,w); w.u32((uint32_t)x->privateMembers.size()); for(auto&s:x->privateMembers) serStmt(s,w); return;}
    if(auto x=std::dynamic_pointer_cast<AST::UnsafeStatement>(s)){ w.u16(K_UNSAFE); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::ContractStatement>(s)){ w.u16(K_CONTRACT); serExpr(x->condition,w); if(x->message){w.u8(1);serExpr(x->message,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::StagedBlockStatement>(s)){ w.u16(K_STAGED_BLOCK); if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::StagedStatement>(s)){ w.u16(K_STAGED_STMT); if(x->declaration){w.u8(1);serStmt(x->declaration,w);}else w.u8(0); if(x->block){w.u8(1);serStmt(x->block,w);}else w.u8(0); if(x->expression){w.u8(1);serExpr(x->expression,w);}else w.u8(0); return;}
    if(auto x=std::dynamic_pointer_cast<AST::FrameMethod>(s)){ // FrameMethod is Statement
        w.u16(K_FUNC_DECL); // reuse func tag
        w.str(x->name); w.u32(0); // params handled below minimally
        // serialize params
        w.u32((uint32_t)x->parameters.size()); for(auto&p:x->parameters){w.str(p.first);serTypeAnn(p.second,w);}
        w.u32((uint32_t)x->optionalParams.size()); for(auto&op:x->optionalParams){w.str(op.first); serTypeAnn(op.second.first,w); if(op.second.second){w.u8(1);serExpr(op.second.second,w);}else w.u8(0);}
        if(x->returnType){w.u8(1);serTypeAnn(x->returnType,w);}else w.u8(0);
        if(x->body){w.u8(1); w.u32((uint32_t)x->body->statements.size()); for(auto&s:x->body->statements) serStmt(s,w);}else w.u8(0);
        w.boolean(false); w.u32(0); w.boolean(false); w.boolean(false); w.u32(0); return;
    }
    w.u16(K_NULL_NODE);
}

} // anonymous namespace

// --- Program ---
std::vector<uint8_t> ASTSerializer::serialize(const std::shared_ptr<AST::Program>& program) {
    Writer w;
    // magic
    w.u8('A'); w.u8('S'); w.u8('T'); w.u8('1');
    if(!program){ w.u32(0); return w.buf; }
    w.u32((uint32_t)program->statements.size());
    for(auto&s: program->statements) serStmt(s,w);
    return w.buf;
}

std::shared_ptr<AST::Program> ASTSerializer::deserialize(const std::vector<uint8_t>& buffer) {
    Reader r(buffer);
    if(r.u8()!='A' || r.u8()!='S' || r.u8()!='T' || r.u8()!='1') throw std::runtime_error("bad magic");
    auto prog = std::make_shared<AST::Program>();
    uint32_t n = r.u32();
    prog->statements.resize(n);
    for(uint32_t i=0;i<n;i++) prog->statements[i] = deserStmt(r);
    return prog;
}

namespace {
std::shared_ptr<AST::Expression> deserExpr(Reader& r) {
    uint16_t k = r.u16();
    switch(k) {
    case K_NULL_NODE: return nullptr;
    case K_BINARY: { auto e=std::make_shared<AST::BinaryExpr>(); e->left=deserExpr(r); e->op=(LM::Frontend::TokenType)r.u32(); e->right=deserExpr(r); return e;}
    case K_UNARY: { auto e=std::make_shared<AST::UnaryExpr>(); e->op=(LM::Frontend::TokenType)r.u32(); e->right=deserExpr(r); return e;}
    case K_INTERP_STR: { auto e=std::make_shared<AST::InterpolatedStringExpr>(); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ if(r.u8()==0){ e->addStringPart(r.str()); } else { e->addExpressionPart(deserExpr(r)); } } return e;}
    case K_LITERAL: { auto e=std::make_shared<AST::LiteralExpr>(); uint8_t t=r.u8(); if(t==0) e->value=r.str(); else if(t==1) e->value=r.boolean(); else e->value=nullptr; e->literalType=(LM::Frontend::TokenType)r.u32(); return e;}
    case K_VARIABLE: { auto e=std::make_shared<AST::VariableExpr>(); e->name=r.str(); return e;}
    case K_THIS: return std::make_shared<AST::ThisExpr>();
    case K_SUPER: return std::make_shared<AST::SuperExpr>();
    case K_CALL: { auto e=std::make_shared<AST::CallExpr>(); e->callee=deserExpr(r); uint32_t n=r.u32(); e->arguments.resize(n); for(auto&a:e->arguments) a=deserExpr(r); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string key=r.str(); e->namedArgs[key]=deserExpr(r);} return e;}
    case K_CALLCLOSURE: { auto e=std::make_shared<AST::CallClosureExpr>(); e->closure=deserExpr(r); uint32_t n=r.u32(); e->arguments.resize(n); for(auto&a:e->arguments) a=deserExpr(r); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string key=r.str(); e->namedArgs[key]=deserExpr(r);} return e;}
    case K_CAST: { auto e=std::make_shared<AST::CastExpr>(); e->expression=deserExpr(r); e->targetType=deserTypeAnn(r); return e;}
    case K_ASSIGN: { auto e=std::make_shared<AST::AssignExpr>(); e->name=r.str(); if(r.u8()) e->object=deserExpr(r); if(r.u8()){std::string m=r.str(); e->member=m;} if(r.u8()) e->index=deserExpr(r); e->value=deserExpr(r); e->op=(LM::Frontend::TokenType)r.u32(); return e;}
    case K_GROUPING: { auto e=std::make_shared<AST::GroupingExpr>(); e->expression=deserExpr(r); return e;}
    case K_INDEX: { auto e=std::make_shared<AST::IndexExpr>(); e->object=deserExpr(r); e->index=deserExpr(r); return e;}
    case K_MEMBER: { auto e=std::make_shared<AST::MemberExpr>(); e->object=deserExpr(r); e->name=r.str(); e->isSafeAccess=r.boolean(); return e;}
    case K_LIST: { auto e=std::make_shared<AST::ListExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); return e;}
    case K_TUPLE: { auto e=std::make_shared<AST::TupleExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); return e;}
    case K_DICT: { auto e=std::make_shared<AST::DictExpr>(); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ auto k=deserExpr(r); auto v=deserExpr(r); e->entries.push_back({k,v}); } return e;}
    case K_OBJLIT: { auto e=std::make_shared<AST::ObjectLiteralExpr>(); e->constructorName=r.str(); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ std::string key=r.str(); e->properties[key]=deserExpr(r);} return e;}
    case K_FRAMEINST: { auto e=std::make_shared<AST::FrameInstantiationExpr>(); e->frameName=r.str(); uint32_t n=r.u32(); e->positionalArgs.resize(n); for(auto&a:e->positionalArgs) a=deserExpr(r); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string key=r.str(); e->namedArgs[key]=deserExpr(r);} return e;}
    case K_RANGE: { auto e=std::make_shared<AST::RangeExpr>(); e->start=deserExpr(r); e->end=deserExpr(r); if(r.u8()) e->step=deserExpr(r); e->inclusive=r.boolean(); return e;}
    case K_CHANNEL_OFFER: { auto e=std::make_shared<AST::ChannelOfferExpr>(); e->value=deserExpr(r); e->channel=deserExpr(r); return e;}
    case K_CHANNEL_POLL: { auto e=std::make_shared<AST::ChannelPollExpr>(); e->channel=deserExpr(r); e->target=r.str(); return e;}
    case K_CHANNEL_SEND: { auto e=std::make_shared<AST::ChannelSendExpr>(); e->value=deserExpr(r); e->channel=deserExpr(r); return e;}
    case K_CHANNEL_RECV: { auto e=std::make_shared<AST::ChannelRecvExpr>(); e->channel=deserExpr(r); e->target=r.str(); return e;}
    case K_TYPE_PATTERN: { auto e=std::make_shared<AST::TypePatternExpr>(); e->type=deserTypeAnn(r); return e;}
    case K_OR_PATTERN: { auto e=std::make_shared<AST::OrPatternExpr>(); uint32_t n=r.u32(); e->patterns.resize(n); for(auto&p:e->patterns) p=deserExpr(r); return e;}
    case K_BINDING_PATTERN: { auto e=std::make_shared<AST::BindingPatternExpr>(); e->typeName=r.str(); uint32_t n=r.u32(); e->patterns.resize(n); for(auto&p:e->patterns) p=deserExpr(r); return e;}
    case K_LIST_PATTERN: { auto e=std::make_shared<AST::ListPatternExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); if(r.u8()) { std::string s=r.str(); e->restElement=s;} return e;}
    case K_DICT_PATTERN: { auto e=std::make_shared<AST::DictPatternExpr>(); uint32_t n=r.u32(); e->fields.resize(n); for(auto&f:e->fields){ f.key=r.str(); if(r.u8()) f.pattern=deserExpr(r);} e->hasRestElement=r.boolean(); if(r.u8()) { std::string s=r.str(); e->restBinding=s;} return e;}
    case K_TUPLE_PATTERN: { auto e=std::make_shared<AST::TuplePatternExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); return e;}
    case K_VAL_PATTERN: { auto e=std::make_shared<AST::ValPatternExpr>(); e->variableName=r.str(); return e;}
    case K_ERR_PATTERN: { auto e=std::make_shared<AST::ErrPatternExpr>(); e->variableName=r.str(); if(r.u8()) { std::string s=r.str(); e->errorType=s;} return e;}
    case K_ERRTYPE_PATTERN: { auto e=std::make_shared<AST::ErrorTypePatternExpr>(); e->errorType=r.str(); uint32_t n=r.u32(); e->parameterNames.resize(n); for(auto&s:e->parameterNames) s=r.str(); return e;}
    case K_LAMBDA: { auto e=std::make_shared<AST::LambdaExpr>(); uint32_t n=r.u32(); e->params.resize(n); for(auto&p:e->params){p.first=r.str(); p.second=deserTypeAnn(r);} if(r.u8()){ e->body=std::make_shared<AST::BlockStatement>(); uint32_t m=r.u32(); e->body->statements.resize(m); for(auto&s:e->body->statements) s=deserStmt(r);} if(r.u8()) { auto ta=deserTypeAnn(r); e->returnType=ta;} uint32_t c=r.u32(); e->capturedVars.resize(c); for(auto&s:e->capturedVars) s=r.str(); return e;}
    case K_TYPE_LITERAL: { auto e=std::make_shared<AST::TypeLiteralExpr>(); e->annotation=deserTypeAnn(r); return e;}
    case K_FALLIBLE: { auto e=std::make_shared<AST::FallibleExpr>(); e->expression=deserExpr(r); if(r.u8()) e->elseHandler=deserStmt(r); e->elseVariable=r.str(); return e;}
    case K_ERROR_CONSTRUCT: { auto e=std::make_shared<AST::ErrorConstructExpr>(); e->errorType=r.str(); uint32_t n=r.u32(); e->arguments.resize(n); for(auto&a:e->arguments) a=deserExpr(r); return e;}
    case K_OK_CONSTRUCT: { auto e=std::make_shared<AST::OkConstructExpr>(); if(r.u8()) e->value=deserExpr(r); return e;}
    case K_SOME: { auto e=std::make_shared<AST::SomeConstructExpr>(); if(r.u8()) e->value=deserExpr(r); return e;}
    case K_NONE: return std::make_shared<AST::NoneConstructExpr>();
    case K_TYPED_HOLE: { auto e=std::make_shared<AST::TypedHoleExpr>(); e->name=r.str(); return e;}
    case K_ERROR_EXPR: { auto e=std::make_shared<AST::ErrorExpr>(); e->message=r.str(); e->line=r.i32(); e->column=r.i32(); e->endColumn=r.i32(); e->lexeme=r.str(); return e;}
    case K_STAGED_EXPR: { auto e=std::make_shared<AST::StagedExpr>(); if(r.u8()) e->expression=deserExpr(r); if(r.u8()){ e->block=std::make_shared<AST::BlockStatement>(); uint32_t m=r.u32(); e->block->statements.resize(m); for(auto&s:e->block->statements) s=deserStmt(r);} e->synthesized=r.boolean(); return e;}
    case K_MAKE_LINEAR: { auto e=std::make_shared<AST::MakeLinearExpr>(nullptr,0,0); e->value=deserExpr(r); e->region_id=(size_t)r.i64(); e->generation=(size_t)r.i64(); return e;}
    case K_MAKE_REF: { auto e=std::make_shared<AST::MakeRefExpr>("",false,0); e->target_var=r.str(); e->is_mutable=r.boolean(); e->creation_scope=(size_t)r.i64(); return e;}
    case K_MOVE: { auto e=std::make_shared<AST::MoveExpr>(nullptr,""); e->value=deserExpr(r); e->source_var=r.str(); return e;}
    case K_DROP: { auto e=std::make_shared<AST::DropExpr>(nullptr,""); e->value=deserExpr(r); e->target_var=r.str(); return e;}
    default: return nullptr;
    }
}

std::shared_ptr<AST::Statement> deserStmt(Reader& r) {
    uint16_t k = r.u16();
    switch(k) {
    case K_NULL_NODE: return nullptr;
    case K_EXPR_STMT: { auto s=std::make_shared<AST::ExprStatement>(); s->expression=deserExpr(r); return s;}
    case K_VAR_DECL: { auto s=std::make_shared<AST::VarDeclaration>(); s->name=r.str(); if(r.u8()) { auto ta=deserTypeAnn(r); s->type=ta;} if(r.u8()) s->initializer=deserExpr(r); s->visibility=(AST::VisibilityLevel)r.u32(); s->isStatic=r.boolean(); s->isConst=r.boolean(); s->gpuShared=r.boolean(); return s;}
    case K_DESTRUCT: { auto s=std::make_shared<AST::DestructuringDeclaration>(); uint32_t n=r.u32(); s->names.resize(n); for(auto&nm:s->names) nm=r.str(); if(r.u8()) s->initializer=deserExpr(r); s->isTuple=r.boolean(); return s;}
    case K_FUNC_DECL: { auto s=std::make_shared<AST::FunctionDeclaration>(); s->name=r.str(); uint32_t n=r.u32(); s->params.resize(n); for(auto&p:s->params){p.first=r.str(); p.second=deserTypeAnn(r);} n=r.u32(); s->stagedParams.resize(n); for(size_t _i=0;_i<n;_i++) s->stagedParams[_i]=r.boolean(); n=r.u32(); s->optionalParams.resize(n); for(auto&op:s->optionalParams){op.first=r.str(); op.second.first=deserTypeAnn(r); if(r.u8()) op.second.second=deserExpr(r);} if(r.u8()) { auto ta=deserTypeAnn(r); s->returnType=ta;} if(r.u8()){ uint32_t m=r.u32(); s->body=std::make_shared<AST::BlockStatement>(); s->body->statements.resize(m); for(auto&st:s->body->statements) st=deserStmt(r);} s->throws=r.boolean(); s->isPure=r.boolean(); n=r.u32(); s->genericParams.resize(n); for(auto&g:s->genericParams) g=r.str(); s->isStaged=r.boolean(); s->canFail=r.boolean(); s->isGenericTemplate=r.boolean(); n=r.u32(); s->templateTokens.resize(n); for(auto&t:s->templateTokens) t=deserToken(r); n=r.u32(); s->declaredErrorTypes.resize(n); for(auto&e:s->declaredErrorTypes) e=r.str(); s->visibility=(AST::VisibilityLevel)r.u32(); s->isStatic=r.boolean(); return s;}
    case K_BLOCK: { auto s=std::make_shared<AST::BlockStatement>(); uint32_t n=r.u32(); s->statements.resize(n); for(auto&st:s->statements) st=deserStmt(r); return s;}
    case K_IF: { auto s=std::make_shared<AST::IfStatement>(); s->condition=deserExpr(r); if(r.u8()) s->thenBranch=deserStmt(r); if(r.u8()) s->elseBranch=deserStmt(r); s->const_branch=r.i32(); return s;}
    case K_FOR: { auto s=std::make_shared<AST::ForStatement>(); if(r.u8()) s->initializer=deserStmt(r); if(r.u8()) s->condition=deserExpr(r); if(r.u8()) s->increment=deserExpr(r); if(r.u8()) s->body=deserStmt(r); return s;}
    case K_WHILE: { auto s=std::make_shared<AST::WhileStatement>(); s->condition=deserExpr(r); if(r.u8()) s->body=deserStmt(r); return s;}
    case K_ITER: { auto s=std::make_shared<AST::IterStatement>(); uint32_t n=r.u32(); s->loopVars.resize(n); for(auto&v:s->loopVars) v=r.str(); s->iterable=deserExpr(r); if(r.u8()) s->body=deserStmt(r); return s;}
    case K_RETURN: { auto s=std::make_shared<AST::ReturnStatement>(); if(r.u8()) s->value=deserExpr(r); return s;}
    case K_BREAK: return std::make_shared<AST::BreakStatement>();
    case K_CONTINUE: return std::make_shared<AST::ContinueStatement>();
    case K_PARALLEL: { auto s=std::make_shared<AST::ParallelStatement>(); s->cores=r.str(); s->timeout=r.str(); s->grace=r.str(); s->on_error=r.str(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); return s;}
    case K_CONCURRENT: { auto s=std::make_shared<AST::ConcurrentStatement>(); s->channel=r.str(); s->channelParam=r.str(); s->mode=r.str(); s->cores=r.str(); s->onError=r.str(); s->timeout=r.str(); s->on_error=r.str(); s->grace=r.str(); s->onTimeout=r.str(); s->order=r.str(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); return s;}
    case K_TASK: { auto s=std::make_shared<AST::TaskStatement>(); s->loopVar=r.str(); if(r.u8()) s->iterable=deserExpr(r); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); s->task_function_name=r.str(); s->channel_param=r.str(); return s;}
    case K_WORKER: { auto s=std::make_shared<AST::WorkerStatement>(); s->param=r.str(); s->paramName=r.str(); if(r.u8()) s->iterable=deserExpr(r); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); s->worker_function_name=r.str(); s->channel_param=r.str(); return s;}
    case K_IMPORT: { auto s=std::make_shared<AST::ImportStatement>(); s->modulePath=r.str(); s->isStringLiteralPath=r.boolean(); if(r.u8()) { std::string a=r.str(); s->alias=a;} if(r.u8()){ AST::ImportFilter f; f.type=(AST::ImportFilterType)r.u32(); uint32_t n=r.u32(); f.identifiers.resize(n); for(auto&i:f.identifiers) i=r.str(); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string k=r.str(); f.renames[k]=r.str();} s->filter=f;} if(r.u8()){ std::string fl=r.str(); s->fromLibrary=fl;} s->visibility=(AST::VisibilityLevel)r.u32(); s->hasExplicitVisibility=r.boolean(); return s;}
    case K_ENUM: { auto s=std::make_shared<AST::EnumDeclaration>(); s->name=r.str(); uint32_t n=r.u32(); s->variants.resize(n); for(auto&v:s->variants){ v.first=r.str(); uint32_t m=r.u32(); v.second.resize(m); for(auto&a:v.second) a=deserTypeAnn(r);} return s;}
    case K_MATCH: { auto s=std::make_shared<AST::MatchStatement>(); s->value=deserExpr(r); uint32_t n=r.u32(); s->cases.resize(n); for(auto&c:s->cases){ c.pattern=deserExpr(r); if(r.u8()) c.guard=deserExpr(r); if(r.u8()) c.body=deserStmt(r);} return s;}
    case K_TYPE_DECL: { auto s=std::make_shared<AST::TypeDeclaration>(); s->name=r.str(); s->type=deserTypeAnn(r); return s;}
    case K_TRAIT: { auto s=std::make_shared<AST::TraitDeclaration>(); s->name=r.str(); uint32_t n=r.u32(); s->methods.resize(n); for(auto&m:s->methods) m=std::dynamic_pointer_cast<AST::FunctionDeclaration>(deserStmt(r)); n=r.u32(); s->extends.resize(n); for(auto&x:s->extends) x=r.str(); s->isOpen=r.boolean(); s->isStaged=r.boolean(); s->isGenerated=r.boolean(); return s;}
    case K_MIXIN: { auto s=std::make_shared<AST::MixinDeclaration>(); s->name=r.str(); return s;}
    case K_EMBED: { auto s=std::make_shared<AST::EmbedStatement>(); s->typeName=r.str(); return s;}
    case K_FRAME: { auto s=std::make_shared<AST::FrameDeclaration>(); s->name=r.str(); uint32_t n=r.u32(); s->fields.resize(n); for(auto&f:s->fields){ f=std::make_shared<AST::FrameField>(); f->name=r.str(); f->type=deserTypeAnn(r); f->visibility=(AST::VisibilityLevel)r.u32(); if(r.u8()) f->defaultValue=deserExpr(r); f->isConst=r.boolean(); f->line=r.i32();} n=r.u32(); s->methods.resize(n); for(auto&m:s->methods) m=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r)); n=r.u32(); s->implements.resize(n); for(auto&x:s->implements) x=r.str(); n=r.u32(); s->embeds.resize(n); for(auto&e:s->embeds) e=std::dynamic_pointer_cast<AST::EmbedStatement>(deserStmt(r)); n=r.u32(); s->mixins.resize(n); for(auto&x:s->mixins) x=r.str();
    n=r.u32(); s->implementsAnnotations.resize(n); for(auto&a:s->implementsAnnotations) a=deserTypeAnn(r);
    if(r.u8()) s->init=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r));
    if(r.u8()) s->deinit=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r));
    n=r.u32(); s->templateBodyTokens.resize(n); for(auto&t:s->templateBodyTokens) t=deserToken(r);
    s->visibility=(AST::VisibilityLevel)r.u32(); s->hasExplicitVisibility=r.boolean(); s->isStaged=r.boolean(); s->isGenerated=r.boolean(); n=r.u32(); s->templateParams.resize(n); for(auto&tp:s->templateParams){ tp.name=r.str(); tp.bound=deserTypeAnn(r);} return s;}
    case K_MODULE: { auto s=std::make_shared<AST::ModuleDeclaration>(); s->name=r.str(); uint32_t n=r.u32(); s->publicMembers.resize(n); for(auto&x:s->publicMembers) x=deserStmt(r); n=r.u32(); s->protectedMembers.resize(n); for(auto&x:s->protectedMembers) x=deserStmt(r); n=r.u32(); s->privateMembers.resize(n); for(auto&x:s->privateMembers) x=deserStmt(r); return s;}
    case K_UNSAFE: { auto s=std::make_shared<AST::UnsafeStatement>(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); return s;}
    case K_CONTRACT: { auto s=std::make_shared<AST::ContractStatement>(); s->condition=deserExpr(r); if(r.u8()) s->message=deserExpr(r); return s;}
    case K_STAGED_BLOCK: { auto s=std::make_shared<AST::StagedBlockStatement>(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); return s;}
    case K_STAGED_STMT: { auto s=std::make_shared<AST::StagedStatement>(); if(r.u8()) s->declaration=deserStmt(r); if(r.u8()) s->block=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); if(r.u8()) s->expression=deserExpr(r); return s;}
    default: return nullptr;
    }
}
} // anonymous namespace

// --- TypeStateSerializer: minimal TypeSystem state ---
std::vector<uint8_t> TypeStateSerializer::serialize(const TypeSystem& ts) {
    Writer w;
    w.u8('T'); w.u8('S'); w.u8('1'); w.u8('1');
    // user-defined types: name -> (tag int) (store tag only; full TypePtr extra not serialized deeply)
    const auto& udts = ts.getUserDefinedTypes();
    w.u32((uint32_t)udts.size());
    for(auto&[k,v]: udts){ w.str(k); w.i32(v? (int)v->tag : 0); }
    const auto& aliases = ts.getTypeAliases();
    w.u32((uint32_t)aliases.size());
    for(auto&[k,v]: aliases){ w.str(k); w.i32(v? (int)v->tag : 0); }
    // frame registry
    const auto& fr = ts.getFrameRegistry();
    w.u32((uint32_t)fr.size());
    for(auto&[k,info]: fr){ w.str(k); w.str(info.name); w.u32((uint32_t)info.fields.size()); for(auto&[fn,ft]: info.fields){ w.str(fn); } w.u32((uint32_t)info.implements.size()); for(auto&s:info.implements) w.str(s); }
    // trait registry
    const auto& tr = ts.getTraitRegistry();
    w.u32((uint32_t)tr.size());
    for(auto&[k,info]: tr){ w.str(k); w.str(info.name); w.u32((uint32_t)info.extends.size()); for(auto&s:info.extends) w.str(s); }
    return w.buf;
}

void TypeStateSerializer::deserialize(const std::vector<uint8_t>& buffer, TypeSystem& ts) {
    Reader r(buffer);
    if(r.u8()!='T' || r.u8()!='S' || r.u8()!='1' || r.u8()!='1') throw std::runtime_error("bad ts magic");
    uint32_t n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string name=r.str(); int tag=r.i32(); (void)name; (void)tag; }
    n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string name=r.str(); int tag=r.i32(); (void)name; (void)tag; }
    n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string key=r.str(); std::string name=r.str(); uint32_t m=r.u32(); for(uint32_t j=0;j<m;j++) r.str(); m=r.u32(); for(uint32_t j=0;j<m;j++) r.str(); (void)key;(void)name; }
    n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string key=r.str(); std::string name=r.str(); uint32_t m=r.u32(); for(uint32_t j=0;j<m;j++) r.str(); (void)key;(void)name; }
}

} // namespace Frontend
} // namespace LM
