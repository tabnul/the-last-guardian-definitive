// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/vk/vk_extra_stages.h"

#include <algorithm>
#include <array>

#include <sirit/sirit.h>

namespace Core::Vkb::ExtraStages {
namespace {

using Sirit::Id;
using Storage = spv::StorageClass;
constexpr u32 Spirv15 = 0x00010500;
constexpr u32 PatchLimit = 32; // the declared length of a stage's input arrays: any patch fits

/// What the three patch stages have in common: the position block, one array of vec4 per varying, and small helpers
class PatchStage : public Sirit::Module {
public:
    PatchStage(spv::ExecutionModel model, std::span<const u32> locations) : Module{Spirv15}, model_{model} {
        AddCapability(spv::Capability::Shader);
        AddCapability(spv::Capability::Tessellation);
        none_ = TypeVoid();
        flag_ = TypeBool();
        number_ = TypeFloat(32);
        whole_ = TypeInt(32, true);
        vec4_ = TypeVector(number_, 4);
        in_vec4_ = TypePointer(Storage::Input, vec4_);
        out_vec4_ = TypePointer(Storage::Output, vec4_);
        // The same members as the vertex stage's block
        const Id one = TypeArray(number_, Whole(1));
        block_ = TypeStruct(vec4_, number_, one, one);
        Decorate(block_, spv::Decoration::Block);
        constexpr std::array members{spv::BuiltIn::Position, spv::BuiltIn::PointSize, spv::BuiltIn::ClipDistance, spv::BuiltIn::CullDistance};
        for (u32 i = 0; i < members.size(); ++i) {
            MemberDecorate(block_, i, spv::Decoration::BuiltIn, static_cast<u32>(members[i]));
        }

        const bool control = model == spv::ExecutionModel::TessellationControl;
        main_ = OpFunction(none_, spv::FunctionControlMask::MaskNone, TypeFunction(none_));
        block_in_ = Variable(Storage::Input, TypeArray(block_, Whole(PatchLimit)));
        block_out_ = Variable(Storage::Output, control ? TypeArray(block_, Whole(4)) : block_);
        for (const u32 location : locations) {
            in_.push_back(Variable(Storage::Input, TypeArray(vec4_, Whole(PatchLimit))));
            Decorate(in_.back(), spv::Decoration::Location, location);
            out_.push_back(Variable(Storage::Output, control ? TypeArray(vec4_, Whole(4)) : vec4_));
            Decorate(out_.back(), spv::Decoration::Location, location);
        }
    }

protected:
    Id Whole(s32 value) {
        return Constant(whole_, value);
    }
    Id Number(float value) {
        return Constant(number_, value);
    }
    Id Variable(Storage storage, Id type) {
        const Id variable = AddGlobalVariable(TypePointer(storage, type), storage);
        interface_.push_back(variable);
        return variable;
    }
    Id BuiltIn(Storage storage, Id type, spv::BuiltIn which) {
        const Id variable = Variable(storage, type);
        Decorate(variable, spv::Decoration::BuiltIn, which);
        return variable;
    }
    Id PositionIn(Id corner) {
        return OpLoad(vec4_, OpAccessChain(in_vec4_, block_in_, corner, Whole(0)));
    }
    Id VaryingIn(size_t i, Id corner) {
        return OpLoad(vec4_, OpAccessChain(in_vec4_, in_[i], corner));
    }
    /// After the last variable
    void Begin() {
        AddEntryPoint(model_, main_, "main", interface_);
        AddLabel(OpLabel());
    }
    std::vector<u32> End() {
        OpReturn();
        OpFunctionEnd();
        return Assemble();
    }

    spv::ExecutionModel model_;
    Id main_{}, none_{}, flag_{}, number_{}, whole_{}, vec4_{}, in_vec4_{}, out_vec4_{}, block_{}, block_in_{}, block_out_{};
    std::vector<Id> in_, out_, interface_;
};

class Control : public PatchStage {
public:
    explicit Control(std::span<const u32> locations) : PatchStage{spv::ExecutionModel::TessellationControl, locations} {
        AddExecutionMode(main_, spv::ExecutionMode::OutputVertices, 4u);
        invocation_ = BuiltIn(Storage::Input, whole_, spv::BuiltIn::InvocationId);
        inner_ = BuiltIn(Storage::Output, TypeArray(number_, Whole(2)), spv::BuiltIn::TessLevelInner);
        outer_ = BuiltIn(Storage::Output, TypeArray(number_, Whole(4)), spv::BuiltIn::TessLevelOuter);
        Decorate(inner_, spv::Decoration::Patch);
        Decorate(outer_, spv::Decoration::Patch);
    }

