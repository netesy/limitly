#include "serializer.hh"
#include "scanner.hh"
#include "ast.hh"
#include "../backend/types.hh"
#include <stdexcept>
#include <cstring>
#include <variant>
#include <unordered_map>
#include <set>

namespace LM {
namespace Frontend {

// ---------- Binary helpers ----------
namespace {
struct Writer {
    std::vector<uint8_t> buf;
    std::unordered_map<const ::Type*, uint32_t> typeIds;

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
    std::vector<TypePtr> typeTable;

    Reader(const std::vector<uint8_t>& b): buf(b){}
    uint8_t u8(){ if(pos>=buf.size()) throw std::runtime_error("unexpected eof"); return buf[pos++]; }
    uint16_t u16(){ uint16_t v = u8(); v |= (uint16_t)u8()<<8; return v; }
    uint32_t u32(){ uint32_t v=0; for(int i=0;i<4;i++) v |= (uint32_t)u8()<<(i*8); return v; }
    int32_t i32(){ return (int32_t)u32(); }
    int64_t i64(){
        if(pos + 8 > buf.size()) throw std::runtime_error("unexpected eof");
        int64_t v=0; for(int i=0;i<8;i++) v |= (int64_t)buf[pos+i]<<(i*8); pos+=8; return v;
    }
    double dbl(){ uint64_t u=(uint64_t)i64(); double v; std::memcpy(&v,&u,8); return v; }
    bool boolean(){ return u8()!=0; }
    std::string str(){ uint32_t n=u32(); if(n > buf.size() - pos) throw std::runtime_error("str eof"); std::string s((const char*)&buf[pos], n); pos+=n; return s; }
    std::vector<uint8_t> bytes(){ uint32_t n=u32(); if(n > buf.size() - pos) throw std::runtime_error("bytes eof"); std::vector<uint8_t> v(buf.begin()+pos, buf.begin()+pos+n); pos+=n; return v; }
};

// Node kind tags
enum Kind : uint16_t {
    K_PROGRAM=1,
    // Statements
    K_EXPR_STMT, K_VAR_DECL, K_DESTRUCT, K_FUNC_DECL, K_FRAME_METHOD, K_BLOCK, K_IF, K_FOR, K_WHILE, K_ITER,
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
void serExpr(const std::shared_ptr<AST::Expression>& e, Writer& w);
void serStmt(const std::shared_ptr<AST::Statement>& s, Writer& w);
void serTypeAnn(const std::shared_ptr<AST::TypeAnnotation>& t, Writer& w);
void serType(const TypePtr& t, Writer& w);
void serBlockBody(const std::shared_ptr<AST::BlockStatement>& body, Writer& w);

std::shared_ptr<AST::Expression> deserExpr(Reader& r);
std::shared_ptr<AST::BlockStatement> deserBlockBody(Reader& r);
std::shared_ptr<AST::Statement> deserStmt(Reader& r);
std::shared_ptr<AST::TypeAnnotation> deserTypeAnn(Reader& r);
TypePtr deserType(Reader& r);

// Token helpers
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

// ---------- TypePtr serialization (shared table handles cycles and sharing) ----------
void serStringList(const std::vector<std::string>& v, Writer& w) {
    w.u32((uint32_t)v.size());
    for (const auto& s : v) w.str(s);
}
std::vector<std::string> deserStringList(Reader& r) {
    uint32_t n = r.u32();
    std::vector<std::string> v(n);
    for (auto& s : v) s = r.str();
    return v;
}
void serTypeList(const std::vector<TypePtr>& v, Writer& w) {
    w.u32((uint32_t)v.size());
    for (const auto& t : v) serType(t, w);
}
std::vector<TypePtr> deserTypeList(Reader& r) {
    uint32_t n = r.u32();
    std::vector<TypePtr> v(n);
    for (auto& t : v) t = deserType(r);
    return v;
}
void serNamedTypeList(const std::vector<std::pair<std::string, TypePtr>>& v, Writer& w) {
    w.u32((uint32_t)v.size());
    for (const auto& [name, t] : v) { w.str(name); serType(t, w); }
}
std::vector<std::pair<std::string, TypePtr>> deserNamedTypeList(Reader& r) {
    uint32_t n = r.u32();
    std::vector<std::pair<std::string, TypePtr>> v;
    v.reserve(n);
    for (uint32_t i = 0; i < n; ++i) { std::string name = r.str(); TypePtr t = deserType(r); v.emplace_back(std::move(name), std::move(t)); }
    return v;
}
void serTypeMap(const std::map<std::string, TypePtr>& m, Writer& w) {
    w.u32((uint32_t)m.size());
    for (const auto& [k, v] : m) { w.str(k); serType(v, w); }
}
std::map<std::string, TypePtr> deserTypeMap(Reader& r) {
    uint32_t n = r.u32();
    std::map<std::string, TypePtr> m;
    for (uint32_t i = 0; i < n; ++i) { std::string k = r.str(); m[k] = deserType(r); }
    return m;
}

void serType(const TypePtr& t, Writer& w) {
    if (!t) { w.u32(0); return; }
    auto it = w.typeIds.find(t.get());
    if (it != w.typeIds.end()) {
        w.u32(0x80000000u | it->second);
        return;
    }
    const uint32_t id = (uint32_t)w.typeIds.size() + 1;
    w.typeIds[t.get()] = id;
    w.u32(id);
    w.i32((int32_t)t->tag);
    w.boolean(t->isList);
    w.boolean(t->isDict);
    w.u8((uint8_t)t->extra.index());

    switch (t->extra.index()) {
    case 0: break; // monostate
    case 1: { // ListType
        const auto& x = std::get<ListType>(t->extra);
        serType(x.elementType, w);
        break;
    }
    case 2: { // DictType
        const auto& x = std::get<DictType>(t->extra);
        serType(x.keyType, w); serType(x.valueType, w);
        break;
    }
    case 3: { // TupleType
        const auto& x = std::get<TupleType>(t->extra);
        serTypeList(x.elementTypes, w);
        break;
    }
    case 4: { // EnumType
        const auto& x = std::get<EnumType>(t->extra);
        w.str(x.name);
        serStringList(x.values, w);
        w.u32((uint32_t)x.variantTypes.size());
        for (const auto& [k, v] : x.variantTypes) { w.str(k); serTypeList(v, w); }
        break;
    }
    case 5: { // FunctionType
        const auto& x = std::get<FunctionType>(t->extra);
        serTypeList(x.paramTypes, w);
        serType(x.returnType, w);
        serStringList(x.paramNames, w);
        w.u32((uint32_t)x.hasDefaultValues.size());
        for (bool b : x.hasDefaultValues) w.boolean(b);
        w.boolean(x.isVariadic);
        serStringList(x.typeParameters, w);
        w.boolean(x.isGeneric);
        break;
    }
    case 6: { // SumType
        const auto& x = std::get<SumType>(t->extra);
        serTypeList(x.variants, w);
        serStringList(x.variantNames, w);
        break;
    }
    case 7: { // UnionType
        const auto& x = std::get<UnionType>(t->extra);
        serTypeList(x.types, w);
        serStringList(x.variantNames, w);
        break;
    }
    case 8: { // ErrorUnionType
        const auto& x = std::get<ErrorUnionType>(t->extra);
        serType(x.successType, w);
        serStringList(x.errorTypes, w);
        w.boolean(x.isGenericError);
        break;
    }
    case 9: { // UserDefinedType
        const auto& x = std::get<UserDefinedType>(t->extra);
        w.str(x.name);
        w.u32((uint32_t)x.fields.size());
        for (const auto& f : x.fields) {
            w.str(f.first);
            w.u32((uint32_t)f.second.size());
            for (const auto& [k, v] : f.second) { w.str(k); serType(v, w); }
        }
        break;
    }
    case 10: { // FrameType
        const auto& x = std::get<FrameType>(t->extra);
        w.str(x.name);
        serNamedTypeList(x.fields, w);
        serStringList(x.implements, w);
        serTypeMap(x.methodSignatures, w);
        w.boolean(x.hasInit);
        w.boolean(x.hasDeinit);
        break;
    }
    case 11: { // TraitType
        const auto& x = std::get<TraitType>(t->extra);
        w.str(x.name);
        serNamedTypeList(x.methodSignatures, w);
        serStringList(x.extends, w);
        break;
    }
    case 12: { // TraitObjectType
        const auto& x = std::get<TraitObjectType>(t->extra);
        w.str(x.traitName);
        serType(x.underlyingType, w);
        break;
    }
    case 13: { // RefinedType: condition is a weak AST reference, not persisted
        const auto& x = std::get<RefinedType>(t->extra);
        serType(x.baseType, w);
        break;
    }
    case 14: { // CapabilityType
        const auto& x = std::get<CapabilityType>(t->extra);
        serType(x.valueType, w);
        w.str(x.region);
        w.i64(x.begin);
        w.i64(x.end);
        w.boolean(x.mutableAccess);
        break;
    }
    case 15: { // StructuralType
        const auto& x = std::get<StructuralType>(t->extra);
        serNamedTypeList(x.fields, w);
        w.boolean(x.hasRest);
        break;
    }
    default:
        throw std::runtime_error("unsupported Type extra variant");
    }
}

TypePtr deserType(Reader& r) {
    uint32_t ref = r.u32();
    if (ref == 0) return nullptr;
    if (ref & 0x80000000u) {
        uint32_t idx = ref & 0x7fffffffu;
        if (idx == 0 || idx > r.typeTable.size()) throw std::runtime_error("bad type reference");
        return r.typeTable[idx - 1];
    }
    if (ref != r.typeTable.size() + 1) throw std::runtime_error("out-of-order type id");
    TypeTag tag = (TypeTag)r.i32();
    auto t = std::make_shared<Type>(tag);
    t->isList = r.boolean();
    t->isDict = r.boolean();
    uint8_t variant = r.u8();
    r.typeTable.push_back(t);
    switch (variant) {
    case 0: break;
    case 1: { ListType x; x.elementType = deserType(r); t->extra = x; break; }
    case 2: { DictType x; x.keyType = deserType(r); x.valueType = deserType(r); t->extra = x; break; }
    case 3: { TupleType x; x.elementTypes = deserTypeList(r); t->extra = x; break; }
    case 4: {
        EnumType x; x.name = r.str(); x.values = deserStringList(r);
        uint32_t n = r.u32();
        for (uint32_t i = 0; i < n; ++i) { std::string k = r.str(); x.variantTypes[k] = deserTypeList(r); }
        t->extra = x; break;
    }
    case 5: {
        FunctionType x;
        x.paramTypes = deserTypeList(r);
        x.returnType = deserType(r);
        x.paramNames = deserStringList(r);
        uint32_t nb = r.u32();
        x.hasDefaultValues.resize(nb);
        for (uint32_t i = 0; i < nb; ++i) x.hasDefaultValues[i] = r.boolean();
        x.isVariadic = r.boolean();
        x.typeParameters = deserStringList(r);
        x.isGeneric = r.boolean();
        t->extra = x; break;
    }
    case 6: { SumType x; x.variants = deserTypeList(r); x.variantNames = deserStringList(r); t->extra = x; break; }
    case 7: { UnionType x; x.types = deserTypeList(r); x.variantNames = deserStringList(r); t->extra = x; break; }
    case 8: {
        ErrorUnionType x;
        x.successType = deserType(r);
        x.errorTypes = deserStringList(r);
        x.isGenericError = r.boolean();
        t->extra = x; break;
    }
    case 9: {
        UserDefinedType x; x.name = r.str();
        uint32_t n = r.u32();
        for (uint32_t i = 0; i < n; ++i) {
            std::string fname = r.str();
            std::map<std::string, TypePtr> fields;
            uint32_t m = r.u32();
            for (uint32_t j = 0; j < m; ++j) { std::string k = r.str(); fields[k] = deserType(r); }
            x.fields.emplace_back(std::move(fname), std::move(fields));
        }
        t->extra = x; break;
    }
    case 10: {
        FrameType x; x.name = r.str();
        x.fields = deserNamedTypeList(r);
        x.implements = deserStringList(r);
        x.methodSignatures = deserTypeMap(r);
        x.hasInit = r.boolean();
        x.hasDeinit = r.boolean();
        t->extra = x; break;
    }
    case 11: {
        TraitType x; x.name = r.str();
        x.methodSignatures = deserNamedTypeList(r);
        x.extends = deserStringList(r);
        t->extra = x; break;
    }
    case 12: { TraitObjectType x; x.traitName = r.str(); x.underlyingType = deserType(r); t->extra = x; break; }
    case 13: { RefinedType x; x.baseType = deserType(r); t->extra = x; break; }
    case 14: {
        CapabilityType x; x.valueType = deserType(r); x.region = r.str();
        x.begin = r.i64(); x.end = r.i64(); x.mutableAccess = r.boolean();
        t->extra = x; break;
    }
    case 15: { StructuralType x; x.fields = deserNamedTypeList(r); x.hasRest = r.boolean(); t->extra = x; break; }
    default: throw std::runtime_error("unsupported Type extra variant");
    }
    return t;
}

// ---------- Node base fields ----------
void serMemoryInfo(const AST::MemoryInfo& m, Writer& w) {
    w.i64((int64_t)m.region_id);
    w.i64((int64_t)m.generation);
    w.boolean(m.is_linear);
    w.boolean(m.is_moved);
    w.boolean(m.is_reference);
    w.str(m.target_linear_var);
    w.i32(m.creation_scope);
    w.boolean(m.needs_drop);
}
void deserMemoryInfo(AST::MemoryInfo& m, Reader& r) {
    m.region_id = (size_t)r.i64();
    m.generation = (size_t)r.i64();
    m.is_linear = r.boolean();
    m.is_moved = r.boolean();
    m.is_reference = r.boolean();
    m.target_linear_var = r.str();
    m.creation_scope = r.i32();
    m.needs_drop = r.boolean();
}

void serExprHead(const AST::Expression& e, uint16_t kind, Writer& w) {
    w.u16(kind);
    w.i32(e.line);
    serType(e.inferred_type, w);
    serMemoryInfo(e.memory_info, w);
}
void serStmtHead(const AST::Statement& s, uint16_t kind, Writer& w) {
    w.u16(kind);
    w.i32(s.line);
    serType(s.inferred_type, w);
    serMemoryInfo(s.memory_info, w);
    w.u32((uint32_t)s.annotations.size());
    for (const auto& a : s.annotations) serToken(a, w);
    w.i32((int32_t)s.visibility);
    w.boolean(s.hasExplicitVisibility);
}

// Struct to return node base fields without repeating the signature everywhere.
struct NodeBase {
    int line = 0;
    TypePtr inferred_type;
    AST::MemoryInfo memory_info;
    std::vector<LM::Frontend::Token> annotations;
    AST::VisibilityLevel visibility = AST::VisibilityLevel::Private;
    bool hasExplicitVisibility = false;
};
NodeBase readExprBase(Reader& r) {
    NodeBase b;
    b.line = r.i32();
    b.inferred_type = deserType(r);
    deserMemoryInfo(b.memory_info, r);
    return b;
}
NodeBase readStmtBase(Reader& r) {
    NodeBase b = readExprBase(r);
    uint32_t na = r.u32();
    b.annotations.resize(na);
    for (auto& a : b.annotations) a = deserToken(r);
    b.visibility = (AST::VisibilityLevel)r.i32();
    b.hasExplicitVisibility = r.boolean();
    return b;
}
template <typename T>
void applyExprBase(const std::shared_ptr<T>& node, const NodeBase& b) {
    if (!node) return;
    node->line = b.line;
    node->inferred_type = b.inferred_type;
    node->memory_info = b.memory_info;
}
template <typename T>
void applyStmtBase(const std::shared_ptr<T>& node, const NodeBase& b) {
    if (!node) return;
    node->line = b.line;
    node->inferred_type = b.inferred_type;
    node->memory_info = b.memory_info;
    node->annotations = b.annotations;
    node->visibility = b.visibility;
    node->hasExplicitVisibility = b.hasExplicitVisibility;
}

// --- TypeAnnotation ---
void serTypeAnn(const std::shared_ptr<AST::TypeAnnotation>& t, Writer& w) {
    if(!t){ w.u8(0); return; }
    w.u8(1);
    auto ft = std::dynamic_pointer_cast<AST::FunctionTypeAnnotation>(t);
    w.boolean(ft != nullptr);
    w.str(t->typeName);
    w.boolean(t->isOptional); w.boolean(t->isPrimitive); w.boolean(t->isUserDefined); w.boolean(t->isStructural);
    w.boolean(t->isUnion); w.boolean(t->isIntersection); w.boolean(t->isList); w.boolean(t->isDict);
    w.boolean(t->isFunction); w.boolean(t->isTuple); w.boolean(t->isDeferred); w.boolean(t->isRefined);
    w.boolean(t->hasRest);
    w.str(t->baseRecord);
    serStringList(t->baseRecords, w);
    w.u32((uint32_t)t->associatedTypes.size()); for(auto&x:t->associatedTypes) serTypeAnn(x,w);
    w.u32((uint32_t)t->unionTypes.size()); for(auto&x:t->unionTypes) serTypeAnn(x,w);
    w.u32((uint32_t)t->tupleTypes.size()); for(auto&x:t->tupleTypes) serTypeAnn(x,w);
    w.u32((uint32_t)t->structuralFields.size());
    for(auto&f:t->structuralFields){ w.str(f.name); serTypeAnn(f.type,w); }
    if(t->refinementCondition){ w.u8(1); serExpr(t->refinementCondition,w);} else w.u8(0);
    w.i32(t->line);
    if(t->returnType){ w.u8(1); serTypeAnn(t->returnType,w);} else w.u8(0);
    if(t->elementType){ w.u8(1); serTypeAnn(t->elementType,w);} else w.u8(0);
    if(t->keyType){ w.u8(1); serTypeAnn(t->keyType,w);} else w.u8(0);
    if(t->valueType){ w.u8(1); serTypeAnn(t->valueType,w);} else w.u8(0);
    w.boolean(t->isFallible);
    serStringList(t->errorTypes, w);
    w.boolean(t->isStagedCall); w.str(t->stagedCallName);
    w.u32((uint32_t)t->stagedCallArgs.size()); for(auto&x:t->stagedCallArgs) serTypeAnn(x,w);
    if(t->stagedCallValueArg){ w.u8(1); serExpr(t->stagedCallValueArg,w);} else w.u8(0);
    w.u32((uint32_t)t->functionParams.size()); for(auto&fp:t->functionParams) serTypeAnn(fp,w);
    w.u32((uint32_t)t->functionParameters.size());
    for(auto&fp:t->functionParameters){ w.str(fp.name); serTypeAnn(fp.type,w); w.boolean(fp.hasDefaultValue); }
    if(ft){
        w.u32((uint32_t)ft->parameters.size());
        for(auto&p:ft->parameters){ w.str(p.name); serTypeAnn(p.type,w); w.boolean(p.hasDefaultValue); }
        w.boolean(ft->isVariadic);
        if(ft->returnType){ w.u8(1); serTypeAnn(ft->returnType,w);} else w.u8(0);
    }
}

std::shared_ptr<AST::TypeAnnotation> deserTypeAnn(Reader& r) {
    if(r.u8()==0) return nullptr;
    bool isFuncType = r.boolean();
    std::shared_ptr<AST::TypeAnnotation> t_sptr;
    if(isFuncType) t_sptr = std::make_shared<AST::FunctionTypeAnnotation>();
    else t_sptr = std::make_shared<AST::TypeAnnotation>();
    auto& t = *t_sptr;
    t.typeName = r.str();
    t.isOptional=r.boolean(); t.isPrimitive=r.boolean(); t.isUserDefined=r.boolean(); t.isStructural=r.boolean();
    t.isUnion=r.boolean(); t.isIntersection=r.boolean(); t.isList=r.boolean(); t.isDict=r.boolean();
    t.isFunction=r.boolean(); t.isTuple=r.boolean(); t.isDeferred=r.boolean(); t.isRefined=r.boolean();
    t.hasRest=r.boolean();
    t.baseRecord=r.str();
    t.baseRecords = deserStringList(r);
    uint32_t n=r.u32(); t.associatedTypes.resize(n); for(auto&x:t.associatedTypes) x=deserTypeAnn(r);
    n=r.u32(); t.unionTypes.resize(n); for(auto&x:t.unionTypes) x=deserTypeAnn(r);
    n=r.u32(); t.tupleTypes.resize(n); for(auto&x:t.tupleTypes) x=deserTypeAnn(r);
    n=r.u32(); t.structuralFields.resize(n); for(auto&f:t.structuralFields){ f.name=r.str(); f.type=deserTypeAnn(r); }
    if(r.u8()) t.refinementCondition=deserExpr(r);
    t.line=r.i32();
    if(r.u8()) t.returnType=deserTypeAnn(r);
    if(r.u8()) t.elementType=deserTypeAnn(r);
    if(r.u8()) t.keyType=deserTypeAnn(r);
    if(r.u8()) t.valueType=deserTypeAnn(r);
    t.isFallible=r.boolean();
    t.errorTypes = deserStringList(r);
    t.isStagedCall=r.boolean(); t.stagedCallName=r.str();
    n=r.u32(); t.stagedCallArgs.resize(n); for(auto&x:t.stagedCallArgs) x=deserTypeAnn(r);
    if(r.u8()) t.stagedCallValueArg=deserExpr(r);
    n=r.u32(); t.functionParams.resize(n); for(auto&fp:t.functionParams) fp=deserTypeAnn(r);
    n=r.u32(); t.functionParameters.resize(n); for(auto&fp:t.functionParameters){ fp.name=r.str(); fp.type=deserTypeAnn(r); fp.hasDefaultValue=r.boolean(); }
    if(isFuncType){
        auto ft = std::static_pointer_cast<AST::FunctionTypeAnnotation>(t_sptr);
        n=r.u32(); ft->parameters.resize(n);
        for(auto&p:ft->parameters){ p.name=r.str(); p.type=deserTypeAnn(r); p.hasDefaultValue=r.boolean(); }
        ft->isVariadic=r.boolean();
        if(r.u8()) ft->returnType=deserTypeAnn(r);
    }
    return t_sptr;
}

// --- Expression serialization ---
void serExpr(const std::shared_ptr<AST::Expression>& e, Writer& w) {
    if(!e){ w.u16(K_NULL_NODE); return; }
    if(auto x=std::dynamic_pointer_cast<AST::BinaryExpr>(e)){
        serExprHead(*x,K_BINARY,w); serExpr(x->left,w); w.u32((uint32_t)x->op); serExpr(x->right,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::UnaryExpr>(e)){
        serExprHead(*x,K_UNARY,w); w.u32((uint32_t)x->op); serExpr(x->right,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::InterpolatedStringExpr>(e)){
        serExprHead(*x,K_INTERP_STR,w); w.u32((uint32_t)x->parts.size());
        for(auto&p:x->parts){ if(std::holds_alternative<std::string>(p)){w.u8(0);w.str(std::get<std::string>(p));}else{w.u8(1);serExpr(std::get<std::shared_ptr<AST::Expression>>(p),w);} }
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::LiteralExpr>(e)){
        serExprHead(*x,K_LITERAL,w);
        if(std::holds_alternative<std::string>(x->value)){ w.u8(0); w.str(std::get<std::string>(x->value)); }
        else if(std::holds_alternative<bool>(x->value)){ w.u8(1); w.boolean(std::get<bool>(x->value)); }
        else if(std::holds_alternative<std::nullptr_t>(x->value)){ w.u8(2); }
        else { throw std::runtime_error("unsupported literal value variant"); }
        w.u32((uint32_t)x->literalType); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::VariableExpr>(e)){
        serExprHead(*x,K_VARIABLE,w); w.str(x->name); return;
    }
    if(std::dynamic_pointer_cast<AST::ThisExpr>(e)){ serExprHead(*e,K_THIS,w); return; }
    if(std::dynamic_pointer_cast<AST::SuperExpr>(e)){ serExprHead(*e,K_SUPER,w); return; }
    if(auto x=std::dynamic_pointer_cast<AST::CallExpr>(e)){
        serExprHead(*x,K_CALL,w); serExpr(x->callee,w);
        w.u32((uint32_t)x->arguments.size()); for(auto&a:x->arguments) serExpr(a,w);
        w.u32((uint32_t)x->namedArgs.size()); for(auto&[k,v]:x->namedArgs){w.str(k);serExpr(v,w);}
        if(x->foldedConst){w.u8(1);serExpr(x->foldedConst,w);}else w.u8(0);
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::CallClosureExpr>(e)){
        serExprHead(*x,K_CALLCLOSURE,w); serExpr(x->closure,w);
        w.u32((uint32_t)x->arguments.size()); for(auto&a:x->arguments) serExpr(a,w);
        w.u32((uint32_t)x->namedArgs.size()); for(auto&[k,v]:x->namedArgs){w.str(k);serExpr(v,w);}
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::CastExpr>(e)){
        serExprHead(*x,K_CAST,w); serExpr(x->expression,w); serTypeAnn(x->targetType,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::AssignExpr>(e)){
        serExprHead(*x,K_ASSIGN,w); w.str(x->name);
        if(x->object){w.u8(1);serExpr(x->object,w);}else w.u8(0);
        if(x->member){w.u8(1);w.str(*x->member);}else w.u8(0);
        if(x->index){w.u8(1);serExpr(x->index,w);}else w.u8(0);
        serExpr(x->value,w); w.u32((uint32_t)x->op); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::GroupingExpr>(e)){
        serExprHead(*x,K_GROUPING,w); serExpr(x->expression,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::IndexExpr>(e)){
        serExprHead(*x,K_INDEX,w); serExpr(x->object,w); serExpr(x->index,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::MemberExpr>(e)){
        serExprHead(*x,K_MEMBER,w); serExpr(x->object,w); w.str(x->name); w.boolean(x->isSafeAccess); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ListExpr>(e)){
        serExprHead(*x,K_LIST,w); w.u32((uint32_t)x->elements.size()); for(auto&el:x->elements) serExpr(el,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TupleExpr>(e)){
        serExprHead(*x,K_TUPLE,w); w.u32((uint32_t)x->elements.size()); for(auto&el:x->elements) serExpr(el,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::DictExpr>(e)){
        serExprHead(*x,K_DICT,w); w.u32((uint32_t)x->entries.size()); for(auto&[k,v]:x->entries){serExpr(k,w);serExpr(v,w);} return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ObjectLiteralExpr>(e)){
        serExprHead(*x,K_OBJLIT,w); w.str(x->constructorName);
        w.u32((uint32_t)x->properties.size()); for(auto&[k,v]:x->properties){w.str(k);serExpr(v,w);} return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::FrameInstantiationExpr>(e)){
        serExprHead(*x,K_FRAMEINST,w); w.str(x->frameName);
        w.u32((uint32_t)x->positionalArgs.size()); for(auto&a:x->positionalArgs) serExpr(a,w);
        w.u32((uint32_t)x->namedArgs.size()); for(auto&[k,v]:x->namedArgs){w.str(k);serExpr(v,w);} return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::RangeExpr>(e)){
        serExprHead(*x,K_RANGE,w); serExpr(x->start,w); serExpr(x->end,w);
        if(x->step){w.u8(1);serExpr(x->step,w);}else w.u8(0);
        w.boolean(x->inclusive); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ChannelOfferExpr>(e)){
        serExprHead(*x,K_CHANNEL_OFFER,w); serExpr(x->value,w); serExpr(x->channel,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ChannelPollExpr>(e)){
        serExprHead(*x,K_CHANNEL_POLL,w); serExpr(x->channel,w); w.str(x->target); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ChannelSendExpr>(e)){
        serExprHead(*x,K_CHANNEL_SEND,w); serExpr(x->value,w); serExpr(x->channel,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ChannelRecvExpr>(e)){
        serExprHead(*x,K_CHANNEL_RECV,w); serExpr(x->channel,w); w.str(x->target); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TypePatternExpr>(e)){
        serExprHead(*x,K_TYPE_PATTERN,w); serTypeAnn(x->type,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::OrPatternExpr>(e)){
        serExprHead(*x,K_OR_PATTERN,w); w.u32((uint32_t)x->patterns.size()); for(auto&p:x->patterns) serExpr(p,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::BindingPatternExpr>(e)){
        serExprHead(*x,K_BINDING_PATTERN,w); w.str(x->typeName);
        w.u32((uint32_t)x->patterns.size()); for(auto&p:x->patterns) serExpr(p,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ListPatternExpr>(e)){
        serExprHead(*x,K_LIST_PATTERN,w); w.u32((uint32_t)x->elements.size()); for(auto&el:x->elements) serExpr(el,w);
        if(x->restElement){w.u8(1);w.str(*x->restElement);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::DictPatternExpr>(e)){
        serExprHead(*x,K_DICT_PATTERN,w); w.u32((uint32_t)x->fields.size());
        for(auto&f:x->fields){w.str(f.key); if(f.pattern){w.u8(1);serExpr(f.pattern,w);}else w.u8(0);}
        w.boolean(x->hasRestElement);
        if(x->restBinding){w.u8(1);w.str(*x->restBinding);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TuplePatternExpr>(e)){
        serExprHead(*x,K_TUPLE_PATTERN,w); w.u32((uint32_t)x->elements.size()); for(auto&el:x->elements) serExpr(el,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ValPatternExpr>(e)){
        serExprHead(*x,K_VAL_PATTERN,w); w.str(x->variableName); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ErrPatternExpr>(e)){
        serExprHead(*x,K_ERR_PATTERN,w); w.str(x->variableName);
        if(x->errorType){w.u8(1);w.str(*x->errorType);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ErrorTypePatternExpr>(e)){
        serExprHead(*x,K_ERRTYPE_PATTERN,w); w.str(x->errorType);
        serStringList(x->parameterNames, w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::LambdaExpr>(e)){
        serExprHead(*x,K_LAMBDA,w);
        w.u32((uint32_t)x->params.size());
        for(auto&p:x->params){w.str(p.first); serTypeAnn(p.second,w);}
        serBlockBody(x->body, w);
        if(x->returnType && *x->returnType){w.u8(1);serTypeAnn(*x->returnType,w);}else w.u8(0);
        serStringList(x->capturedVars, w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TypeLiteralExpr>(e)){
        serExprHead(*x,K_TYPE_LITERAL,w); serTypeAnn(x->annotation,w); serType(x->resolvedType,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::FallibleExpr>(e)){
        serExprHead(*x,K_FALLIBLE,w); serExpr(x->expression,w);
        if(x->elseHandler){w.u8(1); serStmt(x->elseHandler,w);}else w.u8(0);
        w.str(x->elseVariable); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ErrorConstructExpr>(e)){
        serExprHead(*x,K_ERROR_CONSTRUCT,w); w.str(x->errorType);
        w.u32((uint32_t)x->arguments.size()); for(auto&a:x->arguments) serExpr(a,w);
        w.u8(x->payload?1:0); if(x->payload) serExpr(x->payload,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::OkConstructExpr>(e)){
        serExprHead(*x,K_OK_CONSTRUCT,w); if(x->value){w.u8(1);serExpr(x->value,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::SomeConstructExpr>(e)){
        serExprHead(*x,K_SOME,w); if(x->value){w.u8(1);serExpr(x->value,w);}else w.u8(0); return;
    }
    if(std::dynamic_pointer_cast<AST::NoneConstructExpr>(e)){ serExprHead(*e,K_NONE,w); return; }
    if(auto x=std::dynamic_pointer_cast<AST::TypedHoleExpr>(e)){
        serExprHead(*x,K_TYPED_HOLE,w); w.str(x->name); serType(x->expected_type,w);
        w.u32((uint32_t)x->lexical_bindings.size());
        for(auto&[name,type]:x->lexical_bindings){ w.str(name); serType(type,w); } return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ErrorExpr>(e)){
        serExprHead(*x,K_ERROR_EXPR,w); w.str(x->message); w.i32(x->column); w.i32(x->endColumn); w.str(x->lexeme); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::StagedExpr>(e)){
        serExprHead(*x,K_STAGED_EXPR,w);
        if(x->expression){w.u8(1);serExpr(x->expression,w);}else w.u8(0);
        serBlockBody(x->block, w);
        w.boolean(x->synthesized); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::MakeLinearExpr>(e)){
        serExprHead(*x,K_MAKE_LINEAR,w); serExpr(x->value,w); w.i64((int64_t)x->region_id); w.i64((int64_t)x->generation); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::MakeRefExpr>(e)){
        serExprHead(*x,K_MAKE_REF,w); w.str(x->target_var); w.boolean(x->is_mutable); w.i64((int64_t)x->creation_scope); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::MoveExpr>(e)){
        serExprHead(*x,K_MOVE,w); serExpr(x->value,w); w.str(x->source_var); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::DropExpr>(e)){
        serExprHead(*x,K_DROP,w); serExpr(x->value,w); w.str(x->target_var); return;
    }
    throw std::runtime_error("unsupported AST expression node");
}

// --- Statement serialization ---
void serFrameFields(const std::vector<std::shared_ptr<AST::FrameField>>& fields, Writer& w) {
    w.u32((uint32_t)fields.size());
    for(auto&f:fields){
        w.str(f->name); serTypeAnn(f->type,w); w.u32((uint32_t)f->visibility);
        if(f->defaultValue){w.u8(1);serExpr(f->defaultValue,w);}else w.u8(0);
        w.boolean(f->isConst); w.i32(f->line);
    }
}
std::vector<std::shared_ptr<AST::FrameField>> deserFrameFields(Reader& r) {
    uint32_t n = r.u32();
    std::vector<std::shared_ptr<AST::FrameField>> fields;
    fields.reserve(n);
    for(uint32_t i=0;i<n;i++){
        auto f=std::make_shared<AST::FrameField>();
        f->name=r.str(); f->type=deserTypeAnn(r); f->visibility=(AST::VisibilityLevel)r.u32();
        if(r.u8()) f->defaultValue=deserExpr(r);
        f->isConst=r.boolean(); f->line=r.i32();
        fields.push_back(f);
    }
    return fields;
}
void serOptionalParams(const std::vector<std::pair<std::string, std::pair<std::shared_ptr<AST::TypeAnnotation>, std::shared_ptr<AST::Expression>>>>& params, Writer& w) {
    w.u32((uint32_t)params.size());
    for(auto&op:params){
        w.str(op.first); serTypeAnn(op.second.first,w);
        if(op.second.second){w.u8(1);serExpr(op.second.second,w);}else w.u8(0);
    }
}
std::vector<std::pair<std::string, std::pair<std::shared_ptr<AST::TypeAnnotation>, std::shared_ptr<AST::Expression>>>> deserOptionalParams(Reader& r) {
    uint32_t n = r.u32();
    std::vector<std::pair<std::string, std::pair<std::shared_ptr<AST::TypeAnnotation>, std::shared_ptr<AST::Expression>>>> out;
    out.reserve(n);
    for(uint32_t i=0;i<n;i++){
        std::string name=r.str();
        auto type=deserTypeAnn(r);
        std::shared_ptr<AST::Expression> def;
        if(r.u8()) def=deserExpr(r);
        out.push_back({name,{type,def}});
    }
    return out;
}
void serBlockBody(const std::shared_ptr<AST::BlockStatement>& body, Writer& w) {
    if(!body){ w.u8(0); return; }
    w.u8(1);
    serStmtHead(*body, K_BLOCK, w);
    w.u32((uint32_t)body->statements.size());
    for(auto&s:body->statements) serStmt(s,w);
}
std::shared_ptr<AST::BlockStatement> deserBlockBody(Reader& r) {
    if(!r.u8()) return nullptr;
    uint16_t k = r.u16();
    if(k != K_BLOCK) throw std::runtime_error("expected block node");
    auto s=std::make_shared<AST::BlockStatement>();
    auto b=readStmtBase(r);
    applyStmtBase(s,b);
    uint32_t m=r.u32();
    s->statements.resize(m);
    for(auto&st:s->statements) st=deserStmt(r);
    return s;
}
void serTypeAnnList(const std::vector<std::shared_ptr<AST::TypeAnnotation>>& v, Writer& w) {
    w.u32((uint32_t)v.size()); for(auto&t:v) serTypeAnn(t,w);
}
std::vector<std::shared_ptr<AST::TypeAnnotation>> deserTypeAnnList(Reader& r) {
    uint32_t n=r.u32(); std::vector<std::shared_ptr<AST::TypeAnnotation>> v(n);
    for(auto&t:v) t=deserTypeAnn(r); return v;
}

void serStmt(const std::shared_ptr<AST::Statement>& s, Writer& w) {
    if(!s){ w.u16(K_NULL_NODE); return; }
    if(auto x=std::dynamic_pointer_cast<AST::ExprStatement>(s)){
        serStmtHead(*x,K_EXPR_STMT,w); serExpr(x->expression,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::VarDeclaration>(s)){
        serStmtHead(*x,K_VAR_DECL,w); w.str(x->name);
        if(x->type && *x->type){w.u8(1);serTypeAnn(*x->type,w);}else w.u8(0);
        if(x->initializer){w.u8(1);serExpr(x->initializer,w);}else w.u8(0);
        w.u32((uint32_t)x->visibility); w.boolean(x->isStatic); w.boolean(x->isConst); w.boolean(x->gpuShared); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::DestructuringDeclaration>(s)){
        serStmtHead(*x,K_DESTRUCT,w); serStringList(x->names,w);
        if(x->initializer){w.u8(1);serExpr(x->initializer,w);}else w.u8(0);
        w.boolean(x->isTuple); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::FunctionDeclaration>(s)){
        serStmtHead(*x,K_FUNC_DECL,w); w.str(x->name);
        w.u32((uint32_t)x->params.size()); for(auto&p:x->params){w.str(p.first);serTypeAnn(p.second,w);}
        w.u32((uint32_t)x->stagedParams.size()); for(auto b:x->stagedParams) w.boolean(b);
        serOptionalParams(x->optionalParams,w);
        if(x->returnType && *x->returnType){w.u8(1);serTypeAnn(*x->returnType,w);}else w.u8(0);
        serBlockBody(x->body,w);
        w.boolean(x->throws); w.boolean(x->isPure);
        serStringList(x->genericParams,w);
        w.boolean(x->isStaged); w.boolean(x->canFail); w.boolean(x->isGenericTemplate);
        w.u32((uint32_t)x->templateTokens.size()); for(auto&t:x->templateTokens) serToken(t,w);
        serStringList(x->declaredErrorTypes,w);
        w.u32((uint32_t)x->visibility); w.boolean(x->isStatic);
        serStringList(x->effects,w); serStringList(x->capabilities,w);
        w.u32((uint32_t)x->gpuStage);
        w.u32((uint32_t)x->gpuThreads.size()); for(auto&ge:x->gpuThreads) serExpr(ge,w);
        if(x->gpuMaxVertices){w.u8(1);serExpr(x->gpuMaxVertices,w);}else w.u8(0);
        if(x->gpuMaxPrimitives){w.u8(1);serExpr(x->gpuMaxPrimitives,w);}else w.u8(0);
        w.boolean(x->isGenerated);
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::FrameMethod>(s)){
        serStmtHead(*x,K_FRAME_METHOD,w);
        w.str(x->name);
        w.u32((uint32_t)x->parameters.size()); for(auto&p:x->parameters){w.str(p.first);serTypeAnn(p.second,w);}
        serOptionalParams(x->optionalParams,w);
        if(x->returnType){w.u8(1);serTypeAnn(x->returnType,w);}else w.u8(0);
        serBlockBody(x->body,w);
        w.u32((uint32_t)x->visibility);
        w.boolean(x->isInit); w.boolean(x->isDeinit); w.boolean(x->isStatic);
        w.boolean(x->isGenericTemplate); w.boolean(x->isPure);
        serStringList(x->effects,w); serStringList(x->capabilities,w);
        w.boolean(x->isGenerated);
        w.u32((uint32_t)x->templateTokens.size()); for(auto&t:x->templateTokens) serToken(t,w);
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::BlockStatement>(s)){
        // Nested block: body is serialized inline with its own head.
        serStmtHead(*x,K_BLOCK,w);
        w.u32((uint32_t)x->statements.size()); for(auto&st:x->statements) serStmt(st,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::IfStatement>(s)){
        serStmtHead(*x,K_IF,w); serExpr(x->condition,w);
        if(x->thenBranch){w.u8(1);serStmt(x->thenBranch,w);}else w.u8(0);
        if(x->elseBranch){w.u8(1);serStmt(x->elseBranch,w);}else w.u8(0);
        w.i32(x->const_branch); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ForStatement>(s)){
        serStmtHead(*x,K_FOR,w);
        if(x->initializer){w.u8(1);serStmt(x->initializer,w);}else w.u8(0);
        if(x->condition){w.u8(1);serExpr(x->condition,w);}else w.u8(0);
        if(x->increment){w.u8(1);serExpr(x->increment,w);}else w.u8(0);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::WhileStatement>(s)){
        serStmtHead(*x,K_WHILE,w); serExpr(x->condition,w);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::IterStatement>(s)){
        serStmtHead(*x,K_ITER,w); serStringList(x->loopVars,w); serExpr(x->iterable,w);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ReturnStatement>(s)){
        serStmtHead(*x,K_RETURN,w); if(x->value){w.u8(1);serExpr(x->value,w);}else w.u8(0); return;
    }
    if(std::dynamic_pointer_cast<AST::BreakStatement>(s)){ serStmtHead(*s,K_BREAK,w); return; }
    if(std::dynamic_pointer_cast<AST::ContinueStatement>(s)){ serStmtHead(*s,K_CONTINUE,w); return; }
    if(auto x=std::dynamic_pointer_cast<AST::ParallelStatement>(s)){
        serStmtHead(*x,K_PARALLEL,w); w.str(x->cores); w.str(x->timeout); w.str(x->grace); w.str(x->on_error);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0);
        w.u32((uint32_t)x->slice_capabilities.size());
        for(auto&c:x->slice_capabilities){ w.str(c.collection); w.str(c.index_variable); w.i64(c.begin); w.i64(c.end); w.boolean(c.mutable_access); serType(c.capability_type,w); }
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ConcurrentStatement>(s)){
        serStmtHead(*x,K_CONCURRENT,w); w.str(x->channel); w.str(x->channelParam); w.str(x->mode); w.str(x->cores);
        w.str(x->onError); w.str(x->timeout); w.str(x->on_error); w.str(x->grace); w.str(x->onTimeout);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TaskStatement>(s)){
        serStmtHead(*x,K_TASK,w); w.str(x->loopVar);
        if(x->iterable){w.u8(1);serExpr(x->iterable,w);}else w.u8(0);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0);
        w.str(x->task_function_name); w.str(x->channel_param); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::WorkerStatement>(s)){
        serStmtHead(*x,K_WORKER,w); w.str(x->param); w.str(x->paramName);
        if(x->iterable){w.u8(1);serExpr(x->iterable,w);}else w.u8(0);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0);
        w.str(x->worker_function_name); w.str(x->channel_param); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ImportStatement>(s)){
        serStmtHead(*x,K_IMPORT,w); w.str(x->modulePath); w.boolean(x->isStringLiteralPath);
        if(x->alias){w.u8(1);w.str(*x->alias);}else w.u8(0);
        if(x->filter){ w.u8(1); w.u32((uint32_t)x->filter->type); serStringList(x->filter->identifiers,w);
            w.u32((uint32_t)x->filter->renames.size()); for(auto&[k,v]:x->filter->renames){w.str(k);w.str(v);} } else w.u8(0);
        if(x->fromLibrary){w.u8(1);w.str(*x->fromLibrary);}else w.u8(0);
        w.u32((uint32_t)x->visibility); w.boolean(x->hasExplicitVisibility); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::EnumDeclaration>(s)){
        serStmtHead(*x,K_ENUM,w); w.str(x->name);
        w.u32((uint32_t)x->variants.size());
        for(auto&v:x->variants){ w.str(v.first); serTypeAnnList(v.second,w); } return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::MatchStatement>(s)){
        serStmtHead(*x,K_MATCH,w); serExpr(x->value,w);
        w.u32((uint32_t)x->cases.size());
        for(auto&c:x->cases){
            serExpr(c.pattern,w);
            if(c.guard){w.u8(1);serExpr(c.guard,w);}else w.u8(0);
            if(c.body){w.u8(1);serStmt(c.body,w);}else w.u8(0);
        }
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TypeDeclaration>(s)){
        serStmtHead(*x,K_TYPE_DECL,w); w.str(x->name); serTypeAnn(x->type,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::TraitDeclaration>(s)){
        serStmtHead(*x,K_TRAIT,w); w.str(x->name);
        w.u32((uint32_t)x->methods.size()); for(auto&m:x->methods) serStmt(m,w);
        serStringList(x->extends,w);
        w.boolean(x->isOpen); w.boolean(x->isStaged); w.boolean(x->isGenerated);
        w.u32((uint32_t)x->templateParams.size());
        for(auto&tp:x->templateParams){ w.str(tp.name); serTypeAnn(tp.bound,w); }
        w.u32((uint32_t)x->templateBodyTokens.size()); for(auto&t:x->templateBodyTokens) serToken(t,w);
        serStringList(x->method_names,w);
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::MixinDeclaration>(s)){
        serStmtHead(*x,K_MIXIN,w); w.str(x->name);
        serFrameFields(x->fields,w);
        w.u32((uint32_t)x->methods.size()); for(auto&m:x->methods) serStmt(m,w);
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::EmbedStatement>(s)){
        serStmtHead(*x,K_EMBED,w); w.str(x->typeName); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::FrameDeclaration>(s)){
        serStmtHead(*x,K_FRAME,w); w.str(x->name);
        serFrameFields(x->fields,w);
        w.u32((uint32_t)x->methods.size()); for(auto&m:x->methods) serStmt(m,w);
        serStringList(x->implements,w);
        w.u32((uint32_t)x->embeds.size()); for(auto&e:x->embeds) serStmt(e,w);
        serStringList(x->mixins,w);
        w.u32((uint32_t)x->implementsAnnotations.size()); for(auto&a:x->implementsAnnotations) serTypeAnn(a,w);
        if(x->init){w.u8(1);serStmt(x->init,w);}else w.u8(0);
        if(x->deinit){w.u8(1);serStmt(x->deinit,w);}else w.u8(0);
        w.u32((uint32_t)x->templateBodyTokens.size()); for(auto&t:x->templateBodyTokens) serToken(t,w);
        w.u32((uint32_t)x->visibility); w.boolean(x->hasExplicitVisibility);
        w.boolean(x->isStaged); w.boolean(x->isGenerated);
        w.u32((uint32_t)x->templateParams.size());
        for(auto&tp:x->templateParams){ w.str(tp.name); serTypeAnn(tp.bound,w); }
        return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ModuleDeclaration>(s)){
        serStmtHead(*x,K_MODULE,w); w.str(x->name);
        w.u32((uint32_t)x->publicMembers.size()); for(auto&m:x->publicMembers) serStmt(m,w);
        w.u32((uint32_t)x->protectedMembers.size()); for(auto&m:x->protectedMembers) serStmt(m,w);
        w.u32((uint32_t)x->privateMembers.size()); for(auto&m:x->privateMembers) serStmt(m,w); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::UnsafeStatement>(s)){
        serStmtHead(*x,K_UNSAFE,w);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::ContractStatement>(s)){
        serStmtHead(*x,K_CONTRACT,w); serExpr(x->condition,w);
        if(x->message){w.u8(1);serExpr(x->message,w);}else w.u8(0);
        w.u32((uint32_t)x->verification_state); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::StagedBlockStatement>(s)){
        serStmtHead(*x,K_STAGED_BLOCK,w);
        if(x->body){w.u8(1);serStmt(x->body,w);}else w.u8(0); return;
    }
    if(auto x=std::dynamic_pointer_cast<AST::StagedStatement>(s)){
        serStmtHead(*x,K_STAGED_STMT,w);
        if(x->declaration){w.u8(1);serStmt(x->declaration,w);}else w.u8(0);
        if(x->block){w.u8(1);serStmt(x->block,w);}else w.u8(0);
        if(x->expression){w.u8(1);serExpr(x->expression,w);}else w.u8(0); return;
    }
    throw std::runtime_error("unsupported AST statement node");
}

} // anonymous namespace

// --- Program ---
std::vector<uint8_t> ASTSerializer::serialize(const std::shared_ptr<AST::Program>& program) {
    Writer w;
    w.u8('A'); w.u8('S'); w.u8('T'); w.u8('2');
    if(!program){ w.u32(0); return w.buf; }
    w.i32(program->line);
    serType(program->inferred_type, w);
    w.u32((uint32_t)program->statements.size());
    for(auto&s: program->statements) serStmt(s,w);
    w.u32((uint32_t)program->imported_symbols.size());
    for(auto&[k,v]: program->imported_symbols){ w.str(k); serStmt(v,w); }
    return w.buf;
}

std::shared_ptr<AST::Program> ASTSerializer::deserialize(const std::vector<uint8_t>& buffer) {
    Reader r(buffer);
    if(r.u8()!='A' || r.u8()!='S' || r.u8()!='T' || r.u8()!='2') throw std::runtime_error("bad AST magic");
    auto prog = std::make_shared<AST::Program>();
    prog->line = r.i32();
    prog->inferred_type = deserType(r);
    uint32_t n = r.u32();
    prog->statements.resize(n);
    for(uint32_t i=0;i<n;i++) prog->statements[i] = deserStmt(r);
    uint32_t ns = r.u32();
    for(uint32_t i=0;i<ns;i++){ std::string k=r.str(); prog->imported_symbols[k]=deserStmt(r); }
    if(r.pos != buffer.size()) throw std::runtime_error("trailing AST bytes");
    return prog;
}

namespace {
std::shared_ptr<AST::Expression> deserExpr(Reader& r) {
    uint16_t k = r.u16();
    if(k == K_NULL_NODE) return nullptr;
    NodeBase b = readExprBase(r);
    std::shared_ptr<AST::Expression> out;
    switch(k) {
    case K_BINARY: { auto e=std::make_shared<AST::BinaryExpr>(); e->left=deserExpr(r); e->op=(LM::Frontend::TokenType)r.u32(); e->right=deserExpr(r); out=e; break;}
    case K_UNARY: { auto e=std::make_shared<AST::UnaryExpr>(); e->op=(LM::Frontend::TokenType)r.u32(); e->right=deserExpr(r); out=e; break;}
    case K_INTERP_STR: { auto e=std::make_shared<AST::InterpolatedStringExpr>(); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ if(r.u8()==0){ e->addStringPart(r.str()); } else { e->addExpressionPart(deserExpr(r)); } } out=e; break;}
    case K_LITERAL: { auto e=std::make_shared<AST::LiteralExpr>(); uint8_t t=r.u8(); if(t==0) e->value=r.str(); else if(t==1) e->value=r.boolean(); else if(t==2) e->value=nullptr; else throw std::runtime_error("bad literal tag"); e->literalType=(LM::Frontend::TokenType)r.u32(); out=e; break;}
    case K_VARIABLE: { auto e=std::make_shared<AST::VariableExpr>(); e->name=r.str(); out=e; break;}
    case K_THIS: out=std::make_shared<AST::ThisExpr>(); break;
    case K_SUPER: out=std::make_shared<AST::SuperExpr>(); break;
    case K_CALL: { auto e=std::make_shared<AST::CallExpr>(); e->callee=deserExpr(r); uint32_t n=r.u32(); e->arguments.resize(n); for(auto&a:e->arguments) a=deserExpr(r); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string key=r.str(); e->namedArgs[key]=deserExpr(r);} if(r.u8()) e->foldedConst=deserExpr(r); out=e; break;}
    case K_CALLCLOSURE: { auto e=std::make_shared<AST::CallClosureExpr>(); e->closure=deserExpr(r); uint32_t n=r.u32(); e->arguments.resize(n); for(auto&a:e->arguments) a=deserExpr(r); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string key=r.str(); e->namedArgs[key]=deserExpr(r);} out=e; break;}
    case K_CAST: { auto e=std::make_shared<AST::CastExpr>(); e->expression=deserExpr(r); e->targetType=deserTypeAnn(r); out=e; break;}
    case K_ASSIGN: { auto e=std::make_shared<AST::AssignExpr>(); e->name=r.str(); if(r.u8()) e->object=deserExpr(r); if(r.u8()){std::string m=r.str(); e->member=m;} if(r.u8()) e->index=deserExpr(r); e->value=deserExpr(r); e->op=(LM::Frontend::TokenType)r.u32(); out=e; break;}
    case K_GROUPING: { auto e=std::make_shared<AST::GroupingExpr>(); e->expression=deserExpr(r); out=e; break;}
    case K_INDEX: { auto e=std::make_shared<AST::IndexExpr>(); e->object=deserExpr(r); e->index=deserExpr(r); out=e; break;}
    case K_MEMBER: { auto e=std::make_shared<AST::MemberExpr>(); e->object=deserExpr(r); e->name=r.str(); e->isSafeAccess=r.boolean(); out=e; break;}
    case K_LIST: { auto e=std::make_shared<AST::ListExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); out=e; break;}
    case K_TUPLE: { auto e=std::make_shared<AST::TupleExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); out=e; break;}
    case K_DICT: { auto e=std::make_shared<AST::DictExpr>(); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ auto kk=deserExpr(r); auto vv=deserExpr(r); e->entries.push_back({kk,vv}); } out=e; break;}
    case K_OBJLIT: { auto e=std::make_shared<AST::ObjectLiteralExpr>(); e->constructorName=r.str(); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ std::string key=r.str(); e->properties[key]=deserExpr(r);} out=e; break;}
    case K_FRAMEINST: { auto e=std::make_shared<AST::FrameInstantiationExpr>(); e->frameName=r.str(); uint32_t n=r.u32(); e->positionalArgs.resize(n); for(auto&a:e->positionalArgs) a=deserExpr(r); n=r.u32(); for(uint32_t i=0;i<n;i++){std::string key=r.str(); e->namedArgs[key]=deserExpr(r);} out=e; break;}
    case K_RANGE: { auto e=std::make_shared<AST::RangeExpr>(); e->start=deserExpr(r); e->end=deserExpr(r); if(r.u8()) e->step=deserExpr(r); e->inclusive=r.boolean(); out=e; break;}
    case K_CHANNEL_OFFER: { auto e=std::make_shared<AST::ChannelOfferExpr>(); e->value=deserExpr(r); e->channel=deserExpr(r); out=e; break;}
    case K_CHANNEL_POLL: { auto e=std::make_shared<AST::ChannelPollExpr>(); e->channel=deserExpr(r); e->target=r.str(); out=e; break;}
    case K_CHANNEL_SEND: { auto e=std::make_shared<AST::ChannelSendExpr>(); e->value=deserExpr(r); e->channel=deserExpr(r); out=e; break;}
    case K_CHANNEL_RECV: { auto e=std::make_shared<AST::ChannelRecvExpr>(); e->channel=deserExpr(r); e->target=r.str(); out=e; break;}
    case K_TYPE_PATTERN: { auto e=std::make_shared<AST::TypePatternExpr>(); e->type=deserTypeAnn(r); out=e; break;}
    case K_OR_PATTERN: { auto e=std::make_shared<AST::OrPatternExpr>(); uint32_t n=r.u32(); e->patterns.resize(n); for(auto&p:e->patterns) p=deserExpr(r); out=e; break;}
    case K_BINDING_PATTERN: { auto e=std::make_shared<AST::BindingPatternExpr>(); e->typeName=r.str(); uint32_t n=r.u32(); e->patterns.resize(n); for(auto&p:e->patterns) p=deserExpr(r); out=e; break;}
    case K_LIST_PATTERN: { auto e=std::make_shared<AST::ListPatternExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); if(r.u8()) { std::string s=r.str(); e->restElement=s;} out=e; break;}
    case K_DICT_PATTERN: { auto e=std::make_shared<AST::DictPatternExpr>(); uint32_t n=r.u32(); e->fields.resize(n); for(auto&f:e->fields){ f.key=r.str(); if(r.u8()) f.pattern=deserExpr(r);} e->hasRestElement=r.boolean(); if(r.u8()) { std::string s=r.str(); e->restBinding=s;} out=e; break;}
    case K_TUPLE_PATTERN: { auto e=std::make_shared<AST::TuplePatternExpr>(); uint32_t n=r.u32(); e->elements.resize(n); for(auto&el:e->elements) el=deserExpr(r); out=e; break;}
    case K_VAL_PATTERN: { auto e=std::make_shared<AST::ValPatternExpr>(); e->variableName=r.str(); out=e; break;}
    case K_ERR_PATTERN: { auto e=std::make_shared<AST::ErrPatternExpr>(); e->variableName=r.str(); if(r.u8()) { std::string s=r.str(); e->errorType=s;} out=e; break;}
    case K_ERRTYPE_PATTERN: { auto e=std::make_shared<AST::ErrorTypePatternExpr>(); e->errorType=r.str(); e->parameterNames=deserStringList(r); out=e; break;}
    case K_LAMBDA: {
        auto e=std::make_shared<AST::LambdaExpr>(); uint32_t n=r.u32(); e->params.resize(n);
        for(auto&p:e->params){p.first=r.str(); p.second=deserTypeAnn(r);}
        e->body=deserBlockBody(r);
        if(r.u8()) { auto ta=deserTypeAnn(r); e->returnType=ta; }
        e->capturedVars=deserStringList(r); out=e; break;
    }
    case K_TYPE_LITERAL: { auto e=std::make_shared<AST::TypeLiteralExpr>(); e->annotation=deserTypeAnn(r); e->resolvedType=deserType(r); out=e; break;}
    case K_FALLIBLE: { auto e=std::make_shared<AST::FallibleExpr>(); e->expression=deserExpr(r); if(r.u8()) e->elseHandler=deserStmt(r); e->elseVariable=r.str(); out=e; break;}
    case K_ERROR_CONSTRUCT: { auto e=std::make_shared<AST::ErrorConstructExpr>(); e->errorType=r.str(); uint32_t n=r.u32(); e->arguments.resize(n); for(auto&a:e->arguments) a=deserExpr(r); if(r.u8()) e->payload=deserExpr(r); out=e; break;}
    case K_OK_CONSTRUCT: { auto e=std::make_shared<AST::OkConstructExpr>(); if(r.u8()) e->value=deserExpr(r); out=e; break;}
    case K_SOME: { auto e=std::make_shared<AST::SomeConstructExpr>(); if(r.u8()) e->value=deserExpr(r); out=e; break;}
    case K_NONE: out=std::make_shared<AST::NoneConstructExpr>(); break;
    case K_TYPED_HOLE: { auto e=std::make_shared<AST::TypedHoleExpr>(); e->name=r.str(); e->expected_type=deserType(r); uint32_t n=r.u32(); for(uint32_t i=0;i<n;i++){ std::string name=r.str(); e->lexical_bindings.push_back({name, deserType(r)}); } out=e; break;}
    case K_ERROR_EXPR: { auto e=std::make_shared<AST::ErrorExpr>(); e->message=r.str(); e->column=r.i32(); e->endColumn=r.i32(); e->lexeme=r.str(); out=e; break;}
    case K_STAGED_EXPR: {
        auto e=std::make_shared<AST::StagedExpr>();
        if(r.u8()) e->expression=deserExpr(r);
        e->block=deserBlockBody(r);
        e->synthesized=r.boolean(); out=e; break;
    }
    case K_MAKE_LINEAR: { auto e=std::make_shared<AST::MakeLinearExpr>(nullptr,0,0); e->value=deserExpr(r); e->region_id=(size_t)r.i64(); e->generation=(size_t)r.i64(); out=e; break;}
    case K_MAKE_REF: { auto e=std::make_shared<AST::MakeRefExpr>("",false,0); e->target_var=r.str(); e->is_mutable=r.boolean(); e->creation_scope=(size_t)r.i64(); out=e; break;}
    case K_MOVE: { auto e=std::make_shared<AST::MoveExpr>(nullptr,""); e->value=deserExpr(r); e->source_var=r.str(); out=e; break;}
    case K_DROP: { auto e=std::make_shared<AST::DropExpr>(nullptr,""); e->value=deserExpr(r); e->target_var=r.str(); out=e; break;}
    default: throw std::runtime_error("unsupported AST expression tag");
    }
    applyExprBase(out, b);
    return out;
}

std::shared_ptr<AST::Statement> deserStmt(Reader& r) {
    uint16_t k = r.u16();
    if(k == K_NULL_NODE) return nullptr;
    NodeBase b = readStmtBase(r);
    std::shared_ptr<AST::Statement> out;
    switch(k) {
    case K_EXPR_STMT: { auto s=std::make_shared<AST::ExprStatement>(); s->expression=deserExpr(r); out=s; break;}
    case K_VAR_DECL: { auto s=std::make_shared<AST::VarDeclaration>(); s->name=r.str(); if(r.u8()) s->type=deserTypeAnn(r); if(r.u8()) s->initializer=deserExpr(r); s->visibility=(AST::VisibilityLevel)r.u32(); s->isStatic=r.boolean(); s->isConst=r.boolean(); s->gpuShared=r.boolean(); out=s; break;}
    case K_DESTRUCT: { auto s=std::make_shared<AST::DestructuringDeclaration>(); s->names=deserStringList(r); if(r.u8()) s->initializer=deserExpr(r); s->isTuple=r.boolean(); out=s; break;}
    case K_FUNC_DECL: {
        auto s=std::make_shared<AST::FunctionDeclaration>(); s->name=r.str();
        uint32_t n=r.u32(); s->params.resize(n);
        for(auto&p:s->params){p.first=r.str(); p.second=deserTypeAnn(r);}
        n=r.u32(); s->stagedParams.resize(n); for(size_t i=0;i<n;i++) s->stagedParams[i]=r.boolean();
        s->optionalParams=deserOptionalParams(r);
        if(r.u8()) s->returnType=deserTypeAnn(r);
        s->body=deserBlockBody(r);
        s->throws=r.boolean(); s->isPure=r.boolean();
        s->genericParams=deserStringList(r);
        s->isStaged=r.boolean(); s->canFail=r.boolean(); s->isGenericTemplate=r.boolean();
        n=r.u32(); s->templateTokens.resize(n); for(auto&t:s->templateTokens) t=deserToken(r);
        s->declaredErrorTypes=deserStringList(r);
        s->visibility=(AST::VisibilityLevel)r.u32(); s->isStatic=r.boolean();
        s->effects=deserStringList(r); s->capabilities=deserStringList(r);
        s->gpuStage=(AST::GpuStage)r.u32();
        n=r.u32(); s->gpuThreads.resize(n); for(auto&ge:s->gpuThreads) ge=deserExpr(r);
        if(r.u8()) s->gpuMaxVertices=deserExpr(r);
        if(r.u8()) s->gpuMaxPrimitives=deserExpr(r);
        s->isGenerated=r.boolean(); out=s; break;
    }
    case K_FRAME_METHOD: {
        auto s=std::make_shared<AST::FrameMethod>(); s->name=r.str();
        uint32_t n=r.u32(); s->parameters.resize(n);
        for(auto&p:s->parameters){p.first=r.str(); p.second=deserTypeAnn(r);}
        s->optionalParams=deserOptionalParams(r);
        if(r.u8()) s->returnType=deserTypeAnn(r);
        s->body=deserBlockBody(r);
        s->visibility=(AST::VisibilityLevel)r.u32();
        s->isInit=r.boolean(); s->isDeinit=r.boolean(); s->isStatic=r.boolean();
        s->isGenericTemplate=r.boolean(); s->isPure=r.boolean();
        s->effects=deserStringList(r); s->capabilities=deserStringList(r);
        s->isGenerated=r.boolean();
        n=r.u32(); s->templateTokens.resize(n); for(auto&t:s->templateTokens) t=deserToken(r);
        out=s; break;
    }
    case K_BLOCK: {
        auto s=std::make_shared<AST::BlockStatement>();
        uint32_t n=r.u32(); s->statements.resize(n); for(auto&st:s->statements) st=deserStmt(r);
        out=s; break;
    }
    case K_IF: { auto s=std::make_shared<AST::IfStatement>(); s->condition=deserExpr(r); if(r.u8()) s->thenBranch=deserStmt(r); if(r.u8()) s->elseBranch=deserStmt(r); s->const_branch=r.i32(); out=s; break;}
    case K_FOR: { auto s=std::make_shared<AST::ForStatement>(); if(r.u8()) s->initializer=deserStmt(r); if(r.u8()) s->condition=deserExpr(r); if(r.u8()) s->increment=deserExpr(r); if(r.u8()) s->body=deserStmt(r); out=s; break;}
    case K_WHILE: { auto s=std::make_shared<AST::WhileStatement>(); s->condition=deserExpr(r); if(r.u8()) s->body=deserStmt(r); out=s; break;}
    case K_ITER: { auto s=std::make_shared<AST::IterStatement>(); s->loopVars=deserStringList(r); s->iterable=deserExpr(r); if(r.u8()) s->body=deserStmt(r); out=s; break;}
    case K_RETURN: { auto s=std::make_shared<AST::ReturnStatement>(); if(r.u8()) s->value=deserExpr(r); out=s; break;}
    case K_BREAK: out=std::make_shared<AST::BreakStatement>(); break;
    case K_CONTINUE: out=std::make_shared<AST::ContinueStatement>(); break;
    case K_PARALLEL: {
        auto s=std::make_shared<AST::ParallelStatement>();
        s->cores=r.str(); s->timeout=r.str(); s->grace=r.str(); s->on_error=r.str();
        if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r));
        uint32_t n=r.u32(); s->slice_capabilities.resize(n);
        for(auto&c:s->slice_capabilities){
            c.collection=r.str(); c.index_variable=r.str(); c.begin=r.i64(); c.end=r.i64();
            c.mutable_access=r.boolean(); c.capability_type=deserType(r);
        }
        out=s; break;
    }
    case K_CONCURRENT: { auto s=std::make_shared<AST::ConcurrentStatement>(); s->channel=r.str(); s->channelParam=r.str(); s->mode=r.str(); s->cores=r.str(); s->onError=r.str(); s->timeout=r.str(); s->on_error=r.str(); s->grace=r.str(); s->onTimeout=r.str(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); out=s; break;}
    case K_TASK: { auto s=std::make_shared<AST::TaskStatement>(); s->loopVar=r.str(); if(r.u8()) s->iterable=deserExpr(r); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); s->task_function_name=r.str(); s->channel_param=r.str(); out=s; break;}
    case K_WORKER: { auto s=std::make_shared<AST::WorkerStatement>(); s->param=r.str(); s->paramName=r.str(); if(r.u8()) s->iterable=deserExpr(r); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); s->worker_function_name=r.str(); s->channel_param=r.str(); out=s; break;}
    case K_IMPORT: {
        auto s=std::make_shared<AST::ImportStatement>();
        s->modulePath=r.str(); s->isStringLiteralPath=r.boolean();
        if(r.u8()) s->alias=r.str();
        if(r.u8()){
            AST::ImportFilter f; f.type=(AST::ImportFilterType)r.u32();
            f.identifiers=deserStringList(r);
            uint32_t n=r.u32();
            for(uint32_t i=0;i<n;i++){ std::string k2=r.str(); f.renames[k2]=r.str(); }
            s->filter=f;
        }
        if(r.u8()) s->fromLibrary=r.str();
        s->visibility=(AST::VisibilityLevel)r.u32(); s->hasExplicitVisibility=r.boolean(); out=s; break;
    }
    case K_ENUM: {
        auto s=std::make_shared<AST::EnumDeclaration>(); s->name=r.str();
        uint32_t n=r.u32(); s->variants.resize(n);
        for(auto&v:s->variants){ v.first=r.str(); v.second=deserTypeAnnList(r); }
        out=s; break;
    }
    case K_MATCH: {
        auto s=std::make_shared<AST::MatchStatement>(); s->value=deserExpr(r);
        uint32_t n=r.u32(); s->cases.resize(n);
        for(auto&c:s->cases){ c.pattern=deserExpr(r); if(r.u8()) c.guard=deserExpr(r); if(r.u8()) c.body=deserStmt(r); }
        out=s; break;
    }
    case K_TYPE_DECL: { auto s=std::make_shared<AST::TypeDeclaration>(); s->name=r.str(); s->type=deserTypeAnn(r); out=s; break;}
    case K_TRAIT: {
        auto s=std::make_shared<AST::TraitDeclaration>(); s->name=r.str();
        uint32_t n=r.u32(); s->methods.resize(n); for(auto&m:s->methods) m=std::dynamic_pointer_cast<AST::FunctionDeclaration>(deserStmt(r));
        s->extends=deserStringList(r);
        s->isOpen=r.boolean(); s->isStaged=r.boolean(); s->isGenerated=r.boolean();
        n=r.u32(); s->templateParams.resize(n);
        for(auto&tp:s->templateParams){ tp.name=r.str(); tp.bound=deserTypeAnn(r); }
        n=r.u32(); s->templateBodyTokens.resize(n); for(auto&t:s->templateBodyTokens) t=deserToken(r);
        s->method_names=deserStringList(r); out=s; break;
    }
    case K_MIXIN: {
        auto s=std::make_shared<AST::MixinDeclaration>(); s->name=r.str();
        s->fields=deserFrameFields(r);
        uint32_t n=r.u32(); s->methods.resize(n); for(auto&m:s->methods) m=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r));
        out=s; break;
    }
    case K_EMBED: { auto s=std::make_shared<AST::EmbedStatement>(); s->typeName=r.str(); out=s; break;}
    case K_FRAME: {
        auto s=std::make_shared<AST::FrameDeclaration>(); s->name=r.str();
        s->fields=deserFrameFields(r);
        uint32_t n=r.u32(); s->methods.resize(n); for(auto&m:s->methods) m=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r));
        s->implements=deserStringList(r);
        n=r.u32(); s->embeds.resize(n); for(auto&e:s->embeds) e=std::dynamic_pointer_cast<AST::EmbedStatement>(deserStmt(r));
        s->mixins=deserStringList(r);
        s->implementsAnnotations=deserTypeAnnList(r);
        if(r.u8()) s->init=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r));
        if(r.u8()) s->deinit=std::dynamic_pointer_cast<AST::FrameMethod>(deserStmt(r));
        n=r.u32(); s->templateBodyTokens.resize(n); for(auto&t:s->templateBodyTokens) t=deserToken(r);
        s->visibility=(AST::VisibilityLevel)r.u32(); s->hasExplicitVisibility=r.boolean();
        s->isStaged=r.boolean(); s->isGenerated=r.boolean();
        n=r.u32(); s->templateParams.resize(n);
        for(auto&tp:s->templateParams){ tp.name=r.str(); tp.bound=deserTypeAnn(r); }
        out=s; break;
    }
    case K_MODULE: {
        auto s=std::make_shared<AST::ModuleDeclaration>(); s->name=r.str();
        uint32_t n=r.u32(); s->publicMembers.resize(n); for(auto&m:s->publicMembers) m=deserStmt(r);
        n=r.u32(); s->protectedMembers.resize(n); for(auto&m:s->protectedMembers) m=deserStmt(r);
        n=r.u32(); s->privateMembers.resize(n); for(auto&m:s->privateMembers) m=deserStmt(r);
        out=s; break;
    }
    case K_UNSAFE: { auto s=std::make_shared<AST::UnsafeStatement>(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); out=s; break;}
    case K_CONTRACT: { auto s=std::make_shared<AST::ContractStatement>(); s->condition=deserExpr(r); if(r.u8()) s->message=deserExpr(r); s->verification_state=(AST::ContractVerificationState)r.u32(); out=s; break;}
    case K_STAGED_BLOCK: { auto s=std::make_shared<AST::StagedBlockStatement>(); if(r.u8()) s->body=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); out=s; break;}
    case K_STAGED_STMT: { auto s=std::make_shared<AST::StagedStatement>(); if(r.u8()) s->declaration=deserStmt(r); if(r.u8()) s->block=std::dynamic_pointer_cast<AST::BlockStatement>(deserStmt(r)); if(r.u8()) s->expression=deserExpr(r); out=s; break;}
    default: throw std::runtime_error("unsupported AST statement tag");
    }
    applyStmtBase(out, b);
    // Frame/Var/Import keep their own visibility copy in addition to the base field.
    return out;
}
} // anonymous namespace

// --- TypeStateSerializer ---
std::vector<uint8_t> TypeStateSerializer::serialize(const TypeSystem& ts) {
    Writer w;
    w.u8('T'); w.u8('S'); w.u8('2'); w.u8(0);

    // scope stack
    const auto& scopes = ts.getScopeStack();
    w.u32((uint32_t)scopes.size());
    for (const auto& scope : scopes) serTypeMap(scope, w);

    const auto& udts = ts.getUserDefinedTypes();
    w.u32((uint32_t)udts.size());
    for(auto&[k,v]: udts){ w.str(k); serType(v,w); }

    const auto& aliases = ts.getTypeAliases();
    w.u32((uint32_t)aliases.size());
    for(auto&[k,v]: aliases){ w.str(k); serType(v,w); }

    const auto& errs = ts.getErrorTypes();
    w.u32((uint32_t)errs.size());
    for(auto&[k,v]: errs){ w.str(k); serType(v,w); }

    const auto& fr = ts.getFrameRegistry();
    w.u32((uint32_t)fr.size());
    for(auto&[k,info]: fr){
        w.str(k); w.str(info.name);
        serNamedTypeList(info.fields, w);
        w.u32((uint32_t)info.fieldVisibilities.size());
        for(auto&[fn,vis]: info.fieldVisibilities){ w.str(fn); w.i32((int32_t)vis); }
        w.u32((uint32_t)info.fieldOffsets.size());
        for(auto&[fn,off]: info.fieldOffsets){ w.str(fn); w.i64((int64_t)off); }
        serTypeMap(info.methodSignatures, w);
        w.u32((uint32_t)info.methodIndices.size());
        for(auto&[mn,idx]: info.methodIndices){ w.str(mn); w.i64((int64_t)idx); }
        serStringList(info.implements, w);
        w.boolean(info.hasInit); w.boolean(info.hasDeinit);
        w.i64((int64_t)info.totalFieldSize);
    }

    const auto& tr = ts.getTraitRegistry();
    w.u32((uint32_t)tr.size());
    for(auto&[k,info]: tr){
        w.str(k); w.str(info.name);
        serStringList(info.extends, w);
        serTypeMap(info.methodSignatures, w);
    }
    return w.buf;
}

void TypeStateSerializer::deserialize(const std::vector<uint8_t>& buffer, TypeSystem& ts) {
    Reader r(buffer);
    if(r.u8()!='T' || r.u8()!='S' || r.u8()!='2' || r.u8()!=0) throw std::runtime_error("bad TypeState magic");

    std::vector<std::map<std::string, TypePtr>> scopes;
    uint32_t ns = r.u32();
    scopes.resize(ns);
    for(auto& s: scopes) s = deserTypeMap(r);

    std::map<std::string, TypePtr> udts, aliases, errs;
    uint32_t n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string k=r.str(); udts[k]=deserType(r); }
    n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string k=r.str(); aliases[k]=deserType(r); }
    n = r.u32();
    for(uint32_t i=0;i<n;i++){ std::string k=r.str(); errs[k]=deserType(r); }

    struct FrameEntry { std::string key; TypeSystem::FrameInfo info; };
    std::vector<FrameEntry> frames;
    n = r.u32();
    frames.reserve(n);
    for(uint32_t i=0;i<n;i++){
        FrameEntry e;
        e.key = r.str(); e.info.name = r.str();
        e.info.fields = deserNamedTypeList(r);
        uint32_t m = r.u32();
        for(uint32_t j=0;j<m;j++){ std::string fname=r.str(); e.info.fieldVisibilities[fname]=(LM::Frontend::AST::VisibilityLevel)r.i32(); }
        m = r.u32();
        for(uint32_t j=0;j<m;j++){ std::string fname=r.str(); e.info.fieldOffsets[fname]=(size_t)r.i64(); }
        e.info.methodSignatures = deserTypeMap(r);
        m = r.u32();
        for(uint32_t j=0;j<m;j++){ std::string mname=r.str(); e.info.methodIndices[mname]=(size_t)r.i64(); }
        e.info.implements = deserStringList(r);
        e.info.hasInit = r.boolean();
        e.info.hasDeinit = r.boolean();
        e.info.totalFieldSize = (size_t)r.i64();
        frames.push_back(std::move(e));
    }

    struct TraitEntry { std::string key; TypeSystem::TraitInfo info; };
    std::vector<TraitEntry> traits;
    n = r.u32();
    traits.reserve(n);
    for(uint32_t i=0;i<n;i++){
        TraitEntry e;
        e.key = r.str(); e.info.name = r.str();
        e.info.extends = deserStringList(r);
        e.info.methodSignatures = deserTypeMap(r);
        traits.push_back(std::move(e));
    }
    if(r.pos != buffer.size()) throw std::runtime_error("trailing TypeState bytes");

    // Commit only after the whole buffer decoded successfully.
    ts.clearPersistentState();
    ts.setScopeStack(scopes);
    for (const auto& [k, v] : udts) ts.addUserDefinedType(k, v);
    for (const auto& [k, v] : aliases) ts.registerTypeAlias(k, v);
    for (const auto& [k, v] : errs) ts.registerUserError(k, v);
    for (auto& e : frames) ts.registerFrame(e.key, e.info);
    for (auto& e : traits) ts.registerTrait(e.key, e.info);
}

} // namespace Frontend
} // namespace LM
