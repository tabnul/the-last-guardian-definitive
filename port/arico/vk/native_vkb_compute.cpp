// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "base/folders.h"
#include "arico/vk/feature_calls.h"
#include "arico/diag/frame_costs.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/trims.h"
#include "arico/diag/native_vkb_shader_dump.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_debug_server.h"
#include "arico/diag/native_marker.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/native_vkb_pipeline_warm.h"
#include "arico/vk/native_vkb_shader_recipe.h"
#include "arico/vk/native_vkb_shader_store.h"
#include "arico/device/native_device.h"

#include "arico/vk/vk_common.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <filesystem>
#include <mutex>
#include <map>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "platform/settings/tlg_settings.h"
#include "arico/device/guest_memory.h"
#include "arico/device/shader_inputs.h"
#include "arico/device/native_desc.h"
#include "arico/tracker/native_vkb.h"
#include "arico/tracker/particle_records.h"
#include "arico/device/stage_rate_rules.h"
#include "arico/device/stage_settings.h"
#include "arico/vk/vk_convert.h"
#include "arico/vk/vk_shader_module.h"
#include "arico/vk/vk_current.h"
#include "arico/device/write_window.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/device/bindings.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/diag/native_test_delay.h"
#include "arico/vk/native_vkb_util.h"
#include "arico/device/stage_program.h"
#include "arico/device/program_options.h"
#include "arico/device/stage_state.h"
#include "arico/vk/vk_context.h"
#include "arico/vk/vk_dispatch.h"
#include "arico/vk/vk_shader_inputs.h"
#include "arico/vk/native_vkb_shader_tool.h"

