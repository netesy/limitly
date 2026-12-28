#include "frontend/value.hh"
#ifndef LIR_H
#define LIR_H

#include "../memory/model.hh"
#include "../memory/ownership.hh"
#include <vector>
#include <string>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include "../backend/value.hh"
#include "../backend/types.hh"

namespace LM {
namespace LIR {

using Reg = uint32_t;
using Imm = uint32_t;

enum class Type : uint8_t {
    I8, U8, I16, U16, I32, U32, I64, U64, F32, F64, Bool, Ptr, Void
};
std::string type_to_string(Type type);

// === Metadata Encoding for Generic Operations ===
// Used to encode type information and calling conventions in the 'imm' field

namespace Metadata {
    enum class ErrorPolicy : uint8_t { Stop = 0, Continue = 1, Partial = 2 };
    enum class OrderMode : uint8_t { Strict = 0, Window = 1, Unordered = 2 };
    enum class ChannelDrainMode : uint32_t {
        BatchNonBlock = 0,
        BlockingUntilClose = 1
    };

    // OrderBarrier: bits 0-1 carry OrderMode; bits 2-3 carry ErrorPolicy.
    // Operand a is the scheduler, b is the optional Window width.
    inline uint32_t make_order_imm(OrderMode mode, ErrorPolicy policy) {
        return static_cast<uint32_t>(mode) |
               (static_cast<uint32_t>(policy) << 2);
    }
    inline OrderMode order_mode(uint32_t imm) {
        return static_cast<OrderMode>(imm & 0x3u);
    }
    inline ErrorPolicy order_error_policy(uint32_t imm) {
        return static_cast<ErrorPolicy>((imm >> 2) & 0x3u);
    }

    // Concurrency configuration stored in imm: 24-bit grace milliseconds,
    // then two bits each for error and timeout policies. Bit 28 marks
    // ParallelInit blocks, which always take the unordered scheduler path.
    // Cores and timeout are carried by operands a and b.
    inline constexpr uint32_t CONCURRENCY_PARALLEL_FLAG = 1u << 28;
    inline uint32_t make_concurrency_imm(uint32_t grace_ms, ErrorPolicy error,
                                         ErrorPolicy timeout = ErrorPolicy::Stop) {
        return (grace_ms & 0x00FFFFFFu) |
               (static_cast<uint32_t>(error) << 24) |
               (static_cast<uint32_t>(timeout) << 26);
    }
    inline bool concurrency_is_parallel(uint32_t imm) {
        return (imm & CONCURRENCY_PARALLEL_FLAG) != 0;
    }
    inline uint32_t concurrency_grace_ms(uint32_t imm) { return imm & 0x00FFFFFFu; }
    inline ErrorPolicy concurrency_error_policy(uint32_t imm) {
        return static_cast<ErrorPolicy>((imm >> 24) & 0x3u);
    }
    inline ErrorPolicy concurrency_timeout_policy(uint32_t imm) {
        return static_cast<ErrorPolicy>((imm >> 26) & 0x3u);
    }

    // Marshal type encoding: source and target types for data conversions
    enum class MarshalType : uint16_t {
        StringToCString  = 0,
        CStringToString  = 1,
        PtrToBuffer      = 2,
        BufferToPtr      = 3,
        IntToFloat       = 4,
        FloatToInt       = 5,
        // Expand as needed for other conversions
    };
    
    inline uint32_t make_marshal_imm(MarshalType type) {
        return static_cast<uint32_t>(type);
    }
    
    inline MarshalType extract_marshal_type(uint32_t imm) {
        return static_cast<MarshalType>(imm & 0xFFFF);
    }
    
    // Calling convention encoding for ForeignCall operations
    enum class CallingConvention : uint8_t {
        SystemV_x64      = 0,    // System V AMD64 ABI (Linux/BSD)
        Windows_x64      = 1,    // Windows x64 calling convention
        ARM64_EABI       = 2,    // ARM64 EABI
        Default          = SystemV_x64,
    };
    
