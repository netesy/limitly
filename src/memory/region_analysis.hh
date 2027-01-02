#pragma once
#include "../lir/lir.hh"
#include "../lir/analysis.hh"
#include "../backend/vm/vm_value.hh"
#include "aot_value_kind.hh"
#include <optional>
#include <deque>
#include <set>
#include <unordered_set>
#include <utility>

namespace LM::Memory {
// Actual scalar provenance, not an ABI annotation. Unknown/undefined joins
// retain graph promotion. The caller must verify active region targets first.
struct ScalarOperationProof {
    std::unordered_set<size_t> promotions, stores;
};
inline ScalarOperationProof prove_scalar_operations(const LIR::LIR_Function& function) {
    using Op = LIR::LIR_Op;
    constexpr unsigned scalar = 1, unknown = 2, undefined = 4;
    using State = std::unordered_map<LIR::Reg, unsigned>;
    auto kind = [](const State& state, LIR::Reg reg) {
        auto found = state.find(reg); return found == state.end() ? undefined : found->second;
    };
    auto transfer = [&](State& state, const LIR::LIR_Inst& in) {
        if (in.op == Op::LoadConst)
            state[in.dst] = IS_INT(in.const_val) || IS_BOOL(in.const_val) || IS_NIL(in.const_val) ? scalar : unknown;
        else if (in.op == Op::Mov || in.op == Op::Copy) state[in.dst] = kind(state, in.a);
        else if (in.op >= Op::CmpEQ && in.op <= Op::CmpGE) state[in.dst] = scalar;
        else switch (in.op) {
        case Op::Nop: case Op::Label: case Op::Param: case Op::Jump: case Op::JumpIf:
        case Op::JumpIfFalse: case Op::Return: case Op::Ret: case Op::RegionEnter:
        case Op::RegionExit: case Op::RegionMove: case Op::FrameSetField:
        case Op::FrameSetFieldAtomic: case Op::ListSet: case Op::TupleSet:
        case Op::FrameFieldAtomicAdd: case Op::FrameFieldAtomicSub:
        case Op::DictSet: case Op::ListAppend: case Op::StoreGlobal: break;
        default: if (in.dst != UINT32_MAX) state[in.dst] = unknown; break;
        }
    };
    LIR::CFGAnalysis cfg(function); cfg.analyze();
    const auto& blocks = cfg.get_blocks();
    if (blocks.empty()) return {};
    std::vector<std::optional<State>> inputs(blocks.size());
    inputs[0] = State{};
    for (LIR::Reg p = 0; p < function.param_count; ++p) (*inputs[0])[p] = unknown;
    std::deque<uint32_t> pending{0};
    std::vector<bool> queued(blocks.size()); queued[0] = true;
    while (!pending.empty()) {
        auto index = pending.front(); pending.pop_front(); queued[index] = false;
        auto state = *inputs[index];
        const auto& block = blocks[index];
        for (size_t i = block.start_inst_idx; i < block.end_inst_idx; ++i) transfer(state, function.instructions[i]);
        for (auto next : block.successors) {
            bool changed = false;
            if (!inputs[next]) { inputs[next] = state; changed = true; }
            else {
                auto joined = *inputs[next];
                for (auto [reg, value] : state) joined[reg] = kind(*inputs[next], reg) | value;
                for (auto [reg, value] : *inputs[next]) joined[reg] = value | kind(state, reg);
                if (joined != *inputs[next]) { inputs[next] = std::move(joined); changed = true; }
            }
            if (changed && !queued[next]) { pending.push_back(next); queued[next] = true; }
        }
    }
    ScalarOperationProof proof;
    for (size_t index = 0; index < blocks.size(); ++index) {
        if (!inputs[index]) continue;
        auto state = *inputs[index];
        for (size_t i = blocks[index].start_inst_idx; i < blocks[index].end_inst_idx; ++i) {
            const auto& in = function.instructions[i];
            if (in.op == Op::RegionMove && kind(state, in.a) == scalar) proof.promotions.insert(i);
            if (in.op == Op::FrameSetField && kind(state, in.b) == scalar) proof.stores.insert(i);
            transfer(state, in);
        }
    }
    return proof;
}
inline bool eliminate_proven_scalar_promotions(LIR::LIR_Function& function) {
    auto proof = prove_scalar_operations(function);
    for (auto index : proof.promotions) function.instructions[index].op = LIR::LIR_Op::Nop;
    return !proof.promotions.empty();
}
// Flow-sensitive actual kinds, derived from instructions rather than source
// annotations. Union joins and finite bit sets make loops converge. Undef is a
// real obligation; a definition on only one branch never proves a safe use.
inline std::optional<AOTValueKind> scalar_return_kind(const LIR::LIR_Function& function) {
    using Op = LIR::LIR_Op;
    constexpr unsigned integer = 1, boolean = 2, undefined = 4;
    if (function.instructions.empty() || !function.ownership_captures.empty()) return {};
    for (const auto& inst : function.instructions) {
        if (!inst.ownership.consumes.empty()) return {};
        switch (inst.op) {
        case Op::LoadConst: if (!IS_BOOL(inst.const_val) && !IS_INT(inst.const_val)) return {}; break;
        case Op::Nop: case Op::Label: case Op::Mov:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
        case Op::Shl: case Op::Shr: case Op::And: case Op::Or: case Op::Xor:
        case Op::CmpEQ: case Op::CmpNEQ: case Op::CmpLT: case Op::CmpLE: case Op::CmpGT: case Op::CmpGE:
        case Op::Jump: case Op::JumpIf: case Op::JumpIfFalse:
        case Op::RegionEnter: case Op::RegionExit: case Op::RegionMove:
        case Op::Return: case Op::Ret: break;
        // Wrapping integer arithmetic never allocates, so it can carry a
        // proven kind. Checked forms may promote on overflow and stay outside.
        case Op::IAdd_Unchecked: case Op::IXor_Unchecked:
        case Op::IAnd_Unchecked: case Op::IOr_Unchecked: break;
        case Op::FrameGetField: {
            // A field load contributes a proven kind only when the field's
            // declared ABI type is an immediate integer or boolean. Float and
            // pointer fields carry tracked objects and keep the dynamic contract.
            auto field = function.register_types.find(inst.dst);
            if (field == function.register_types.end()) return {};
            switch (field->second) {
            case LIR::Type::I8: case LIR::Type::U8: case LIR::Type::I16: case LIR::Type::U16:
            case LIR::Type::I32: case LIR::Type::U32: case LIR::Type::I64: case LIR::Type::U64:
            case LIR::Type::Bool: break;
            default: return {};
            }
        } break;
        default: return {}; // Includes unknown calls, arithmetic overflow, and every memory effect.
        }
    }
    LIR::CFGAnalysis cfg(function); cfg.analyze();
    const auto& blocks = cfg.get_blocks();
    if (blocks.empty()) return {};
    using State = std::unordered_map<LIR::Reg, unsigned>;
    auto kind = [&](const State& state, LIR::Reg reg) {
        auto found = state.find(reg); return found == state.end() ? undefined : found->second;
    };
    std::vector<std::optional<State>> inputs(blocks.size()); inputs[0] = State{};
    std::deque<uint32_t> pending{0};
    std::vector<bool> queued(blocks.size(), false); queued[0] = true;
    while (!pending.empty()) {
        auto index = pending.front(); pending.pop_front(); queued[index] = false;
        auto state = *inputs[index];
        const auto& block = blocks[index];
        for (size_t i = block.start_inst_idx; i < block.end_inst_idx; ++i) {
            const auto& inst = function.instructions[i];
            if (inst.op == Op::LoadConst) state[inst.dst] = IS_BOOL(inst.const_val) ? boolean : integer;
            else if (inst.op == Op::Mov) state[inst.dst] = kind(state, inst.a);
            else if (inst.op >= Op::CmpEQ && inst.op <= Op::CmpGE) state[inst.dst] = boolean;
            else if (inst.op >= Op::Add && inst.op <= Op::Xor) state[inst.dst] = integer;
            else if (inst.op == Op::IAdd_Unchecked || inst.op == Op::IXor_Unchecked ||
                     inst.op == Op::IAnd_Unchecked || inst.op == Op::IOr_Unchecked) state[inst.dst] = integer;
            else if (inst.op == Op::FrameGetField)
                state[inst.dst] = function.register_types.at(inst.dst) == LIR::Type::Bool ? boolean : integer;
        }
        for (auto next : block.successors) {
            bool changed = false;
            if (!inputs[next]) { inputs[next] = state; changed = true; }
            else {
                auto joined = *inputs[next];
                for (auto [reg, value] : state) joined[reg] = kind(*inputs[next], reg) | value;
                for (auto [reg, value] : *inputs[next]) joined[reg] = value | kind(state, reg);
                if (joined != *inputs[next]) { inputs[next] = std::move(joined); changed = true; }
            }
            if (changed && !queued[next]) { queued[next] = true; pending.push_back(next); }
        }
    }
    unsigned returned = 0;
    for (size_t index = 0; index < blocks.size(); ++index) {
        if (!inputs[index]) continue;
        auto state = *inputs[index];
        const auto& block = blocks[index];
        for (size_t i = block.start_inst_idx; i < block.end_inst_idx; ++i) {
            const auto& inst = function.instructions[i];
            auto valid = [&](LIR::Reg reg) { auto value = kind(state, reg); return value && !(value & undefined); };
            switch (inst.op) {
            case Op::LoadConst: state[inst.dst] = IS_BOOL(inst.const_val) ? boolean : integer; break;
            case Op::Mov: if (!valid(inst.a)) return {}; state[inst.dst] = kind(state, inst.a); break;
            case Op::CmpEQ: case Op::CmpNEQ: case Op::CmpLT: case Op::CmpLE: case Op::CmpGT: case Op::CmpGE:
                if (!valid(inst.a) || !valid(inst.b)) return {};
                // Mixed-kind comparison needs the dynamic kind side channel.
                // Boolean ordering also retains its existing runtime semantics.
                if (kind(state, inst.a) != kind(state, inst.b) ||
                    (kind(state, inst.a) != integer && kind(state, inst.a) != boolean) ||
                    (kind(state, inst.a) == boolean && inst.op != Op::CmpEQ && inst.op != Op::CmpNEQ)) return {};
                state[inst.dst] = boolean; break;
            case Op::RegionMove: if (!valid(inst.a)) return {}; break;
            case Op::IAdd_Unchecked: case Op::IXor_Unchecked:
            case Op::IAnd_Unchecked: case Op::IOr_Unchecked:
                if (!valid(inst.a) || !valid(inst.b)) return {};
                state[inst.dst] = integer; break;
            case Op::FrameGetField:
                // The scan gate already proved the declared field kind immediate.
                state[inst.dst] = function.register_types.at(inst.dst) == LIR::Type::Bool ? boolean : integer;
                break;
            case Op::JumpIf: case Op::JumpIfFalse:
                if (kind(state, inst.a) != boolean || block.successors.size() != 2) return {};
                break;
            case Op::Jump: if (block.successors.size() != 1) return {}; break;
            case Op::Return: case Op::Ret:
                if (!valid(inst.a)) return {};
                returned |= kind(state, inst.a); break;
            default: break;
            }
        }
        auto last = function.instructions[block.end_inst_idx - 1].op;
        if (block.successors.empty() && last != Op::Return && last != Op::Ret) return {};
    }
    if (returned == boolean) return AOTValueKind::Boolean;
    if (returned == integer) return AOTValueKind::Integer;
    return {}; // Mixed return kinds need the dynamic callable boundary.
}

// A closed, backend-independent proof. Every unlisted operation is unknown.
// In particular arithmetic can allocate on overflow, and calls may run
// finalizers, retain aliases, allocate or reenter the compiler runtime.
inline bool proven_scalar_leaf(const LIR::LIR_Function& function) {
    using Op = LIR::LIR_Op;
    if (!scalar_return_kind(function)) return false;
    // Parameter annotations alone do not prove actual kinds through `any` or
    // opaque callable boundaries. Until those obligations are represented,
    // retain the entire dynamic contract for every parameterized function.
    if (function.instructions.empty() || function.param_count != 0 ||
        !function.ownership_captures.empty()) return false;
    for (const auto& inst : function.instructions) {
        if (!inst.ownership.consumes.empty()) return false;
        switch (inst.op) {
        case Op::LoadConst:
            if (!IS_BOOL(inst.const_val) && !IS_INT(inst.const_val)) return false;
            break;
        case Op::Return: case Op::Ret: break;
        case Op::Nop: case Op::Label: case Op::Mov:
        case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
        case Op::Shl: case Op::Shr: case Op::And: case Op::Or: case Op::Xor:
        case Op::CmpEQ: case Op::CmpNEQ: case Op::CmpLT: case Op::CmpLE:
        case Op::CmpGT: case Op::CmpGE:
        case Op::Jump: case Op::JumpIf: case Op::JumpIfFalse:
        case Op::RegionEnter: case Op::RegionExit: case Op::RegionMove: break;
        default: return false;
        }
    }
    // The register placement proof is deliberately SSA-shaped: each definition
    // dominates every use and no parameter or temporary is reassigned.
    LIR::CFGAnalysis cfg(function); cfg.analyze();
    bool returns_boolean = false;
    for (const auto& block : cfg.get_blocks()) {
        if (!block.reachable) continue;
        const auto op = function.instructions[block.end_inst_idx - 1].op;
        if (op == Op::Return || op == Op::Ret) returns_boolean = true;
        else if (block.successors.empty()) return false;
        if (op == Op::Jump && block.successors.size() != 1) return false;
        if ((op == Op::JumpIf || op == Op::JumpIfFalse) && block.successors.size() != 2) return false;
    }
    // Falling off a body returns nil, which cannot use a boolean boundary.
    if (!returns_boolean) return false;
    LIR::DominatorAnalysis dominators(function, cfg); dominators.analyze();
    std::unordered_map<LIR::Reg, size_t> definitions;
    for (LIR::Reg p = 0; p < function.param_count; ++p) definitions[p] = SIZE_MAX;
    for (size_t i = 0; i < function.instructions.size(); ++i) {
        const auto& inst = function.instructions[i];
        switch (inst.op) {
        case Op::LoadConst: case Op::Mov: case Op::CmpEQ: case Op::CmpNEQ:
        case Op::CmpLT: case Op::CmpLE: case Op::CmpGT: case Op::CmpGE:
            if (inst.dst == UINT32_MAX || !definitions.emplace(inst.dst, i).second) return false;
            break;
        default: break;
        }
    }
    for (size_t i = 0; i < function.instructions.size(); ++i) {
        const auto& inst = function.instructions[i];
        auto available = [&](LIR::Reg reg) {
            auto definition = definitions.find(reg);
            if (definition == definitions.end()) return false;
            if (definition->second == SIZE_MAX) return true;
            if (definition->second >= i) return false;
            auto source = cfg.get_block_for_inst(definition->second);
            auto destination = cfg.get_block_for_inst(i);
            return source == destination ? definition->second < i : dominators.dominates(source, destination);
        };
        switch (inst.op) {
        case Op::Mov: case Op::JumpIf: case Op::JumpIfFalse: case Op::Return:
        case Op::Ret: case Op::RegionMove:
            if (!available(inst.a)) return false;
            break;
        case Op::CmpEQ: case Op::CmpNEQ: case Op::CmpLT: case Op::CmpLE:
        case Op::CmpGT: case Op::CmpGE:
            if (!available(inst.a) || !available(inst.b)) return false;
            break;
        default: break;
        }
    }
    return true;
}
inline bool runtime_regions_proven_unnecessary(const LIR::LIR_Function& function) {
    if (!scalar_return_kind(function)) return false;
    for (const auto& inst : function.instructions)
        if (inst.op == LIR::LIR_Op::RegionEnter || inst.op == LIR::LIR_Op::RegionExit ||
            inst.op == LIR::LIR_Op::RegionMove) return false;
    return true;
}
inline bool proven_closed_boolean_boundary(const LIR::LIR_Function& function) {
    // Declared boolean parameters can still receive erased values. The dynamic
    // callable boundary must preserve their actual kinds and returned aliases.
    return scalar_return_kind(function) == AOTValueKind::Boolean && runtime_regions_proven_unnecessary(function);
}
inline bool eliminate_scalar_leaf_regions(LIR::LIR_Function& function) {
    if (!scalar_return_kind(function)) return false;
    bool changed = false;
    for (auto& inst : function.instructions) {
        if (inst.op == LIR::LIR_Op::RegionEnter || inst.op == LIR::LIR_Op::RegionExit ||
            inst.op == LIR::LIR_Op::RegionMove) {
            // Keep positions/labels and ownership facts intact.
            inst.op = LIR::LIR_Op::Nop;
            changed = true;
        }
    }
    return changed;
}

// Escape analysis for managed constructors (frames and collection literals).
//
// A constructor is non-escaping when its value is never observed outside its
// own construction: it is never returned, passed to a call, stored into a
// live location, read back, or allowed to leave its construction region. The
// proof follows the CFG from the defining block with liveness-pruned taint.
// Tainted regions must be acyclic, and every removed write must be dominated
// by the defining block. Definite taint (present on every path) gates removable
// Mov/Copy aliases and construction writes (FrameSetField, ListAppend/ListSet,
// DictSet, TupleSet); possible taint refuses every other use. A write op must
// match the constructor kind; an instruction with ownership events is never
// removed. Dead pure value producers used only by removed operations are also
// removed; calls, cleanup and trapping arithmetic are never removed.
struct NonEscapingConstructs {
    std::unordered_set<size_t> allocations;
    std::unordered_set<size_t> removable;
};

inline NonEscapingConstructs prove_non_escaping_managed_constructs(const LIR::LIR_Function& function) {
    using Op = LIR::LIR_Op;
    NonEscapingConstructs proof;
    if (function.instructions.empty()) return proof;

    auto is_allocator = [](Op op) {
        return op == Op::NewFrame || op == Op::ListCreate ||
               op == Op::DictCreate || op == Op::TupleCreate;
    };
    auto allowed_write = [](Op alloc, Op write) {
        switch (alloc) {
            case Op::NewFrame: return write == Op::FrameSetField;
            case Op::ListCreate: return write == Op::ListAppend || write == Op::ListSet;
            case Op::DictCreate: return write == Op::DictSet;
            case Op::TupleCreate: return write == Op::TupleSet;
            default: return false;
        }
    };
    auto overwrites_dst = [](const LIR::LIR_Inst& inst) {
        switch (inst.op) {
            case Op::LoadConst: case Op::Mov: case Op::Copy:
            case Op::Add: case Op::Sub: case Op::Mul: case Op::Div: case Op::Mod:
            case Op::Neg: case Op::And: case Op::Or: case Op::Xor: case Op::Shl: case Op::Shr:
            case Op::CmpEQ: case Op::CmpNEQ: case Op::CmpLT: case Op::CmpLE:
            case Op::CmpGT: case Op::CmpGE:
            case Op::IAdd_Unchecked: case Op::IXor_Unchecked:
            case Op::IAnd_Unchecked: case Op::IOr_Unchecked:
            case Op::DecAdd: case Op::DecSub: case Op::DecMul: case Op::DecDiv:
            case Op::DecMod: case Op::DecNeg: case Op::DecRescale:
            case Op::Cast: case Op::ToString: case Op::STR_CONCAT: case Op::STR_FORMAT:
            case Op::Load: case Op::MemoryLoad: case Op::LoadGlobal:
            case Op::FrameGetField: case Op::FrameGetFieldAtomic:
            case Op::ListIndex: case Op::DictGet: case Op::DictHas: case Op::ListLen:
            case Op::DictLen: case Op::TupleGet: case Op::TupleLen: case Op::StringIndex:
            case Op::GetTag: case Op::GetPayload: case Op::IsError: case Op::Unwrap:
            case Op::UnwrapOr: case Op::MakeEnum: case Op::ProbeKind:
            case Op::Call: case Op::CallIndirect: case Op::CallBuiltin: case Op::CallVariadic:
            case Op::ForeignCall: case Op::ForeignCallDirect:
            case Op::ListCreate: case Op::DictCreate: case Op::TupleCreate: case Op::NewFrame:
            case Op::MakeTraitObject: case Op::BufferCreate: case Op::BufferView: case Op::BufferResize:
            case Op::ConstructError: case Op::ConstructOk:
            case Op::TaskGetState: case Op::TaskGetField:
            case Op::ChannelPop: case Op::ChannelPoll: case Op::ChannelRecv: case Op::ChannelHasData:
            case Op::ChanCount: case Op::GetTickCount:
            case Op::MemoryCompare: case Op::PtrAdd: case Op::PtrSub: case Op::PtrDiff:
            case Op::PtrAlign: case Op::PtrIsAligned:
                return inst.dst != UINT32_MAX;
            default:
                return false;
        }
    };

    LIR::CFGAnalysis cfg(function);
    cfg.analyze();
    const auto& blocks = cfg.get_blocks();
    if (blocks.empty()) return proof;
    LIR::DominatorAnalysis dominators(function, cfg);
    dominators.analyze();

    auto tainted = [](const std::unordered_set<LIR::Reg>& set, LIR::Reg r) {
        return r != UINT32_MAX && set.count(r) != 0;
    };

    // Conservative register reads for liveness and dead-producer proofs.
    // Frame field offsets live in a/b as numbers, not registers.
    auto reads_registers = [&](const LIR::LIR_Inst& inst, std::vector<LIR::Reg>& reads) {
        auto offset_operand_a = [](Op op) {
            return op == Op::FrameSetField || op == Op::FrameSetFieldAtomic ||
                   op == Op::FrameFieldAtomicAdd || op == Op::FrameFieldAtomicSub;
        };
        auto offset_operand_b = [](Op op) {
            return op == Op::FrameGetField || op == Op::FrameGetFieldAtomic;
        };
        if (inst.a != UINT32_MAX && !offset_operand_a(inst.op)) reads.push_back(inst.a);
        if (inst.b != UINT32_MAX && !offset_operand_b(inst.op)) reads.push_back(inst.b);
        for (LIR::Reg r : inst.call_args)
            if (r != UINT32_MAX) reads.push_back(r);
        if (inst.dst != UINT32_MAX && !overwrites_dst(inst)) reads.push_back(inst.dst);
    };

    // Register liveness over reachable blocks. Taint that is not live at a
    // block boundary cannot be observed, so it is pruned on that edge.
    std::vector<std::unordered_set<LIR::Reg>> block_use(blocks.size()), block_def(blocks.size());
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        if (!blocks[bi].reachable) continue;
        std::unordered_set<LIR::Reg> defined;
        for (size_t i = blocks[bi].start_inst_idx; i < blocks[bi].end_inst_idx; ++i) {
            const auto& inst = function.instructions[i];
            std::vector<LIR::Reg> reads;
            reads_registers(inst, reads);
            for (LIR::Reg r : reads)
                if (!defined.count(r)) block_use[bi].insert(r);
            if (overwrites_dst(inst) && inst.dst != UINT32_MAX) {
                defined.insert(inst.dst);
                block_def[bi].insert(inst.dst);
            }
        }
    }
    std::vector<std::unordered_set<LIR::Reg>> live_in(blocks.size()), live_out(blocks.size());
    bool live_changed = true;
    while (live_changed) {
        live_changed = false;
        for (size_t bi = 0; bi < blocks.size(); ++bi) {
            if (!blocks[bi].reachable) continue;
            std::unordered_set<LIR::Reg> out, in;
            for (uint32_t succ : blocks[bi].successors) {
                if (succ >= blocks.size() || !blocks[succ].reachable) continue;
                out.insert(live_in[succ].begin(), live_in[succ].end());
            }
            in = block_use[bi];
            for (LIR::Reg r : out)
                if (!block_def[bi].count(r)) in.insert(r);
            if (out != live_out[bi] || in != live_in[bi]) {
                live_out[bi] = std::move(out);
                live_in[bi] = std::move(in);
                live_changed = true;
            }
        }
    }

