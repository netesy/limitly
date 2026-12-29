#pragma once
#include "../lir/lir.hh"
#include "../lir/analysis.hh"
#include "../lir/function_registry.hh"
#include "reference_flags.hh"
#include <algorithm>
#include <bit>
#include <cstdint>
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
    if (function.pre_elision_instructions.empty())
        function.pre_elision_instructions = code;

    struct BorrowCandidate {
        size_t create_idx = 0;
        uint32_t token_reg = UINT32_MAX;
        uint32_t owner_reg = UINT32_MAX;
        uint32_t base_reg = UINT32_MAX;
        uint32_t field_idx = UINT32_MAX;
        bool writable = false;
        bool nullable = false;
        bool valid = true;
    };

    std::unordered_map<uint32_t, size_t> def_counts;
    std::unordered_map<uint32_t, Op> single_def_op;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> field_projection_of;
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
            if ((inst.op == Op::FrameGetField || inst.op == Op::TupleGet) && inst.a != UINT32_MAX) {
                field_projection_of[inst.dst] = {inst.a, inst.b};
            }
        }
    }

    std::vector<BorrowCandidate> candidates;
    std::unordered_map<uint32_t, size_t> cand_by_reg;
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
        if (def_counts[cand.owner_reg] == 1) {
            if (auto pit = field_projection_of.find(cand.owner_reg); pit != field_projection_of.end()) {
                cand.base_reg = pit->second.first;
                cand.field_idx = pit->second.second;
            }
        }
        cand.writable = (inst.imm & ReferenceWritable) != 0;
        cand.nullable = (inst.imm & ReferenceNullable) != 0;

        if (cand.nullable) {
            auto def_it = single_def_op.find(cand.owner_reg);
            bool non_nil = def_counts[cand.owner_reg] == 1 && def_it != single_def_op.end() &&
                           (def_it->second == Op::NewFrame || def_it->second == Op::ListCreate ||
                            def_it->second == Op::TupleCreate || def_it->second == Op::DictCreate);
            if (!non_nil) cand.valid = false;
        }
        cand_by_reg[cand.token_reg] = candidates.size();
        candidates.push_back(cand);
    }
    if (candidates.empty()) return false;

    auto find_cand = [&](uint32_t reg) -> BorrowCandidate* {
        auto it = cand_by_reg.find(reg);
        return it != cand_by_reg.end() ? &candidates[it->second] : nullptr;
    };

    // May-alias sets: registers connected by Mov/Copy may refer to the same
    // storage. Conservatively treat any use of an alias as a use of the
    // owner, so copying a register and mutating/consuming the alias cannot
    // produce a false elision.
    std::unordered_map<uint32_t, std::vector<uint32_t>> alias_adj;
    for (const auto& inst : code) {
        if (inst.op != Op::Mov && inst.op != Op::Copy) continue;
        if (inst.dst == UINT32_MAX) continue;
        for (uint32_t src : {inst.a, inst.b}) {
            if (src == UINT32_MAX || src == inst.dst) continue;
            alias_adj[inst.dst].push_back(src);
            alias_adj[src].push_back(inst.dst);
        }
    }
    std::vector<std::unordered_set<uint32_t>> cand_aliases(candidates.size());
    for (size_t cidx = 0; cidx < candidates.size(); ++cidx) {
        std::unordered_set<uint32_t> seen;
        std::vector<uint32_t> work{candidates[cidx].owner_reg};
        seen.insert(candidates[cidx].owner_reg);
        while (!work.empty()) {
            uint32_t r = work.back(); work.pop_back();
            auto it = alias_adj.find(r);
            if (it == alias_adj.end()) continue;
            for (uint32_t next : it->second)
                if (seen.insert(next).second) work.push_back(next);
        }
        cand_aliases[cidx] = std::move(seen);
    }
    auto aliases_reg = [&](size_t cidx, uint32_t reg) -> bool {
        return reg != UINT32_MAX && cand_aliases[cidx].count(reg) != 0;
    };

    // Verify no candidate token escapes and all RefResolve modes are compatible.
    for (size_t i = 0; i < code.size(); ++i) {
        const auto& inst = code[i];
        auto check_non_token_use = [&](uint32_t r) {
            if (auto* c = find_cand(r)) c->valid = false;
        };
        if (inst.op == Op::RefResolve) {
            if (auto* c = find_cand(inst.a)) {
                if (inst.dst == UINT32_MAX || inst.dst == inst.a || inst.b != UINT32_MAX ||
                    inst.imm > (ReferenceWritable | ReferenceNullable) ||
                    ((inst.imm & ReferenceWritable) != 0 && !c->writable)) {
                    c->valid = false;
                }
            }
            check_non_token_use(inst.b);
        } else if (inst.op == Op::RefRelease) {
            if (auto* c = find_cand(inst.a)) {
                if (inst.dst != UINT32_MAX || inst.b != UINT32_MAX ||
                    (inst.imm & ~ReferenceNullable) != 0) {
                    c->valid = false;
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
    for (const auto& cand : candidates) {
        if (cand.valid) { any_valid = true; break; }
    }
    if (!any_valid) return false;

    // Backward dataflow analysis over the CFG (Reverse Borrow Check) using
    // compact bitvectors (zero hash-table allocations inside the fixpoint).
    LIR::CFGAnalysis cfg(function);
    cfg.analyze();
    const auto& blocks = cfg.get_blocks();
    if (blocks.empty()) return false;

    const size_t num_cands = candidates.size();
    const size_t num_words = (num_cands + 63) / 64;
    std::vector<std::vector<uint64_t>> live_in(blocks.size(), std::vector<uint64_t>(num_words, 0));
    std::vector<uint64_t> live(num_words, 0);

    auto set_bit = [](std::vector<uint64_t>& bv, size_t idx) {
        bv[idx >> 6] |= (uint64_t(1) << (idx & 63));
    };
    auto clear_bit = [](std::vector<uint64_t>& bv, size_t idx) {
        bv[idx >> 6] &= ~(uint64_t(1) << (idx & 63));
    };
    auto any_bit = [](const std::vector<uint64_t>& bv) -> bool {
        for (uint64_t w : bv) if (w) return true;
        return false;
    };

    bool df_changed = true;
    while (df_changed) {
        df_changed = false;
        for (size_t b = blocks.size(); b-- > 0;) {
            if (!blocks[b].reachable) continue;
            std::fill(live.begin(), live.end(), 0);
            for (uint32_t succ : blocks[b].successors) {
                const auto& succ_in = live_in[succ];
                for (size_t w = 0; w < num_words; ++w) live[w] |= succ_in[w];
            }
            for (size_t i = blocks[b].end_inst_idx; i-- > blocks[b].start_inst_idx;) {
                const auto& inst = code[i];
                // Walking backwards, a borrow is live from its RefRelease (or
                // RefResolve when no release exists) back to its RefCreate.
                // This covers the whole lifetime, including invalidations
                // after RefResolve and before RefRelease.
                if (inst.op == Op::RefResolve) {
                    auto it = cand_by_reg.find(inst.a);
                    if (it != cand_by_reg.end() && candidates[it->second].valid) {
                        set_bit(live, it->second);
                    }
                    continue;
                }
                if (inst.op == Op::RefRelease) {
                    auto it = cand_by_reg.find(inst.a);
                    if (it != cand_by_reg.end() && candidates[it->second].valid) {
                        set_bit(live, it->second);
                    }
                    continue;
                }
                if (inst.op == Op::RefCreate) {
                    auto it = cand_by_reg.find(inst.dst);
                    if (it != cand_by_reg.end() && candidates[it->second].valid) {
                        clear_bit(live, it->second);
                    }
                    // Check for conflicting borrow on the same owner while another is live.
                    for (size_t w = 0; w < num_words; ++w) {
                        uint64_t word = live[w];
                        while (word) {
                            unsigned bit = static_cast<unsigned>(std::countr_zero(word));
                            word &= word - 1;
                            size_t cidx = (w << 6) + bit;
                            auto& cand = candidates[cidx];
                            bool same_owner = aliases_reg(cidx, inst.a);
                            if (!same_owner && cand.base_reg != UINT32_MAX) {
                                // Disjoint fields on the same base (p.x vs p.y) do not conflict.
                                if (auto pit = field_projection_of.find(inst.a);
                                    pit != field_projection_of.end() && def_counts[inst.a] == 1 &&
                                    pit->second.first == cand.base_reg &&
                                    pit->second.second != cand.field_idx) {
                                    same_owner = false;
                                } else if (inst.a == cand.base_reg) {
                                    same_owner = true;
                                }
                            }
                            bool conflict = same_owner && (cand.writable || (inst.imm & ReferenceWritable) != 0);
                            if (conflict) {
                                cand.valid = false;
                                if (it != cand_by_reg.end()) candidates[it->second].valid = false;
                                clear_bit(live, cidx);
                            }
                        }
                    }
                    continue;
                }

                if (!any_bit(live)) continue;

                // Check whether `inst` can invalidate any currently live borrow.
                for (size_t w = 0; w < num_words; ++w) {
                    uint64_t word = live[w];
                    while (word) {
                        unsigned bit = static_cast<unsigned>(std::countr_zero(word));
                        word &= word - 1;
                        size_t cidx = (w << 6) + bit;
                        auto& cand = candidates[cidx];
                        bool invalidates = false;
                        if (inst.op == Op::OwnershipConsume || inst.op == Op::MemoryFree ||
                            inst.op == Op::RegionExit) {
                            invalidates = true;
                        } else if (inst.op == Op::ResourceCall) {
                            bool touches_owner = !inst.ownership.consumes.empty() ||
                                aliases_reg(cidx, inst.a) || aliases_reg(cidx, inst.b) ||
                                (cand.base_reg != UINT32_MAX && (inst.a == cand.base_reg || inst.b == cand.base_reg));
                            for (auto arg : inst.call_args) {
                                if (aliases_reg(cidx, arg) || (cand.base_reg != UINT32_MAX && arg == cand.base_reg)) {
                                    touches_owner = true;
                                    break;
                                }
                            }
                            invalidates = touches_owner;
                        } else if (inst.op == Op::Call || inst.op == Op::CallVoid ||
                                   inst.op == Op::CallBuiltin || inst.op == Op::CallIndirect) {
                            if (!inst.ownership.consumes.empty() ||
                                aliases_reg(cidx, inst.a) || aliases_reg(cidx, inst.b)) {
                                invalidates = true;
                            } else {
                                // Collect the parameter indices at which the borrow
                                // owner (or any may-alias of it) is passed.
                                std::vector<size_t> owner_param_indices;
                                for (size_t ai = 0; ai < inst.call_args.size(); ++ai) {
                                    if (aliases_reg(cidx, inst.call_args[ai]))
                                        owner_param_indices.push_back(ai);
                                }
                                if (owner_param_indices.empty()) {
                                    // Even when the owner is not passed as an argument,
                                    // an unknown callee or one that mutates globals/captures
                                    // can invalidate a reachable owner.
                                    const LIR::LIR_Function* callee = inst.cached_function;
                                    if (!callee && !inst.func_name.empty())
                                        callee = LIR::FunctionRegistry::getInstance().getFunction(inst.func_name);
                                    bool may_mutate_indirectly = (callee == nullptr) ||
                                        !callee->inferred_effects.captures_consumed.empty() ||
                                        !callee->inferred_effects.captures_mutated.empty() ||
                                        !callee->inferred_effects.captures_opaque.empty();
                                    invalidates = may_mutate_indirectly;
                                } else {
                                    // Feed inferred_effects: if the callee proves every such
                                    // parameter is read-only (no Consume/Mutate/Retain/Opaque),
                                    // the borrow can stay proven across the call. Otherwise
                                    // (missing callee, mismatched arity, or any mutating effect)
                                    // conservatively invalidate.
                                    const LIR::LIR_Function* callee = inst.cached_function;
                                    if (!callee && !inst.func_name.empty())
                                        callee = LIR::FunctionRegistry::getInstance().getFunction(inst.func_name);
                                    bool proven_readonly = callee != nullptr &&
                                        callee->inferred_effects.parameters.size() == callee->param_count &&
                                        callee->param_count == inst.call_args.size();
                                    if (proven_readonly) {
                                        for (size_t idx : owner_param_indices) {
                                            if (idx >= callee->inferred_effects.parameters.size()) { proven_readonly = false; break; }
                                            uint8_t fx = callee->inferred_effects.parameters[idx];
                                            if (fx & (Memory::Consume | Memory::Mutate | Memory::Retain | Memory::Opaque)) {
                                                proven_readonly = false; break;
                                            }
                                        }
                                    }
                                    if (!proven_readonly) invalidates = true;
                                }
                            }
                        } else if (is_container_write(inst.op)) {
                            // A container write touching the owner or any may-alias
                            // mutates or escapes the borrowed storage. For field-projected
                            // borrows (p.x), a write to a different field (p.y) is disjoint.
                            bool touches = aliases_reg(cidx, inst.dst) ||
                                aliases_reg(cidx, inst.a) || aliases_reg(cidx, inst.b);
                            for (auto arg : inst.call_args) touches = touches || aliases_reg(cidx, arg);
                            if (!touches && cand.base_reg != UINT32_MAX &&
                                (inst.op == Op::FrameSetField || inst.op == Op::TupleSet ||
                                 inst.op == Op::FrameSetFieldAtomic || inst.op == Op::FrameFieldAtomicAdd ||
                                 inst.op == Op::FrameFieldAtomicSub) &&
                                inst.dst == cand.base_reg && inst.a == cand.field_idx) {
                                touches = true;
                            }
                            if (touches) invalidates = true;
                        } else if ((inst.dst == cand.owner_reg || inst.dst == cand.base_reg) &&
                                   inst.op != Op::Nop && inst.op != Op::Label &&
                                   inst.op != Op::Jump && inst.op != Op::JumpIf &&
                                   inst.op != Op::JumpIfFalse && inst.op != Op::Return &&
                                   inst.op != Op::Ret) {
                            // Owner register overwritten while borrow is live.
                            invalidates = true;
                        }
                        if (invalidates) {
                            cand.valid = false;
                            clear_bit(live, cidx);
                        }
                    }
                }
            }
            if (live != live_in[b]) {
                live_in[b] = live;
                df_changed = true;
            }
        }
    }

    // Any token live at function entry was not dominated by its RefCreate.
    for (size_t w = 0; w < num_words; ++w) {
        uint64_t word = live_in[0][w];
        while (word) {
            unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            word &= word - 1;
            candidates[(w << 6) + bit].valid = false;
        }
    }

    // O(1) deduplicated membership for elided token records.
    std::unordered_set<uint32_t> recorded_elisions(
        function.elided_borrow_tokens.begin(), function.elided_borrow_tokens.end());
    auto record_elision = [&](uint32_t token_reg) {
        if (recorded_elisions.insert(token_reg).second)
            function.elided_borrow_tokens.push_back(token_reg);
    };
    bool changed = false;
    for (size_t i = 0; i < code.size(); ++i) {
        auto& inst = code[i];
        if (inst.op == Op::RefCreate) {
            if (auto* c = find_cand(inst.dst); c && c->valid) {
                record_elision(c->token_reg);
                inst = LIR::LIR_Inst{};
                changed = true;
            }
        } else if (inst.op == Op::RefResolve) {
            if (auto* c = find_cand(inst.a); c && c->valid) {
                record_elision(c->token_reg);
                inst = LIR::LIR_Inst(Op::Mov, LIR::Type::Ptr, inst.dst, c->owner_reg, UINT32_MAX);
                changed = true;
            }
        } else if (inst.op == Op::RefRelease) {
            if (auto* c = find_cand(inst.a); c && c->valid) {
                record_elision(c->token_reg);
                inst = LIR::LIR_Inst{};
                changed = true;
            }
        }
    }
    return changed;
}
} // namespace LM::Memory