    std::vector<u32> Quad() {
        // corners go round the quad (0 1 2 3); the rows of the square are (1 2) and (0 3)
        const Id four = TypeArray(whole_, Whole(4));
        const Id order = ConstantComposite(four, Whole(1), Whole(2), Whole(0), Whole(3));
        Begin();
        const Id table = AddLocalVariable(TypePointer(Storage::Function, four), Storage::Function, order);
        const Id corner = Start();
        const Id from = OpLoad(whole_, OpAccessChain(TypePointer(Storage::Function, whole_), table, corner));
        Write(block_out_, corner, PositionIn(from), true);
        for (size_t i = 0; i < in_.size(); ++i) {
            Write(out_[i], corner, VaryingIn(i, from), false);
        }
        return End();
    }

    std::vector<u32> Rectangle() {
        Begin();
        const Id corner = Start();
        const Id flag2 = TypeVector(flag_, 2), vec2 = TypeVector(number_, 2);
        std::array<Id, 3> position{}, same{}, square{}, weight{};
        for (s32 i = 0; i < 3; ++i) {
            position[i] = PositionIn(Whole(i));
        }
        // same[i]: does the side from corner i to the next one run straight up (x equal) or straight across (y equal)?
        for (u32 i = 0; i < 3; ++i) {
            const Id next = position[(i + 1) % 3];
            same[i] = OpFOrdEqual(flag2, OpVectorShuffle(vec2, position[i], position[i], 0, 1), OpVectorShuffle(vec2, next, next, 0, 1));
        }
        // The corner with one side of each kind has the right angle. The missing corner lies across from it: the other two minus this one.
        for (u32 i = 0; i < 3; ++i) {
            const Id after = same[i], before = same[(i + 2) % 3];
            const auto both = [&](u32 a, u32 b) {
                return OpLogicalAnd(flag_, OpCompositeExtract(flag_, after, a), OpCompositeExtract(flag_, before, b));
            };
            const Id up_across = both(0, 1);
            const Id across_up = both(1, 0);
            square[i] = OpLogicalOr(flag_, up_across, across_up);
            weight[i] = OpSelect(number_, square[i], Number(-1.0f), Number(1.0f));
        }
        const auto missing = [&](Id a, Id b, Id c) {
            const Id first = OpVectorTimesScalar(vec4_, a, weight[0]);
            const Id second = OpVectorTimesScalar(vec4_, b, weight[1]);
            const Id third = OpVectorTimesScalar(vec4_, c, weight[2]);
            return OpFAdd(vec4_, first, OpFAdd(vec4_, second, third));
        };
        // The control points start at the right angle, so that the missing corner is the last one of the square
        const Id second_or_first = OpSelect(whole_, square[2], Whole(2), Whole(0));
        const Id start = OpSelect(whole_, square[1], Whole(1), second_or_first);
        const Id from = OpSMod(whole_, OpIAdd(whole_, start, corner), Whole(3));
        const Id is_missing = OpIEqual(flag_, corner, Whole(3));

        const Id fourth = missing(position[0], position[1], position[2]);
        Write(block_out_, corner, OpSelect(vec4_, is_missing, fourth, PositionIn(from)), true);
        for (size_t i = 0; i < in_.size(); ++i) {
            const Id a = VaryingIn(i, Whole(0)), b = VaryingIn(i, Whole(1)), c = VaryingIn(i, Whole(2));
            const Id value = missing(a, b, c);
            Write(out_[i], corner, OpSelect(vec4_, is_missing, value, VaryingIn(i, from)), false);
        }
        return End();
    }

private:
    /// Two triangles, not cut any further
    Id Start() {
        const Id out_number = TypePointer(Storage::Output, number_);
        for (s32 i = 0; i < 4; ++i) {
            OpStore(OpAccessChain(out_number, outer_, Whole(i)), Number(1.0f));
        }
        for (s32 i = 0; i < 2; ++i) {
            OpStore(OpAccessChain(out_number, inner_, Whole(i)), Number(1.0f));
        }
        return OpLoad(whole_, invocation_);
    }
    void Write(Id array, Id corner, Id value, bool position) {
        OpStore(position ? OpAccessChain(out_vec4_, array, corner, Whole(0)) : OpAccessChain(out_vec4_, array, corner), value);
    }