    inline uint32_t make_calling_convention_imm(CallingConvention cc) {
        return static_cast<uint32_t>(cc);
    }
    
    inline CallingConvention extract_calling_convention(uint32_t imm) {
        return static_cast<CallingConvention>(imm & 0xFF);
    }
}

// NOTE: This enum must stay in sync with the mirror in
// src/backend/vm/resource_types.hh
enum class ResourceType : uint32_t {
    FILE = 0, SOCKET = 1, WINDOW = 2, SURFACE = 3, PROCESS = 4, CHANNEL = 5,
    TIMER = 6, TASK = 7, LIBRARY = 8, STDOUT = 9, STDERR = 10, MEMORY = 11,
    ENTROPY = 12, DNS_RESOLVER = 13, UDP_SOCKET = 14, WEBSOCKET = 15, HASH_ENGINE = 16,
    GRAPHICS = 17, OS = 18, REACTOR = 19, STRIP_ARENA = 20
};

enum class ResourceOperation : uint32_t {
    OPEN = 0, CLOSE = 1, READ = 2, WRITE = 3, SEND = 4, RECEIVE = 5,
    CONNECT = 6, DRAW_RECT = 7, DRAW_TEXT = 8, SPAWN = 9, POLL = 10,
    PUSH = 11, POP = 12, GET_STATE = 13, SET_STATE = 14, COPY = 15,
    FILL = 16, COMPARE = 17, ADD_PTR = 18, SUB_PTR = 19, PTR_DIFF = 20,
    ALIGN_PTR = 21, IS_ALIGNED = 22, BIND = 23, LISTEN = 24, ACCEPT = 25,
    RESOLVE = 26, SEND_TO = 27, RECV_FROM = 28,
    FLUSH = 29, MKDIR = 30, READDIR = 31, RENAME = 32, EXISTS = 33, DELETE = 34, HMAC = 35,
    DRAW_TRIANGLE = 36, APPLY_PIPELINE = 37, APPLY_BINDINGS = 38, DRAW = 39,
    MAKE_BUFFER = 40, MAKE_IMAGE = 41, MAKE_PIPELINE = 42, MAKE_BINDINGS = 43,
    END_PASS = 44, MEASURE_TEXT = 45, GET_FONT_METRICS = 46, READ_BYTES = 47,
    SIZE = 48,
    // ResourceType::OS
    ENV_GET = 49, ENV_SET = 50, ENV_UNSET = 51, ENV_LIST = 52, CWD = 53,
    CHDIR = 54, HOME_DIR = 55, TEMP_DIR = 56, EXE_PATH = 57, OS_NAME = 58,
    ARCH = 59, HOSTNAME = 60, NUM_CPU = 61,
    // ResourceType::PROCESS (child processes use SPAWN = 9)
    PROC_ARGS = 62, PROC_EXIT = 63, PROC_ID = 64, PROC_RSS = 65,
    PROC_PEAK_RSS = 66, PROC_COMMAND = 67,
    // Graphics: external native window attach/detach (see resource_types.hh)
    ATTACH_WINDOW = 68, DETACH_WINDOW = 69, DRAW_SHADOW = 70,
    TIME_NOW = 71, TIME_MONOTONIC = 72, TIME_SLEEP = 73,
    NATIVE_HANDLE = 74, REACTOR_REGISTER = 75, REACTOR_UNREGISTER = 76,
    REACTOR_WAIT = 77, STRIP_ACQUIRE = 78, STRIP_DESCRIBE = 79,
    STRIP_WRITE = 80, STRIP_READ = 81, STRIP_RELEASE = 82, LOCAL_PORT = 83,
    RECV_ENVELOPE = 84
};

enum class LIR_Op : uint8_t {
    // === Core Operations ===
    Mov, LoadConst, Add, Sub, Mul, Div, Mod, Neg, And, Or, Xor, Shl, Shr,
    CmpEQ, CmpNEQ, CmpLT, CmpLE, CmpGT, CmpGE, StringIndex,
    Jump, JumpIfFalse, JumpIf, Label,
    Call, CallVoid, CallIndirect, CallBuiltin, CallVariadic,
    Return, FuncDef, Param, Ret, VaStart, VaArg, VaEnd, Copy,
    Nop, Load, Store, Cast, ToString, STR_CONCAT, STR_FORMAT,