    for (size_t site = 0; site < function.instructions.size(); ++site) {
        const auto& alloc_inst = function.instructions[site];
        if (!is_allocator(alloc_inst.op)) continue;
        if (alloc_inst.dst == UINT32_MAX) continue;
        if (!alloc_inst.ownership.empty()) continue;

        uint32_t def_block = cfg.get_block_for_inst(site);
        if (def_block == UINT32_MAX || def_block >= blocks.size()) continue;
        if (!blocks[def_block].reachable) continue;

        // First pass: propagate possible taint over the CFG with liveness
        // pruning to find the tainted region and its edges.
        std::vector<std::unordered_set<LIR::Reg>> flow_in(blocks.size()), flow_out(blocks.size());
        std::set<std::pair<uint32_t, uint32_t>> tainted_edges;
        bool cyclic = false;
        auto apply_flow = [&](const LIR::LIR_Inst& inst, std::unordered_set<LIR::Reg>& set) {
            switch (inst.op) {
                case Op::Mov:
                case Op::Copy:
                    if (inst.dst != UINT32_MAX) {
                        if (tainted(set, inst.a)) set.insert(inst.dst);
                        else set.erase(inst.dst);
                    }
                    break;
                case Op::Nop: case Op::Label: case Op::Jump:
                case Op::RegionEnter: case Op::RegionExit:
                case Op::FrameSetField: case Op::FrameSetFieldAtomic:
                case Op::FrameFieldAtomicAdd: case Op::FrameFieldAtomicSub:
                case Op::ListSet: case Op::DictSet: case Op::TupleSet:
                case Op::ListAppend:
                case Op::Return: case Op::Ret:
                case Op::JumpIf: case Op::JumpIfFalse:
                    break;
                case Op::FrameGetField: case Op::FrameGetFieldAtomic:
                    if (inst.dst != UINT32_MAX) set.erase(inst.dst);
                    break;
                case Op::RegionMove:
                    if (inst.dst != UINT32_MAX) {
                        if (tainted(set, inst.a)) set.insert(inst.dst);
                        else set.erase(inst.dst);
                    }
                    break;
                default:
                    if (overwrites_dst(inst) && inst.dst != UINT32_MAX) set.erase(inst.dst);
                    break;
            }
        };
        {
            std::unordered_set<LIR::Reg> seed{alloc_inst.dst};
            for (size_t i = site + 1; i < blocks[def_block].end_inst_idx; ++i)
                apply_flow(function.instructions[i], seed);
            flow_out[def_block] = std::move(seed);
        }
        std::deque<uint32_t> flow_queue;
        std::vector<bool> flow_queued(blocks.size(), false);
        auto propagate_edge = [&](uint32_t from, uint32_t to) {
            if (to >= blocks.size() || !blocks[to].reachable) return;
            std::unordered_set<LIR::Reg> edge;
            for (LIR::Reg r : flow_out[from])
                if (live_in[to].count(r)) edge.insert(r);
            if (edge.empty()) return;
            tainted_edges.emplace(from, to);
            if (to == def_block) { cyclic = true; return; }
            bool changed = false;
            for (LIR::Reg r : edge)
                if (flow_in[to].insert(r).second) changed = true;
            if (changed && !flow_queued[to]) {
                flow_queued[to] = true;
                flow_queue.push_back(to);
            }
        };
        for (uint32_t succ : blocks[def_block].successors) propagate_edge(def_block, succ);
        while (!flow_queue.empty() && !cyclic) {
            uint32_t b = flow_queue.front();
            flow_queue.pop_front();
            flow_queued[b] = false;
            std::unordered_set<LIR::Reg> state = flow_in[b];
            for (size_t i = blocks[b].start_inst_idx; i < blocks[b].end_inst_idx; ++i)
                apply_flow(function.instructions[i], state);
            flow_out[b] = std::move(state);
            for (uint32_t succ : blocks[b].successors) propagate_edge(b, succ);
        }
        if (cyclic) continue;

        // Reject cyclic tainted regions (loop-carried taint). A construction
        // inside a loop whose taint dies at the block boundary is acyclic.
        std::unordered_set<uint32_t> tainted_nodes{def_block};
        for (const auto& edge : tainted_edges) {
            tainted_nodes.insert(edge.first);
            tainted_nodes.insert(edge.second);
        }
        std::unordered_map<uint32_t, size_t> indegree;
        for (uint32_t b : tainted_nodes) indegree[b] = 0;
        for (const auto& edge : tainted_edges) ++indegree[edge.second];
        std::vector<uint32_t> order;
        order.reserve(tainted_nodes.size());
        for (uint32_t b : tainted_nodes)
            if (indegree[b] == 0) order.push_back(b);
        for (size_t head = 0; head < order.size(); ++head) {
            uint32_t b = order[head];
            for (const auto& edge : tainted_edges)
                if (edge.first == b && --indegree[edge.second] == 0) order.push_back(edge.second);
        }
        if (order.size() != tainted_nodes.size()) continue;

        // Second pass: definite taint gates removal, possible taint refuses
        // every other observation.
        std::unordered_map<uint32_t, std::unordered_set<LIR::Reg>> definite_out, possible_out;
        std::vector<size_t> collected;
        bool escaped = false;
        for (uint32_t b : order) {
            if (escaped) break;
            std::unordered_set<LIR::Reg> definite, possible;
            size_t begin = blocks[b].start_inst_idx;
            if (b == def_block) {
                begin = site + 1;
                definite.insert(alloc_inst.dst);
                possible.insert(alloc_inst.dst);
                collected.push_back(site);
            } else {
                bool first = true;
                for (uint32_t pred : blocks[b].predecessors) {
                    if (pred >= blocks.size() || !blocks[pred].reachable) continue;
                    std::unordered_set<LIR::Reg> pd, pp;
                    auto d = definite_out.find(pred);
                    if (d != definite_out.end()) {
                        for (LIR::Reg r : d->second)
                            if (live_in[b].count(r)) pd.insert(r);
                    }
                    auto p = possible_out.find(pred);
                    if (p != possible_out.end()) {
                        for (LIR::Reg r : p->second)
                            if (live_in[b].count(r)) pp.insert(r);
                    }
                    if (first) {
                        definite = std::move(pd);
                        possible = std::move(pp);
                        first = false;
                    } else {
                        for (auto it = definite.begin(); it != definite.end(); ) {
                            if (pd.count(*it)) ++it;
                            else it = definite.erase(it);
                        }
                        possible.insert(pp.begin(), pp.end());
                    }
                }
                if (first) continue;
            }
            auto kill = [&](LIR::Reg r) {
                if (r == UINT32_MAX) return;
                definite.erase(r);
                possible.erase(r);
            };
            for (size_t i = begin; i < blocks[b].end_inst_idx && !escaped; ++i) {
                const auto& inst = function.instructions[i];
                bool def_a = tainted(definite, inst.a), pos_a = tainted(possible, inst.a);
                bool def_b = tainted(definite, inst.b), pos_b = tainted(possible, inst.b);
                bool def_dst = tainted(definite, inst.dst), pos_dst = tainted(possible, inst.dst);
                switch (inst.op) {
                    case Op::Mov:
                    case Op::Copy: {
                        if (def_a) {
                            if (!inst.ownership.empty()) { escaped = true; break; }
                            collected.push_back(i);
                            if (inst.dst != UINT32_MAX) {
                                definite.insert(inst.dst);
                                possible.insert(inst.dst);
                            }
                        } else if (pos_a) {
                            escaped = true;
                        } else {
                            kill(inst.dst);
                        }
                        break;
                    }
                    case Op::Nop:
                    case Op::Label:
                    case Op::Jump:
                    case Op::RegionEnter:
                    case Op::RegionExit:
                        break;
                    case Op::FrameSetField: case Op::FrameSetFieldAtomic:
                    case Op::FrameFieldAtomicAdd: case Op::FrameFieldAtomicSub: {
                        if (pos_dst || def_dst) {
                            if (def_dst && allowed_write(alloc_inst.op, inst.op) &&
                                inst.ownership.empty()) {
                                collected.push_back(i);
                            } else escaped = true;
                        } else if (pos_b || def_b) {
                            escaped = true;
                        }
                        break;
                    }
                    case Op::ListSet: case Op::DictSet: case Op::TupleSet: {
                        if (pos_dst || def_dst) {
                            if (def_dst && allowed_write(alloc_inst.op, inst.op) &&
                                inst.ownership.empty()) {
                                collected.push_back(i);
                            } else escaped = true;
                        } else if (pos_a || def_a || pos_b || def_b) {
                            escaped = true;
                        }
                        break;
                    }
                    case Op::ListAppend: {
                        if (pos_a || def_a) {
                            if (def_a && allowed_write(alloc_inst.op, inst.op) &&
                                inst.ownership.empty()) {
                                collected.push_back(i);
                            } else escaped = true;
                        } else if (pos_b || def_b) {
                            escaped = true;
                        }
                        break;
                    }
                    case Op::FrameGetField: case Op::FrameGetFieldAtomic: {
                        if (pos_a || def_a) { escaped = true; break; }
                        kill(inst.dst);
                        break;
                    }
                    case Op::Return: case Op::Ret:
                    case Op::JumpIf: case Op::JumpIfFalse: {
                        if (pos_dst || pos_a || pos_b) escaped = true;
                        for (LIR::Reg r : inst.call_args)
                            if (tainted(possible, r)) escaped = true;
                        break;
                    }
                    case Op::RegionMove: {
                        if (pos_a || def_a) escaped = true;
                        else kill(inst.dst);
                        break;
                    }
                    default: {
                        if (pos_a || pos_b) { escaped = true; break; }
                        for (LIR::Reg r : inst.call_args) {
                            if (tainted(possible, r)) { escaped = true; break; }
                        }
                        if (escaped) break;
                        if (inst.dst != UINT32_MAX) {
                            if (overwrites_dst(inst)) kill(inst.dst);
                            else if (pos_dst || def_dst) escaped = true;
                        }
                        break;
                    }
                }
            }
            if (escaped) break;
            definite_out[b] = std::move(definite);
            possible_out[b] = std::move(possible);
        }
        if (escaped) continue;

        bool ok = true;
        for (size_t idx : collected) {
            const auto& inst = function.instructions[idx];
            if (!inst.ownership.empty()) { ok = false; break; }
            if (idx != site && is_allocator(inst.op)) { ok = false; break; }
            uint32_t block_of = cfg.get_block_for_inst(idx);
            if (block_of != def_block && !dominators.dominates(def_block, block_of)) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;

        proof.allocations.insert(site);
        for (size_t idx : collected) proof.removable.insert(idx);
    }

    // Remove dead pure producers whose results are read only by removed
    // construction operations. Calls, cleanup, allocators, ownership-bearing
    // operations and trapping arithmetic are never included.
    auto is_dead_producer_op = [](Op op) {
        switch (op) {
            case Op::LoadConst: case Op::Mov: case Op::Copy:
            case Op::Add: case Op::Sub: case Op::Mul: case Op::Neg:
            case Op::And: case Op::Or: case Op::Xor: case Op::Shl: case Op::Shr:
            case Op::CmpEQ: case Op::CmpNEQ: case Op::CmpLT: case Op::CmpLE:
            case Op::CmpGT: case Op::CmpGE:
            case Op::IAdd_Unchecked: case Op::IXor_Unchecked:
            case Op::IAnd_Unchecked: case Op::IOr_Unchecked:
                return true;
            default:
                return false;
        }
    };
    bool removed_more = true;
    while (removed_more) {
        removed_more = false;
        for (size_t i = 0; i < function.instructions.size(); ++i) {
            if (proof.removable.count(i)) continue;
            const auto& inst = function.instructions[i];
            if (!is_dead_producer_op(inst.op)) continue;
            if (inst.dst == UINT32_MAX) continue;
            if (!inst.ownership.empty()) continue;
            bool used_elsewhere = false;
            for (size_t j = 0; j < function.instructions.size() && !used_elsewhere; ++j) {
                if (j == i || proof.removable.count(j)) continue;
                std::vector<LIR::Reg> reads;
                reads_registers(function.instructions[j], reads);
                for (LIR::Reg r : reads) {
                    if (r == inst.dst) { used_elsewhere = true; break; }
                }
            }
            if (used_elsewhere) continue;
            proof.removable.insert(i);
            removed_more = true;
        }
    }
    return proof;
}

inline bool eliminate_non_escaping_managed_constructs(LIR::LIR_Function& function) {
    auto proof = prove_non_escaping_managed_constructs(function);
    if (proof.removable.empty()) return false;
    bool changed = false;
    for (size_t idx : proof.removable) {
        auto& inst = function.instructions[idx];
        // Replace the dead construction with an operand-free Nop so labels,
        // region nesting, and ownership events on neighbouring Nops are kept.
        inst.op = LIR::LIR_Op::Nop;
        inst.dst = UINT32_MAX;
        inst.a = UINT32_MAX;
        inst.b = UINT32_MAX;
        inst.call_args.clear();
        inst.call_arg_types.clear();
        inst.call_arg_ownership.clear();
        inst.ownership = Memory::OwnershipEvent{};
        changed = true;
    }
    return changed;
}
}
