#include "serializer.hh"
#include "verifier.hh"
#include "../memory/lir_analysis.hh"
#include "backend/vm/vm_runtime.hh"
#include "backend/vm/vm_value.hh"
#include "backend/vm/vm_string.hh"
#include <limits>
#include <cstring>
#include <cstdint>
#include <stdexcept>

namespace LM {
namespace LIR {

// ============================================================================
// LIR tagged binary serialization format — version 1 ("LIR1")
//
// Header:
//   magic         4 bytes   "LIR1"
//   version       1 byte    = 1
//
// Function:
//   name_len      4 bytes   uint32_t LE
//   name          name_len bytes
//   param_count   4 bytes   uint32_t
//   reg_count     4 bytes   uint32_t
//   inst_count    4 bytes   uint32_t
//
// Per instruction (in order):
//   op            4 bytes   uint32_t (LIR_Op enum value)
//   result_type   4 bytes   uint32_t (Type enum value)
//   type_a        4 bytes   uint32_t
//   type_b        4 bytes   uint32_t
//   dst           4 bytes   uint32_t
//   a             4 bytes   uint32_t
//   b             4 bytes   uint32_t
//   imm           8 bytes   uint64_t (Imm is uint32_t but we reserve 8 for
//                                  forward-compat / future expansion)
//   const_tag     1 byte    ConstTag (see below)
//   [const payload — see ConstTag table]
//   has_func_name 1 byte    0/1
//   [if 1: 4 bytes len + bytes]
//   has_type_name 1 byte    0/1
//   [if 1: 4 bytes len + bytes]
//   args_count    4 bytes   uint32_t
//   args          count * 4 bytes (uint32_t Reg each)
//   arg_types_cnt 4 bytes   uint32_t
//   arg_types     count * 4 bytes (uint32_t Type each — fits in 1 byte,
//                                  padded to 4 for alignment)
//   has_loc       1 byte    0/1
//   [if 1: 4 bytes file_len + file bytes + 4 bytes line + 4 bytes column]
//   has_comment   1 byte    0/1
//   [if 1: 4 bytes len + bytes]
//
// ConstTag (uint8_t):
//   0   None           — same as Nil (used when const_val == VAL_NIL)
//   1   Nil            — VAL_NIL (no payload)
//   2   True           — VAL_TRUE (no payload)
//   3   False          — VAL_FALSE (no payload)
//   4   Smi            — 8 bytes int64_t  (BOX_INT(v))
//   5   HeapI64        — 8 bytes int64_t  (lm_alloc_i64(v))
//   6   HeapU64        — 8 bytes uint64_t (lm_alloc_u64(v))
//   7   HeapI128       — 16 bytes __int128 (lm_alloc_i128(v))
//   8   HeapU128       — 16 bytes unsigned __int128 (lm_alloc_u128(v))
//   9   HeapFloat      — 8 bytes double   (lm_alloc_float(v))
//  10   BoxedString    — 4 bytes len + len bytes  (lm_box_string(s))
//  11   BoxedInt       — 8 bytes int64_t  (lm_box_int(v))
//  12   BoxedFloat     — 8 bytes double   (lm_box_float(v))
//  13   BoxedBool      — 1 byte           (lm_box_bool(v))
//  14   BoxedNullPtr   — no payload       (lm_box_nullptr())
//  15   NativeString   — 4 bytes byte length + payload (including embedded NUL)
//  Unsupported constants and unknown tags are rejected.
// ============================================================================

namespace {

constexpr char kMagic[4] = {'L', 'I', 'R', '1'};
constexpr uint8_t kVersion = 5; // v5: control metadata (elided borrow tokens + pre-elision instructions) appended

enum class ConstTag : uint8_t {
    None         = 0,
    Nil          = 1,
    True         = 2,
    False        = 3,
    Smi          = 4,
    HeapI64      = 5,
    HeapU64      = 6,
    HeapI128     = 7,
    HeapU128     = 8,
    HeapFloat    = 9,
    BoxedString  = 10,
    BoxedInt     = 11,
    BoxedFloat   = 12,
    BoxedBool    = 13,
    BoxedNullPtr = 14,
    NativeString = 15,
};

// ---- Byte writer (serialize side) ---------------------------------------

struct Writer {
    std::vector<uint8_t> buf;

    void u8(uint8_t v) { buf.push_back(v); }
    void u32(uint32_t v) {
        buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v),
                   reinterpret_cast<uint8_t*>(&v) + 4);
    }
    void u64(uint64_t v) {
        buf.insert(buf.end(), reinterpret_cast<uint8_t*>(&v),
                   reinterpret_cast<uint8_t*>(&v) + 8);
    }
    void bytes(const void* p, size_t n) {
        const auto* b = reinterpret_cast<const uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
    }
    void str(const std::string& s) {
        u32(static_cast<uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }
    void flag(bool v) { u8(v ? 1 : 0); }
};

// ---- Byte reader (deserialize side) -------------------------------------

struct Reader {
    const std::vector<uint8_t>& buf;
    size_t pos = 0;

    explicit Reader(const std::vector<uint8_t>& b) : buf(b) {}