    // === Unchecked Integer Operations (for optimized hot loops) ===
    IAdd_Unchecked, IXor_Unchecked, IAnd_Unchecked, IOr_Unchecked,

    // === Decimal Operations ===
    DecAdd, DecSub, DecMul, DecDiv, DecMod, DecNeg, DecRescale,
    
    // === Error Handling ===
    ConstructError, ConstructOk, IsError, Unwrap, UnwrapOr,
    
    // === Type Operations ===
    MakeEnum, GetTag, GetPayload,
    
    // === Atomic Operations ===
    AtomicLoad, AtomicStore, AtomicFetchAdd,
    
    // === Concurrency ===
    TaskContextAlloc, TaskContextInit, TaskGetState, TaskSetState, TaskSetField, TaskGetField,
    ChannelAlloc, ChannelPush, ChannelPop, ChannelHasData,
    ChannelSend, ChannelOffer, ChannelRecv, ChannelPoll, ChannelClose,
    SchedulerInit, SchedulerRun, SchedulerTick, SchedulerAddTask,
    GetTickCount, DelayUntil, CapabilityAcquire, CapabilityRelease, ParallelInit, ParallelSync,
    
    // === Collections ===
    ListCreate, ListAppend, ListIndex, ListSet, ListLen,
    DictCreate, DictSet, DictGet, DictHas, DictLen, DictItems,
    TupleCreate, TupleGet, TupleSet, TupleLen,
    ProbeKind,
    
    // === Object-Oriented ===
    NewFrame, FrameGetField, FrameSetField, FrameGetFieldAtomic, FrameSetFieldAtomic,
    FrameFieldAtomicAdd, FrameFieldAtomicSub, FrameCallMethod, FrameCallInit, FrameCallDeinit,
    TraitCallMethod, MakeTraitObject,
    
    // === Module System ===
    ImportModule, ExportSymbol, BeginModule, EndModule, LoadGlobal, StoreGlobal,
    
    // === Legacy Resource Operations ===
    ResourceCreate, ResourceDestroy, ResourceCall,
    
    // === REDESIGNED: Memory Operations (generic with type dispatch via result_type) ===
    MemoryAlloc,        // malloc(size)
    MemoryFree,         // free(ptr)
    MemoryResize,       // realloc(ptr, size)
    MemoryLoad,         // Load from memory: result_type controls interpretation
    MemoryStore,        // Store to memory: type_a controls interpretation
    MemoryCopy,         // memcpy(dst, src, size)
    MemoryFill,         // memset(dst, value, size)
    MemoryCompare,      // memcmp(lhs, rhs, size) -> result
    
    // === REDESIGNED: Pointer Operations (renamed from FFI*Ptr) ===
    PtrAdd,             // ptr + offset
    PtrSub,             // ptr - offset
    PtrDiff,            // ptr1 - ptr2
    PtrAlign,           // align_to(ptr, alignment)
    PtrIsAligned,       // (ptr % alignment) == 0 ? true : false
    
    // === REDESIGNED: Marshaling Operations (data conversions) ===
    Marshal,            // Convert value (from_type, to_type in imm field)
    Unmarshal,          // Reverse conversion (to_type, from_type in imm field)
    BufferView,         // Create buffer view of memory range
    BufferCreate,       // Allocate new buffer
    BufferResize,       // Resize existing buffer
    
    // === REDESIGNED: Dynamic Linking (genuine C boundary crossing) ===
    LibraryLoad,        // dlopen(path)
    LibraryUnload,      // dlclose(handle)
    LibrarySymbol,      // dlsym(handle, symbol)
    
