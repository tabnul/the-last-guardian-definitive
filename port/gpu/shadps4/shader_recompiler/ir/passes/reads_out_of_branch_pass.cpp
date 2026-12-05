// SPDX-License-Identifier: GPL-2.0-or-later
// tlg: texture reads with automatic level choice out of per-pixel branches (pixel shaders).
// The console shaders switch pixels of a 2x2 group on and off inside one wave (exec mask); the
// translator turns every such region into an "if". A read with automatic level choice (plain
// sample, sample with bias, compare sample, level query) works out its level and direction from
// the neighbours of its 2x2 group. Inside an "if" that not every pixel of the group enters, those
// neighbours did not run the read's coordinate code: Vulkan leaves the result undefined, and the
// driver uses whatever its registers hold. With a sharp filter (forced anisotropic filtering) that
// shows as stripes along the edges of the "if" (the grid over the sky in s19_FlashBack2A
// fl2A_010 on AMD).
//
// This pass moves each such read, together with the pure arithmetic its operands need, to the end
// of the block before the outermost per-pixel "if" around it. A read has no side effects, so the
// values inside the "if" stay as they were; every pixel of the group now runs the coordinate code,
// so the level is defined. The move stops at anything that is not pure arithmetic, at loops, at
// code after an early return or a per-pixel loop exit, and at shaders that write memory; such a
// read stays where it is.
//
// Switch: TLG_READS_OUT_OF_BRANCH=0 keeps the old translation (read once at start; translated
// shaders on disk keep the way they were built, so clear the shader cache when switching).

#include <algorithm>
#include <cstdlib>
#include <unordered_map>
#include <vector>

#include "shader_recompiler/info.h"
#include "shader_recompiler/ir/basic_block.h"
#include "shader_recompiler/ir/passes/ir_passes.h"
#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

namespace {

bool IsAutoLevelRead(IR::Opcode op) {
    return op == IR::Opcode::ImageSampleImplicitLod ||
           op == IR::Opcode::ImageSampleDrefImplicitLod || op == IR::Opcode::ImageQueryLod;
}

/// Pure arithmetic: the result depends only on the operands; no memory, no other lanes.
bool IsPure(IR::Opcode op) {
    if (op >= IR::Opcode::CompositeConstructU32x2 && op <= IR::Opcode::ConvertS32S16) {
        return true; // vector utility, select, bit casts, packing, float, integer, logic, conversion
    }
    if (op >= IR::Opcode::UndefU1 && op <= IR::Opcode::UndefU64) {
        return true;
    }
    switch (op) {
    case IR::Opcode::CubeFaceIndex:
    case IR::Opcode::GetAttribute: // the pixel's own inputs
    case IR::Opcode::GetAttributeU32:
    case IR::Opcode::GetAttributeU1:
        return true;
    default:
        return false;
    }
}

/// True when the value is provably the same for every pixel of the wave: built only from
/// immediates, user data and constant buffer reads at such addresses. Everything else counts as
/// per pixel (the safe side: at worst a read moves that did not need to).
class Uniformity {
public:
    bool Of(const IR::Value& value) {
        if (value.IsImmediate()) {
            return true;
        }
        IR::Inst* inst = value.TryInst();
        if (inst == nullptr) {
            return false;
        }
        if (const auto it = memo.find(inst); it != memo.end()) {
            return it->second;
        }
        memo[inst] = false; // a cycle (only through merged values) stays per pixel
        const IR::Opcode op = inst->GetOpcode();
        bool uniform = false;
        if (op == IR::Opcode::GetUserData || op == IR::Opcode::ReadConstBuffer ||
            op == IR::Opcode::ConditionRef ||
            (IsPure(op) && op != IR::Opcode::GetAttribute && op != IR::Opcode::GetAttributeU32 &&
             op != IR::Opcode::GetAttributeU1)) {
            uniform = true;
            for (size_t i = 0; i < inst->NumArgs() && uniform; ++i) {
                const IR::Value arg = inst->Arg(i);
                if (!arg.IsImmediate()) {
                    uniform = Of(arg);
                }
            }
        }
        memo[inst] = uniform;
        return uniform;
    }

private:
    std::unordered_map<const IR::Inst*, bool> memo;
};

/// The shader writes memory (buffers, images): then a read must keep its place after those writes.
bool WritesMemory(const IR::Program& program) {
    for (const IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (!inst.MayHaveSideEffects()) {
                continue;
            }
            switch (inst.GetOpcode()) {
            case IR::Opcode::ConditionRef:
            case IR::Opcode::Prologue:
            case IR::Opcode::Epilogue:
            case IR::Opcode::Discard:
            case IR::Opcode::DiscardCond:
            case IR::Opcode::SetAttribute: // the pixel's outputs
            case IR::Opcode::DebugPrint:
                break;
            default:
                return true;
            }
        }
    }
    return false;
}

struct Construct {
    bool is_loop{};
    bool exited{};       ///< a loop that some pixels may leave early
    bool per_pixel{};    ///< an "if" whose condition can differ between pixels
    IR::Block* header{}; ///< an "if": the block that ends with the branch into it
};

struct Place {
    std::vector<u32> constructs; ///< the "if"s and loops around the block, outermost first
    bool after_early_return{};
    bool after_loop_exit{};
};

const bool pass_on = [] {
    const char* e = std::getenv("TLG_READS_OUT_OF_BRANCH");
    return e == nullptr || e[0] != '0';
}();

} // namespace

