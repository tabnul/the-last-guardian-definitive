// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>

#include "arico/device/device.h"
#include "arico/vk/native_vkb_shader_tool.h"
#include "arico/vk/feature_calls.h"
#include "arico/diag/frame_costs.h"
#include "arico/diag/switch_reader.h"
#include "arico/device/draw_state.h"
#include "arico/diag/native_vkb_shader_dump.h"
#include "arico/diag/native_framewalk.h"
#include "arico/diag/native_debug_server.h"
#include "arico/diag/native_c_path.h"
#include "arico/diag/native_marker.h"
#include "arico/vk/native_vkb_graphics.h"
#include "arico/diag/trims.h"
#include "arico/vk/native_vkb_indexed.h"
#include "arico/vk/native_vkb_compute.h"
#include "arico/vk/native_vkb_shader_recipe.h"
#include "arico/vk/native_vkb_shader_store.h"

#include "arico/vk/vk_common.h"

#include <fstream>
#include <algorithm>
#include <cstdlib>
#include <array>
#include <atomic>
#include <bit>
#include <type_traits>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "base/log.h"
#include "platform/settings/tlg_settings.h"
#include <deque>
#include <filesystem>
#include "base/folders.h"
#include "arico/tracker/native_vkb.h"
#include "arico/device/guest_memory.h"
#include "arico/tracker/resource_table.h"
#include "arico/device/native_desc.h"
#include "arico/device/native_device.h"
#include "arico/device/shader_inputs.h"
#include "arico/vk/vk_state_objects.h"
#include "arico/device/shader_env.h"
#include "arico/device/bound_targets.h"
#include "arico/vk/native_vkb_objects.h"
#include "arico/tracker/native_vkb_stream.h"
#include "arico/diag/native_test_delay.h"
#include "arico/vk/native_vkb_util.h"
#include "arico/device/stage_program.h"
#include "arico/device/vertex_layout.h"
#include "arico/device/program_options.h"
#include "arico/device/stage_state.h"
#include "arico/device/stage_key.h"
#include "arico/vk/vk_fixed_state.h"
#include "arico/vk/native_vkb_pipeline.h"
#include "arico/vk/native_vkb_pipeline_warm.h"
#include "arico/vk/vk_convert.h"
#include "arico/vk/vk_draw.h"
#include "arico/vk/vk_sampler.h"
#include "arico/device/stage_settings.h"
#include "arico/vk/vk_shader_module.h"
#include "arico/vk/vk_current.h"
#include "arico/vk/vk_context.h"

extern "C" int runtime_memory_read_backing(uintptr_t address, void* data, uint64_t size);

// debug (race hunt 2026-12-01, TLG_VKB_DEAD_VIEW_CHECK=1): the last draw binding of each view seen by FastRow, for the view destructor's check
namespace Core::Vkb {
namespace {
struct BoundNote {
    u64 view, submit;
    u32 stage_slot, pgm;
};
BoundNote g_bound[1u << 16];
u32 BoundIndex(u64 view) {
    return static_cast<u32>((view >> 4) * 0x9e3779b97f4a7c15ull >> 48);
}
} // namespace
bool BoundInfo(u64 view, u64& submit, u32& stage_slot, u32& pgm) {
    const BoundNote n = g_bound[BoundIndex(view)];
    if (n.view != view) {
        return false;
    }
    submit = n.submit, stage_slot = n.stage_slot, pgm = n.pgm;
    return true;
}
} // namespace Core::Vkb