    // === REDESIGNED: Foreign Calls (generic with args in call_args vector) ===
    ForeignCall,        // Indirect: call function pointer with args
    ForeignCallDirect,  // Direct: call known function (func_name field)
    
    // === REDESIGNED: Callbacks (genuine C boundary crossing) ===
    CallbackCreate,     // Create callback wrapper returning callback ID
    CallbackDestroy,    // Destroy callback wrapper
    
    // === Region Operations ===
    RegionEnter,        // Enter region
    RegionExit,         // Exit region
    RegionMove,         // Move register pointer ownership to another region
    
    // === Algebraic Effects ===
    RefCreate,          // dst = checked capability for a; imm 0 read, 1 write
    RefResolve,         // dst = checked pointer from token a; imm 0 read, 1 write
    RefRelease,         // End capability a; a second release is an error
    OwnershipConsume,   // Invalidate old capabilities for a; refuse live borrows
    RefMove,            // dst = moved capability a in ancestor lexical region imm (0 caller)

    // Appended to preserve serialized opcode values.
    // ChanInit: dst=channel, a=capacity register (or UINT32_MAX),
    // imm bit 0=bounded, bits 1..=full policy.
    // ChanDrain: dst=list, a=channel, b=max-items register,
    // imm=Metadata::ChannelDrainMode. A zero max means an empty batch in
    // BatchNonBlock mode and unbounded drain in BlockingUntilClose mode.
    // StripAcquire: dst=generation token, a=arena/lease handle, b=length,
    // call_args[0]=absolute monotonic deadline in nanoseconds when present;
    // otherwise imm carries the low 32 bits (0 means no deadline).
    // StripRelease: a=arena/lease handle, b=generation token.
    // LeaseClose: a=resource handle, b=grace nanoseconds (or UINT32_MAX to
    // use imm); registers cleanup for the current region.
    // OrderBarrier: a=scheduler, b=Window(k) width (otherwise unset),
    // imm=OrderMode and task error policy.
    ChanInit, ChanDrain, StripAcquire, StripRelease, OrderBarrier, LeaseClose, ChanCount,
};

// ============================================================================
// LIR_OP_LIST — X-macro enumerating every opcode in `LIR_Op`, in declaration
// order.  Used to derive `lir_op_to_string()` and any other per-opcode tables
// without risking the "unknown opcode" fall-through that plagues hand-written
// switch statements.
//
// To use:
//   #define X(name) ...
//   LIR_OP_LIST(X)
//   #undef X
//
// IMPORTANT: keep this list in lock-step with the enum above.
// ============================================================================
#define LIR_OP_LIST(X) \
    /* === Core Operations === */ \
    X(Mov) X(LoadConst) X(Add) X(Sub) X(Mul) X(Div) X(Mod) X(Neg) \
    X(And) X(Or) X(Xor) X(Shl) X(Shr) \
    X(CmpEQ) X(CmpNEQ) X(CmpLT) X(CmpLE) X(CmpGT) X(CmpGE) X(StringIndex) \
    X(Jump) X(JumpIfFalse) X(JumpIf) X(Label) \
    X(Call) X(CallVoid) X(CallIndirect) X(CallBuiltin) X(CallVariadic) \
    X(Return) X(FuncDef) X(Param) X(Ret) \
    X(VaStart) X(VaArg) X(VaEnd) X(Copy) \
    X(Nop) X(Load) X(Store) X(Cast) X(ToString) X(STR_CONCAT) X(STR_FORMAT) \
    /* === Unchecked Integer Operations === */ \
    X(IAdd_Unchecked) X(IXor_Unchecked) X(IAnd_Unchecked) X(IOr_Unchecked) \
    /* === Decimal Operations === */ \
    X(DecAdd) X(DecSub) X(DecMul) X(DecDiv) X(DecMod) X(DecNeg) X(DecRescale) \
    /* === Error Handling === */ \
    X(ConstructError) X(ConstructOk) X(IsError) X(Unwrap) X(UnwrapOr) \
    /* === Type Operations === */ \
    X(MakeEnum) X(GetTag) X(GetPayload) \
    /* === Atomic Operations === */ \
    X(AtomicLoad) X(AtomicStore) X(AtomicFetchAdd) \
    /* === Concurrency === */ \
    X(TaskContextAlloc) X(TaskContextInit) X(TaskGetState) X(TaskSetState) \
    X(TaskSetField) X(TaskGetField) \
    X(ChannelAlloc) X(ChannelPush) X(ChannelPop) X(ChannelHasData) \
    X(ChannelSend) X(ChannelOffer) X(ChannelRecv) X(ChannelPoll) X(ChannelClose) \
    X(SchedulerInit) X(SchedulerRun) X(SchedulerTick) X(SchedulerAddTask) \
    X(GetTickCount) X(DelayUntil) X(CapabilityAcquire) X(CapabilityRelease) X(ParallelInit) X(ParallelSync) \
    /* === Collections === */ \
    X(ListCreate) X(ListAppend) X(ListIndex) X(ListSet) X(ListLen) \
    X(DictCreate) X(DictSet) X(DictGet) X(DictHas) X(DictLen) X(DictItems) \
    X(TupleCreate) X(TupleGet) X(TupleSet) X(TupleLen) X(ProbeKind) \
    /* === Object-Oriented === */ \
    X(NewFrame) X(FrameGetField) X(FrameSetField) \
    X(FrameGetFieldAtomic) X(FrameSetFieldAtomic) \
    X(FrameFieldAtomicAdd) X(FrameFieldAtomicSub) \
    X(FrameCallMethod) X(FrameCallInit) X(FrameCallDeinit) \
    X(TraitCallMethod) X(MakeTraitObject) \
    /* === Module System === */ \
    X(ImportModule) X(ExportSymbol) X(BeginModule) X(EndModule) \
    X(LoadGlobal) X(StoreGlobal) \
    /* === Shared Memory === */ \
    /* === Legacy Resource Operations === */ \
    X(ResourceCreate) X(ResourceDestroy) X(ResourceCall) \
    /* === REDESIGNED: Memory Operations === */ \
    X(MemoryAlloc) X(MemoryFree) X(MemoryResize) \
    X(MemoryLoad) X(MemoryStore) X(MemoryCopy) X(MemoryFill) X(MemoryCompare) \
    /* === REDESIGNED: Pointer Operations === */ \
    X(PtrAdd) X(PtrSub) X(PtrDiff) X(PtrAlign) X(PtrIsAligned) \
    /* === REDESIGNED: Marshaling Operations === */ \
    X(Marshal) X(Unmarshal) X(BufferView) X(BufferCreate) X(BufferResize) \
    /* === REDESIGNED: Dynamic Linking === */ \
    X(LibraryLoad) X(LibraryUnload) X(LibrarySymbol) \
    /* === REDESIGNED: Foreign Calls === */ \
    X(ForeignCall) X(ForeignCallDirect) \
    /* === REDESIGNED: Callbacks === */ \
    X(CallbackCreate) X(CallbackDestroy) \
    /* === Region Operations === */ \
    X(RegionEnter) X(RegionExit) X(RegionMove) \
    /* === Algebraic Effects === */ \
    X(RefCreate) X(RefResolve) X(RefRelease) X(OwnershipConsume) X(RefMove) \
    X(ChanInit) X(ChanDrain) X(StripAcquire) X(StripRelease) X(OrderBarrier) X(LeaseClose) X(ChanCount)

struct LIR_SourceLoc {
    std::string file;
    uint32_t line;
    uint32_t column;
};

class LIR_Function;

struct LIR_Inst {
    Memory::OwnershipEvent ownership;
    LIR_Op op;
    Type result_type;
    Type type_a;
    Type type_b;
    Reg dst;
    Reg a;
    Reg b;
    Imm imm;
    Backend::Value const_val;
    std::string func_name;
    std::string type_name;
    std::vector<Reg> call_args;
    std::vector<Type> call_arg_types;
    std::vector<Memory::Ownership> call_arg_ownership;
    std::string comment;
    LIR_SourceLoc loc;
    mutable const LIR_Function* cached_function = nullptr;
    mutable uint32_t cached_param_count = 0;
    
