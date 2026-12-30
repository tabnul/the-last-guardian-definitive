// SPDX-License-Identifier: GPL-2.0-or-later
// The feather and grass programs' corrections for frame rates above 30 (stage_rate_rules.h), on made-up programs that have an instruction of
// the expected form at every place of the rule table and nothing of the game's in between.
//   ninja -C out/gpu rate-rules-test && out/gpu/rate-rules-test
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "arico/device/stage_rate_rules.h"
#include "arico/device/stage_resources.h"
#include "arico/vk/native_vkb_shader_store.h"
#include "tools/shader-build/shader_recompiler/backend/spirv/emit_spirv.h"
#include "tools/shader-build/shader_recompiler/recompiler.h"

#undef NDEBUG
#include <cassert>

extern "C" __attribute__((weak)) void runtime_report(void) {}

namespace {
namespace IR = VkbShader::IR;
namespace Rules = Core::Program::RateRules;
namespace Store = Core::Vkb::ShaderStore;
using Rules::How;
using Rules::Where;

constexpr u32 GroupWidth = 64;
constexpr std::array<u64, 5> Hashes{0x3780af9e, 0x235f924e, 0x7d9e85a5, 0xee29a0b1, 0x1d99a308};

constexpr u32 AddF32(u32 to, u32 first, u32 second_register) {
    return 3u << 25 | to << 17 | second_register << 9 | first;
}
constexpr u32 Vector(u32 number) {
    return 256 + number;
}

/// Every rule's number is added to v1, which the program writes to shared memory at its end.
std::vector<u32> ProgramFor(std::span<const Rules::Rule> rules) {
    u32 last = 0;
    for (const Rules::Rule& rule : rules) {
        last = std::max(last, rule.at);
    }
    std::vector<u32> code(last + 4, 0xBF800000); // s_nop
    code[0] = 0x7E020300;                        // v_mov_b32 v1, v0
    code[1] = 0x7E280300;                        // v_mov_b32 v20, v0
    for (const Rules::Rule& rule : rules) {
        u32* const at = &code[rule.at];
        switch (rule.where) {
        case Where::Literal: at[0] = AddF32(1, 255, 1), at[1] = rule.is; break;
        case Where::Half: at[0] = AddF32(1, 240, 1); break;
        case Where::MinusHalf: at[0] = AddF32(1, 241, 1); break;
        case Where::ScalarSource: at[0] = AddF32(1, rule.is, 1); break;
        case Where::VectorSource: at[0] = AddF32(1, Vector(1), rule.is); break;
        case Where::Result: at[0] = AddF32(rule.is, Vector(1), 1), at[1] = AddF32(1, Vector(1), rule.is); break;
        }
    }
    code.insert(code.end(), {0xD8340000, 0x00000100, 0xBF810000}); // ds_write_b32 v0, v1; s_endpgm
    return code;
}

struct Translated {
    std::vector<u32> spv;
    std::unique_ptr<VkbShader::Info> info;
    Core::Program::RuntimeInfo runtime_in{}, runtime{};
    Core::Program::Bindings end;
    /// Each corrected number at a factor f, next to what the program had there
    struct Number {
        float own, at_one, at_half;
    };
    std::vector<Number> numbers;
};

float FloatOf(const IR::Value& value, float f);
bool Truth(const IR::Value& value, float f) {
    if (value.IsImmediate()) {
        return value.U1();
    }
    const IR::Inst& inst = *value.Inst();
    switch (inst.GetOpcode()) {
    case IR::Opcode::FPOrdGreaterThanEqual32: return FloatOf(inst.Arg(0), f) >= FloatOf(inst.Arg(1), f);
    case IR::Opcode::FPOrdGreaterThan32: return FloatOf(inst.Arg(0), f) > FloatOf(inst.Arg(1), f);
    case IR::Opcode::FPOrdLessThan32: return FloatOf(inst.Arg(0), f) < FloatOf(inst.Arg(1), f);
    case IR::Opcode::LogicalAnd: return Truth(inst.Arg(0), f) && Truth(inst.Arg(1), f);
    default: assert(!"a condition the corrections do not make"); return false;
    }
}
/// The value a graphics card would work out; anything that is not part of a correction counts as 0.25.
float FloatOf(const IR::Value& value, float f) {
    if (value.IsImmediate()) {
        return value.Type() == IR::Type::U32 ? std::bit_cast<float>(value.U32()) : value.F32();
    }
    const IR::Inst& inst = *value.Inst();
    const auto arg = [&](u32 i) { return FloatOf(inst.Arg(i), f); };
    switch (inst.GetOpcode()) {
    case IR::Opcode::TlgPushF32: assert(inst.Arg(0).U32() == Core::Program::PushData::RateFactorIndex); return f;
    case IR::Opcode::FPMul32: return arg(0) * arg(1);
    case IR::Opcode::FPSub32: return arg(0) - arg(1);
    case IR::Opcode::FPRecip32: return 1.0f / arg(0);
    case IR::Opcode::FPExp2: return std::exp2(arg(0));
    case IR::Opcode::FPLog2: return std::log2(arg(0));
    case IR::Opcode::SelectF32: return Truth(inst.Arg(0), f) ? arg(1) : arg(2);
    default: return 0.25f;
    }
}
/// The outer choice of a correction: at a factor of 1 or more the program's own number
bool IsCorrection(const IR::Inst& inst) {
    if (inst.GetOpcode() != IR::Opcode::SelectF32 || inst.Arg(0).IsImmediate()) {
        return false;
    }
    const IR::Inst& choice = *inst.Arg(0).Inst();
    return choice.GetOpcode() == IR::Opcode::FPOrdGreaterThanEqual32 && !choice.Arg(0).IsImmediate() &&
           choice.Arg(0).Inst()->GetOpcode() == IR::Opcode::TlgPushF32;
}

const Core::Program::Options& Card() {
    static const Core::Program::Options card = [] {
        Core::Program::Options options{};
        options.supported_spirv = 0x00010600;
        options.subgroup_size = 64;
        options.support_int64 = true;
        return options;
    }();
    return card;
}
constexpr std::array<u32, Core::Program::ShaderParams::NumShaderUserData> UserData{};
Core::Program::ShaderParams ParamsOf(u64 hash, const std::vector<u32>& code) {
    return {.user_data = UserData, .code = code, .hash = hash};
}

/// As the shader tool does it for a program asked for under `salt`
Translated Translate(u64 hash, u64 salt, const std::vector<u32>& code) {
    Translated out;
    out.info = std::make_unique<VkbShader::Info>(Core::Program::HwStage::Compute, Core::Program::SwStage::Compute, ParamsOf(hash, code));
    out.info->rate_rules = Rules::RulesFor(hash, salt, code);
    out.runtime.Initialize(Core::Program::HwStage::Compute, Core::Program::SwStage::Compute);
    out.runtime.props.num_user_data = 3;
    out.runtime.props.num_allocated_vgprs = 80;
    out.runtime.hw.cs.workgroup_size = {GroupWidth, 1, 1};
    out.runtime.hw.cs.shared_memory_size = 1024;
    out.runtime_in = out.runtime;
    VkbShader::Pools pools;
    const IR::Program program = VkbShader::TranslateProgram(code, pools, *out.info, out.runtime, Card());
    assert(!out.info->translation_failed);
    for (const IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (IsCorrection(inst)) {
                const IR::Value whole{const_cast<IR::Inst*>(&inst)};
                out.numbers.push_back({FloatOf(inst.Arg(1), 1.0f), FloatOf(whole, 1.0f), FloatOf(whole, 0.5f)});
            }
        }
    }
    out.spv = VkbShader::Backend::SPIRV::EmitSPIRV(Card(), out.runtime, program, out.end);
    return out;
}

