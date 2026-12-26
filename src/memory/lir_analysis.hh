#pragma once
#include "../lir/lir.hh"
#include "../lir/analysis.hh"
#include "reference_flags.hh"
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace LM::Memory {
inline bool valid_reference_instruction(const LIR::LIR_Inst& inst) {
    using Op = LIR::LIR_Op;
    const bool create = inst.op == Op::RefCreate;
    const bool resolve = inst.op == Op::RefResolve;
    const bool release = inst.op == Op::RefRelease;
    const bool consume = inst.op == Op::OwnershipConsume;
    const bool move = inst.op == Op::RefMove;
    if (!create && !resolve && !release && !consume && !move) return true;
    if (inst.a == UINT32_MAX || inst.b != UINT32_MAX || !inst.call_args.empty()) return false;
    if (move) return inst.dst != UINT32_MAX && !(inst.imm & ~ReferenceMoveMask) && inst.result_type == LIR::Type::U64;
    if (create || resolve)
        return inst.dst != UINT32_MAX && inst.imm <= (ReferenceWritable | ReferenceNullable) &&
               inst.result_type == (create ? LIR::Type::U64 : LIR::Type::Ptr);
    return inst.dst == UINT32_MAX && (release ? !(inst.imm & ~ReferenceNullable) : inst.imm == 0) && inst.result_type == LIR::Type::Void;
}

// The frontend's semantic facts remain authoritative. A native ABI type is
// not an ownership proof: an annotated scalar can receive an erased alias.
// Unknown synthesized/opaque callable parameters therefore stay unspecified.
inline void infer_lir_effects(LIR::LIR_Function& function) {
    if (function.memory_effects.parameters.empty())
        function.memory_effects.parameters.assign(function.param_count, Ownership::Unspecified);
    if (function.param_count && function.inferred_effects.parameters.size() == function.param_count) {
        function.memory_effects.parameters.clear();
        for (auto effects : function.inferred_effects.parameters)
            function.memory_effects.parameters.push_back(effects & Consume ? Ownership::Owned :
                effects & Opaque ? Ownership::Unspecified : effects & Mutate ? Ownership::WriteBorrow : Ownership::ReadBorrow);
        if (function.inferred_effects.return_aliases.size() == 1) {
            function.memory_effects.result = Ownership::ReadBorrow;
            function.memory_effects.borrowed_parameter = *function.inferred_effects.return_aliases.begin();
        }
    }
}
// Reverse borrow checker: walks backwards from RefResolve uses toward RefCreate
// definitions across the CFG. Any borrow token that does not escape, whose
// owner is not overwritten/consumed/freed/exited while the borrow is live, and
// that never conflicts with another borrow is proven safe and lowered to a
// direct pointer Mov, eliminating RefCreate/RefResolve/RefRelease.
inline bool eliminate_proven_local_borrows(LIR::LIR_Function& function) {
    using Op = LIR::LIR_Op;
    auto& code = function.instructions;
    if (code.empty()) return false;

    struct BorrowCandidate {
        size_t create_idx = 0;
        uint32_t token_reg = UINT32_MAX;
        uint32_t owner_reg = UINT32_MAX;
        bool writable = false;
        bool nullable = false;
        bool valid = true;
    };

    std::unordered_map<uint32_t, size_t> def_counts;
    std::unordered_map<uint32_t, Op> single_def_op;
    auto is_container_write = [](Op op) {
        return op == Op::FrameSetField || op == Op::TupleSet || op == Op::ListSet ||
               op == Op::DictSet || op == Op::RegionMove ||
               op == Op::FrameSetFieldAtomic || op == Op::FrameFieldAtomicAdd ||
               op == Op::FrameFieldAtomicSub;
    };
    for (const auto& inst : code) {
        if (inst.dst != UINT32_MAX && !is_container_write(inst.op) &&
            inst.op != Op::Nop && inst.op != Op::Label && inst.op != Op::Jump &&
            inst.op != Op::JumpIf && inst.op != Op::JumpIfFalse &&
            inst.op != Op::Return && inst.op != Op::Ret) {
            def_counts[inst.dst]++;
            single_def_op[inst.dst] = inst.op;
        }
    }

    std::unordered_map<uint32_t, BorrowCandidate> candidates;
    for (size_t i = 0; i < code.size(); ++i) {
        const auto& inst = code[i];
        if (inst.op != Op::RefCreate) continue;
        if (inst.dst == UINT32_MAX || inst.a == UINT32_MAX || inst.b != UINT32_MAX) continue;
        if (inst.imm > (ReferenceWritable | ReferenceNullable)) continue;
        if (def_counts[inst.dst] != 1) continue;

        BorrowCandidate cand;
        cand.create_idx = i;
        cand.token_reg = inst.dst;
        cand.owner_reg = inst.a;
        cand.writable = (inst.imm & ReferenceWritable) != 0;
        cand.nullable = (inst.imm & ReferenceNullable) != 0;

        if (cand.nullable) {
            auto def_it = single_def_op.find(cand.owner_reg);
            bool non_nil = def_counts[cand.owner_reg] == 1 && def_it != single_def_op.end() &&
                           (def_it->second == Op::NewFrame || def_it->second == Op::ListCreate ||
                            def_it->second == Op::TupleCreate || def_it->second == Op::DictCreate);
            if (!non_nil) cand.valid = false;
        }
        candidates[cand.token_reg] = cand;
    }
    if (candidates.empty()) return false;

    // Verify no candidate token escapes and all RefResolve modes are compatible.
    for (size_t i = 0; i < code.size(); ++i) {
        const auto& inst = code[i];
        auto check_non_token_use = [&](uint32_t r) {
            auto it = candidates.find(r);
            if (it != candidates.end()) it->second.valid = false;
        };
        if (inst.op == Op::RefResolve) {
            auto it = candidates.find(inst.a);
            if (it != candidates.end()) {
                if (inst.dst == UINT32_MAX || inst.dst == inst.a || inst.b != UINT32_MAX ||
                    inst.imm > (ReferenceWritable | ReferenceNullable) ||
                    ((inst.imm & ReferenceWritable) != 0 && !it->second.writable)) {
                    it->second.valid = false;
                }
            }
            check_non_token_use(inst.b);
        } else if (inst.op == Op::RefRelease) {
            auto it = candidates.find(inst.a);
            if (it != candidates.end()) {
                if (inst.dst != UINT32_MAX || inst.b != UINT32_MAX ||
                    (inst.imm & ~ReferenceNullable) != 0) {
                    it->second.valid = false;
                }
            }
            check_non_token_use(inst.b);
        } else {
            check_non_token_use(inst.a);
            check_non_token_use(inst.b);
            for (auto arg : inst.call_args) check_non_token_use(arg);
            if (is_container_write(inst.op) || inst.isReturn() ||
                inst.op == Op::JumpIf || inst.op == Op::JumpIfFalse) {
                check_non_token_use(inst.dst);
            }
        }
    }

    bool any_valid = false;
    for (const auto& [tok, cand] : candidates) {
        if (cand.valid) { any_valid = true; break; }
    }
    if (!any_valid) return false;

    // Backward dataflow analysis over the CFG (Reverse Borrow Check).
    LIR::CFGAnalysis cfg(function);
    cfg.analyze();
    const auto& blocks = cfg.get_blocks();
    if (blocks.empty()) return false;

    std::vector<std::unordered_set<uint32_t>> live_in(blocks.size());
    bool df_changed = true;
    while (df_changed) {
        df_changed = false;
        for (size_t b = blocks.size(); b-- > 0;) {
            if (!blocks[b].reachable) continue;
            std::unordered_set<uint32_t> live;
            for (uint32_t succ : blocks[b].successors) {
                live.insert(live_in[succ].begin(), live_in[succ].end());
            }
            for (size_t i = blocks[b].end_inst_idx; i-- > blocks[b].start_inst_idx;) {
                const auto& inst = code[i];
                if (inst.op == Op::RefResolve) {
                    auto it = candidates.find(inst.a);
                    if (it != candidates.end() && it->second.valid) {
                        live.insert(inst.a);
                    }
                    continue;
                }
                if (inst.op == Op::RefRelease) {
                    auto it = candidates.find(inst.a);
                    if (it != candidates.end() && it->second.valid) {
                        live.erase(inst.a);
                    }
                    continue;
                }
                if (inst.op == Op::RefCreate) {
                    auto it = candidates.find(inst.dst);
                    if (it != candidates.end() && it->second.valid) {
                        live.erase(inst.dst);
                    }
                    // Check for conflicting borrow on the same owner while another is live.
                    for (auto it_live = live.begin(); it_live != live.end();) {
                        auto& cand = candidates.at(*it_live);
                        bool same_owner = (inst.a == cand.owner_reg);
                        bool conflict = same_owner && (cand.writable || (inst.imm & ReferenceWritable) != 0);
                        if (conflict) {
                            cand.valid = false;
                            if (it != candidates.end()) it->second.valid = false;
                            it_live = live.erase(it_live);
                        } else {
                            ++it_live;
                        }
                    }
                    continue;
                }

                if (live.empty()) continue;

                // Check whether `inst` can invalidate any currently live borrow.
                for (auto it_live = live.begin(); it_live != live.end();) {
                    auto& cand = candidates.at(*it_live);
                    bool invalidates = false;
                    if (inst.op == Op::OwnershipConsume || inst.op == Op::MemoryFree ||
                        inst.op == Op::RegionExit) {
                        invalidates = true;
                    } else if (inst.op == Op::CallIndirect || inst.op == Op::ResourceCall) {
                        invalidates = true;
                    } else if (inst.op == Op::Call || inst.op == Op::CallVoid ||
                               inst.op == Op::CallBuiltin) {
                        if (!inst.ownership.consumes.empty() ||
                            inst.a == cand.owner_reg || inst.b == cand.owner_reg) {
                            invalidates = true;
                        } else {
                            for (auto arg : inst.call_args) {
                                if (arg == cand.owner_reg) { invalidates = true; break; }
                            }
                        }
                    } else if (inst.dst == cand.owner_reg && !is_container_write(inst.op) &&
                               inst.op != Op::Nop && inst.op != Op::Label &&
                               inst.op != Op::Jump && inst.op != Op::JumpIf &&
                               inst.op != Op::JumpIfFalse && inst.op != Op::Return &&
                               inst.op != Op::Ret) {
                        // Owner register overwritten while borrow is live.
                        invalidates = true;
                    }
                    if (invalidates) {
                        cand.valid = false;
                        it_live = live.erase(it_live);
                    } else {
                        ++it_live;
                    }
                }
            }
            if (live != live_in[b]) {
                live_in[b] = std::move(live);
                df_changed = true;
            }
        }
    }

    // Any token live at function entry was not dominated by its RefCreate.
    for (uint32_t tok : live_in[0]) {
        auto it = candidates.find(tok);
        if (it != candidates.end()) it->second.valid = false;
    }

    bool changed = false;
    for (size_t i = 0; i < code.size(); ++i) {
        auto& inst = code[i];
        if (inst.op == Op::RefCreate) {
            auto it = candidates.find(inst.dst);
            if (it != candidates.end() && it->second.valid) {
                inst = LIR::LIR_Inst{};
                changed = true;
            }
        } else if (inst.op == Op::RefResolve) {
            auto it = candidates.find(inst.a);
            if (it != candidates.end() && it->second.valid) {
                inst = LIR::LIR_Inst(Op::Mov, LIR::Type::Ptr, inst.dst, it->second.owner_reg, UINT32_MAX);
                changed = true;
            }
        } else if (inst.op == Op::RefRelease) {
            auto it = candidates.find(inst.a);
            if (it != candidates.end() && it->second.valid) {
                inst = LIR::LIR_Inst{};
                changed = true;
            }
        }
    }
    return changed;
}
} // namespace LM::Memory