    LIR_Inst() : op(LIR_Op::Nop), result_type(Type::Void), type_a(Type::Void), type_b(Type::Void),
                dst(UINT32_MAX), a(UINT32_MAX), b(UINT32_MAX), imm(0), const_val(VAL_NIL) {}
    
    LIR_Inst(LIR_Op op, Type res_type, Reg dst = 0, Reg a = 0, Reg b = 0, Imm imm = 0,
             Type type_a = Type::Void, Type type_b = Type::Void)
        : op(op), result_type(res_type), type_a(type_a), type_b(type_b),
          dst(dst), a(a), b(b), imm(imm), const_val(VAL_NIL) {}

    LIR_Inst(LIR_Op op, Reg dst = 0, Reg a = 0, Reg b = 0, Imm imm = 0)
        : op(op), result_type(Type::I64), type_a(Type::Void), type_b(Type::Void),
          dst(dst), a(a), b(b), imm(imm), const_val(VAL_NIL) {}
          
    LIR_Inst(LIR_Op op, Type result_type, Reg dst, Backend::Value constant)
        : op(op), result_type(result_type), type_a(Type::Void), type_b(Type::Void),
          dst(dst), a(UINT32_MAX), b(UINT32_MAX), imm(0), const_val(constant) { if (op == LIR_Op::LoadConst) lm_keep_constant(constant); }