    void need(size_t n) const {
        if (pos + n > buf.size()) {
            throw std::runtime_error("LIR deserialize: unexpected end of buffer");
        }
    }
    uint8_t u8() {
        need(1);
        return buf[pos++];
    }
    uint32_t u32() {
        need(4);
        uint32_t v;
        std::memcpy(&v, &buf[pos], 4);
        pos += 4;
        return v;
    }
    uint64_t u64() {
        need(8);
        uint64_t v;
        std::memcpy(&v, &buf[pos], 8);
        pos += 8;
        return v;
    }
    double f64() {
        uint64_t bits = u64();
        double v;
        std::memcpy(&v, &bits, 8);
        return v;
    }
    int64_t i64() { return static_cast<int64_t>(u64()); }
    __int128 i128() {
        need(16);
        __int128 v;
        std::memcpy(&v, &buf[pos], 16);
        pos += 16;
        return v;
    }
    unsigned __int128 u128() {
        need(16);
        unsigned __int128 v;
        std::memcpy(&v, &buf[pos], 16);
        pos += 16;
        return v;
    }
    std::string str() {
        uint32_t n = u32();
        need(n);
        std::string s(reinterpret_cast<const char*>(&buf[pos]), n);
        pos += n;
        return s;
    }
    bool flag() { return u8() != 0; }
};

// Map a Backend::Value (LmValue) to its ConstTag, writing payload to `w`.
void write_const_val(Writer& w, Backend::Value v) {
    if (IS_NIL(v)) {
        w.u8(static_cast<uint8_t>(ConstTag::Nil));
        return;
    }
    if (v == VAL_TRUE) {
        w.u8(static_cast<uint8_t>(ConstTag::True));
        return;
    }
    if (v == VAL_FALSE) {
        w.u8(static_cast<uint8_t>(ConstTag::False));
        return;
    }
    if (IS_INT(v)) {
        w.u8(static_cast<uint8_t>(ConstTag::Smi));
        w.u64(static_cast<uint64_t>(UNBOX_INT(v)));
        return;
    }
    if (IS_PTR(v)) {
        void* raw = UNBOX_PTR(v);
        if (!raw) {
            // Treat null pointer as nil for safety.
            w.u8(static_cast<uint8_t>(ConstTag::Nil));
            return;
        }
        ObjHeader* h = static_cast<ObjHeader*>(raw);
        switch (h->type_id) {
            case TYPE_STRING: {
                auto* string = reinterpret_cast<LmStringHeader*>(h);
                if (string->len > std::numeric_limits<uint32_t>::max()) throw std::runtime_error("LIR serialize: string constant is too large");
                w.u8(static_cast<uint8_t>(ConstTag::NativeString));
                w.u32(static_cast<uint32_t>(string->len)); w.bytes(string->data, string->len);
                return;
            }
            case TYPE_I64: {
                w.u8(static_cast<uint8_t>(ConstTag::HeapI64));
                int64_t val = reinterpret_cast<ObjI64*>(h)->value;
                w.u64(static_cast<uint64_t>(val));
                return;
            }
            case TYPE_U64: {
                w.u8(static_cast<uint8_t>(ConstTag::HeapU64));
                w.u64(reinterpret_cast<ObjU64*>(h)->value);
                return;
            }
            case TYPE_I128: {
                w.u8(static_cast<uint8_t>(ConstTag::HeapI128));
                __int128 val = reinterpret_cast<ObjI128*>(h)->value;
                w.bytes(&val, 16);
                return;
            }
            case TYPE_U128: {
                w.u8(static_cast<uint8_t>(ConstTag::HeapU128));
                unsigned __int128 val = reinterpret_cast<ObjU128*>(h)->value;
                w.bytes(&val, 16);
                return;
            }
            case TYPE_FLOAT: {
                w.u8(static_cast<uint8_t>(ConstTag::HeapFloat));
                double val = reinterpret_cast<ObjFloat*>(h)->value;
                uint64_t bits;
                std::memcpy(&bits, &val, 8);
                w.u64(bits);
                return;
            }
            case TYPE_BOX: {
                LmBox* box = reinterpret_cast<LmBox*>(h);
                switch (box->type) {
                    case LM_BOX_INT:
                        w.u8(static_cast<uint8_t>(ConstTag::BoxedInt));
                        w.u64(static_cast<uint64_t>(box->value.as_int));
                        return;
                    case LM_BOX_FLOAT: {
                        w.u8(static_cast<uint8_t>(ConstTag::BoxedFloat));
                        double val = box->value.as_float;
                        uint64_t bits;
                        std::memcpy(&bits, &val, 8);
                        w.u64(bits);
                        return;
                    }
                    case LM_BOX_BOOL:
                        w.u8(static_cast<uint8_t>(ConstTag::BoxedBool));
                        w.u8(box->value.as_bool ? 1 : 0);
                        return;
                    case LM_BOX_STRING: {
                        const char* s = static_cast<const char*>(box->value.as_ptr);
                        uint32_t len = s ? static_cast<uint32_t>(std::strlen(s)) : 0;
                        w.u8(static_cast<uint8_t>(ConstTag::BoxedString));
                        w.u32(len);
                        if (len) w.bytes(s, len);
                        return;
                    }
                    case LM_BOX_NULLPTR:
                        w.u8(static_cast<uint8_t>(ConstTag::BoxedNullPtr));
                        return;
                    default:
                        break; // fall through to unknown
                }
            }
            // fall through
        }
    }
    throw std::runtime_error("LIR serialize: unsupported constant representation");
}

// Read a ConstTag + payload from `r` and reconstruct a Backend::Value.
Backend::Value read_const_val(Reader& r) {
    ConstTag tag = static_cast<ConstTag>(r.u8());
    switch (tag) {
        case ConstTag::None:
        case ConstTag::Nil:
            return VAL_NIL;
        case ConstTag::True:
            return VAL_TRUE;
        case ConstTag::False:
            return VAL_FALSE;
        case ConstTag::Smi:
            return BOX_INT(static_cast<int64_t>(r.u64()));
        case ConstTag::HeapI64:
            return lm_alloc_i64(r.i64());
        case ConstTag::HeapU64:
            return lm_alloc_u64(r.u64());
        case ConstTag::HeapI128:
            return lm_alloc_i128(r.i128());
        case ConstTag::HeapU128:
            return lm_alloc_u128(r.u128());
        case ConstTag::HeapFloat:
            return lm_alloc_float(r.f64());
        case ConstTag::NativeString: {
            auto bytes = r.str();
            return BOX_PTR(lm_str_from_bytes(bytes.data(), bytes.size()));
        }
        case ConstTag::BoxedString: {
            uint32_t len = r.u32();
            std::string s;
            s.reserve(len);
            for (uint32_t i = 0; i < len; ++i) s.push_back(static_cast<char>(r.u8()));
            return BOX_PTR(lm_box_string(s.c_str()));
        }
        case ConstTag::BoxedInt:
            return BOX_PTR(lm_box_int(r.i64()));
        case ConstTag::BoxedFloat:
            return BOX_PTR(lm_box_float(r.f64()));
        case ConstTag::BoxedBool:
            return BOX_PTR(lm_box_bool(r.u8()));
        case ConstTag::BoxedNullPtr:
            return BOX_PTR(lm_box_nullptr());
        default:
            throw std::runtime_error("LIR deserialize: unknown constant tag");
    }
}

// ---- Language type codec (serializer version 3+) -------------------------
// register_language_types carry frontend TypePtr trees the VM consults for
// value representation (string conversion, casts, call marshaling, match
// probes). They are serialized recursively. Only semantic payload is kept:
// RefinedType conditions are AST expressions and are dropped (the refinement
// was already enforced at type-check time), and Enum/Function name/default
// metadata that the VM never queries is omitted.

constexpr uint8_t kLangTypeNull = 0xFF;
constexpr int kLangTypeMaxDepth = 24;

void write_lang_type(Writer& w, const TypePtr& t, int depth) {
    if (!t) { w.u8(kLangTypeNull); return; }
    w.u8(static_cast<uint8_t>(t->tag));
    if (depth >= kLangTypeMaxDepth) return;
    using FT = TypeTag;
    auto wt = [&](const TypePtr& c) { write_lang_type(w, c, depth + 1); };
    // Payload-bearing tags write a has-payload flag first so hand-built
    // Type(tag) values with monostate extras round-trip losslessly.
    auto has_extra = t->extra.index() != 0;
    switch (t->tag) {
        case FT::List:
            w.flag(has_extra);
            if (has_extra) wt(std::get<ListType>(t->extra).elementType);
            break;
        case FT::Dict:
            w.flag(has_extra);
            if (has_extra) {
                auto& d = std::get<DictType>(t->extra);
                wt(d.keyType); wt(d.valueType);
            }
            break;
        case FT::Tuple:
            w.flag(has_extra);
            if (has_extra) {
                auto& tp = std::get<TupleType>(t->extra);
                w.u32(static_cast<uint32_t>(tp.elementTypes.size()));
                for (auto& e : tp.elementTypes) wt(e);
            }
            break;
        case FT::Union:
            w.flag(has_extra);
            if (has_extra) {
                auto& u = std::get<UnionType>(t->extra);
                w.u32(static_cast<uint32_t>(u.types.size()));
                for (auto& m : u.types) wt(m);
                w.u32(static_cast<uint32_t>(u.variantNames.size()));
                for (auto& n : u.variantNames) w.str(n);
            }
            break;
        case FT::ErrorUnion:
            w.flag(has_extra);
            if (has_extra) {
                auto& e = std::get<ErrorUnionType>(t->extra);
                wt(e.successType);
                w.u32(static_cast<uint32_t>(e.errorTypes.size()));
                for (auto& n : e.errorTypes) w.str(n);
                w.u8(e.isGenericError ? 1 : 0);
            }
            break;
        case FT::Enum:
            w.flag(has_extra);
            if (has_extra) {
                auto& en = std::get<EnumType>(t->extra);
                w.str(en.name);
                w.u32(static_cast<uint32_t>(en.values.size()));
                for (auto& v : en.values) w.str(v);
                w.u32(static_cast<uint32_t>(en.variantTypes.size()));
                for (auto& kv : en.variantTypes) {
                    w.str(kv.first);
                    w.u32(static_cast<uint32_t>(kv.second.size()));
                    for (auto& pt : kv.second) wt(pt);
                }
            }
            break;
        case FT::Sum:
            w.flag(has_extra);
            if (has_extra) {
                auto& s = std::get<SumType>(t->extra);
                w.u32(static_cast<uint32_t>(s.variants.size()));
                for (auto& v : s.variants) wt(v);
                w.u32(static_cast<uint32_t>(s.variantNames.size()));
                for (auto& n : s.variantNames) w.str(n);
            }
            break;
        case FT::Function:
        case FT::Closure:
            w.flag(has_extra);
            if (has_extra) {
                auto& f = std::get<FunctionType>(t->extra);
                w.u32(static_cast<uint32_t>(f.paramTypes.size()));
                for (auto& p : f.paramTypes) wt(p);
                wt(f.returnType);
            }
            break;
        case FT::UserDefined:
            w.flag(has_extra);
            if (has_extra) {
                auto& u = std::get<UserDefinedType>(t->extra);
                w.str(u.name);
                w.u32(static_cast<uint32_t>(u.fields.size()));
                for (auto& kv : u.fields) {
                    w.str(kv.first);
                    w.u32(static_cast<uint32_t>(kv.second.size()));
                    for (auto& ft2 : kv.second) { w.str(ft2.first); wt(ft2.second); }
                }
            }
            break;
        case FT::Frame:
            w.flag(has_extra);
            if (has_extra) {
                auto& fr = std::get<FrameType>(t->extra);
                w.str(fr.name);
                w.u32(static_cast<uint32_t>(fr.fields.size()));
                for (auto& kv : fr.fields) { w.str(kv.first); wt(kv.second); }
                w.u32(static_cast<uint32_t>(fr.implements.size()));
                for (auto& n : fr.implements) w.str(n);
                w.u32(static_cast<uint32_t>(fr.methodSignatures.size()));
                for (auto& kv : fr.methodSignatures) { w.str(kv.first); wt(kv.second); }
                w.u8((fr.hasInit ? 1 : 0) | (fr.hasDeinit ? 2 : 0));
            }
            break;
        case FT::Trait:
            w.flag(has_extra);
            if (has_extra) {
                auto& tr = std::get<TraitType>(t->extra);
                w.str(tr.name);
                w.u32(static_cast<uint32_t>(tr.methodSignatures.size()));
                for (auto& kv : tr.methodSignatures) { w.str(kv.first); wt(kv.second); }
                w.u32(static_cast<uint32_t>(tr.extends.size()));
                for (auto& n : tr.extends) w.str(n);
            }
            break;
        case FT::TraitObject:
            w.flag(has_extra);
            if (has_extra) {
                auto& to = std::get<TraitObjectType>(t->extra);
                w.str(to.traitName);
                wt(to.underlyingType);
            }
            break;
        case FT::Structural:
            w.flag(has_extra);
            if (has_extra) {
                auto& s = std::get<StructuralType>(t->extra);
                w.u32(static_cast<uint32_t>(s.fields.size()));
                for (auto& kv : s.fields) { w.str(kv.first); wt(kv.second); }
                w.u8(s.hasRest ? 1 : 0);
            }
            break;
        case FT::Refined:
            w.flag(has_extra);
            if (has_extra) wt(std::get<RefinedType>(t->extra).baseType);
            break;
        case FT::Capability:
            w.flag(has_extra);
            if (has_extra) {
                auto& c = std::get<CapabilityType>(t->extra);
                wt(c.valueType);
                w.str(c.region);
                w.u64(static_cast<uint64_t>(c.begin));
                w.u64(static_cast<uint64_t>(c.end));
                w.u8(c.mutableAccess ? 1 : 0);
            }
            break;
        default:
            break;
    }
}

TypePtr read_lang_type(Reader& r, int depth) {
    uint8_t tag = r.u8();
    if (tag == kLangTypeNull) return nullptr;
    if (tag > static_cast<uint8_t>(TypeTag::Decimal6))
        throw std::runtime_error("LIR deserialize: invalid language type tag");
    auto tt = static_cast<TypeTag>(tag);
    auto mk = [](TypeTag t) { return std::make_shared<::Type>(t); };
    if (depth >= kLangTypeMaxDepth) return mk(tt);
    using FT = TypeTag;
    auto rt = [&]() { return read_lang_type(r, depth + 1); };
    auto has_extra = [&]() { return r.u8() != 0; };
    auto rd_strs = [&](std::vector<std::string>& out, uint32_t n) {
        out.reserve(n);
        for (uint32_t i = 0; i < n; ++i) out.push_back(r.str());
    };
    switch (tt) {
        case FT::List: {
            if (!has_extra()) return mk(tt);
            return std::make_shared<::Type>(tt, ListType{rt()});
        }
        case FT::Dict: {
            if (!has_extra()) return mk(tt);
            DictType d{rt(), rt()};
            return std::make_shared<::Type>(tt, d);
        }
        case FT::Tuple: {
            if (!has_extra()) return mk(tt);
            auto n = r.u32();
            std::vector<TypePtr> elems;
            elems.reserve(n);
            for (uint32_t i = 0; i < n; ++i) elems.push_back(rt());
            return std::make_shared<::Type>(tt, TupleType(elems));
        }
        case FT::Union: {
            if (!has_extra()) return mk(tt);
            UnionType u;
            auto n = r.u32();
            u.types.reserve(n);
            for (uint32_t i = 0; i < n; ++i) u.types.push_back(rt());
            rd_strs(u.variantNames, r.u32());
            return std::make_shared<::Type>(tt, u);
        }
        case FT::ErrorUnion: {
            if (!has_extra()) return mk(tt);
            ErrorUnionType e;
            e.successType = rt();
            rd_strs(e.errorTypes, r.u32());
            e.isGenericError = r.u8() != 0;
            return std::make_shared<::Type>(tt, e);
        }
        case FT::Enum: {
            if (!has_extra()) return mk(tt);
            EnumType en;
            en.name = r.str();
            rd_strs(en.values, r.u32());
            auto vn = r.u32();
            for (uint32_t i = 0; i < vn; ++i) {
                auto vname = r.str();
                auto pt_n = r.u32();
                std::vector<TypePtr> pts;
                pts.reserve(pt_n);
                for (uint32_t j = 0; j < pt_n; ++j) pts.push_back(rt());
                en.variantTypes[vname] = std::move(pts);
            }
            return std::make_shared<::Type>(tt, en);
        }
        case FT::Sum: {
            if (!has_extra()) return mk(tt);
            SumType s;
            auto n = r.u32();
            s.variants.reserve(n);
            for (uint32_t i = 0; i < n; ++i) s.variants.push_back(rt());
            rd_strs(s.variantNames, r.u32());
            return std::make_shared<::Type>(tt, s);
        }
        case FT::Function:
        case FT::Closure: {
            if (!has_extra()) return mk(tt);
            FunctionType f;
            auto n = r.u32();
            f.paramTypes.reserve(n);
            for (uint32_t i = 0; i < n; ++i) f.paramTypes.push_back(rt());
            f.returnType = rt();
            return std::make_shared<::Type>(tt, f);
        }
        case FT::UserDefined: {
            if (!has_extra()) return mk(tt);
            UserDefinedType u;
            u.name = r.str();
            auto n = r.u32();
            for (uint32_t i = 0; i < n; ++i) {
                auto fname = r.str();
                std::map<std::string, TypePtr> ftypes;
                auto nf = r.u32();
                for (uint32_t j = 0; j < nf; ++j) {
                    auto tname = r.str();
                    ftypes.emplace(std::move(tname), rt());
                }
                u.fields.emplace_back(std::move(fname), std::move(ftypes));
            }
            return std::make_shared<::Type>(tt, u);
        }
        case FT::Frame: {
            if (!has_extra()) return mk(tt);
            FrameType fr;
            fr.name = r.str();
            auto nf = r.u32();
            for (uint32_t i = 0; i < nf; ++i) {
                auto fname = r.str();
                fr.fields.emplace_back(std::move(fname), rt());
            }
            rd_strs(fr.implements, r.u32());
            auto nm = r.u32();
            for (uint32_t i = 0; i < nm; ++i) {
                auto mname = r.str();
                fr.methodSignatures.emplace(mname, rt());
            }
            auto flags = r.u8();
            fr.hasInit = (flags & 1) != 0;
            fr.hasDeinit = (flags & 2) != 0;
            return std::make_shared<::Type>(tt, fr);
        }
        case FT::Trait: {
            if (!has_extra()) return mk(tt);
            TraitType tr;
            tr.name = r.str();
            auto nm = r.u32();
            for (uint32_t i = 0; i < nm; ++i) {
                auto mname = r.str();
                tr.methodSignatures.emplace_back(mname, rt());
            }
            rd_strs(tr.extends, r.u32());
            return std::make_shared<::Type>(tt, tr);
        }
        case FT::TraitObject: {
            if (!has_extra()) return mk(tt);
            TraitObjectType to;
            to.traitName = r.str();
            to.underlyingType = rt();
            return std::make_shared<::Type>(tt, to);
        }
        case FT::Structural: {
            if (!has_extra()) return mk(tt);
            StructuralType s;
            auto n = r.u32();
            for (uint32_t i = 0; i < n; ++i) {
                auto fname = r.str();
                s.fields.emplace_back(std::move(fname), rt());
            }
            s.hasRest = r.u8() != 0;
            return std::make_shared<::Type>(tt, s);
        }
        case FT::Refined: {
            if (!has_extra()) return mk(tt);
            RefinedType ref;
            ref.baseType = rt();
            return std::make_shared<::Type>(tt, ref);
        }
        case FT::Capability: {
            if (!has_extra()) return mk(tt);
            CapabilityType c;
            c.valueType = rt();
            c.region = r.str();
            c.begin = static_cast<int64_t>(r.u64());
            c.end = static_cast<int64_t>(r.u64());
            c.mutableAccess = r.u8() != 0;
            return std::make_shared<::Type>(tt, c);
        }
        default:
            return mk(tt);
    }
}

} // namespace

// ========================================================================
// Public API
// ========================================================================

std::vector<uint8_t> Serializer::serialize(const LIR_Function& func, bool nested) {
    Writer w;

    // Header
    w.bytes(kMagic, 4);
    w.u8(kVersion);

    // Function metadata
    w.str(func.name);
    w.u32(func.param_count);
    w.u32(func.register_count);
    w.u32(static_cast<uint32_t>(func.memory_effects.parameters.size()));
    for (auto effect : func.memory_effects.parameters) w.u8(static_cast<uint8_t>(effect));
    w.u8(static_cast<uint8_t>(func.memory_effects.result));
    w.u32(func.memory_effects.borrowed_parameter);
    w.u32(static_cast<uint32_t>(func.instructions.size()));

    for (const auto& inst : func.instructions) {
        // Fixed-width fields
        w.u32(static_cast<uint32_t>(inst.op));
        w.u32(static_cast<uint32_t>(inst.result_type));
        w.u32(static_cast<uint32_t>(inst.type_a));
        w.u32(static_cast<uint32_t>(inst.type_b));
        w.u32(inst.dst);
        w.u32(inst.a);
        w.u32(inst.b);
        w.u64(static_cast<uint64_t>(inst.imm));

        // const_val (tagged)
        write_const_val(w, inst.const_val);

        // func_name (optional)
        w.flag(!inst.func_name.empty());
        if (!inst.func_name.empty()) w.str(inst.func_name);

        // type_name (optional)
        w.flag(!inst.type_name.empty());
        if (!inst.type_name.empty()) w.str(inst.type_name);

        // call_args
        w.u32(static_cast<uint32_t>(inst.call_args.size()));
        for (Reg r : inst.call_args) w.u32(r);

        // call_arg_types
        w.u32(static_cast<uint32_t>(inst.call_arg_types.size()));
        for (Type t : inst.call_arg_types) w.u32(static_cast<uint32_t>(t));

        w.u32(static_cast<uint32_t>(inst.call_arg_ownership.size()));
        for (auto effect : inst.call_arg_ownership) w.u8(static_cast<uint8_t>(effect));

        // loc (optional)
        bool has_loc = !inst.loc.file.empty();
        w.flag(has_loc);
        if (has_loc) {
            w.str(inst.loc.file);
            w.u32(inst.loc.line);
            w.u32(inst.loc.column);
        }

        // comment (optional)
        w.flag(!inst.comment.empty());
        if (!inst.comment.empty()) w.str(inst.comment);
    }

    // Baseline version 1: semantic ownership facts are part of canonical LIR.
    auto identities = [&](const auto& ids) {
        w.u32(static_cast<uint32_t>(ids.size())); for (auto id : ids) w.u64(id);
    };
    identities(func.ownership_parameters); identities(func.ownership_captures);
    w.u32(static_cast<uint32_t>(func.inferred_effects.parameters.size()));
    for (auto flags : func.inferred_effects.parameters) w.u8(flags);
    identities(func.inferred_effects.return_aliases); identities(func.inferred_effects.return_projections);
    identities(func.inferred_effects.captures_read); identities(func.inferred_effects.captures_consumed);
    w.flag(func.inferred_effects.unknown_result);
    identities(func.inferred_effects.returned_callables); identities(func.inferred_effects.returned_globals);
    w.u32(static_cast<uint32_t>(func.inferred_effects.returned_capture_parameters.size()));
    for (auto [capture, p] : func.inferred_effects.returned_capture_parameters) {w.u64(capture); w.u32(p);}
    identities(func.inferred_effects.captures_opaque);
    identities(func.inferred_effects.captures_mutated);
    for (const auto& inst : func.instructions) {
        identities(inst.ownership.reads); identities(inst.ownership.consumes); identities(inst.ownership.defines); identities(inst.ownership.initializes);
        w.u32(static_cast<uint32_t>(inst.ownership.aliases.size()));
        for (auto [binding, origin] : inst.ownership.aliases) { w.u64(binding); w.u64(origin); }
    }
    w.u32(static_cast<uint32_t>(func.ownership_provenance.size()));
    std::map<Reg, Memory::NodeOwnership> ordered(func.ownership_provenance.begin(), func.ownership_provenance.end());
    for (const auto& [reg, fact] : ordered) {
        w.u32(reg); w.u64(fact.binding); w.u64(fact.allocation); w.u64(fact.region);
        w.flag(fact.managed); w.flag(fact.unknown_origin); identities(fact.origins);
    }

    // GPU stage metadata (version 2+)
    w.u8(func.gpu_stage);
    w.u64(static_cast<uint64_t>(func.gpu_threads[0])); w.u64(static_cast<uint64_t>(func.gpu_threads[1])); w.u64(static_cast<uint64_t>(func.gpu_threads[2]));
    w.u64(static_cast<uint64_t>(func.gpu_max_vertices)); w.u64(static_cast<uint64_t>(func.gpu_max_primitives));

    // Language types for register metadata (version 3+)
    w.u32(static_cast<uint32_t>(func.register_language_types.size()));
    for (const auto& kv : func.register_language_types) {
        w.u32(kv.first);
        write_lang_type(w, kv.second, 0);
    }

    // Declared language return type for erased-boundary tagging (version 4+)
    w.u8(func.return_language_type ? 1 : 0);
    if (func.return_language_type) write_lang_type(w, func.return_language_type, 0);

    // Control metadata (version 5+): elided borrow tokens and pre-elision instructions.
    w.u32(static_cast<uint32_t>(func.elided_borrow_tokens.size()));
    for (auto tok : func.elided_borrow_tokens) w.u32(tok);
    // Serialize the pre-elision snapshot at most once. Clearing
    // dummy.pre_elision_instructions alone is not a reliable guard: the copy
    // constructor propagates the non-empty vector, and dummy.instructions is
    // reassigned to the snapshot without emptying pre_elision_instructions on
    // every path, so a nested serialize() can re-enter this block and recurse
    // indefinitely. The `nested` parameter is the explicit, thread-safe guard.
    if (nested || func.pre_elision_instructions.empty()) {
        w.u32(0);
    } else {
        LIR_Function dummy = func;
        dummy.instructions = func.pre_elision_instructions;
        dummy.elided_borrow_tokens.clear();
        dummy.pre_elision_instructions.clear();
        auto blob = Serializer::serialize(dummy, true);
        w.u32(static_cast<uint32_t>(blob.size()));
        w.bytes(blob.data(), blob.size());
    }
    return w.buf;
}

LIR_Function Serializer::deserialize(const std::vector<uint8_t>& buffer) {
    Reader r(buffer);

    // Header
    r.need(4);
    if (std::memcmp(&buffer[0], kMagic, 4) != 0) {
        throw std::runtime_error("LIR deserialize: bad magic header");
    }
    r.pos += 4;
    uint8_t version = r.u8();
    if (version != kVersion) {
        throw std::runtime_error("LIR deserialize: unsupported version " +
                                 std::to_string(version));
    }

    // Function metadata
    std::string name = r.str();
    uint32_t param_count = r.u32();
    uint32_t register_count = r.u32();
    Memory::FunctionEffects effects;
    auto read_effect = [&]() {
        auto value = r.u8();
        if (value > static_cast<uint8_t>(Memory::Ownership::WriteBorrow))
            throw std::runtime_error("LIR deserialize: invalid ownership effect");
        return static_cast<Memory::Ownership>(value);
    };
    auto effect_count = r.u32();
    if (effect_count && effect_count != param_count)
        throw std::runtime_error("LIR deserialize: parameter effect count mismatch");
    for (uint32_t i = 0; i < effect_count; ++i) effects.parameters.push_back(read_effect());
    effects.result = read_effect();
    effects.borrowed_parameter = r.u32();
    if (effects.borrowed_parameter != UINT32_MAX && effects.borrowed_parameter >= param_count)
        throw std::runtime_error("LIR deserialize: invalid borrow origin");
    uint32_t inst_count = r.u32();

    LIR_Function func(name, param_count);
    func.register_count = register_count;
    func.memory_effects = std::move(effects);
    func.instructions.reserve(inst_count);

    for (uint32_t i = 0; i < inst_count; ++i) {
        LIR_Inst inst;
        // LIR_Inst's default constructor does not value-initialize the POD
        // members of LIR_SourceLoc (line/column). Force zero-init here so
        // that an instruction with no loc on the wire round-trips to a
        // deterministic loc{} rather than uninitialized memory.
        inst.loc = LIR_SourceLoc{"", 0, 0};
        auto opcode = r.u32();
        if (opcode > static_cast<uint32_t>(LIR_Op::ChanCount))
            throw std::runtime_error("LIR deserialize: invalid opcode");
        inst.op = static_cast<LIR_Op>(opcode);
        auto read_type = [&]() {
            auto type = r.u32();
            if (type > static_cast<uint32_t>(Type::Void)) throw std::runtime_error("LIR deserialize: invalid type");
            return static_cast<Type>(type);
        };
        inst.result_type = read_type();
        inst.type_a = read_type();
        inst.type_b = read_type();
        inst.dst = r.u32();
        inst.a = r.u32();
        inst.b = r.u32();
        inst.imm = static_cast<Imm>(r.u64());

        inst.const_val = read_const_val(r);
        if (inst.op == LIR_Op::LoadConst) lm_keep_constant(inst.const_val);

        if (r.flag()) inst.func_name = r.str();
        if (r.flag()) inst.type_name = r.str();

        uint32_t args_n = r.u32();
        inst.call_args.reserve(args_n);
        for (uint32_t k = 0; k < args_n; ++k) inst.call_args.push_back(r.u32());

        uint32_t arg_t_n = r.u32();
        inst.call_arg_types.reserve(arg_t_n);
        for (uint32_t k = 0; k < arg_t_n; ++k) {
            inst.call_arg_types.push_back(read_type());
        }

        auto ownership_count = r.u32();
        if (ownership_count && ownership_count != inst.call_args.size())
            throw std::runtime_error("LIR deserialize: argument effect count mismatch");
        for (uint32_t k = 0; k < ownership_count; ++k) inst.call_arg_ownership.push_back(read_effect());

        if (r.flag()) {
            inst.loc.file = r.str();
            inst.loc.line = r.u32();
            inst.loc.column = r.u32();
        }

        if (r.flag()) inst.comment = r.str();

        if (!Memory::valid_reference_instruction(inst))
            throw std::runtime_error("LIR deserialize: malformed memory capability instruction");
        func.instructions.push_back(std::move(inst));
    }

    auto read_ids = [&](auto& ids) {
        auto count = r.u32(); r.need(static_cast<size_t>(count) * 8);
        for (uint32_t i = 0; i < count; ++i) {
            const auto id = r.u64();
            if constexpr (requires { ids.push_back(id); }) ids.push_back(id);
            else ids.insert(static_cast<typename std::decay_t<decltype(ids)>::value_type>(id));
        }
    };
    read_ids(func.ownership_parameters); read_ids(func.ownership_captures);
    auto flags_count = r.u32();
    if (flags_count > func.param_count) throw std::runtime_error("LIR deserialize: semantic parameter count mismatch");
    for (uint32_t i = 0; i < flags_count; ++i) {
        auto flags = r.u8();
        if (flags & ~31u) throw std::runtime_error("LIR deserialize: invalid semantic effects");
        func.inferred_effects.parameters.push_back(flags);
    }
    read_ids(func.inferred_effects.return_aliases); read_ids(func.inferred_effects.return_projections);
    for (auto p : func.inferred_effects.return_projections) if (p >= func.param_count) throw std::runtime_error("LIR deserialize: invalid return projection");
    for (auto p : func.inferred_effects.return_aliases)
        if (p >= func.param_count) throw std::runtime_error("LIR deserialize: invalid semantic return alias");
    read_ids(func.inferred_effects.captures_read); read_ids(func.inferred_effects.captures_consumed);
    func.inferred_effects.unknown_result = r.flag();
    read_ids(func.inferred_effects.returned_callables); read_ids(func.inferred_effects.returned_globals);
    auto capture_count = r.u32(); r.need(static_cast<size_t>(capture_count) * 12);
    for (uint32_t i = 0; i < capture_count; ++i) {
        auto capture = r.u64(); auto p = r.u32();
        if (!capture || p >= func.param_count || !func.inferred_effects.returned_capture_parameters.emplace(capture, p).second)
            throw std::runtime_error("LIR deserialize: invalid returned closure capture");
    }
    read_ids(func.inferred_effects.captures_opaque);
    read_ids(func.inferred_effects.captures_mutated);
    for (auto& inst : func.instructions) {
        read_ids(inst.ownership.reads); read_ids(inst.ownership.consumes); read_ids(inst.ownership.defines); read_ids(inst.ownership.initializes);
        auto count = r.u32(); r.need(static_cast<size_t>(count) * 16);
        for (uint32_t i = 0; i < count; ++i) {auto binding = r.u64(); auto origin = r.u64(); inst.ownership.aliases.emplace_back(binding, origin);}
    }
    auto provenance_count = r.u32();
    for (uint32_t i = 0; i < provenance_count; ++i) {
        auto reg = r.u32();
        if (reg >= func.register_count) throw std::runtime_error("LIR deserialize: invalid provenance register");
        Memory::NodeOwnership fact;
        fact.binding = r.u64(); fact.allocation = r.u64(); fact.region = r.u64();
        fact.managed = r.flag(); fact.unknown_origin = r.flag(); read_ids(fact.origins);
        if (!func.ownership_provenance.emplace(reg, std::move(fact)).second)
            throw std::runtime_error("LIR deserialize: duplicate provenance register");
    }

    // GPU stage metadata (version 2+)
    func.gpu_stage = r.u8();
    if (func.gpu_stage > 4) throw std::runtime_error("LIR deserialize: invalid gpu stage");
    func.gpu_threads[0] = static_cast<int64_t>(r.u64()); func.gpu_threads[1] = static_cast<int64_t>(r.u64()); func.gpu_threads[2] = static_cast<int64_t>(r.u64());
    func.gpu_max_vertices = static_cast<int64_t>(r.u64()); func.gpu_max_primitives = static_cast<int64_t>(r.u64());

    // Language types for register metadata (version 3+)
    auto lang_count = r.u32();
    for (uint32_t i = 0; i < lang_count; ++i) {
        auto reg = r.u32();
        if (reg >= func.register_count) throw std::runtime_error("LIR deserialize: invalid language-type register");
        func.register_language_types[reg] = read_lang_type(r, 0);
    }

    // Declared language return type for erased-boundary tagging (version 4+)
    if (r.u8()) func.return_language_type = read_lang_type(r, 0);

    // Control metadata (version 5+): elided borrow tokens and pre-elision instructions.
    {
        auto et_n = r.u32();
        func.elided_borrow_tokens.reserve(et_n);
        for (uint32_t i = 0; i < et_n; ++i) func.elided_borrow_tokens.push_back(r.u32());
    }
    {
        auto blob_n = r.u32();
        if (blob_n == 0) {
            func.pre_elision_instructions.clear();
        } else {
            r.need(blob_n);
            std::vector<uint8_t> blob(buffer.begin() + r.pos, buffer.begin() + r.pos + blob_n);
            r.pos += blob_n;
            auto dummy = Serializer::deserialize(blob);
            func.pre_elision_instructions = std::move(dummy.instructions);
        }
    }

    if (r.pos != buffer.size()) throw std::runtime_error("LIR deserialize: trailing data");
    std::vector<std::string> ownership_errors;
    if (!Verifier::verify_memory_regions(func, ownership_errors) || !Verifier::verify_ownership(func, ownership_errors)) throw std::runtime_error("LIR deserialize: invalid ownership dataflow");
    return func;
}

} // namespace LIR
} // namespace LM