    Id invocation_{}, inner_{}, outer_{};
};

class Evaluation : public PatchStage {
public:
    explicit Evaluation(std::span<const u32> locations) : PatchStage{spv::ExecutionModel::TessellationEvaluation, locations} {
        AddExecutionMode(main_, spv::ExecutionMode::Quads);
        AddExecutionMode(main_, spv::ExecutionMode::SpacingEqual);
        AddExecutionMode(main_, spv::ExecutionMode::VertexOrderCw);
        place_ = BuiltIn(Storage::Input, TypeVector(number_, 3), spv::BuiltIn::TessCoord);
    }

    std::vector<u32> Corners() {
        Begin();
        const Id in_number = TypePointer(Storage::Input, number_);
        const Id column = OpConvertFToS(whole_, OpLoad(number_, OpAccessChain(in_number, place_, Whole(0))));
        const Id row = OpConvertFToS(whole_, OpLoad(number_, OpAccessChain(in_number, place_, Whole(1))));
        const Id from = OpIAdd(whole_, OpIMul(whole_, row, Whole(2)), column);
        OpStore(OpAccessChain(out_vec4_, block_out_, Whole(0)), PositionIn(from));
        for (size_t i = 0; i < in_.size(); ++i) {
            OpStore(out_[i], VaryingIn(i, from));
        }
        return End();
    }

private:
    Id place_{};
};

} // namespace

std::vector<u32> RectangleControl(std::span<const u32> locations) {
    return Control{locations}.Rectangle();
}

std::vector<u32> QuadControl(std::span<const u32> locations) {
    return Control{locations}.Quad();
}

std::vector<u32> CornerEvaluation(std::span<const u32> locations) {
    return Evaluation{locations}.Corners();
}

std::vector<u32> ClipPixels(std::span<const ClipDistance> distances) {
    Sirit::Module m{Spirv15};
    m.AddCapability(spv::Capability::Shader);
    m.AddCapability(spv::Capability::DemoteToHelperInvocation);
    m.AddExtension("SPV_EXT_demote_to_helper_invocation");
    m.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const Id none = m.TypeVoid(), flag = m.TypeBool(), number = m.TypeFloat(32), vec4 = m.TypeVector(number, 4);
    const Id zero = m.Constant(number, 0.0f);

    std::vector<u32> locations;
    for (const ClipDistance& distance : distances) {
        if (std::ranges::find(locations, distance.location) == locations.end()) {
            locations.push_back(distance.location);
        }
    }
    std::vector<Id> inputs, values;
    for (const u32 location : locations) {
        inputs.push_back(m.AddGlobalVariable(m.TypePointer(Storage::Input, vec4), Storage::Input));
        m.Decorate(inputs.back(), spv::Decoration::Location, location);
    }
    const Id main = m.OpFunction(none, spv::FunctionControlMask::MaskNone, m.TypeFunction(none));
    m.AddEntryPoint(spv::ExecutionModel::Fragment, main, "main", inputs);
    m.AddExecutionMode(main, spv::ExecutionMode::OriginUpperLeft);
    m.AddLabel(m.OpLabel());
    for (const Id input : inputs) {
        values.push_back(m.OpLoad(vec4, input));
    }
    for (const ClipDistance& distance : distances) {
        const size_t at = std::ranges::find(locations, distance.location) - locations.begin();
        const Id outside = m.OpFOrdLessThan(flag, m.OpCompositeExtract(number, values[at], distance.element), zero);
        const Id drop = m.OpLabel(), next = m.OpLabel();
        m.OpSelectionMerge(next, spv::SelectionControlMask::MaskNone);
        m.OpBranchConditional(outside, drop, next);
        m.AddLabel(drop);
        m.OpDemoteToHelperInvocationEXT();
        m.OpBranch(next);
        m.AddLabel(next);
    }
    m.OpReturn();
    m.OpFunctionEnd();
    return m.Assemble();
}

} // namespace Core::Vkb::ExtraStages