    LIR_Inst(LIR_Op op, Reg dst, Backend::Value constant)
        : op(op), result_type(Type::I64), type_a(Type::Void), type_b(Type::Void),
          dst(dst), a(UINT32_MAX), b(UINT32_MAX), imm(0), const_val(constant) { if (op == LIR_Op::LoadConst) lm_keep_constant(constant); }

    LIR_Inst(LIR_Op op, Reg dst, const std::string& func, const std::vector<Reg>& args,
             const std::vector<Type>& arg_types = {})
        : op(op), result_type(Type::I64), type_a(Type::Void), type_b(Type::Void),
          dst(dst), a(UINT32_MAX), b(UINT32_MAX), imm(0), const_val(VAL_NIL),
          func_name(func), call_args(args), call_arg_types(arg_types) {}

    LIR_Inst(LIR_Op op, const std::string& func, const std::vector<Reg>& args,
             const std::vector<Type>& arg_types = {})
        : op(op), result_type(Type::Void), type_a(Type::Void), type_b(Type::Void),
          dst(UINT32_MAX), a(UINT32_MAX), b(UINT32_MAX), imm(0), const_val(VAL_NIL),
          func_name(func), call_args(args), call_arg_types(arg_types) {}

    LIR_Inst(LIR_Op op, const std::string& func, const std::vector<Reg>& params, Reg return_reg,
             const std::vector<Type>& param_types = {})
        : op(op), result_type(Type::Void), type_a(Type::Void), type_b(Type::Void),
          dst(return_reg), a(UINT32_MAX), b(UINT32_MAX), imm(0), const_val(VAL_NIL),
          func_name(func), call_args(params), call_arg_types(param_types) {}

    std::string to_string() const;
    bool isReturn() const { return op == LIR_Op::Return || op == LIR_Op::Ret; }
};

struct LIR_BasicBlock {
    uint32_t id;
    std::string label;
    std::vector<LIR_Inst> instructions;
    std::vector<uint32_t> successors;
    std::vector<uint32_t> predecessors;
    bool is_entry;
    bool is_exit;
    bool terminated;
    
    LIR_BasicBlock(uint32_t id, const std::string& label = "") 
        : id(id), label(label), is_entry(false), is_exit(false), terminated(false) {}
    