namespace Core::Vkb::Graphics {

namespace {

namespace Bound = Core::Device::Bound;
using Bound::Mix;
using Util::Source;
using Util::SourceOf;
using Core::Program::HwStage;
using Core::Program::SwStage;

/// One stage of a variant: its program, the user data it was specialized with (kept: the info's spans point into it), its module and its slot map
struct Stage {
    u32 index{};                          ///< 0 vertex, 1 pixel (the engine's stage numbers)
    u64 shader{};                         ///< the shader object it was compiled from
    Core::NativeDraw::UserLayout layout;
    Core::NativeDraw::UserLayout live;    ///< the user data of the current draw (the flat user data buffer only)
    std::vector<vk::ImageViewType> image_types;
    std::vector<std::unique_ptr<Core::Vk::Sampler>> constant_samplers; ///< per sampler: ours from the S# the shader holds as a constant (null: from a slot)
    std::vector<Core::NativeDesc::SamplerDesc> constant_descs; ///< issue 42: per sampler, the constant S#'s description (for a draw's bias / anisotropy)
    std::vector<u32> constant_ids;                             ///< issue 42: per sampler, a session-unique number of the constant S# (0: from a slot), for the per-thread memo
    bool has_flat{};
    std::unique_ptr<Core::Program::StageInfo> info;
    std::span<const u32> code; ///< the program in the game's memory
    Core::Program::RuntimeInfo runtime{};
    Core::Program::RuntimeInfo runtime_in{};   ///< the runtime info and bindings as handed to the translator (the store's inputs: the pipeline
    Core::Program::Bindings start_in{}; ///< warm-up names the list entry of this stage by them)
    vk::ShaderModule module{};
    u64 code_hash{}; ///< of its SPIR-V (PipelineWarm::StageInputs::code)
    std::vector<Source> buffers, images, samplers;
    u32 row_start{}; ///< R2 (record mode): the stage's first entry in the draw's row
};

struct Variant {
    Stage vs, ps;
    bool has_ps{};
    Core::Program::VertexLayout fetch{};
    bool has_fetch{};
    std::vector<Source> attributes; ///< per fetch attribute: the vertex buffer table element it reads (tag kind 5)
    VkbVulkan::Vkb::GraphicsPipelineKey key{};
    std::array<vk::Format, 8> color_formats{}; ///< the pipeline's attachment formats (our views are made in them)
    vk::Format depth_format{};                 ///< our depth image's format (the pipeline's depth format)
    std::unique_ptr<VkbVulkan::Vkb::GraphicsPipeline> pipeline;
    bool ok{};
    bool record{};     ///< R2: compiled in record mode (resources through the global set and the draw's row)
    u32 row_dwords{};  ///< R2: the entries of a draw's row
    u32 first_vertex_register{}; ///< new path (Choose): the vertex shader's register for the first vertex, 0 = it names none
    std::vector<Core::Device::Hooks::SlotUse> vertex_uses, pixel_uses; ///< new path (Choose): the binding places the two shaders read
    bool uses_known{};
    bool hdr_out{};    ///< the engine's HDR output pass (its pixel shader is render device + 0xff8): the upscale point with HDR on (HdrPicture, scene_rules.h)
    std::unique_ptr<Core::Device::Draws::Program> handed; ///< new path (Choose): the same in the draw path's terms
};

std::mutex mutex;
std::unordered_map<u64, std::unique_ptr<Variant>> variants;
std::unordered_map<u64, std::unique_ptr<Variant>> record_variants; ///< R2: the record-mode twin of a variant (same key)
Core::Program::Options profile{};
std::atomic<u64> c_rec_compiled{0}, c_rec_refused{0};
std::array<std::atomic<u64>, 8> c_rec_refused_by{};
constexpr std::array<const char*, 8> RecRefusedNames{"flat_user_data", "written_buffer", "not_indexed_buffer", "bda_or_fault", "image_without_key", "compile", "pipeline", "other"};
const Core::Vk::Context* instance = nullptr;

enum Fail : u32 { FailLayout, FailNoCode, FailTranslation, FailFetch, FailNoDynamicVertexInput, FailPipeline, FailCount };
constexpr std::array<const char*, FailCount> FailNames{"user_data_layout", "no_program", "translation", "fetch_shader", "no_dynamic_vertex_input", "pipeline"};
std::array<std::atomic<u64>, FailCount> c_fail{};
Core::Trims::Tally c_draws{0}, c_by_kind[3]{}, c_no_vs{0}, c_special{0}, c_no_fixed{0}, c_found{0};
std::atomic<u64> c_compiled{0}, c_failed{0}, c_compile_ns{0};
std::atomic<u64> c_depth_only{0}, c_unsupported_layout_bits{0};
std::atomic<u64> c_src[2][3][2]{}; ///< [stage vs/ps][buffers/images/samplers][mapped/unmapped]
std::atomic<u64> c_attr_mapped{0}, c_attr_unmapped{0};
std::atomic<u64> c_skip_not_compiled{0}, c_late_views{0};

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
    return true;
}

/// The variant of the draw: the shaders, the fetch object, the fixed state (cached per state, so its address names it), what the targets say about formats and samples, and the
/// class of every object in the view slots the two shaders use. Only the slots in use are visited, and a bound object's class is remembered per thread.
u64 VariantKey(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState* fixed, bool indirect) {
    u64 h = Mix(0x6a, Bound::NumberOf(vs));
    if (indirect) {
        h = Mix(h, 0x1d00000000ull | Bound::IndirectRegisters(vs));
    }
    h = Mix(h, Bound::NumberOf(ps));
    h = Mix(h, fetch);
    h = Mix(h, Bound::VertexLayout(ctx));
    h = Mix(h, reinterpret_cast<u64>(fixed));
    const auto views = Core::Device::ReadBoundTargets(ctx).color;
    for (u32 slot = 0; slot < 8; ++slot) {
        if (u64 a, b; Core::Device::TargetKey(views[slot], false, a, b)) { // D3: the engine's format and samples
            h = Mix(Mix(Mix(h, slot), a), b);
        }
    }
    if (const u64 dsv = Bound::DepthView(ctx); dsv != 0) {
        if (u64 a, b; Core::Device::TargetKey(dsv, true, a, b)) {
            h = Mix(Mix(h, a), b);
        }
        h = Mix(h, static_cast<u64>(Core::Vkb::ViewFormat(Bound::NumberOf(dsv))));
    }
    for (u32 stage = 0; stage < 2; ++stage) {
        if (const u64 shader = stage == 0 ? vs : ps; shader != 0) {
            Bound::ForEachSlot(Bound::ViewsUsed(shader), [&](u32 slot) { h = Mix(Mix(h, stage << 8 | slot), Bound::ClassOfKnown(Bound::ViewInSlot(ctx, stage, slot))); });
        }
    }
    return h;
}

/// Compiles one stage (mutex held): its user data, program, translation, module and slot map
std::atomic<u32> next_constant_id{1}; ///< issue 42: the session-unique numbers of the shaders' constant S#s (Stage::constant_ids)
bool CompileStage(u64 ctx, u64 shader, u32 stage, u64 code_address, Stage& out, Core::Program::Bindings& binding, bool record = false) {
    const HwStage hw = stage == 0 ? HwStage::Vertex : HwStage::Fragment;
    const SwStage sw = stage == 0 ? SwStage::Vertex : SwStage::Fragment;
    Core::NativeDraw::BuildUserLayout(ctx, stage, shader, false, out.layout);
    if (out.layout.unsupported_types != 0) {
        c_unsupported_layout_bits.fetch_or(out.layout.unsupported_types, std::memory_order_relaxed);
        c_fail[FailLayout].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (code_address == 0 || !IsGuestAddress(code_address)) {
        c_fail[FailNoCode].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const u32* code = reinterpret_cast<const u32*>(code_address);
    const Core::Program::ShaderParams params = Core::Device::StageParams(out.layout.sgpr, code);
    out.code = params.code;
    out.info = std::make_unique<Core::Program::StageInfo>(hw, sw, params);
    out.info->pgm_base = params.Base();
    out.info->indexed = record;          // R2: resources through the global set and the draw's row
    out.info->constant_offsets = record; // (the row layout's two entries behind a read-only guest buffer's slot)
    out.row_start = binding.indexed;
    // the shader store: a stage translated before with the same inputs, in this session or an earlier one; one it lacks is built by the shader
    // tool while this draw waits
    namespace Store = Core::Vkb::ShaderStore;
    out.runtime_in = out.runtime;
    out.start_in = binding;
    const Store::Inputs store_in{.params = params, .runtime = out.runtime_in, .start = binding, .salt = record ? 1u : 0u}; // R2: a record-mode stage is another translation
    Store::Translation stored;
    if (!Store::Find(store_in, stored)) {
        if (!Core::Vkb::ShaderTool::Fetch(store_in, 0, stored)) { // logged and counted there; what needs this stage is left out
            c_fail[FailTranslation].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        Store::NoteBuild(params.hash, static_cast<u32>(hw));
    }
    out.info = std::move(stored.info);
    out.runtime = stored.runtime;
    binding = stored.end;
    const std::vector<u32> spv = std::move(stored.spv);
    { // debug: TLG_VKB_DUMP_SPV=<hashes, hex, comma separated>: each compiled stage of those shaders -> log/vkb_spv/<vs|ps>_<hash>_<n>.spv, its GCN code (.gcn) and user data (.ud)
        static const std::vector<u64> dump_spv = [] {
            std::vector<u64> list;
            if (const char* e = Core::Diag::Raw("TLG_VKB_DUMP_SPV")) {
                for (const char* p = e; *p != 0;) {
                    char* end = nullptr;
                    const u64 h = std::strtoull(p, &end, 16);
                    if (end == p) {
                        break;
                    }
                    list.push_back(h);
                    p = (*end == ',' || *end == '+') ? end + 1 : end;
                }
            }
            return list;
        }();
        if (std::ranges::find(dump_spv, static_cast<u64>(out.info->pgm_hash)) != dump_spv.end()) {
            static std::atomic<u32> dumped{0};
            const auto dir = Base::PathOf(Base::Folder::Log) / "vkb_spv";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const std::string base = (dir / fmt::format("{}_{:08x}_{}_s{}", stage == 0 ? "vs" : "ps", out.info->pgm_hash, dumped.fetch_add(1), Core::Vkb::GraphicsSubmits())).string();
            if (FILE* f = std::fopen((base + ".spv").c_str(), "wb")) {
                std::fwrite(spv.data(), sizeof(u32), spv.size(), f);
                std::fclose(f);
            }
            if (FILE* f = std::fopen((base + ".gcn").c_str(), "wb")) {
                std::fwrite(params.code.data(), sizeof(u32), params.code.size(), f);
                std::fclose(f);
            }
            if (FILE* f = std::fopen((base + ".ud").c_str(), "wb")) {
                std::fwrite(out.layout.sgpr.data(), sizeof(u32), out.layout.sgpr.size(), f);
                std::fclose(f);
            }
        }
    }
    out.module = Core::Vk::CompileSPV(spv, instance->GetDevice());
    out.code_hash = Core::Vkb::PipelineWarm::CodeHash(spv);
    Core::Vkb::ShaderDump::Keep(stage == 0 ? Core::Vkb::ShaderDump::Stage::Vertex : Core::Vkb::ShaderDump::Stage::Pixel, out.info->pgm_hash, spv, params.code);
    // the slot map: the same layout with a tag per slot, flattened by the shader's own table walker
    Core::NativeDraw::UserLayout tagged;
    Core::NativeDraw::BuildUserLayout(ctx, stage, shader, true, tagged);
    const std::span<const u32> real = out.info->user_data;
    out.info->user_data = std::span<const u32>{tagged.sgpr.data(), tagged.sgpr.size()};
    out.info->RefreshFlatBuf();
    const std::vector<u32> flat = out.info->flattened_ud_buf;
    out.info->user_data = real;
    out.info->RefreshFlatBuf();
    const auto count = [&](u32 kind, const Source& s) {
        c_src[stage][kind][s.cls == Source::Class::Unmapped ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
    };
    for (const auto& b : out.info->buffers) {
        Source s = SourceOf(b.sharp_fetch, flat, b.IsSpecial(), b.post_op == Core::Program::SharpFetchPostOp::OffsetByProgramBase);
        if (s.cls == Source::Class::ProgramConstant) {
            const Core::NativeDesc::BufferDesc d = Core::Device::DescribeBuffer(b, *out.info);
            s.address = d.address;
            s.size = d.size;
        }
        out.buffers.push_back(s);
        count(0, s);
    }
    for (const auto& image : out.info->images) {
        out.images.push_back(SourceOf(image.sharp_fetch, flat, false, false));
        count(1, out.images.back());
        out.image_types.push_back(Core::Vk::Convert::ViewType(Core::Device::ViewOf(image, *out.info)));
    }
    for (const auto& b : out.info->buffers) {
        out.has_flat |= b.buffer_type == Core::Program::BufferType::Flatbuf;
    }
    out.index = stage;
    out.shader = shader;
    for (const auto& sampler : out.info->samplers) {
        Source s = SourceOf(sampler.sharp_fetch, flat, false, false);
        std::unique_ptr<Core::Vk::Sampler> constant;
        Core::NativeDesc::SamplerDesc constant_desc{};
        u32 constant_id = 0;
        using Summary = std::remove_cvref_t<decltype(sampler.sharp_fetch)>::Summary;
        if (s.cls == Source::Class::Unmapped && sampler.sharp_fetch.summary == Summary::MultiLoad && sampler.sharp_fetch.load_mask == 0) {
            // the S# is a constant of the shader's code (no table load): our sampler made from it, once
            constant_desc = Core::Device::DescribeSampler(sampler, *out.info);
            constant_id = next_constant_id.fetch_add(1, std::memory_order_relaxed);
            constant = std::make_unique<Core::Vk::Sampler>(*instance, constant_desc, sampler.is_depth);
            s.cls = Source::Class::ProgramConstant;
        }
        out.samplers.push_back(s);
        out.constant_samplers.push_back(std::move(constant));
        out.constant_descs.push_back(constant_desc);
        out.constant_ids.push_back(constant_id);
        count(2, out.samplers.back());
    }
    return true;
}

/// Compiles the variant of the draw (mutex held)
/// R2: can a record-mode stage's resources all be found through the global set and the row (counted by the reason it cannot)
bool RecordEligible(const Stage& st) {
    u32 why = 0;
    if (!RecordEligibleStage(*st.info, &why)) {
        c_rec_refused_by[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void Compile(u64 ctx, u64 vs, u64 ps, u64 fetch_object, const VkbVulkan::FixedState& fixed, Variant& v, bool indirect, bool record = false) {
    v.record = record;
    v.hdr_out = ps != 0 && ps == Core::NativeDraw::HdrOutputShader();
    const u64 t0 = NowNs();
    const u64 vs_gnm = Bound::BinaryOf(vs);
    const u64 ps_gnm = ps != 0 ? Bound::BinaryOf(ps) : 0;
    const Core::ShaderEnv::DrawEnv env = Core::ShaderEnv::ReadDrawEnv(vs_gnm, ps_gnm, fetch_object);
    auto& key = v.key;
    // the targets: depth from the depth view's words, colour from each render target view's words (the PS4 description the engine keeps in its views; stated in the notes)
    const Core::Device::BoundTargets targets = Core::Device::ReadBoundTargets(ctx);
    const Core::Device::DepthTargetFormat depth_desc = Core::Device::ReadDepthTarget(targets.depth);
    const bool db_enabled = fixed.depth_target || fixed.stencil_target;
    key.z_format = depth_desc.z;
    key.stencil_format = depth_desc.stencil;
    if (const u64 dsv = targets.depth; dsv != 0) {
        v.depth_format = Core::Vkb::ViewFormat(Bound::NumberOf(dsv));
    }
    if (v.depth_format != vk::Format::eD32SfloatS8Uint) {
        key.stencil_format = Core::Device::StencilBits::Invalid; // our depth image has no stencil
    }
    if (v.depth_format == vk::Format::eUndefined) {
        key.z_format = Core::Device::DepthBits::Invalid;
    }
    key.depth_clamp_enable = fixed.depth_clamp;
    key.depth_clip_enable = fixed.depth_clip;
    key.negative_one_to_one = fixed.negative_one_to_one;
    key.provoking_first = fixed.provoking_first;
    key.prim_type = fixed.primitive_type;
    key.polygon_mode = fixed.polygon_mode;
    key.logic_op = fixed.logic_op;
    key.logic_op_enable = fixed.logic_op_enabled;
    key.depth_samples = db_enabled && (depth_desc.z != Core::Device::DepthBits::Invalid ||
                                       depth_desc.stencil != Core::Device::StencilBits::Invalid) ? depth_desc.samples : 1;
    key.num_samples = key.depth_samples;
    key.alpha_not_exported = fixed.alpha_not_exported;
    std::array<Core::Device::ColorTargetFormat, 8> colors{};
    std::array<bool, 8> bound{};
    for (u32 cb = 0; cb < 8 && fixed.color_enabled; ++cb) {
        bound[cb] = Core::Device::ReadColorTarget(targets.color[cb], colors[cb]);
        if (!bound[cb]) {
            continue;
        }
        if (fixed.target_write_mask[cb] == 0) {
            continue;
        }
        auto& color_buffer = key.color_buffers[cb];
        color_buffer.data_format = colors[cb].data;
        color_buffer.num_format = colors[cb].number;
        color_buffer.num_conversion = colors[cb].conversion;
        if (env.has_pixel) {
            Core::Device::SetExportFormat(color_buffer, env.pixel.fragment.color_export_format[cb]);
        } else {
            Core::Device::SetNoExport(color_buffer);
        }
        color_buffer.swizzle = colors[cb].swizzle;
        const auto& bc = fixed.blend[cb];
        color_buffer.blend_self_scale = bc.enable && !colors[cb].blend_bypass && (bc.color_op == vk::BlendOp::eMin || bc.color_op == vk::BlendOp::eMax) &&
                                        bc.src_color == vk::BlendFactor::eSrcColor && bc.dst_color == vk::BlendFactor::eDstColor;
    }
    u32 samples = key.num_samples;
    for (u32 cb = 0; cb < 8; ++cb) {
        if (bound[cb]) {
            samples = std::max(samples, colors[cb].samples);
        }
    }
    // the pixel stage first, then the vertex stage, with one binding counter (the pipeline layout walks the stages in that order)
    Core::Program::Bindings binding{};
    v.has_ps = env.has_pixel && ps != 0;
    if (v.has_ps) {
        auto& rt = v.ps.runtime;
        rt.Initialize(HwStage::Fragment, SwStage::Fragment);
        rt.hw.fs.dual_source_blending = fixed.DualSourceBlending();
        for (u32 i = 0; i < Core::Program::MaxColorBuffers; ++i) {
            rt.hw.fs.color_buffers[i] = key.color_buffers[i];
        }
        rt.hw.fs.clip_distance_emulation =
            ((env.has_vertex && Core::Device::GuestClipDistances(env.vertex)) || fixed.user_clip_plane_mask != 0) && profile.needs_clip_distance_emulation;
        Core::Device::ApplyShaderEnv(rt, env, HwStage::Fragment, samples);
        if (!CompileStage(ctx, ps, 1, env.pixel.program.address, v.ps, binding, record)) {
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    } else {
        c_depth_only.fetch_add(1, std::memory_order_relaxed);
    }
    key.mrt_mask = v.has_ps ? v.ps.info->mrt_mask : 0u;
    key.num_color_attachments = std::bit_width(key.mrt_mask);
    {
        auto& rt = v.vs.runtime;
        rt.Initialize(HwStage::Vertex, SwStage::Vertex);
        rt.hw.vs.user_clip_plane_mask = fixed.user_clip_plane_mask;
        rt.hw.vs.emulate_depth_negative_one_to_one = !instance->IsDepthClipControlSupported() && fixed.negative_one_to_one;
        rt.hw.vs.clip_disable = fixed.clip_disabled;
        rt.sw.vs.tess_emulated_primitive =
            fixed.primitive_type == Core::NativePrimitive::Kind::RectList || fixed.primitive_type == Core::NativePrimitive::Kind::QuadList;
        Core::Device::ApplyShaderEnv(rt, env, HwStage::Vertex, samples);
        if (indirect) {
            // V5a: the indirect draw's base vertex and instance come from its arguments (gl_BaseVertex / gl_BaseInstance where the console's user data had them)
            const u32 sgprs = Bound::IndirectRegisters(vs);
            rt.sw.vs.vertex_sgpr_offset = static_cast<u16>(sgprs & 0xffff);
            rt.sw.vs.instance_sgpr_offset = static_cast<u16>(sgprs >> 16);
            rt.sw.vs.is_indirect = true;
        }
        if (!CompileStage(ctx, vs, 0, env.vertex.program.address, v.vs, binding, record)) {
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    // the vertex attributes: which element of the vertex buffer table each reads (the tagged walk of the fetch shader's table)
    if (v.vs.info->has_fetch_shader) {
        if (!Core::Program::VertexLayoutOf(*v.vs.info, v.fetch)) {
            c_fail[FailFetch].fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        v.has_fetch = true;
        Core::NativeDraw::UserLayout tagged;
        Core::NativeDraw::BuildUserLayout(ctx, 0, vs, true, tagged);
        for (const auto& attribute : v.fetch.attributes) {
            Source s;
            const u32 pointer_lo = attribute.sgpr_base < 16 ? tagged.sgpr[attribute.sgpr_base] : 0;
            const u32 pointer_hi = attribute.sgpr_base + 1 < 16 ? tagged.sgpr[attribute.sgpr_base + 1] : 0;
            const u64 table = static_cast<u64>(pointer_hi) << 32 | pointer_lo;
            u32 kind = 0, slot = 0;
            if (table != 0 && Core::NativeDraw::UserLayout::TagOf(*reinterpret_cast<const u32*>(table + attribute.dword_offset * 4ull), kind, slot) && kind == 5) {
                s.cls = Source::Class::Slot;
                s.kind = 5;
                s.slot = static_cast<u16>(slot);
                c_attr_mapped.fetch_add(1, std::memory_order_relaxed);
            } else {
                c_attr_unmapped.fetch_add(1, std::memory_order_relaxed);
            }
            v.attributes.push_back(s);
        }
    }
    if (!instance->IsVertexInputDynamicState()) {
        c_fail[FailNoDynamicVertexInput].fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // the second pass of the key: targets the pixel shader does not write are dropped; blend, write masks, samples
    u8 color_samples = 0;
    for (u32 cb = 0; cb < key.num_color_attachments && fixed.color_enabled; ++cb) {
        const u32 target_mask = fixed.target_write_mask[cb];
        if (!bound[cb] || target_mask == 0) {
            continue;
        }
        if ((key.mrt_mask & (1u << cb)) == 0) {
            std::memset(&key.color_buffers[cb], 0, sizeof(Core::Program::PsColorBuffer));
            continue;
        }
        if (fixed.blend[cb].enable && !colors[cb].blend_bypass) {
            key.blend[cb] = fixed.blend[cb];
        }
        key.write_masks[cb] = vk::ColorComponentFlags{key.color_buffers[cb].swizzle.ApplyMask(target_mask)};
        color_samples = static_cast<u8>(colors[cb].samples);
        key.color_samples[cb] = color_samples;
        key.num_samples = std::max<u8>(key.num_samples, color_samples);
    }
    key.stage_hashes[static_cast<u32>(SwStage::Vertex)] = v.vs.info->pgm_hash;
    key.stage_hashes[static_cast<u32>(SwStage::Fragment)] = v.has_ps ? v.ps.info->pgm_hash : 0;
    // our pipeline
    std::array<const Core::Program::StageInfo*, VkbVulkan::Vkb::MaxShaderStages> infos{};
    std::array<Core::Program::RuntimeInfo, VkbVulkan::Vkb::MaxShaderStages> runtimes{};
    std::array<vk::ShaderModule, VkbVulkan::Vkb::MaxShaderStages> modules{};
    infos[static_cast<u32>(SwStage::Vertex)] = v.vs.info.get();
    runtimes[static_cast<u32>(SwStage::Vertex)] = v.vs.runtime;
    modules[static_cast<u32>(SwStage::Vertex)] = v.vs.module;
    if (v.has_ps) {
        infos[static_cast<u32>(SwStage::Fragment)] = v.ps.info.get();
        runtimes[static_cast<u32>(SwStage::Fragment)] = v.ps.runtime;
        modules[static_cast<u32>(SwStage::Fragment)] = v.ps.module;
    }
    VkbVulkan::Vkb::GraphicsPipeline::SerializationSupport sdata{};
    for (u32 i = 0; i < key.num_color_attachments; ++i) {
        v.color_formats[i] = instance->GetSupportedFormat(Core::Vk::Convert::SurfaceFormat(static_cast<u32>(key.color_buffers[i].data_format), static_cast<u32>(key.color_buffers[i].num_format)),
                                                          vk::FormatFeatureFlagBits2::eColorAttachment);
    }
    if (record) { // R2: every resource of both stages through the global set, or no record twin
        if (!v.attributes.empty()) {
            c_rec_refused_by[7].fetch_add(1, std::memory_order_relaxed);
        }
        if (!v.attributes.empty() || !RecordEligible(v.vs) || (v.has_ps && !RecordEligible(v.ps))) {
            c_rec_refused.fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        v.row_dwords = binding.indexed;
    }
    if (!record) { // (a record-mode twin has the same key: the check counts each key once)
        Core::Vkb::PipelineWarm::Check(key, static_cast<u32>(v.depth_format), {&v.vs.runtime_in, &v.vs.start_in},
                                       v.has_ps ? Core::Vkb::PipelineWarm::StageInputs{&v.ps.runtime_in, &v.ps.start_in} : Core::Vkb::PipelineWarm::StageInputs{}); // is this pipeline among the list's converted keys
    }
    // the warm-up's own pipeline of this key and these stages, when it has it (no second driver make); a pipeline with vertex attributes baked
    // in (no dynamic vertex input) is not the warm-up's
    const u64 ready = (v.has_fetch && !instance->IsVertexInputDynamicState())
                          ? 0
                          : Core::Vkb::PipelineWarm::Take(key, static_cast<u32>(v.depth_format), record, {&v.vs.runtime_in, &v.vs.start_in, v.vs.code_hash},
                                                          v.has_ps ? Core::Vkb::PipelineWarm::StageInputs{&v.ps.runtime_in, &v.ps.start_in, v.ps.code_hash}
                                                                   : Core::Vkb::PipelineWarm::StageInputs{});
    const u64 make_t0 = Core::Vkb::ShaderStore::BuildStatsOn() ? NowNs() : 0; // TLG_SHADER_BUILD_STATS: the driver's make
    std::optional<Core::FrameCosts::Timer> timer;
    if (ready == 0) {
        timer.emplace(Core::FrameCosts::Kind::GraphicsPipeline);
    }
    v.pipeline = std::make_unique<VkbVulkan::Vkb::GraphicsPipeline>(*instance, key, vk::PipelineCache{Core::Vkb::PipelineWarm::Cache()},
                                                             std::span<const Core::Program::StageInfo*, VkbVulkan::Vkb::MaxShaderStages>{infos},
                                                             std::span<const Core::Program::RuntimeInfo, VkbVulkan::Vkb::MaxShaderStages>{runtimes}, v.has_fetch ? &v.fetch : nullptr,
                                                             std::span<const vk::ShaderModule>{modules}, sdata, false, v.depth_format,
                                                             record ? Core::Vkb::Indexed::Layout() : vk::DescriptorSetLayout{},
                                                             vk::Pipeline{reinterpret_cast<VkPipeline>(ready)});
    timer.reset();
    if (make_t0 != 0) {
        Core::Vkb::ShaderStore::NotePipeline(record, static_cast<u32>((NowNs() - make_t0) / 1000));
    }
    if (ready == 0 && v.pipeline->Handle() && !(v.has_fetch && !instance->IsVertexInputDynamicState()) &&
        Core::Vkb::PipelineWarm::Give(key, static_cast<u32>(v.depth_format), record, {&v.vs.runtime_in, &v.vs.start_in, v.vs.code_hash},
                                      v.has_ps ? Core::Vkb::PipelineWarm::StageInputs{&v.ps.runtime_in, &v.ps.start_in, v.ps.code_hash} : Core::Vkb::PipelineWarm::StageInputs{},
                                      reinterpret_cast<u64>(static_cast<VkPipeline>(v.pipeline->Handle())))) {
        v.pipeline->MarkShared(); // the next variant of this pipeline gets the same handle
    }
    if (!v.pipeline->Handle()) {
        c_fail[FailPipeline].fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.ok = true;
    c_compiled.fetch_add(1, std::memory_order_relaxed);
    if (record) {
        c_rec_compiled.fetch_add(1, std::memory_order_relaxed);
    }
    Core::Vkb::FrameNote(fmt::format("new graphics variant: vs {:#x} ps {:#x} colors {} depth {}", v.vs.info ? v.vs.info->pgm_hash : 0ull,
                                     v.has_ps && v.ps.info ? v.ps.info->pgm_hash : 0ull, key.num_color_attachments, v.depth_format != vk::Format::eUndefined ? 1 : 0));
    c_compile_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

bool TimesOn() { static const bool on = Core::Diag::On("TLG_VKB_TIMES", false, Core::Diag::Off::NotOne); return on; }

} // namespace

/// the per-thread pipeline cache of record-mode draws. Its key holds every context word the fixed state and the variant key read
/// in a cascade pass (shaders, input layout, state objects, depth target, viewport, the batch's views, the material and its render object), so a hit is exactly the slow
/// path's answer; TLG_VKB_R7_VERIFY=1 computes the slow path too and counts disagreements.
Core::Trims::Tally c_pipe_hits{0}, c_pipe_misses{0};
std::atomic<u64> c_pipe_verify{0}, c_pipe_verify_diff{0};
std::atomic<u64> c_variant_find_ns{0};
void FlushBatch() {
    Core::Device::Draws::Flush();
}
/// Can we make this draw at all: a vertex shader, a pixel shader or none, and no other stage (counted)
bool Drawable(u64 ctx, u64 vs, u64 ps) {
    if (vs == 0 || !IsHeapPointer(vs) || Bound::BinaryOf(vs) == 0 || (ps != 0 && (!IsHeapPointer(ps) || Bound::BinaryOf(ps) == 0))) {
        c_no_vs.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // a vertex shader variant, a hull / domain or geometry stage, a dispatch draw: the pipeline is vertex plus pixel only (counted)
    if (Bound::OtherStages(ctx, vs)) {
        c_special.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return true;
}
/// The pipeline of a draw, compiled at its first use; null: it does not compile (counted). The caller holds `mutex`; `since`: when it began to wait for it (TLG_VKB_TIMES)
Variant* VariantOf(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState& fixed, u64 key, u32 kind, u64 since) {
    auto [it, fresh] = variants.try_emplace(key);
    if (TimesOn()) {
        c_variant_find_ns.fetch_add(NowNs() - since, std::memory_order_relaxed);
    }
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        it->second = std::make_unique<Variant>();
        Compile(ctx, vs, ps, fetch, fixed, *it->second, kind == 2);
    }
    if (!it->second->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    return it->second.get();
}
/// Does a draw of this kind go through the record-mode twin of its pipeline when there is one
bool TwinWanted(u32 kind) {
    return (kind == 0 || kind == 2) && Core::Vkb::Indexed::On();
}
/// The twin, compiled at its first use; null: this pipeline has none. The caller holds `mutex`
Variant* RecordVariantOf(u64 ctx, u64 vs, u64 ps, u64 fetch, const VkbVulkan::FixedState& fixed, u64 key, u32 kind) {
    auto [it, fresh] = record_variants.try_emplace(key);
    if (fresh) {
        it->second = std::make_unique<Variant>();
        Compile(ctx, vs, ps, fetch, fixed, *it->second, kind == 2, true);
    }
    return it->second->ok ? it->second.get() : nullptr;
}

namespace {
/// The flat user data of a shader, rebuilt from what the game has bound right now
std::span<const u32> UserWords(u64 ctx, Stage& st) {
    Core::NativeDraw::BuildUserLayout(ctx, st.index, st.shader, false, st.live);
    st.info->user_data = std::span<const u32>{st.live.sgpr.data(), st.live.sgpr.size()};
    st.info->RefreshFlatBuf();
    return st.info->flattened_ud_buf;
}
/// The texture slots the pixel shader uses, by its own table
std::vector<u32> PixelTextureSlots(u64 shader) {
    std::vector<u32> slots;
    Bound::ForEachSlot(Bound::ViewsUsed(shader), [&](u32 slot) { slots.push_back(slot); });
    return slots;
}
/// The target views of a draw that were made without a call of ours are announced before the draw names them. A target set this thread has just checked is not checked again,
/// unless a view went since.
/// Returns whether the formats of all of them were known already.
bool NoteLateViews(u64 ctx, u32 colors) {
    struct Checked {
        u64 epoch = ~0ull;
        std::array<u64, 9> ids{};
    };
    static thread_local Checked checked;
    const auto views = Core::Device::ReadBoundTargets(ctx).color;
    const u64 depth = Bound::DepthView(ctx);
    Checked now{.epoch = Core::Vkb::ViewEpoch(), .ids = {}};
    for (u32 i = 0; i < 9; ++i) {
        const u64 view = i == 8 ? depth : i < colors ? views[i] : 0;
        now.ids[i] = Bound::NumberOf(view);
    }
    if (now.epoch == checked.epoch && now.ids == checked.ids) {
        return true;
    }
    bool known = true;
    for (u32 i = 0; i < 9; ++i) {
        if (now.ids[i] == 0 || Core::Vkb::ViewFormat(now.ids[i]) != vk::Format::eUndefined) {
            continue;
        }
        const u64 view = i == 8 ? depth : views[i];
        Core::NativeDevice::NoteView(i == 8 ? Core::NativeDevice::Kind::DepthStencilView : Core::NativeDevice::Kind::RenderTargetView, view, Bound::DescriptionOf(view));
        c_late_views.fetch_add(1, std::memory_order_relaxed);
        now.epoch = ~0ull; // noted just now: the next draw checks again
        known = false;
    }
    checked = now;
    return known;
}
void AddUse(std::vector<Core::Device::Hooks::SlotUse>& uses, Core::Device::Hooks::SlotUse use) {
    if (std::ranges::find(uses, use) == uses.end()) {
        uses.push_back(use);
    }
}
void AddUses(const Stage& st, std::vector<Core::Device::Hooks::SlotUse>& uses) {
    for (const auto* sources : {&st.buffers, &st.images, &st.samplers}) {
        for (const Source& src : *sources) {
            if (src.cls == Source::Class::Slot) {
                AddUse(uses, {static_cast<Core::Device::Hooks::SlotKind>(src.kind), static_cast<u16>(src.slot)});
            }
        }
    }
}
Core::Device::ShaderDescription Describe(const Stage& st, u64 shader, Core::Device::ShaderStage stage) {
    return {.id = {Bound::NumberOf(shader)}, .stage = stage, .code = st.code, .code_hash = st.info->pgm_hash};
}
/// The compiled pair of shaders in the terms of the draw path. The caller holds `mutex` and has set the first vertex register.
std::unique_ptr<Core::Device::Draws::Program> TypedProgram(const Variant& v) {
    using Core::Device::From;
    const auto slot_of = [](const Source& s) { return Core::Device::SlotUse{static_cast<Core::Device::SlotKind>(s.kind), s.slot}; };
    const auto describe = [&](const Stage& st, Core::Device::Draws::Stage& out) {
        out.hash = st.info->pgm_hash;
        out.row_start = st.row_start;
        for (u32 i = 0; i < st.buffers.size(); ++i) {
            const Source& s = st.buffers[i];
            const auto& desc = st.info->buffers[i];
            Core::Device::BufferPlace place{.slot = slot_of(s), .constants = {s.address, s.size}, .written = desc.is_written};
            if (s.cls == Source::Class::Slot) {
                place.from = From::Slot;
            } else if (s.cls == Source::Class::ProgramConstant) {
                place.from = From::Shader;
            } else if (s.cls == Source::Class::Special) {
                using enum Core::Program::BufferType;
                place.from = desc.buffer_type == GdsBuffer ? From::Counters : desc.buffer_type == Flatbuf ? From::UserWords : desc.buffer_type == ClipPlanes ? From::Empty : From::Nowhere;
            }
            out.buffers.push_back(place);
        }
        for (u32 i = 0; i < st.images.size(); ++i) {
            out.images.push_back({.known = st.images[i].cls == Source::Class::Slot, .slot = slot_of(st.images[i]), .shape = st.image_types[i],
                                  .written = st.info->images[i].is_written, .array_key = st.info->images[i].array_key});
        }
        for (u32 i = 0; i < st.samplers.size(); ++i) {
            const bool constant = st.constant_ids[i] != 0;
            out.samplers.push_back({.known = constant || (st.samplers[i].cls == Source::Class::Slot && st.samplers[i].kind == 2), .slot = st.samplers[i].slot,
                                    .compare = st.info->samplers[i].is_depth, .constant = constant ? &st.constant_descs[i] : nullptr});
        }
    };
    auto p = std::make_unique<Core::Device::Draws::Program>();
    p->pipeline = v.pipeline->Handle(), p->layout = v.pipeline->GetLayout(), p->set_layout = v.pipeline->GetDescriptorSetLayout();
    p->push_descriptors = v.pipeline->UsesPushDescriptors();
    describe(v.vs, p->vertex);
    p->has_pixel = v.has_ps;
    if (v.has_ps) {
        describe(v.ps, p->pixel);
    }
    using InstanceIdType = Core::Program::VertexAttribute::InstanceIdType;
    for (u32 i = 0; i < v.attributes.size(); ++i) {
        const auto& attribute = v.fetch.attributes[i];
        const auto step = attribute.GetStepRate();
        p->inputs.push_back({.known = v.attributes[i].cls == Source::Class::Slot, .element = v.attributes[i].slot, .offset = attribute.inst_offset,
                             .format = attribute.data_format != 0 ? Core::Vk::Convert::SurfaceFormat(attribute.data_format, attribute.num_format)
                                                                  : vk::Format::eUndefined,
                             .rate = step == InstanceIdType::None ? vk::VertexInputRate::eVertex : vk::VertexInputRate::eInstance,
                             .divisor = step == InstanceIdType::OverStepRate0   ? v.vs.runtime.sw.vs.step_rate_0
                                        : step == InstanceIdType::OverStepRate1 ? v.vs.runtime.sw.vs.step_rate_1
                                                                                : 1});
    }
    p->color_formats = v.color_formats;
    p->color_count = v.key.num_color_attachments, p->color_mask = v.key.mrt_mask, p->write_masks = v.key.write_masks;
    p->depth = v.key.z_format != Core::Device::DepthBits::Invalid;
    p->stencil = v.key.stencil_format != Core::Device::StencilBits::Invalid;
    p->card_adds_first_vertex = v.first_vertex_register == 0 || (v.has_fetch && v.fetch.vertex_offset_sgpr != -1);
    p->rows = v.record, p->row_words = v.row_dwords, p->hdr_output = v.hdr_out;
    return p;
}
/// The answers of Choose per thread, by every word of the context the answer depends on (Bound::ReadDrawWords) and the numbers of the bound targets,
/// because the words have the targets' addresses only. The depth passes are drawn by several threads at once: a hit needs no lock.
struct ChoiceSlot {
    u64 hash{}, targets{};
    Bound::DrawWords words{};
    u32 colors{};
    bool filled{};
    Choice choice;
};
u64 TargetIds(u64 ctx) {
    u64 h = 0xcbf29ce484222325ull;
    for (const u64 view : Core::Device::ReadBoundTargets(ctx).color) {
        h = (h ^ Bound::NumberOf(view)) * 0x100000001b3ull;
    }
    return h;
}
} // namespace

bool Choose(u64 ctx, u32 kind, std::vector<u32>& vertex_words, std::vector<u32>& pixel_words, Choice& out) {
    c_draws.fetch_add(1, std::memory_order_relaxed);
    c_by_kind[std::min<u32>(kind, 2)].fetch_add(1, std::memory_order_relaxed);
    vertex_words.clear();
    pixel_words.clear();
    const Bound::DrawShaders shaders = Bound::ReadDrawShaders(ctx);
    const u64 vs = shaders.vertex, ps = shaders.pixel;
    if (!Drawable(ctx, vs, ps)) {
        return false;
    }
    static thread_local const auto answers = std::make_unique<std::array<ChoiceSlot, 4096>>();
    Bound::DrawWords words{};
    Bound::ReadDrawWords(ctx, kind, shaders, words);
    const u64 targets = TargetIds(ctx);
    u64 hash = 0xcbf29ce484222325ull;
    for (const u64 w : words) {
        hash = (hash ^ w) * 0x100000001b3ull;
    }
    ChoiceSlot& slot = (*answers)[static_cast<u32>(hash >> 52) & 4095];
    if (slot.filled && slot.hash == hash && slot.targets == targets && slot.words == words && Ready()) {
        c_pipe_hits.fetch_add(1, std::memory_order_relaxed);
        static const bool verify = Core::Diag::On("TLG_VKB_R7_VERIFY", false, Core::Diag::Off::NotOne);
        if (verify) {
            const VkbVulkan::FixedState* f = Core::Vk::FixedStateOf(ctx);
            const u64 k = f != nullptr ? VariantKey(ctx, vs, ps, Core::NativeDraw::FetchObjectOf(ctx, vs), f, kind == 2) : 0;
            c_pipe_verify.fetch_add(1, std::memory_order_relaxed);
            if (reinterpret_cast<u64>(f) != slot.choice.program.state || k != slot.choice.program.value) {
                c_pipe_verify_diff.fetch_add(1, std::memory_order_relaxed);
            }
        }
        out = slot.choice;
        NoteLateViews(ctx, slot.colors);
        return true;
    }
    c_pipe_misses.fetch_add(1, std::memory_order_relaxed);
    const VkbVulkan::FixedState* fixed = Core::Vk::FixedStateOf(ctx);
    if (fixed == nullptr) {
        c_no_fixed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const u64 fetch = Core::NativeDraw::FetchObjectOf(ctx, vs);
    const u64 key = VariantKey(ctx, vs, ps, fetch, fixed, kind == 2);
    u32 colors = 0;
    bool keep = false;
    {
        const u64 since = TimesOn() ? NowNs() : 0;
        std::scoped_lock lock{mutex};
        if (!Ready()) {
            return false;
        }
        Variant* const v = VariantOf(ctx, vs, ps, fetch, *fixed, key, kind, since);
        if (v == nullptr) {
            return false;
        }
        if (!v->uses_known) {
            v->uses_known = true;
            v->first_vertex_register = Bound::FirstVertexRegister(vs);
            AddUses(v->vs, v->vertex_uses);
            if (v->has_ps) {
                AddUses(v->ps, v->pixel_uses);
                for (const u32 slot : PixelTextureSlots(ps)) { // the depth test for decals and lights looks at every texture the shader names
                    AddUse(v->pixel_uses, {Core::Device::Hooks::SlotKind::View, static_cast<u16>(slot)});
                }
            }
        }
        if (v->handed == nullptr) {
            v->handed = TypedProgram(*v);
        }
        u64 fast = 0;
        if (TwinWanted(kind)) {
            if (Variant* const twin = RecordVariantOf(ctx, vs, ps, fetch, *fixed, key, kind); twin != nullptr) {
                twin->first_vertex_register = v->first_vertex_register;
                if (twin->handed == nullptr) {
                    twin->handed = TypedProgram(*twin);
                }
                fast = reinterpret_cast<u64>(twin);
            }
        }
        if (v->vs.has_flat) {
            const std::span<const u32> words = UserWords(ctx, v->vs);
            vertex_words.assign(words.begin(), words.end());
        }
        if (v->has_ps && v->ps.has_flat) {
            const std::span<const u32> words = UserWords(ctx, v->ps);
            pixel_words.assign(words.begin(), words.end());
        }
        colors = v->key.num_color_attachments;
        out = {.program = {.value = key, .state = reinterpret_cast<u64>(fixed), .fast = fast},
               .vertex = Describe(v->vs, vs, Core::Device::ShaderStage::Vertex),
               .pixel = v->has_ps ? Describe(v->ps, ps, Core::Device::ShaderStage::Pixel) : Core::Device::ShaderDescription{},
               .has_pixel = v->has_ps,
               .has_vertex_inputs = !v->attributes.empty(),
               .vertex_uses = v->vertex_uses,
               .pixel_uses = v->pixel_uses};
        keep = !v->vs.has_flat && !(v->has_ps && v->ps.has_flat); // user words are read at every draw, under the lock
    }
    // (the program's key holds the formats of the targets: an answer from before a view was noted is not the next draw's answer)
    if (NoteLateViews(ctx, colors) && keep) {
        slot = {.hash = hash, .targets = targets, .words = words, .colors = colors, .filled = true, .choice = out};
    }
    return true;
}

const Core::Device::Draws::Program* ProgramOf(Core::Device::ProgramId id) {
    struct Remembered {
        u64 id{};
        const Core::Device::Draws::Program* program{};
    };
    thread_local std::array<Remembered, 2048> memo; // a variant stays for the whole run
    Remembered& known = memo[(id.value * 0x9E3779B97F4A7C15ull) >> 53];
    if (known.program == nullptr || known.id != id.value) {
        std::scoped_lock lock{mutex};
        const auto it = variants.find(id.value);
        if (it == variants.end() || !it->second->ok || it->second->handed == nullptr) {
            return nullptr;
        }
        known = {id.value, it->second->handed.get()};
    }
    return known.program;
}
const Core::Device::Draws::Program* RowProgramOf(Core::Device::ProgramId id) {
    return id.fast != 0 ? reinterpret_cast<const Variant*>(id.fast)->handed.get() : nullptr; // Choose made it before it handed the number out
}

nlohmann::json Report() {
    nlohmann::json skipped = Core::Device::Draws::Refusals(); // draws the game asked for that are not in the picture
    skipped["not_compiled"] = c_skip_not_compiled.load();
    const u64 compiled = c_compiled.load(), draws = c_draws.load();
    nlohmann::json fails = nlohmann::json::object();
    for (u32 i = 0; i < FailCount; ++i) {
        fails[FailNames[i]] = c_fail[i].load();
    }
    const auto src = [&](u32 stage) {
        return nlohmann::json{{"buffers", {c_src[stage][0][0].load(), c_src[stage][0][1].load()}},
                              {"images", {c_src[stage][1][0].load(), c_src[stage][1][1].load()}},
                              {"samplers", {c_src[stage][2][0].load(), c_src[stage][2][1].load()}}};
    };
    nlohmann::json record_refused = nlohmann::json::object();
    for (u32 i = 0; i < RecRefusedNames.size(); ++i) {
        record_refused[RecRefusedNames[i]] = c_rec_refused_by[i].load();
    }
    nlohmann::json report = {{"draws", draws},
            {"record", {{"compiled", c_rec_compiled.load()}, {"refused", c_rec_refused.load()}, {"refused_by", record_refused}}},
            {"by_kind_indexed_auto_indirect", {c_by_kind[0].load(), c_by_kind[1].load(), c_by_kind[2].load()}},
            {"choice_hits_misses_verified_different", {c_pipe_hits.load(), c_pipe_misses.load(), c_pipe_verify.load(), c_pipe_verify_diff.load()}},
            {"no_vertex_shader", c_no_vs.load()},
            {"special_pipeline", c_special.load()},
            {"no_fixed_state", c_no_fixed.load()},
            {"variant_found", c_found.load()},
            {"variants", compiled + c_failed.load()},
            {"compiled", compiled},
            {"failed", c_failed.load()},
            {"failed_by", fails},
            {"skipped", std::move(skipped)},
            {"unsupported_layout_type_bits", fmt::format("{:#x}", c_unsupported_layout_bits.load())},
            {"depth_only_variants", c_depth_only.load()},
            {"compile_ms_mean", compiled ? static_cast<double>(c_compile_ns.load()) / 1e6 / static_cast<double>(compiled) : 0.0},
            {"shader_store", Core::Vkb::ShaderStore::Report()}, // graphics and compute stages
            {"shader_recipes", Core::Vkb::ShaderRecipe::Report()}, // TLG_VKB_SHADER_RECIPES
            {"shader_tool", Core::Vkb::ShaderTool::Report()},
            {"slot_map_mapped_unmapped", {{"vertex", src(0)}, {"pixel", src(1)}}},
            {"vertex_attributes_mapped_unmapped", {c_attr_mapped.load(), c_attr_unmapped.load()}},
            {"d3_targets_engine_unmapped", Core::Device::TargetFormatCounts()},
            {"variant_find_us_mean", draws ? static_cast<double>(c_variant_find_ns.load()) / 1e3 / static_cast<double>(draws) : 0.0},
            {"views_noted_at_first_use", c_late_views.load()}};
    Core::Vk::AddReportParts(report);
    return report;
}

bool RecordEligibleStage(const Core::Program::StageInfo& info, u32* why) {
    using BT = Core::Program::BufferType;
    const auto refuse = [why](u32 reason) {
        if (why != nullptr) {
            *why = reason;
        }
        return false;
    };
    for (const auto& b : info.buffers) {
        if (b.buffer_type == BT::Flatbuf) {
            return refuse(0);
        }
        if (b.buffer_type == BT::BdaPagetable || b.buffer_type == BT::FaultBuffer) {
            return refuse(3);
        }
        if (!Core::Program::Indexed::IsIndexedBufferType(b.buffer_type)) {
            return refuse(2);
        }
        if (b.buffer_type == BT::Guest && b.is_written) {
            return refuse(1);
        }
        if (b.buffer_type == BT::SharedMemory) {
            return refuse(7);
        }
    }
    for (const auto& image : info.images) {
        if (!Core::Program::Indexed::IsIndexedImage(image) || image.mip_fallback_mode == Core::Program::MipStorageFallbackMode::DynamicIndex) {
            return refuse(4);
        }
    }
    return true;
}

} // namespace Core::Vkb::Graphics