namespace Core::Vkb::Compute {

namespace {

namespace Bound = Core::Device::Bound;
using Util::Source;
using Util::SourceOf;

struct Variant {
    u32 group_width{};
    u32 shared_bytes{};
    Core::NativeDraw::UserLayout layout; ///< the user data the module was specialized with (kept: the info's spans point into it)
    std::unique_ptr<Core::Program::StageInfo> info;
    vk::PipelineLayout pipeline_layout{};
    vk::Pipeline pipeline{};
    std::vector<Source> buffers, images, samplers;
    std::vector<vk::ImageViewType> image_types; ///< the view type the module declares for each image
    Core::NativeDraw::UserLayout live;            ///< the user data of the current dispatch (the flat user data buffer only)
    bool has_flat{}, multi_binding{};
    u64 key{};                                         ///< its key in `variants`
    std::span<const u32> code;                         ///< the game's shader code (its own memory)
    std::vector<Core::Device::Hooks::SlotUse> uses;    ///< the binding places the module reads (Choose; empty until the first)
    bool async{}; ///< compiled for the async compute context
    bool ok{};
    const Core::Program::RateRules::Program* rate{}; ///< set for a feather or grass program whose module has the corrections for frame rates above 30
    u32 grid_x{0}; ///< native replacement module (research section 13): the game's 1x1x1 dispatch runs as grid_x groups (0: as the game asks)
    std::vector<Core::Program::WriteWindow::Window> windows; ///< per buffer binding, the range one dispatch can write
    std::vector<u32> plain;                  ///< the culling loop's module as it was translated, for FewerFeathers
    std::array<vk::Pipeline, 2> every{};     ///< the same program for every 2nd and every 3rd item (made when first asked for)
    std::array<bool, 2> every_tried{};
    std::unique_ptr<Core::Device::Dispatches::Program> handed; ///< the same for the draw path (ProgramOf; none until it first asks)
};

/// R5: `TLG_VKB_WRITE_WINDOWS=1`: a written buffer binding with a proved write window is tracked by that range, not the whole binding
bool WriteWindowsOn() {
    static const bool on = Core::Diag::On("TLG_VKB_WRITE_WINDOWS", false, Core::Diag::Off::NotOne);
    return on;
}
std::atomic<u64> c_window_narrowed{0}, c_window_whole{0}, c_window_empty{0};

/// Wide loops (research section 35; replaces the decompiled module of section 13, removed 2026-11-21): some game compute shaders run as one workgroup that walks a
/// list with a loop "i = global id; i += workgroup size". Our recompiled module is patched at run time (nothing of the game ships): the step becomes the whole
/// grid (workgroup size * groups), and the backend dispatches the game's 1x1x1 as WideGrid groups. Each item is still visited once.
constexpr u32 WideGrid = 64;
constexpr std::array<u64, 1> WideLoopShaders{0xa3c4525b}; ///< the culling loop (research sections 12, 30-34)
std::atomic<u64> c_native_cull_modules{0}, c_native_cull_dispatches{0}, c_native_cull_failed{0};

/// The SPIR-V patch: exactly one loop counter `phi = OpIAdd(phi, local size x)` that starts at `workgroup id x * local size x + ...` (our recompiler's global
/// thread id): its step becomes local size x * the grid's groups. Anything else leaves the module as it is (false).
/// `every` > 1 (the setting feather_count): start and step are that many times as large, so the loop visits only every second, third ... item, always the same ones. With the one
/// group the game asks for the order stays the game's.
bool WidenGridLoop(std::vector<u32>& spv, u32 every = 1) {
    constexpr u32 OpEntryPoint = 15, OpExecutionMode = 16, OpTypePointer = 32, OpConstant = 43, OpVariable = 59, OpLoad = 61, OpDecorate = 71,
                  OpCompositeExtract = 81, OpIAdd = 128, OpIMul = 132, OpPhi = 245, OpFunction = 54;
    constexpr u32 DecorationBuiltIn = 11, NumWorkgroups = 24, WorkgroupId = 26;
    if (spv.size() < 5 || spv[0] != 0x07230203u) {
        return false;
    }
    struct Ins {
        size_t at;
        u32 op, wc;
    };
    std::vector<Ins> ins;
    for (size_t i = 5; i < spv.size();) {
        const u32 wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) {
            return false;
        }
        ins.push_back({i, spv[i] & 0xffffu, wc});
        i += wc;
    }
    std::unordered_map<u32, size_t> def;
    size_t wg_decorate = ~size_t{0}, entry = ~size_t{0};
    u32 wg_var = 0, entries = 0, local_x = 0;
    for (size_t k = 0; k < ins.size(); ++k) {
        const u32* w = &spv[ins[k].at];
        const u32 op = ins[k].op, wc = ins[k].wc;
        if (op == OpDecorate && wc >= 4 && w[2] == DecorationBuiltIn) {
            if (w[3] == WorkgroupId) {
                wg_var = w[1], wg_decorate = k;
            } else if (w[3] == NumWorkgroups) {
                return false; // already uses the grid size: not the shape this patch knows
            }
        } else if (op == OpEntryPoint) {
            ++entries, entry = k;
        } else if (op == OpExecutionMode && wc >= 6 && w[2] == 17) { // LocalSize
            local_x = (w[4] == 1 && w[5] == 1) ? w[3] : 0;
        } else if (op == OpTypePointer && wc >= 4) {
            def[w[1]] = k;
        } else if ((op == OpConstant || op == OpVariable || op == OpLoad || op == OpIAdd || op == OpIMul || op == OpCompositeExtract || op == OpPhi) && wc >= 3) {
            def[w[2]] = k;
        }
    }
    if (wg_var == 0 || entries != 1 || local_x == 0) {
        return false;
    }
    const auto op_of = [&](u32 id) -> const u32* {
        const auto it = def.find(id);
        return it == def.end() ? nullptr : &spv[ins[it->second].at];
    };
    const auto is_op = [&](const u32* w, u32 op) { return w != nullptr && (w[0] & 0xffffu) == op; };
    const auto is_local_x = [&](u32 id) {
        const u32* c = op_of(id);
        return is_op(c, OpConstant) && (c[0] >> 16) == 4 && c[3] == local_x;
    };
    // the start: workgroup id x * local size x + (something): each group starts at its own items, so a wider step visits every item once
    const auto starts_at_group = [&](u32 id) {
        const u32* a = op_of(id);
        if (!is_op(a, OpIAdd)) {
            return false;
        }
        for (const u32 term : {a[3], a[4]}) {
            const u32* m = op_of(term);
            if (!is_op(m, OpIMul)) {
                continue;
            }
            for (int s = 0; s < 2; ++s) {
                const u32 x = s == 0 ? m[3] : m[4], c = s == 0 ? m[4] : m[3];
                const u32* e = op_of(x);
                if (!is_local_x(c) || !is_op(e, OpCompositeExtract) || (e[0] >> 16) != 5 || e[4] != 0) {
                    continue;
                }
                const u32* l = op_of(e[3]);
                if (is_op(l, OpLoad) && l[3] == wg_var) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto wg_it = def.find(wg_var);
    if (wg_it == def.end() || ins[wg_it->second].op != OpVariable) {
        return false;
    }
    const size_t var_k = wg_it->second;
    const u32 ptr_type = spv[ins[var_k].at + 1];
    const u32* ptr = op_of(ptr_type);
    if (!is_op(ptr, OpTypePointer) || ptr[2] != 1) { // Input
        return false;
    }
    const u32 vec_type = ptr[3];
    size_t add_k = ~size_t{0}, start_k = ~size_t{0}, function_k = ~size_t{0};
    u32 add_slot = 0, step_const = 0;
    for (size_t k = 0; k < ins.size() && function_k == ~size_t{0}; ++k) {
        function_k = ins[k].op == OpFunction ? k : function_k;
    }
    for (size_t k = 0; k < ins.size(); ++k) {
        if (ins[k].op != OpPhi || ins[k].wc != 7) { // a counter: one start value, one step value
            continue;
        }
        const u32* w = &spv[ins[k].at];
        for (int j = 0; j < 2; ++j) {
            const u32 step_id = w[3 + 2 * j], start_id = w[3 + 2 * (1 - j)];
            const u32* a = op_of(step_id);
            if (!is_op(a, OpIAdd) || (a[0] >> 16) != 5) {
                continue;
            }
            const u32 slot = a[3] == w[2] ? 4 : a[4] == w[2] ? 3 : 0;
            if (slot == 0 || !is_local_x(a[slot])) {
                continue;
            }
            if (!starts_at_group(start_id)) {
                return false; // a loop by the local size that does not start at the group's items: widening it would visit items twice
            }
            if (add_k != ~size_t{0}) {
                return false; // two such loops: not the shape this patch knows
            }
            add_k = def[step_id], add_slot = slot, step_const = a[slot], start_k = def[start_id];
        }
    }
    if (add_k == ~size_t{0} || (every > 1 && (function_k == ~size_t{0} || spv[ins[start_k].at + 1] != spv[ins[add_k].at + 1]))) {
        return false;
    }
    const u32 uint_type = spv[ins[add_k].at + 1];
    const u32 bound = spv[3];
    const u32 nwg = bound, ld = bound + 1, ex = bound + 2, mul = bound + 3, times = bound + 4, first = bound + 5, stride = bound + 6;
    std::vector<u32> out(spv.begin(), spv.begin() + 5);
    out[3] = bound + (every > 1 ? 7 : 4);
    out.reserve(spv.size() + 24);
    for (size_t k = 0; k < ins.size(); ++k) {
        const u32* w = &spv[ins[k].at];
        if (every > 1 && k == function_k) {
            out.insert(out.end(), {(4u << 16) | OpConstant, uint_type, times, every});
        }
        if (every > 1 && k == start_k) { // the start gets a new name, its old one is the start times `every`: whoever reads it (a test before the loop too) sees the same item
            const size_t at = out.size();
            out.insert(out.end(), w, w + ins[k].wc);
            out[at + 2] = first;
            out.insert(out.end(), {(5u << 16) | OpIMul, uint_type, w[2], first, times});
            continue;
        }
        if (k == entry) {
            out.push_back(((ins[k].wc + 1) << 16) | OpEntryPoint);
            out.insert(out.end(), w + 1, w + ins[k].wc);
            out.push_back(nwg); // the interface lists every input
            continue;
        }
        if (k == add_k) {
            out.insert(out.end(), {(4u << 16) | OpLoad, vec_type, ld, nwg, (5u << 16) | OpCompositeExtract, uint_type, ex, ld, 0u, (5u << 16) | OpIMul, uint_type, mul, ex, step_const});
            if (every > 1) {
                out.insert(out.end(), {(5u << 16) | OpIMul, uint_type, stride, mul, times});
            }
            const size_t at = out.size();
            out.insert(out.end(), w, w + ins[k].wc);
            out[at + add_slot] = every > 1 ? stride : mul; // the step: the whole grid
            continue;
        }
        out.insert(out.end(), w, w + ins[k].wc);
        if (k == wg_decorate) {
            out.insert(out.end(), {(4u << 16) | OpDecorate, nwg, DecorationBuiltIn, NumWorkgroups});
        } else if (k == var_k) {
            out.insert(out.end(), {(4u << 16) | OpVariable, ptr_type, nwg, 1u});
        }
    }
    spv = std::move(out);
    return true;
}

std::mutex mutex;
std::unordered_map<u64, std::unique_ptr<Variant>> variants; ///< by variant key
std::unordered_map<u64, u32> variants_per_shader;
Core::Program::Options profile{};
const Core::Vk::Context* instance = nullptr;

std::atomic<u64> c_dispatches{0}, c_found{0}, c_compiled{0}, c_failed{0}, c_failed_unsupported_input{0}, c_failed_translation{0}, c_failed_pipeline{0},
    c_too_many_bindings{0}, c_compile_ns{0}, c_no_shader{0}, c_key_ns{0};
std::atomic<u64> c_async_dispatches{0}, c_async_recorded{0}, c_async_unsupported{0}, c_gds_inits{0};
std::atomic<u64> c_recorded{0}, c_indirect{0}, c_skip_not_compiled{0}, c_flat_rebuilt{0}, c_record_ns{0};
/// GPU time per shader (timestamps around every dispatch)
struct Timed {
    u64 generation{};
    u64 shader_id{}, pgm_hash{};
    u32 begin{};
    u32 x{}, y{}, z{};
    bool indirect{};
};
std::vector<Timed> frame_timed;
std::mutex timed_mutex; ///< V4g: frame_timed, shader_time and the totals (the recording thread adds, the submit reads)
struct ShaderTime {
    u64 pgm_hash{}, ns{}, count{}, max_ns{}, indirect{};
    u32 max_x{}, max_y{}, max_z{};
};
std::unordered_map<u64, ShaderTime> shader_time;
u64 timed_submits = 0, timed_ns = 0, timed_submit_max_ns = 0;
std::atomic<u64> c_buf_slot{0}, c_buf_special{0}, c_buf_constant{0}, c_buf_unmapped{0}, c_img_slot{0}, c_img_unmapped{0}, c_smp_slot{0}, c_smp_unmapped{0};

/// The record and key timers only with TLG_VKB_TIMES=1 (a clock read per dispatch costs about 3 % of the render thread)
bool DispatchTimesOn() {
    static const bool on = Core::Diag::On("TLG_VKB_TIMES", false, Core::Diag::Off::NotOne);
    return on;
}
u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool Ready() {
    if (instance != nullptr) {
        return true;
    }
    if (!Core::Vkb::Device::Ready()) { // merge the backend's own device, made by its presenter
        return false;
    }
    instance = &Core::Vkb::Device::Instance();
    profile = Core::Vkb::Device::Profile();
    Core::Vkb::ShaderStore::Open(profile);
    Stream::Init(*instance);
    Core::Vk::CallStarts(*instance);
    return true;
}

/// A pipeline made from one module, shared by every variant that has it and by the warm-up; never destroyed
struct Made {
    std::once_flag once;
    vk::PipelineLayout layout{};
    vk::Pipeline pipeline{}; ///< null: not made
    bool too_many_bindings{};
};
std::mutex made_mutex;

/// The pipeline of a translated program (its module as it runs, after the wide loop patch). Each one is made once: whoever asks while another thread
/// makes it waits for that thread. Images with a dynamic mip index need the user data in `info`.
const Made& Make(const Core::Vk::Context& context, const Core::Program::StageInfo& info, std::span<const u32> spv) {
    // our layout: the module's ABI (storage buffers, then images, then samplers; one push-descriptor set; the push data block)
    u32 index = 0;
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    std::vector<u32> kinds; // the bindings in short: part of the pipeline's key
    const auto add = [&](vk::DescriptorType type, u32 count) {
        bindings.push_back({.binding = index, .descriptorType = type, .descriptorCount = count, .stageFlags = vk::ShaderStageFlagBits::eCompute});
        kinds.push_back(static_cast<u32>(type));
        kinds.push_back(count);
        index += count;
    };
    for (size_t i = 0; i < info.buffers.size(); ++i) {
        add(vk::DescriptorType::eStorageBuffer, 1);
    }
    for (const auto& image : info.images) {
        add(image.is_written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage, Core::Device::PictureCount(image, info));
    }
    for (size_t i = 0; i < info.samplers.size(); ++i) {
        add(vk::DescriptorType::eSampler, 1);
    }
    static auto& all = *new std::map<std::pair<u64, std::vector<u32>>, std::unique_ptr<Made>>; // never freed: the device goes first at exit
    Made* made = nullptr;
    {
        std::scoped_lock lock{made_mutex};
        auto& slot = all[{Core::Vkb::PipelineWarm::CodeHash(spv), std::move(kinds)}];
        if (!slot) {
            slot = std::make_unique<Made>();
        }
        made = slot.get();
    }
    std::call_once(made->once, [&] {
        if (index >= context.MaxPushDescriptors()) {
            made->too_many_bindings = true;
            return;
        }
        const vk::Device device = context.GetDevice();
        const vk::DescriptorSetLayout set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                                                    .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
        const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(Core::Program::PushData)};
        made->layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}).value;
        const vk::ShaderModule module = Core::Vk::CompileSPV(spv, device);
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{.requiredSubgroupSize = context.RequiredComputeSubgroupSize()};
        const vk::ComputePipelineCreateInfo ci{
            .stage = {.pNext = subgroup.requiredSubgroupSize != 0 ? &subgroup : nullptr, .stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
            .layout = made->layout,
        };
        const auto [result, pipeline] = device.createComputePipeline(vk::PipelineCache{Core::Vkb::PipelineWarm::Cache()}, ci); // the cache is kept on disk
        device.destroyShaderModule(module);
        if (result == vk::Result::eSuccess) {
            made->pipeline = pipeline;
        }
    });
    return *made;
}

/// Compiles the variant of the shader bound at `ctx` (mutex held)
void BuildLayout(u64 ctx, u64 shader, bool async, bool tags, Core::NativeDraw::UserLayout& out) {
    async ? Core::NativeDraw::BuildAsyncLayout(ctx, tags, out) : Core::NativeDraw::BuildUserLayout(ctx, 5, shader, tags, out);
}

/// The feather or grass program to correct for frame rates above 30 (stage_rate_rules.h); null: this one runs as the game made it
const Core::Program::RateRules::Program* ToCorrect(const Core::Program::ShaderParams& params) {
    namespace Rules = Core::Program::RateRules;
    const Rules::Program* program = Rules::Find(params.hash);
    if (program == nullptr || !Rules::SwitchedOn(program->kind)) {
        return nullptr;
    }
    if (const Rules::Rule* wrong = Rules::FirstWrong(program->rules, params.code)) {
        LOG_ERROR(Render_Vulkan, "Frame counts: {} program {} ({:#x}) is not the expected one at word {}, it runs without correction",
                  program->kind == Rules::Kind::Grass ? "grass" : "feather", program->number, params.hash, wrong->at);
        return nullptr;
    }
    return program;
}

void Compile(u64 ctx, u64 shader, Variant& v) {
    const u64 t0 = NowNs();
    const u64 gnm = Bound::BinaryOf(shader);
    const u64 regs = Bound::RegistersOf(shader);
    BuildLayout(ctx, shader, v.async, false, v.layout);
    if (v.layout.unsupported_types != 0) {
        c_failed_unsupported_input.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Core::Program::RuntimeInfo runtime{};
    runtime.Initialize(Core::Program::HwStage::Compute, Core::Program::SwStage::Compute);
    const Core::Device::ComputeStage stage = Core::Device::ReadComputeStage(runtime, regs, v.layout.sgpr);
    v.group_width = stage.group_width;
    v.shared_bytes = stage.shared_bytes;
    const Core::Program::ShaderParams& params = stage.params;
    v.info = std::make_unique<Core::Program::StageInfo>(Core::Program::HwStage::Compute, Core::Program::SwStage::Compute, params);
    v.info->pgm_base = params.Base();
    v.code = params.code;
    v.rate = ToCorrect(params);
    Core::Program::Bindings binding{};
    // the shader store: a program translated before with the same inputs, in this session or an earlier one, with its write windows (they also
    // depend on the local size, the salt, which also tells a corrected feather or grass program from the game's own); one it lacks is built by the shader tool while this draw waits
    namespace Store = Core::Vkb::ShaderStore;
    const Core::Program::RuntimeInfo runtime_in = runtime;
    const Store::Inputs store_in{.params = params, .runtime = runtime_in, .start = binding,
                                 .salt = v.rate != nullptr ? Core::Program::RateRules::TaggedSalt(v.group_width) : v.group_width};
    Store::Translation stored;
    if (!Store::Find(store_in, stored)) {
        if (!Core::Vkb::ShaderTool::Fetch(store_in, v.group_width, stored)) { // logged and counted there; this dispatch is left out
            c_failed_translation.fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Store::NoteBuild(params.hash, static_cast<u32>(Core::Program::HwStage::Compute));
    }
    v.info = std::move(stored.info);
    runtime = stored.runtime;
    binding = stored.end;
    std::vector<u32> spv = std::move(stored.spv);
    v.windows = std::move(stored.windows);
    if (std::ranges::find(WideLoopShaders, v.info->pgm_hash & 0xffffffffull) != WideLoopShaders.end()) {
        // section 35: patched after the store (the store keeps the plain translation)
        v.plain = spv;
        if (WidenGridLoop(spv)) {
            v.grid_x = WideGrid;
            c_native_cull_modules.fetch_add(1, std::memory_order_relaxed);
        } else {
            c_native_cull_failed.fetch_add(1, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "vkb wide loop: shader {:#x} does not have the loop shape, left as it is", v.info->pgm_hash);
        }
    }
    Core::Vkb::ShaderDump::Keep(v.async ? Core::Vkb::ShaderDump::Stage::AsyncCompute : Core::Vkb::ShaderDump::Stage::Compute, v.info->pgm_hash, spv, params.code);
    for (const auto& image : v.info->images) {
        v.multi_binding |= Core::Device::PictureCount(image, *v.info) != 1;
    }
    const Made& made = [&]() -> const Made& {
        const Core::FrameCosts::Timer timer{Core::FrameCosts::Kind::ComputePipeline};
        return Make(*instance, *v.info, spv); // the warm-up's, when it made this one
    }();
    if (!made.pipeline) {
        (made.too_many_bindings ? c_too_many_bindings : c_failed_pipeline).fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.pipeline_layout = made.layout;
    v.pipeline = made.pipeline;
    // the slot map: the same layout with a tag per slot, flattened by the shader's own table walker
    Core::NativeDraw::UserLayout tagged;
    BuildLayout(ctx, shader, v.async, true, tagged);
    const std::span<const u32> real_ud = v.info->user_data;
    v.info->user_data = std::span<const u32>{tagged.sgpr.data(), tagged.sgpr.size()};
    v.info->RefreshFlatBuf();
    const std::vector<u32> flat = v.info->flattened_ud_buf;
    v.info->user_data = real_ud;
    v.info->RefreshFlatBuf();
    for (const auto& b : v.info->buffers) {
        Source s = SourceOf(b.sharp_fetch, flat, b.IsSpecial(), b.post_op == Core::Program::SharpFetchPostOp::OffsetByProgramBase);
        if (s.cls == Source::Class::ProgramConstant) {
            const Core::NativeDesc::BufferDesc d = Core::Device::DescribeBuffer(b, *v.info); // the shader's own memory: the same for every dispatch
            s.address = d.address;
            s.size = d.size;
        }
        v.has_flat |= b.buffer_type == Core::Program::BufferType::Flatbuf;
        v.buffers.push_back(s);
        (s.cls == Source::Class::Slot ? c_buf_slot : s.cls == Source::Class::Special ? c_buf_special : s.cls == Source::Class::ProgramConstant ? c_buf_constant : c_buf_unmapped)
            .fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& image : v.info->images) {
        const Source s = SourceOf(image.sharp_fetch, flat, false, false);
        v.images.push_back(s);
        v.image_types.push_back(Core::Vk::Convert::ViewType(Core::Device::ViewOf(image, *v.info)));
        (s.cls == Source::Class::Slot ? c_img_slot : c_img_unmapped).fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& sampler : v.info->samplers) {
        const Source s = SourceOf(sampler.sharp_fetch, flat, false, false);
        v.samplers.push_back(s);
        (s.cls == Source::Class::Slot ? c_smp_slot : c_smp_unmapped).fetch_add(1, std::memory_order_relaxed);
    }
    v.ok = true;
    c_compiled.fetch_add(1, std::memory_order_relaxed);
    Core::Vkb::FrameNote(fmt::format("new compute variant: cs {:#x}{}", v.info ? v.info->pgm_hash : 0ull, v.async ? " async" : ""));
    c_compile_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

/// The flat user data as the shader's own walk over the bound objects' descriptors gives it now
std::span<const u32> UserWords(u64 ctx, u64 shader, bool async, Variant& v) {
    BuildLayout(ctx, shader, async, false, v.live);
    v.info->user_data = std::span<const u32>{v.live.sgpr.data(), v.live.sgpr.size()};
    v.info->RefreshFlatBuf();
    return {v.info->flattened_ud_buf.data(), v.info->flattened_ud_buf.size()};
}

/// The views a dispatch has bound, for the frame dump
struct StateSlots {
    const Core::Device::StageBindings& stage;

    bool View(const Source& src, u64& id) const {
        const auto& bindings = src.kind == 4 ? stage.write_views : stage.views;
        const auto it = std::ranges::find(bindings, src.slot, &Core::Device::ViewBinding::slot);
        if (src.cls != Source::Class::Slot || it == bindings.end()) {
            return false;
        }
        id = it->view.value;
        return true;
    }
};

// Debug frame dump (ArmFrameDump, /vkb_dump_frame): the images of the dispatches of a window of graphics submissions, once each
struct FrameDumpState {
    std::mutex mutex;
    std::atomic<bool> armed{false};
    u64 from = 0, to = 0; ///< graphics submissions [from, to)
    u32 min_width = 0, max_images = 0, images = 0, dispatches = 0;
    std::unordered_set<u64> seen; ///< engine view ids already dumped
    std::string log;              ///< one line per dumped image, in order (written as log/vkb_image_dump/frame_dump.txt at the end)
};
FrameDumpState frame_dump;
void FrameDumpDispatch(const StateSlots& slots, const Variant& v, std::vector<std::pair<u64, std::string>>& dump_views) {
    if (!frame_dump.armed.load(std::memory_order_relaxed)) [[likely]] {
        return;
    }
    std::scoped_lock lock{frame_dump.mutex};
    const u64 submit = Core::Vkb::GraphicsSubmits();
    if (submit < frame_dump.from) {
        return;
    }
    if (submit >= frame_dump.to || frame_dump.images >= frame_dump.max_images) {
        frame_dump.armed.store(false, std::memory_order_relaxed);
        const auto dir = Base::PathOf(Base::Folder::Log) / "vkb_image_dump";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (FILE* f = std::fopen((dir / "frame_dump.txt").string().c_str(), "w")) {
            std::fputs(frame_dump.log.c_str(), f);
            std::fclose(f);
        }
        LOG_INFO(Render_Vulkan, "vkb frame dump: {} images from {} dispatches written", frame_dump.images, frame_dump.dispatches);
        return;
    }
    const u32 index = frame_dump.dispatches++;
    for (u32 i = 0; i < v.images.size() && frame_dump.images < frame_dump.max_images; ++i) {
        u64 view_id = 0;
        if (!slots.View(v.images[i], view_id)) {
            continue;
        }
        u32 w = 0, h = 0, d = 1;
        u64 texture_id = 0;
        const bool written = v.info->images[i].is_written;
        // screen-sized images and every volume; a written one each time it is written (later writes into the lit image), a read one once
        if (!Core::Vkb::ViewExtent(view_id, w, h, &d, &texture_id) || (w < frame_dump.min_width && d <= 1) || (!frame_dump.seen.insert(view_id).second && !written)) {
            continue;
        }
        const std::string name = fmt::format("fd{:03}_d{:04}_cs{:08x}_i{}{}_v{}", frame_dump.images, index, v.info->pgm_hash, i, written ? "W" : "R", view_id);
        dump_views.push_back({view_id, name});
        std::string extra;
        if (d > 1 || h < 2160) { // a volume or a table (not a screen target): the engine's own copy (guest memory, in its PS4 layout) and its T#, to compare with ours
            Core::NativeDevice::Object view_object, texture;
            const bool view_known = Core::NativeDevice::Lookup(view_id, view_object), texture_known = Core::NativeDevice::Lookup(texture_id, texture);
            extra = fmt::format("  lookup view {} texture {} (id {}) address {:#x} bytes {} kind {} T# {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x} {:08x}", view_known,
                                texture_known, texture_id, texture.address, texture.bytes, static_cast<u32>(texture.kind), view_object.tsharp[0], view_object.tsharp[1],
                                view_object.tsharp[2], view_object.tsharp[3], view_object.tsharp[4], view_object.tsharp[5], view_object.tsharp[6], view_object.tsharp[7]);
            if (texture_known && texture.address != 0 && texture.bytes != 0 && texture.bytes <= (256ull << 20)) {
                const auto dir = Base::PathOf(Base::Folder::Log) / "vkb_image_dump";
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
                if (FILE* f = std::fopen((dir / fmt::format("{}_guest_{:#x}_{}B.raw", name, texture.address, texture.bytes)).string().c_str(), "wb")) {
                    std::fwrite(reinterpret_cast<const void*>(texture.address), 1, texture.bytes, f);
                    std::fclose(f);
                }
                extra += "  guest copy written";
            }
        }
        frame_dump.log += fmt::format("{}  submit {}  dispatch {}  shader {:#010x}  image {} {}  {}{}\n", name, submit, index, v.info->pgm_hash, i, written ? "written" : "read",
                                      Core::Vkb::DescribeView(view_id), extra);
        ++frame_dump.images;
    }
}

/// The compiled variant one dispatch of the device context runs with; null: counted and left out. Takes the mutex (`lock`: not locked yet)
Variant* Find(std::unique_lock<std::mutex>& lock, u64 ctx, u32 x, u32 y, u32 z, bool indirect) {
    c_dispatches.fetch_add(1, std::memory_order_relaxed);
    const u64 shader = Bound::ComputeShader(ctx, false);
    if (shader == 0 || Bound::BinaryOf(shader) == 0) {
        c_no_shader.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (!indirect && (x == 0 || y == 0 || z == 0)) {
        return nullptr;
    }
    const u64 k0 = DispatchTimesOn() ? NowNs() : 0;
    const u64 key = Bound::ComputeKey(ctx, shader);
    if (DispatchTimesOn()) {
        c_key_ns.fetch_add(NowNs() - k0, std::memory_order_relaxed);
    }
    lock.lock();
    if (!Ready()) {
        return nullptr;
    }
    auto [it, fresh] = variants.try_emplace(key);
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        it->second = std::make_unique<Variant>();
        it->second->key = key;
        if (++variants_per_shader[Bound::NumberOf(shader)] == 1) {
            DevLog::Count(DevLog::Kind::ComputeShaderBindings); // the shaders the developer dump "vkb bindings" describes
        }
        Compile(ctx, shader, *it->second);
    }
    if (!it->second->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    if (Core::FrameWalk::DebuggerMode() && it->second->info) [[unlikely]] { // The shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDispatch(it->second->info->pgm_hash, it->second->async);
    }
    static const bool no_record = Core::Diag::On("TLG_VKB_NO_RECORD", false, Core::Diag::Off::NotOne); // kill experiment: compile only (V3a)
    // Test only: TLG_VKB_TEST_SKIP_HASHES=hex,... skips the device-context dispatches of those shaders (the async ones: TLG_VKB_TEST_SKIP_ASYNC_HASHES); the picture is wrong
    static const std::vector<u64> skip_device = [] {
        std::vector<u64> out;
        if (const char* e = Core::Diag::Raw("TLG_VKB_TEST_SKIP_HASHES")) {
            for (const char* p = e; *p != 0;) {
                char* end = nullptr;
                const u64 h = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                out.push_back(h);
                p = *end == ',' ? end + 1 : end;
            }
        }
        return out;
    }();
    if (!skip_device.empty() && Core::TestDelay::SkipList() && it->second->info && std::find(skip_device.begin(), skip_device.end(), it->second->info->pgm_hash) != skip_device.end()) {
        return nullptr;
    }
    if (Core::TestDelay::SkipDispatch(u64{x} * y * z, indirect, it->second->info ? it->second->info->pgm_hash : 0)) { // K3 kill experiment only (off unless set)
        return nullptr;
    }
    return no_record ? nullptr : it->second.get();
}

/// The same for the async compute context. `not_built`: it is left out because its shader is not there (its counters start all the same)
Variant* FindAsync(std::unique_lock<std::mutex>& lock, u64 jcc, u32 x, u32 y, u32 z, bool& not_built) {
    c_async_dispatches.fetch_add(1, std::memory_order_relaxed);
    static const bool no_async = Core::Diag::On("TLG_VKB_NO_ASYNC_DISPATCH", false, Core::Diag::Off::NotOne); // Test only: what overlap could hide
    if (no_async) {
        return nullptr;
    }
    const u64 shader = Bound::ComputeShader(jcc, true);
    if (shader == 0 || !IsHeapPointer(shader) || Bound::BinaryOf(shader) == 0 || x == 0 || y == 0 || z == 0) {
        c_no_shader.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    const u64 key = Bound::AsyncComputeKey(jcc, shader);
    lock.lock();
    if (!Ready()) {
        return nullptr;
    }
    auto [it, fresh] = variants.try_emplace(key);
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        it->second = std::make_unique<Variant>();
        it->second->key = key;
        it->second->async = true;
        if (++variants_per_shader[Bound::NumberOf(shader)] == 1) {
            DevLog::Count(DevLog::Kind::ComputeShaderBindings); // the shaders the developer dump "vkb bindings" describes
        }
        Compile(jcc, shader, *it->second);
        if (!it->second->ok && (it->second->layout.unsupported_types >> 31) != 0) {
            c_async_unsupported.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!it->second->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        not_built = true;
        return nullptr;
    }
    if (Core::FrameWalk::DebuggerMode() && it->second->info) [[unlikely]] { // The shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDispatch(it->second->info->pgm_hash, it->second->async);
    }
    // Test only: TLG_VKB_TEST_SKIP_ASYNC_HASHES=hex,hex,... skips the async dispatches of those shaders (the picture is wrong)
    static const std::vector<u64> skip_hashes = [] {
        std::vector<u64> out;
        if (const char* e = Core::Diag::Raw("TLG_VKB_TEST_SKIP_ASYNC_HASHES")) {
            for (const char* p = e; *p != 0;) {
                char* end = nullptr;
                const u64 h = std::strtoull(p, &end, 16);
                if (end == p) {
                    break;
                }
                out.push_back(h);
                p = *end == ',' ? end + 1 : end;
            }
        }
        return out;
    }();
    if (!skip_hashes.empty() && it->second->info && std::find(skip_hashes.begin(), skip_hashes.end(), it->second->info->pgm_hash) != skip_hashes.end()) {
        return nullptr;
    }
    if (Core::TestDelay::SkipDispatch(u64{x} * y * z, false, it->second->info ? it->second->info->pgm_hash : 0)) { // K3 kill experiment only (off unless set)
        return nullptr;
    }
    return it->second.get();
}

} // namespace

bool Warm(const Core::Program::StageInfo& info, std::vector<u32> spv) {
    if (std::ranges::find(WideLoopShaders, info.pgm_hash & 0xffffffffull) != WideLoopShaders.end()) {
        (void)WidenGridLoop(spv); // as Compile does
    }
    return static_cast<bool>(Make(Core::Vkb::Device::Instance(), info, spv).pipeline);
}

bool Choose(u64 context, bool async, u32 x, u32 y, u32 z, bool indirect, std::vector<u32>& user_words, Choice& out) {
    user_words.clear();
    std::unique_lock lock{mutex, std::defer_lock};
    bool not_built = false;
    Variant* v = async ? FindAsync(lock, context, x, y, z, not_built) : Find(lock, context, x, y, z, indirect);
    if (v == nullptr) {
        out = {.counters = not_built ? Bound::WriteViewsUsed(Bound::ComputeShader(context, async)) : 0};
        return false;
    }
    if (v->uses.empty()) {
        for (const auto* sources : {&v->buffers, &v->images, &v->samplers}) {
            for (const Source& src : *sources) {
                const Core::Device::Hooks::SlotUse use{static_cast<Core::Device::Hooks::SlotKind>(src.kind), src.slot};
                if (src.cls == Source::Class::Slot && std::ranges::find(v->uses, use) == v->uses.end()) {
                    v->uses.push_back(use);
                }
            }
        }
    }
    const u64 shader = Bound::ComputeShader(context, async);
    if (std::ranges::any_of(v->info->buffers, [](const auto& b) { return b.buffer_type == Core::Program::BufferType::Flatbuf; })) {
        const std::span<const u32> words = UserWords(context, shader, async, *v);
        user_words.assign(words.begin(), words.end());
    }
    out = {.program = {v->key},
           .shader = {.id = {Bound::NumberOf(shader)}, .stage = Core::Device::ShaderStage::Compute, .code = v->code, .code_hash = v->info->pgm_hash},
           .uses = v->uses,
           .counters = Bound::WriteViewsUsed(shader)};
    return true;
}

namespace {
/// The compiled variant in the terms of the device layer
std::unique_ptr<Core::Device::Dispatches::Program> Describe(const Variant& v) {
    namespace D = Core::Device::Dispatches;
    static_assert(sizeof(Core::Device::ShaderInputs) == sizeof(Core::Program::PushData) && Core::Device::ShaderInputs::MostBuffers == Core::Program::NUM_BUFFERS);
    static_assert(offsetof(Core::Device::ShaderInputs, x_scale) == offsetof(Core::Program::PushData, xscale) &&
                  offsetof(Core::Device::ShaderInputs, buffer_offsets) == offsetof(Core::Program::PushData, buf_offsets) &&
                  offsetof(Core::Device::ShaderInputs, motion) == offsetof(Core::Program::PushData, motion_param) &&
                  offsetof(Core::Device::ShaderInputs, scene_size) == offsetof(Core::Program::PushData, scene_size) &&
                  offsetof(Core::Device::ShaderInputs, row) == offsetof(Core::Program::PushData, row_base));
    auto p = std::make_unique<D::Program>();
    p->pipeline = v.pipeline, p->layout = v.pipeline_layout, p->hash = v.info->pgm_hash;
    const auto slot = [](const Source& s) { return Core::Device::SlotUse{static_cast<Core::Device::SlotKind>(s.kind), s.slot}; };
    for (u32 i = 0; i < v.buffers.size(); ++i) {
        const Source& s = v.buffers[i];
        const auto& desc = v.info->buffers[i];
        Core::Device::BufferPlace place{.slot = slot(s), .constants = {s.address, s.size}, .written = desc.is_written};
        if (s.cls == Source::Class::Slot) {
            place.from = Core::Device::From::Slot;
        } else if (s.cls == Source::Class::ProgramConstant) {
            place.from = Core::Device::From::Shader;
        } else if (s.cls == Source::Class::Special) {
            using enum Core::Program::BufferType;
            place.from = desc.buffer_type == GdsBuffer      ? Core::Device::From::Counters
                         : desc.buffer_type == Flatbuf      ? Core::Device::From::UserWords
                         : desc.buffer_type == SharedMemory ? Core::Device::From::SharedMemory
                                                            : Core::Device::From::Nowhere;
        }
        p->buffers.push_back(place);
    }
    for (u32 i = 0; i < v.images.size(); ++i) {
        p->images.push_back({.known = v.images[i].cls == Source::Class::Slot, .slot = slot(v.images[i]), .shape = v.image_types[i], .written = v.info->images[i].is_written});
    }
    for (u32 i = 0; i < v.samplers.size(); ++i) {
        p->samplers.push_back({.known = v.samplers[i].cls == Source::Class::Slot && v.samplers[i].kind == 2, .slot = v.samplers[i].slot, .compare = v.info->samplers[i].is_depth});
    }
    p->windows = v.windows;
    p->group_width = v.group_width;
    p->rate = v.rate;
    p->shared_bytes = v.shared_bytes;
    p->wide_groups = v.grid_x;
    p->async = v.async, p->arrays = v.multi_binding;
    return p;
}
} // namespace

const Core::Device::Dispatches::Program* ProgramOf(Core::Device::ProgramId id) {
    std::scoped_lock lock{mutex};
    const auto it = variants.find(id.value);
    if (it == variants.end() || !it->second->ok) {
        return nullptr;
    }
    if (it->second->handed == nullptr) {
        it->second->handed = Describe(*it->second);
    }
    return it->second->handed.get(); // a variant stays for the whole run
}

namespace {
std::atomic<u64> c_fewer_dispatches{0}, c_fewer_failed{0};
/// NoteConstants: the last particle constants this thread wrote
struct Noted {
    u64 buffer{}, id{}, address{};
    u32 version{}, count{}, first{};
};
thread_local Noted t_noted;
thread_local const GivenConstants* t_given = nullptr;
constexpr u64 MemoryOfBuffer = 0x60, VersionOfBuffer = 0x160, BytesOfBuffer = 0x180; ///< of the game's buffer object: its V#, the number each new memory gets, its size
constexpr u32 ParticleBlockBytes = 0x1f0;
template <class T>
T Read(u64 at) {
    T value;
    std::memcpy(&value, reinterpret_cast<const void*>(at), sizeof(T));
    return value;
}
} // namespace

vk::Pipeline FewerFeathers(u64 program) {
    const int percent = TlgSettings::Get().feather_count.load(std::memory_order_relaxed);
    if (percent >= 100) {
        return {};
    }
    const u32 every = percent >= 50 ? 2 : 3;
    std::scoped_lock lock{mutex};
    const auto it = variants.find(program);
    if (it == variants.end() || !it->second->ok || it->second->plain.empty()) {
        return {};
    }
    Variant& v = *it->second;
    vk::Pipeline& made = v.every[every - 2];
    if (!made && !std::exchange(v.every_tried[every - 2], true)) {
        std::vector<u32> spv = v.plain;
        if (WidenGridLoop(spv, every)) {
            made = Make(*instance, *v.info, spv).pipeline; // (its layout is made of the same bindings as the program's own: they fit each other)
        }
        if (!made) {
            c_fewer_failed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (made) {
        c_fewer_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    return made;
}

void NoteConstants(u64 buffer, u64 source) {
    if (Read<u32>(buffer + BytesOfBuffer) != ParticleBlockBytes) {
        return;
    }
    t_noted = {.buffer = buffer, .id = Bound::NumberOf(buffer), .address = Read<u64>(buffer + MemoryOfBuffer) & 0xff'ffff'ffffull, .version = Read<u32>(buffer + VersionOfBuffer),
               .count = Read<u32>(source + Core::Tracker::RecordCountWord * 4), .first = Read<u32>(source + Core::Tracker::RecordFirstWord * 4)};
}

bool NotedConstants(u64 buffer_id, u64 address, u32& count, u32& first) {
    if (t_given != nullptr) { // (a thread that records for another one)
        count = t_given->count, first = t_given->first;
        return t_given->known;
    }
    if (buffer_id == 0 || t_noted.id != buffer_id || t_noted.address != address || Read<u32>(t_noted.buffer + VersionOfBuffer) != t_noted.version) { // (the id is bound now: its object is there)
        return false;
    }
    count = t_noted.count, first = t_noted.first;
    return true;
}

GivenConstants NotedFor(const Core::Device::Dispatches::Program& program, const Core::Device::StageBindings& stage) {
    GivenConstants out;
    if (!Stream::IsLanternShader(program.hash) || program.buffers.empty() || program.buffers[0].slot.kind != Core::Device::SlotKind::Constant) {
        return out;
    }
    if (const auto* block = Core::Device::At(stage.constants, program.buffers[0].slot.slot); block != nullptr) {
        out.known = NotedConstants(block->buffer.value, block->memory.address, out.count, out.first);
    }
    return out;
}
void GiveConstants(const GivenConstants* constants) {
    t_given = constants;
}
bool FrameDumpArmed() {
    return frame_dump.armed.load(std::memory_order_relaxed);
}

std::vector<std::pair<u64, std::string>> FrameDumpViews(const Core::Device::DispatchState& state) {
    std::vector<std::pair<u64, std::string>> views;
    if (frame_dump.armed.load(std::memory_order_relaxed)) [[unlikely]] {
        std::scoped_lock lock{mutex};
        if (const auto it = variants.find(state.program.value); it != variants.end()) {
            FrameDumpDispatch(StateSlots{state.compute}, *it->second, views);
        }
    }
    return views;
}

void NoteTimed(u64 shader, u64 hash, u32 stamp, u32 x, u32 y, u32 z, bool indirect) {
    std::scoped_lock lock{timed_mutex};
    frame_timed.push_back({Stream::Generation(), shader, hash, stamp, x, y, z, indirect});
}

nlohmann::json GpuTimeReport() {
    std::scoped_lock lock{timed_mutex};
    std::vector<std::pair<u64, ShaderTime>> all(shader_time.begin(), shader_time.end());
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
    nlohmann::json top = nlohmann::json::array();
    const double frames = static_cast<double>(std::max<u64>(Core::Vkb::GraphicsSubmits(), 1));
    for (size_t i = 0; i < all.size() && i < (Core::Vkb::Census::On() ? 200u : 15u); ++i) {
        const ShaderTime& st = all[i].second;
        top.push_back({{"shader_id", all[i].first}, {"pgm_hash", fmt::format("{:#x}", st.pgm_hash)}, {"ms_per_frame", static_cast<double>(st.ns) / 1e6 / frames},
                       {"dispatches", st.count}, {"indirect", st.indirect}, {"us_mean", static_cast<double>(st.ns) / 1e3 / static_cast<double>(st.count)},
                       {"us_max", static_cast<double>(st.max_ns) / 1e3}, {"groups_of_max", fmt::format("{}x{}x{}", st.max_x, st.max_y, st.max_z)}});
    }
    return {{"frames", Core::Vkb::GraphicsSubmits()}, {"timed_submissions", timed_submits}, {"dispatch_ms_per_frame", static_cast<double>(timed_ns) / 1e6 / frames},
            {"worst_submission_ms", static_cast<double>(timed_submit_max_ns) / 1e6}, {"top_shaders", top}};
}

nlohmann::json ArmFrameDump(u32 submits, u32 min_width, u32 max_images) {
    std::scoped_lock lock{frame_dump.mutex};
    frame_dump.from = Core::Vkb::GraphicsSubmits() + 1;
    frame_dump.to = frame_dump.from + std::max(submits, 1u);
    frame_dump.min_width = min_width, frame_dump.max_images = std::max(max_images, 1u);
    frame_dump.images = 0, frame_dump.dispatches = 0;
    frame_dump.seen.clear();
    frame_dump.log.clear();
    frame_dump.armed.store(true, std::memory_order_relaxed);
    return {{"armed_from_submit", frame_dump.from}, {"to_submit", frame_dump.to}, {"min_width", min_width}, {"max_images", frame_dump.max_images},
            {"folder", (Base::PathOf(Base::Folder::Log) / "vkb_image_dump").string()}};
}

void FrameDone() {
    if (!Stream::Ready()) {
        return;
    }
    const std::vector<Stream::Stamps> finished = Stream::FinishedStamps();
    if (finished.empty()) {
        return;
    }
    std::scoped_lock lock{timed_mutex};
    for (const Stream::Stamps& f : finished) {
        u64 ns_total = 0;
        for (const Timed& t : frame_timed) {
            if (t.generation != f.generation || t.begin + 1 >= f.ns.size() || f.ns[t.begin + 1] < f.ns[t.begin]) {
                continue;
            }
            const u64 ns = f.ns[t.begin + 1] - f.ns[t.begin];
            ns_total += ns;
            ShaderTime& st = shader_time[t.shader_id];
            st.pgm_hash = t.pgm_hash;
            st.ns += ns;
            ++st.count;
            st.indirect += t.indirect ? 1 : 0;
            if (ns > st.max_ns) {
                st.max_ns = ns, st.max_x = t.x, st.max_y = t.y, st.max_z = t.z;
            }
        }
        // a submission begun earlier may finish later (several recorders, work sent in the order of the calls): its jobs stay until its own stamps come (64: one without stamps)
        std::erase_if(frame_timed, [&](const Timed& t) { return t.generation == f.generation || t.generation + 64 < f.generation; });
        timed_ns += ns_total;
        timed_submit_max_ns = std::max(timed_submit_max_ns, ns_total);
        ++timed_submits;
    }
}

u64 VariantsWithAWindow() {
    std::scoped_lock lock{mutex};
    u64 n = 0;
    for (const auto& [key, var] : variants) {
        if (var) {
            for (const auto& w : var->windows) {
                if (w.valid) {
                    ++n;
                    break;
                }
            }
        }
    }
    return n;
}

nlohmann::json Report() {
    nlohmann::json skipped = Core::Device::Dispatches::Refusals(); // dispatches the game asked for that were not run
    skipped["not_compiled"] = c_skip_not_compiled.load();
    const u64 compiled = c_compiled.load(), dispatches = c_dispatches.load();
    u64 shaders = 0, most = 0;
    {
        std::scoped_lock lock{mutex};
        shaders = variants_per_shader.size();
        for (const auto& [id, n] : variants_per_shader) {
            most = std::max<u64>(most, n);
        }
    }
    return {{"dispatches", dispatches},
            {"variant_found", c_found.load()},
            {"shaders", shaders},
            {"most_variants_of_one_shader", most},
            {"compiled", compiled},
            {"native_cull", {{"on", true}, {"modules", c_native_cull_modules.load()}, {"dispatches", c_native_cull_dispatches.load()}, {"failed", c_native_cull_failed.load()}, {"fewer_feathers", c_fewer_dispatches.load()}, {"fewer_feathers_failed", c_fewer_failed.load()}}},
            {"failed", c_failed.load()},
            {"failed_unsupported_input_type", c_failed_unsupported_input.load()},
            {"failed_translation", c_failed_translation.load()},
            {"failed_pipeline", c_failed_pipeline.load()},
            {"failed_too_many_bindings", c_too_many_bindings.load()},
            {"compile_ms_mean", compiled ? static_cast<double>(c_compile_ns.load()) / 1e6 / static_cast<double>(compiled) : 0.0},
            {"variant_key_us_mean", dispatches ? static_cast<double>(c_key_ns.load()) / 1e3 / static_cast<double>(dispatches) : 0.0},
            {"no_shader", c_no_shader.load()},
            {"buffers", {{"slot", c_buf_slot.load()}, {"special", c_buf_special.load()}, {"program_constant", c_buf_constant.load()}, {"unmapped", c_buf_unmapped.load()}}},
            {"images", {{"slot", c_img_slot.load()}, {"unmapped", c_img_unmapped.load()}}},
            {"samplers", {{"slot", c_smp_slot.load()}, {"unmapped", c_smp_unmapped.load()}}},
            {"recorded", c_recorded.load()},
            {"recorded_indirect", c_indirect.load()},
            {"write_windows", {{"on", WriteWindowsOn()}, {"narrowed", c_window_narrowed.load()}, {"kept_whole", c_window_whole.load()}, {"empty", c_window_empty.load()}, {"variants_with_a_window", VariantsWithAWindow()}}},
            {"async_census", Core::Vkb::Census::Report()},
            {"async", {{"dispatches", c_async_dispatches.load()}, {"recorded", c_async_recorded.load()}, {"layouts_not_known", c_async_unsupported.load()},
                       {"gds_counter_inits", c_gds_inits.load()}}},
            {"record_us_mean", c_recorded.load() ? static_cast<double>(c_record_ns.load()) / 1e3 / static_cast<double>(c_recorded.load()) : 0.0},
            {"flat_user_data_rebuilt", c_flat_rebuilt.load()},
            {"skipped", std::move(skipped)},
            {"stream", Stream::Report()},
            {"gpu_time", GpuTimeReport()}};
}

} // namespace Core::Vkb::Compute