    void add_instruction(const LIR_Inst& inst) { instructions.push_back(inst); }
    bool has_terminator() const {
        if (terminated) return true;
        if (instructions.empty()) return false;
        const auto& last = instructions.back();
        return last.op == LIR_Op::Jump || last.op == LIR_Op::Return || last.op == LIR_Op::Ret;
    }
};

class LIR_CFG {
public:
    std::vector<std::unique_ptr<LIR_BasicBlock>> blocks;
    uint32_t entry_block_id;
    uint32_t exit_block_id;
    uint32_t next_block_id;
    LIR_CFG() : entry_block_id(0), exit_block_id(UINT32_MAX), next_block_id(0) {}
    LIR_BasicBlock* create_block(const std::string& label = "") {
        auto block = std::make_unique<LIR_BasicBlock>(next_block_id++, label);
        LIR_BasicBlock* block_ptr = block.get();
        blocks.push_back(std::move(block));
        return block_ptr;
    }
    LIR_BasicBlock* get_block(uint32_t id) { return (id < blocks.size()) ? blocks[id].get() : nullptr; }
    void add_edge(uint32_t from_id, uint32_t to_id) {
        LIR_BasicBlock* from = get_block(from_id);
        LIR_BasicBlock* to = get_block(to_id);
        if (from && to) { 
            from->successors.push_back(to_id); 
            to->predecessors.push_back(from_id); 
        }
    }
    bool validate() const;
    void dump_dot() const;
};

struct LIR_DebugInfo {
    std::string function_name;
    LIR_SourceLoc loc;
    std::unordered_map<uint32_t, std::string> var_names;
    std::unordered_map<uint32_t, LIR_SourceLoc> reg_defs;
};

struct OptimizationFlags {
    bool enable_peephole : 1;
    bool enable_const_fold : 1;
    bool enable_dead_code_elim : 1;
    OptimizationFlags() : enable_peephole(false), enable_const_fold(false), enable_dead_code_elim(false) {}
};

class LIR_Function {
public:
    std::string name;
    std::vector<LIR_Inst> instructions;
    std::unique_ptr<LIR_CFG> cfg;
    uint32_t param_count;
    uint32_t register_count;
    LIR_DebugInfo debug_info;
    Memory::FunctionEffects memory_effects;
    Memory::SemanticEffects inferred_effects;
    std::vector<Memory::Identity> ownership_parameters, ownership_captures;
    std::unordered_map<Reg, Memory::NodeOwnership> ownership_provenance;
    // Proof metadata: token registers of borrows elided by
    // eliminate_proven_local_borrows. Empty unless that pass modified this
    // function. The verifier checks these are not left as live RefResolve.
    std::vector<uint32_t> elided_borrow_tokens;
    // Snapshot of instructions before elision, retained so the verifier can
    // re-run the reverse-borrow dominance check on the original LIR and
    // confirm the recorded elisions are justified. Empty if the pass never
    // modified this function.
    std::vector<LIR_Inst> pre_elision_instructions;
    OptimizationFlags optimizations;
    std::unordered_map<std::string, Reg> variable_to_reg;
    std::unordered_map<Reg, Type> register_types;
    std::unordered_map<Reg, TypePtr> register_language_types;
    // Declared function return language type. Erased-domain returns (any,
    // unions, error unions, nil) carry tagged LmValue words; scalar returns
    // stay raw. The AOT backend needs this to tag raw scalars at Return.
    TypePtr return_language_type;

    // GPU stage metadata for `gpu task|vertex|pixel|mesh` declarations.
    // gpu_stage: 0 = ordinary function, 1 = task (compute), 2 = vertex, 3 = pixel, 4 = mesh.
    uint8_t gpu_stage = 0;
    int64_t gpu_threads[3] = {1, 1, 1};
    int64_t gpu_max_vertices = 0;
    int64_t gpu_max_primitives = 0;