/// The number at 60 FPS, written out once more
float AtHalf(const Rules::Rule& rule, float own) {
    switch (rule.how) {
    case How::Step: return own / 2;
    case How::PerStep: return own * 2;
    case How::Square: return own / 4;
    case How::Decay: return std::sqrt(own);
    case How::Share: {
        const float rest = rule.where == Where::VectorSource ? 1 - own : rule.rest;
        return own * (1 - std::sqrt(rest)) / (1 - rest);
    }
    }
    return 0;
}

void Numbers(u64 hash) {
    const Rules::Program* program = Rules::Find(hash);
    assert(program != nullptr && Rules::Find(hash | 0xabcdull << 32) == program);
    const std::vector<u32> code = ProgramFor(program->rules);
    assert(Rules::FirstWrong(program->rules, code) == nullptr);

    const Translated own = Translate(hash, GroupWidth, code), corrected = Translate(hash, Rules::TaggedSalt(GroupWidth), code);
    assert(own.numbers.empty() && own.spv != corrected.spv);
    std::vector<Rules::Rule> rules{program->rules.begin(), program->rules.end()};
    std::ranges::sort(rules, {}, &Rules::Rule::at);
    assert(corrected.numbers.size() == rules.size());
    for (u32 i = 0; i < rules.size(); ++i) {
        const Translated::Number& number = corrected.numbers[i];
        if (rules[i].where == Where::Literal) {
            assert(std::bit_cast<u32>(number.own) == rules[i].is);
        }
        assert(std::bit_cast<u32>(number.at_one) == std::bit_cast<u32>(number.own));
        const float expected = AtHalf(rules[i], number.own);
        if (std::abs(number.at_half - expected) > std::abs(expected) * 1e-5f) {
            std::printf("FAIL: %llx word %u: %g becomes %g, expected %g\n", static_cast<unsigned long long>(hash), rules[i].at, number.own, number.at_half, expected);
            std::exit(1);
        }
    }

    // One place that is not as expected, whichever: no place of the program is touched
    for (const Rules::Rule& rule : program->rules) {
        std::vector<u32> other = code;
        (rule.where == Where::Literal ? other[rule.at + 1] : other[rule.at]) = rule.where == Where::Literal ? rule.is ^ 1 : 0xBF800000;
        assert(Rules::FirstWrong(program->rules, other) == &rule);
        assert(Rules::RulesFor(hash, Rules::TaggedSalt(GroupWidth), other).empty());
        if (&rule == &program->rules[0]) {
            assert(Translate(hash, Rules::TaggedSalt(GroupWidth), other).spv == Translate(hash, GroupWidth, other).spv);
        }
    }
    // cut off before its last place
    assert(Rules::FirstWrong(program->rules, std::span{code}.first(100)) != nullptr);
}