void ReadsOutOfBranchPass(IR::Program& program) {
    if (!pass_on || program.info.sw_stage != SwStage::Fragment) {
        return;
    }
    std::vector<Construct> constructs;
    std::unordered_map<const IR::Block*, Place> places;
    std::vector<u32> stack;
    IR::Block* last_block = nullptr;
    bool after_return = false;
    bool structure_ok = true;
    Uniformity uniformity;
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Block:
            places[node.data.block] =
                Place{stack, after_return,
                      std::ranges::any_of(stack, [&](u32 c) { return constructs[c].exited; })};
            last_block = node.data.block;
            break;
        case IR::AbstractSyntaxNode::Type::If: {
            const auto& preds = node.data.if_node.body->ImmPredecessors();
            IR::Block* header = last_block;
            if (header == nullptr || preds.size() != 1 || preds[0] != header) {
                structure_ok = false;
            }
            constructs.push_back(
                Construct{false, false, !uniformity.Of(node.data.if_node.cond), header});
            stack.push_back(static_cast<u32>(constructs.size() - 1));
            break;
        }
        case IR::AbstractSyntaxNode::Type::Loop:
            constructs.push_back(Construct{true, false, false, nullptr});
            stack.push_back(static_cast<u32>(constructs.size() - 1));
            break;
        case IR::AbstractSyntaxNode::Type::EndIf:
        case IR::AbstractSyntaxNode::Type::Repeat:
            if (stack.empty()) {
                structure_ok = false;
            } else {
                stack.pop_back();
            }
            break;
        case IR::AbstractSyntaxNode::Type::Return:
            if (std::ranges::any_of(stack, [&](u32 c) { return constructs[c].per_pixel; })) {
                after_return = true;
            }
            break;
        case IR::AbstractSyntaxNode::Type::Break:
            if (!uniformity.Of(node.data.break_node.cond) ||
                std::ranges::any_of(stack, [&](u32 c) { return constructs[c].per_pixel; })) {
                for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
                    if (constructs[*it].is_loop) {
                        constructs[*it].exited = true;
                        break;
                    }
                }
            }
            break;
        default:
            break;
        }
    }
    if (!structure_ok || WritesMemory(program)) {
        return;
    }

    // A constant buffer read at an address that is the same for every pixel may move with the
    // read: on the console it is a scalar load that runs for the whole wave anyway.
    const auto movable_constant = [&](IR::Inst* inst) {
        if (inst->GetOpcode() != IR::Opcode::ReadConstBuffer) {
            return false;
        }
        for (size_t i = 0; i < inst->NumArgs(); ++i) {
            if (!uniformity.Of(inst->Arg(i))) {
                return false;
            }
        }
        return true;
    };
    const auto place_of = [&](const IR::Block* block) -> const Place* {
        const auto it = places.find(block);
        return it == places.end() ? nullptr : &it->second;
    };
    const auto inside = [&](const IR::Inst* inst, u32 c) {
        const Place* p = place_of(inst->GetParent());
        return p == nullptr || std::ranges::find(p->constructs, c) != p->constructs.end();
    };

    std::vector<IR::Inst*> reads;
    for (IR::Block* block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (IsAutoLevelRead(inst.GetOpcode())) {
                reads.push_back(&inst);
            }
        }
    }
    std::vector<const IR::Inst*> taken; ///< reads already moved as an operand of another read
    for (IR::Inst* read : reads) {
        if (std::ranges::find(taken, read) != taken.end()) {
            continue;
        }
        const Place* place = place_of(read->GetParent());
        if (place == nullptr ||
            !std::ranges::any_of(place->constructs,
                                 [&](u32 c) { return constructs[c].per_pixel; })) {
            continue;
        }
        // The outermost per-pixel "if" around the read with no loop between them and the read.
        s32 target = -1;
        bool loop = false;
        for (auto it = place->constructs.rbegin(); it != place->constructs.rend(); ++it) {
            if (constructs[*it].is_loop) {
                loop = true;
                break;
            }
            if (constructs[*it].per_pixel) {
                target = static_cast<s32>(*it);
            }
        }
        if (loop || target < 0 || place->after_loop_exit) {
            continue;
        }
        const Construct& c = constructs[target];
        const Place* header_place = place_of(c.header);
        if (header_place == nullptr || header_place->after_early_return) {
            continue;
        }
        // The read and the operands it needs from inside the "if", operands first.
        std::vector<IR::Inst*> order;
        std::vector<IR::Inst*> seen;
        bool ok = true;
        const auto collect = [&](auto&& self, IR::Inst* inst) -> void {
            if (!ok || std::ranges::find(seen, inst) != seen.end()) {
                return;
            }
            seen.push_back(inst);
            if (!inside(inst, static_cast<u32>(target))) {
                return; // defined before the "if": available at the header
            }
            const IR::Opcode op = inst->GetOpcode();
            if (inst != read && !IsPure(op) && !IsAutoLevelRead(op) && !movable_constant(inst)) {
                ok = false;
                return;
            }
            for (size_t i = 0; i < inst->NumArgs(); ++i) {
                if (IR::Inst* a = inst->Arg(i).TryInst(); a != nullptr) {
                    self(self, a);
                }
            }
            order.push_back(inst);
        };
        collect(collect, read);
        if (!ok) {
            continue;
        }
        for (IR::Inst* inst : order) {
            if (IsAutoLevelRead(inst->GetOpcode())) {
                taken.push_back(inst);
            }
            IR::Block* from = inst->GetParent();
            from->Instructions().erase(IR::Block::InstructionList::s_iterator_to(*inst));
            c.header->Instructions().push_back(*inst);
            inst->SetParent(c.header);
        }
    }
}

} // namespace Shader::Optimization