    LIR_Function(const std::string& name, uint32_t param_count = 0)
        : name(name), cfg(std::make_unique<LIR_CFG>()), param_count(param_count), register_count(0) {}
    
    LIR_Function(const LIR_Function& other) 
        : name(other.name), instructions(other.instructions), cfg(std::make_unique<LIR_CFG>()),
          param_count(other.param_count), register_count(other.register_count),
          debug_info(other.debug_info), memory_effects(other.memory_effects), inferred_effects(other.inferred_effects),
          ownership_parameters(other.ownership_parameters), ownership_captures(other.ownership_captures),
          ownership_provenance(other.ownership_provenance), elided_borrow_tokens(other.elided_borrow_tokens), pre_elision_instructions(other.pre_elision_instructions), optimizations(other.optimizations),
          variable_to_reg(other.variable_to_reg), register_types(other.register_types),
          register_language_types(other.register_language_types),
          return_language_type(other.return_language_type),
          gpu_stage(other.gpu_stage), gpu_threads{other.gpu_threads[0], other.gpu_threads[1], other.gpu_threads[2]},
          gpu_max_vertices(other.gpu_max_vertices), gpu_max_primitives(other.gpu_max_primitives) {}
          
    LIR_Function& operator=(const LIR_Function& other) {
        if (this != &other) {
            name = other.name; instructions = other.instructions; cfg = std::make_unique<LIR_CFG>();
            param_count = other.param_count; register_count = other.register_count;
            debug_info = other.debug_info; memory_effects = other.memory_effects; inferred_effects = other.inferred_effects;
            ownership_parameters = other.ownership_parameters; ownership_captures = other.ownership_captures;
            ownership_provenance = other.ownership_provenance; elided_borrow_tokens = other.elided_borrow_tokens; pre_elision_instructions = other.pre_elision_instructions; optimizations = other.optimizations;
            variable_to_reg = other.variable_to_reg; register_types = other.register_types;
            register_language_types = other.register_language_types;
            return_language_type = other.return_language_type;
            gpu_stage = other.gpu_stage;
            gpu_threads[0] = other.gpu_threads[0]; gpu_threads[1] = other.gpu_threads[1]; gpu_threads[2] = other.gpu_threads[2];
            gpu_max_vertices = other.gpu_max_vertices; gpu_max_primitives = other.gpu_max_primitives;
        }
        return *this;
    }
    
    Reg allocate_register() { return register_count++; }
    Reg get_variable_register(const std::string& name) const {
        auto it = variable_to_reg.find(name); return (it != variable_to_reg.end()) ? it->second : UINT32_MAX;
    }
    void set_variable_register(const std::string& name, Reg reg) { variable_to_reg[name] = reg; }
    void set_register_abi_type(Reg reg, Type abi_type) { register_types[reg] = abi_type; }
    void set_register_language_type(Reg reg, TypePtr lang_type) { register_language_types[reg] = lang_type; }
    Type get_register_abi_type(Reg reg) const {
        auto it = register_types.find(reg); return (it != register_types.end()) ? it->second : Type::Void;
    }
    TypePtr get_register_language_type(Reg reg) const {
        auto it = register_language_types.find(reg); return (it != register_language_types.end()) ? it->second : nullptr;
    }
    void add_instruction(const LIR_Inst& inst) { instructions.push_back(inst); }
    std::string to_string() const;
};

class Disassembler {
    const LIR_Function& func; bool show_debug_info;
public:
    Disassembler(const LIR_Function& f, bool debug = false) : func(f), show_debug_info(debug) {}
    std::string disassemble() const;
    std::string disassemble_instruction(const LIR_Inst& inst) const;
};

size_t get_type_size(Type type);
size_t get_type_alignment(Type type);
bool is_integer_type(Type type);
bool is_unsigned_type(Type type);
bool is_float_type(Type type);
std::string lir_op_to_string(LIR_Op op);
Type language_type_to_abi_type(TypePtr lang_type);

} // namespace LIR
} // namespace LM

#endif