/// The store keeps the two translations of one program apart, whichever it has.
void Kept(u64 hash) {
    const std::vector<u32> code = ProgramFor(Rules::Find(hash)->rules);
    const Core::Program::ShaderParams params = ParamsOf(hash, code);
    const std::array<u64, 2> salts{GroupWidth, Rules::TaggedSalt(GroupWidth)};
    std::array<std::vector<u32>, 2> kept;
    for (u32 i = 0; i < 2; ++i) {
        const Translated made = Translate(hash, salts[i], code);
        const Store::Inputs in{.params = params, .runtime = made.runtime_in, .start = {}, .salt = salts[i]};
        Store::Translation stored;
        assert(!Store::Find(in, stored));
        assert(Store::Keep(in, Card(), *made.info, made.runtime, made.end, made.spv, {}, 0));
        assert(Store::Find(in, stored) && stored.spv == made.spv);
        kept[i] = stored.spv;
    }
    assert(kept[0] != kept[1]);
}

} // namespace

int main() {
    const auto folder = std::filesystem::temp_directory_path() / "tlg-rate-rules-test";
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
#ifdef _WIN32
    _putenv_s("TLG_GPU_USER_DIR", folder.string().c_str());
#else
    setenv("TLG_GPU_USER_DIR", folder.string().c_str(), 1);
#endif
    Store::Open(Card());

    assert(Rules::Find(0x5ade) == nullptr && Rules::RulesFor(0x5ade, Rules::TaggedSalt(8), {}).empty());
    assert(Rules::TaggedSalt(GroupWidth) != GroupWidth && static_cast<u32>(Rules::TaggedSalt(GroupWidth)) == GroupWidth);
    for (const u64 hash : Hashes) {
        Numbers(hash);
        Kept(hash);
    }
    std::printf("rate rules: ok\n");
    std::fflush(stdout);
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    return 0;
}
