// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef _WIN32
#include <windows.h>
#else
#include <ctime>
#endif

#include "native/trims.h"
#include "native/native_vkb_aa.h"
#include "native/native_vkb_shader_dump.h"
#include "native/native_framewalk.h"
#include "native/native_debug_server.h"
#include "native/native_marker.h"
#include "native/native_vkb_compute.h"
#include "native/native_vkb_shader_recipe.h"
#include "native/native_vkb_shader_store.h"
#include "native/native_device.h"

#include "native/shadps4/video_core/renderer_vulkan/vk_common.h"

#include <immintrin.h>
#include <algorithm>
#include <bit>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <filesystem>
#include <mutex>
#include <deque>
#include <map>
#include <set>
#include <unordered_set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <boost/container/small_vector.hpp>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/thread.h"
#include "tlg_settings.h"
#include "native/shadps4/core/guest_heap.h"
#include "native/native_dispatch_inputs.h"
#include "native/native_draw.h"
#include "native/native_guest.h"
#include "native/native_desc.h"
#include "native/native_vkb.h"
#include "native/vkb_core/vkb_device.h"
#include "native/native_vkb_write_window.h"
#include "native/native_vkb_objects.h"
#include "native/native_vkb_stream.h"
#include "native/native_answer_trace.h"
#include "native/native_test_delay.h"
#include "native/native_vkb_util.h"
#include "native/shadps4/shader_recompiler/backend/bindings.h"
#include "native/shadps4/shader_recompiler/backend/spirv/emit_spirv.h"
#include "native/shadps4/shader_recompiler/info.h"
#include "native/shadps4/shader_recompiler/profile.h"
#include "native/shadps4/shader_recompiler/recompiler.h"
#include "native/shadps4/shader_recompiler/runtime_info.h"
#include "native/shadps4/video_core/amdgpu/regs_shader.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_host_import.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_instance.h"
#include "native/native_vkb_side_census.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_shader_boundary.h"
#include "native/shadps4/video_core/renderer_vulkan/vk_shader_util.h"


namespace Core::Vkb::Compute {

namespace {

using Util::Mix;
using Util::ObjectClass;
using Util::Rd;
using Util::Source;
using Util::SourceOf;

struct Variant {
    VkbAmdGpu::ComputeProgram program{};
    Core::NativeDraw::UserLayout layout; ///< the user data the module was specialized with (kept: the info's spans point into it)
    std::unique_ptr<VkbShader::Info> info;
    vk::ShaderModule module{};
    vk::DescriptorSetLayout set_layout{};
    vk::PipelineLayout pipeline_layout{};
    vk::Pipeline pipeline{};
    std::vector<Source> buffers, images, samplers;
    std::vector<vk::ImageViewType> image_types; ///< the view type the module declares for each image
    Core::NativeDraw::UserLayout live;            ///< the user data of the current dispatch (the flat user data buffer only)
    bool has_flat{}, multi_binding{};
    bool async{}; ///< compiled for the async compute context
    bool ok{};
    u32 grid_x{0}; ///< native replacement module (research section 13): the game's 1x1x1 dispatch runs as grid_x groups (0: as the game asks)
    std::vector<u32> wide_plain;        ///< the module before the loop was widened, for FeatherPipeline
    std::array<vk::Pipeline, 2> every{}; ///< the same program for every 2nd and every 3rd item (FeatherPipeline, made when first asked for)
    std::array<bool, 2> every_tried{};
    /// Trims::FlatDirect: the words of the flat user data the shader reads and the descriptor word each one is; `flat_direct`: they are all of that kind
    struct FlatWord {
        u16 at{}, slot{};
        u8 kind{}, word{};
    };
    std::vector<FlatWord> flat_words;
    bool flat_direct{};
    bool footprint{}; ///< a particle shader whose touched records are read from its inputs (Record, "lantern waits")
    std::vector<Core::Vkb::WriteWindow::Window> windows; ///< R5 (note 38): per buffer binding, the range one dispatch can write
};

/// R5 (note 38): `TLG_VKB_WRITE_WINDOWS=1`: a written buffer binding with a proved write window is tracked by that range, not the whole binding
bool WriteWindowsOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_WRITE_WINDOWS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
std::atomic<u64> c_window_narrowed{0}, c_window_whole{0}, c_window_empty{0};

/// Wide loops (research section 35; replaces the decompiled module of section 13, removed 2026-11-21): some game compute shaders run as one workgroup that walks a
/// list with a loop "i = global id; i += workgroup size". Our recompiled module is patched at run time (nothing of the game ships): the step becomes the whole
/// grid (workgroup size * groups), and the backend dispatches the game's 1x1x1 as WideGrid groups. Each item is still visited once.
/// Default on since 2026-11-28 (owner picture check OK); TLG_VKB_WIDE_CULL=0 runs the game's loop as it is.
bool NativeCullOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_WIDE_CULL"); return e == nullptr || e[0] != '0'; }();
    return on;
}
constexpr u32 WideGrid = 64;
constexpr std::array<u64, 1> WideLoopShaders{0xa3c4525b}; ///< the culling loop (research sections 12, 30-34)
std::atomic<u64> c_native_cull_modules{0}, c_native_cull_dispatches{0}, c_native_cull_failed{0};

/// The SPIR-V patch: exactly one loop counter `phi = OpIAdd(phi, local size x)` that starts at `workgroup id x * local size x + ...` (our recompiler's global
/// thread id): its step becomes local size x * the grid's groups. Anything else leaves the module as it is (false).
/// `every` > 1 (the setting feather_count): start and step are that many times as large, so the loop visits only every second, third ... item, always the same ones.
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
std::unique_ptr<VkbShader::Pools> pools;
VkbShader::Profile profile{};
const VkbVulkan::Instance* instance = nullptr;

std::atomic<u64> c_dispatches{0}, c_found{0}, c_compiled{0}, c_failed{0}, c_failed_unsupported_input{0}, c_failed_translation{0}, c_failed_pipeline{0},
    c_too_many_bindings{0}, c_compile_ns{0}, c_no_shader{0}, c_key_ns{0};
std::atomic<u64> c_async_dispatches{0}, c_async_recorded{0}, c_async_unsupported{0}, c_gds_inits{0};
std::atomic<u64> c_recorded{0}, c_indirect{0}, c_skip_not_compiled{0}, c_skip_multi_binding{0}, c_skip_buffer{0}, c_skip_image{0}, c_skip_image_type{0}, c_skip_sampler{0},
    c_skip_indirect_args{0}, c_skip_shared_memory{0}, c_skip_special{0}, c_flat_rebuilt{0}, c_record_ns{0};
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

/// note 60: the record and key timers only with TLG_VKB_TIMES=1 (a clock read per dispatch costs about 3 % of the render thread)
bool DispatchTimesOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_TIMES"); return e != nullptr && e[0] == '1'; }();
    return on;
}
u64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// The variant of the bound compute shader: the shader's id and the class of every object in the slots its usage table names
u64 VariantKey(u64 ctx, u64 shader) {
    u64 h = Mix(0x7c, Rd<u64>(shader, 0x10));
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u32 count = Rd<u8>(gnm, 3);
    constexpr u32 Stage = 5;
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + 0x28 + i * 4;
        const u32 type = Rd<u8>(e, 0);
        const u32 slot = Rd<u8>(e, 1);
        switch (type) {
        case 0: h = Mix(h, ObjectClass(Rd<u64>(ctx, 0x580 + Stage * 0x400 + slot * 8))); break;
        case 4: h = Mix(h, ObjectClass(Rd<u64>(ctx, 0x2098 + slot * 8))); break;
        case 19:
            // note 67: only the slots the shader's used-slot mask names (shader + 0xf0 / + 0xf8, as the engine's PrepareDispatch walks them); the other slots can hold
            // stale or non-pointer values (a crash read 0x100000001 from an unused slot)
            for (u32 half = 0; half < 2; ++half) {
                for (u64 bits = Rd<u64>(shader, 0xf0 + half * 8); bits != 0; bits &= bits - 1) {
                    const u32 s = half * 64 + static_cast<u32>(std::countr_zero(bits));
                    if (const u64 o = Rd<u64>(ctx, 0x580 + Stage * 0x400 + s * 8); o != 0) {
                        h = Mix(Mix(h, s), ObjectClass(o));
                    }
                }
            }
            break;
        case 25:
            for (u32 bits = Rd<u32>(shader, 0x100) & 0xff; bits != 0; bits &= bits - 1) { // note 67: the shader's UAV mask (shader + 0x100)
                const u32 s = static_cast<u32>(std::countr_zero(bits));
                if (const u64 o = Rd<u64>(ctx, 0x2098 + s * 8); o != 0) {
                    h = Mix(Mix(h, s), ObjectClass(o));
                }
            }
            break;
        default:
            h = Mix(h, type); // constant buffers and samplers do not change a module
            break;
        }
    }
    // Tint hunt kill experiment (2026-11-16, TLG_VKB_FULL_COMPUTE_KEY=1): the key also takes every descriptor word the compile reads (each used resource slot's
    // T# / V# without its address, every sampler slot's S#), so a module is never reused with descriptors it was not specialized with.
    static const bool full = [] { const char* e = std::getenv("TLG_VKB_FULL_COMPUTE_KEY"); return e != nullptr && e[0] == '1'; }();
    if (full) {
        for (u32 half = 0; half < 2; ++half) {
            for (u64 bits = Rd<u64>(shader, 0xf0 + half * 8); bits != 0; bits &= bits - 1) {
                const u32 s = half * 64 + static_cast<u32>(std::countr_zero(bits));
                const u64 o = Rd<u64>(ctx, 0x580 + Stage * 0x400 + s * 8);
                if (o == 0 || !IsHeapPointer(o)) {
                    continue;
                }
                const u32 kind = Rd<u32>(o, 0x44);
                const bool buffer = kind == 1 || kind == 0xb;
                const u64 src = o + (buffer ? 0x78 : 0x58);
                h = Mix(h, 0x5100 + s);
                h = Mix(h, Rd<u32>(src, 4) & ~0xffu); // word 1 without the address's high bits
                for (u32 w = 2; w < (buffer ? 4u : 8u); ++w) {
                    h = Mix(h, Rd<u32>(src, w * 4));
                }
            }
        }
        for (u32 s = 0; s < 16; ++s) {
            if (const u64 o = Rd<u64>(ctx, 0x2000 + s * 8); o != 0 && IsHeapPointer(o)) {
                h = Mix(h, 0x5200 + s);
                for (u32 w = 0; w < 4; ++w) {
                    h = Mix(h, Rd<u32>(o, 0x64 + w * 4));
                }
            }
        }
    }
    return h;
}

/// The variant of the shader bound at the async context: the shader's id and the class of every view its masks name
u64 AsyncVariantKey(u64 jcc, u64 shader) {
    u64 h = Mix(0xa5c, Rd<u64>(shader, 0x10));
    for (u32 mask = Rd<u32>(shader, 0xf0), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            h = Mix(Mix(h, index), ObjectClass(Rd<u64>(jcc, 0x1d18 + index * 8)));
        }
    }
    for (u32 mask = Rd<u32>(shader, 0x100), index = 0; mask != 0; mask >>= 1, ++index) {
        if ((mask & 1) != 0) {
            h = Mix(Mix(h, 0x100 + index), ObjectClass(Rd<u64>(jcc, 0x2118 + index * 8)));
        }
    }
    return h;
}

/// TLG_TRIMS bit 8192: the words a variant key comes from. The classes it mixes do not change during an object's life, and an object is known by its address and unique id (+ 0x10),
/// so the same shader with the same objects has the same key. A shader's slot masks and parameter table are its own.
struct KnownJob {
    static constexpr u32 Most = 24;
    u64 shader{}, sid{};
    u32 count{};
    bool async{}, usable{true};
    std::array<std::array<u64, 2>, Most> objects{}; ///< object, its unique id
    void Add(u64 object) {
        if (count == Most) {
            usable = false;
            return;
        }
        objects[count++] = {object, object != 0 && IsHeapPointer(object) ? Rd<u64>(object, 0x10) : 0};
    }
    bool Same(const KnownJob& o) const {
        return shader == o.shader && sid == o.sid && count == o.count && async == o.async && std::memcmp(objects.data(), o.objects.data(), count * sizeof(objects[0])) == 0;
    }
    u32 Place() const {
        u64 h = shader ^ u64{count};
        for (u32 i = 0; i < count; ++i) {
            h = (h ^ objects[i][0]) * 0x9e3779b97f4a7c15ull;
        }
        return static_cast<u32>(h >> 52);
    }
};
struct KnownEntry {
    KnownJob job{};
    std::unique_ptr<Variant>* at{}; ///< in `variants` (never erased; a map's values stay where they are)
};
std::array<KnownEntry, 4096> known_jobs; ///< under `mutex`
std::atomic<u64> c_known_kept{0}, c_known_asked{0}, c_known_checked{0}, c_known_different{0};
void CollectKnown(u64 ctx, u64 shader, bool async, KnownJob& out) { // the slots VariantKey / AsyncVariantKey read
    out.shader = shader, out.sid = Rd<u64>(shader, 0x10), out.async = async;
    const auto slots = [&](u64 mask, u64 table) {
        for (; mask != 0; mask &= mask - 1) {
            out.Add(Rd<u64>(ctx, table + static_cast<u32>(std::countr_zero(mask)) * 8));
        }
    };
    if (async) {
        slots(Rd<u32>(shader, 0xf0), 0x1d18);
        slots(Rd<u32>(shader, 0x100), 0x2118);
        return;
    }
    static const bool full = [] { const char* e = std::getenv("TLG_VKB_FULL_COMPUTE_KEY"); return e != nullptr && e[0] == '1'; }();
    out.usable &= !full; // that key also takes words that change
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u32 count = Rd<u8>(gnm, 3);
    constexpr u64 Resources = 0x580 + 5 * 0x400;
    for (u32 i = 0; i < count && i < 40; ++i) {
        const u64 e = gnm + 0x28 + i * 4;
        const u32 slot = Rd<u8>(e, 1);
        switch (Rd<u8>(e, 0)) {
        case 0: out.Add(Rd<u64>(ctx, Resources + slot * 8)); break;
        case 4: out.Add(Rd<u64>(ctx, 0x2098 + slot * 8)); break;
        case 19: slots(Rd<u64>(shader, 0xf0), Resources), slots(Rd<u64>(shader, 0xf8), Resources + 64 * 8); break;
        case 25: slots(Rd<u32>(shader, 0x100) & 0xff, 0x2098); break;
        default: break;
        }
    }
}
/// The variant of the job, under `mutex`: the kept one, else looked up by its key (`key` is filled in when it is computed). `fresh`: a new, empty entry.
std::unique_ptr<Variant>* VariantAt(u64 ctx, u64 shader, const KnownJob* job, u64& key, bool async, bool& fresh) {
    KnownEntry* entry = nullptr;
    fresh = false;
    if (job != nullptr && job->usable) {
        entry = &known_jobs[job->Place()];
        if (entry->at != nullptr && entry->job.Same(*job)) {
            c_known_kept.fetch_add(1, std::memory_order_relaxed);
            if (Core::Trims::On(Core::Trims::FlatCheck)) [[unlikely]] {
                const auto found = variants.find(async ? AsyncVariantKey(ctx, shader) : VariantKey(ctx, shader));
                c_known_checked.fetch_add(1, std::memory_order_relaxed);
                if ((found == variants.end() || &found->second != entry->at) && c_known_different.fetch_add(1, std::memory_order_relaxed) < 16) {
                    LOG_ERROR(Render_Vulkan, "known variant: shader {:#x} async {}: the kept one is not the one of the key", job->sid, async);
                }
            }
            return entry->at;
        }
        c_known_asked.fetch_add(1, std::memory_order_relaxed);
    }
    if (job != nullptr) {
        key = async ? AsyncVariantKey(ctx, shader) : VariantKey(ctx, shader);
    }
    const auto [it, made] = variants.try_emplace(key);
    fresh = made;
    if (entry != nullptr) {
        *entry = {*job, &it->second};
    }
    return &it->second;
}

bool Ready() {
    if (instance != nullptr) {
        return true;
    }
    if (!Core::Vkb::Device::Ready()) { // merge note 5: the backend's own device, made by its presenter
        return false;
    }
    instance = &Core::Vkb::Device::Instance();
    profile = Core::Vkb::Device::Profile();
    Core::Vkb::ShaderStore::Open(profile); // TLG_VKB_SHADER_PREBUILD (no-op when off)
    pools = std::make_unique<VkbShader::Pools>();
    Stream::Init(*instance);
    Core::Vkb::Aa::Init(*instance);
    return true;
}

/// Which dwords of the storage buffer at `binding` the module reads, each by a constant index (the flat user data). False: it is also used another way.
bool WordsRead(std::span<const u32> spv, u32 binding, std::vector<std::pair<u32, u32>>& out) { // (dword, the pointer's id)
    constexpr u32 OpEntryPoint = 15, OpConstant = 43, OpVariable = 59, OpAccessChain = 65, OpInBoundsAccessChain = 66, OpDecorate = 71, OpName = 5, Binding = 33;
    std::unordered_set<u32> variables;
    std::unordered_map<u32, u32> constants;
    const auto each = [&](const auto& f) {
        for (size_t at = 5; at < spv.size();) {
            const u32 n = spv[at] >> 16, op = spv[at] & 0xffff;
            if (n == 0 || at + n > spv.size() || !f(op, spv.subspan(at, n))) {
                return false;
            }
            at += n;
        }
        return true;
    };
    if (!each([&](u32 op, std::span<const u32> w) {
            if (op == OpDecorate && w.size() == 4 && w[2] == Binding && w[3] == binding) {
                variables.insert(w[1]);
            } else if (op == OpConstant && w.size() == 4) {
                constants[w[2]] = w[3];
            }
            return true;
        })) {
        return false;
    }
    out.clear();
    const bool ok = each([&](u32 op, std::span<const u32> w) {
        if ((op == OpAccessChain || op == OpInBoundsAccessChain) && w.size() >= 4 && variables.contains(w[3])) {
            const auto index = w.size() == 6 ? constants.find(w[5]) : constants.end();
            if (index == constants.end()) {
                return false;
            }
            out.push_back({index->second, w[2]});
            return true;
        }
        if (op == OpVariable || op == OpDecorate || op == OpName || op == OpEntryPoint || op == OpConstant) {
            return true;
        }
        for (size_t i = 1; i < w.size() && op >= 54 && op <= 71; ++i) { // functions, loads, stores, copies of the variable itself: not read word by word
            if (variables.contains(w[i])) {
                return false;
            }
        }
        return true;
    });
    return ok && !variables.empty();
}
/// Whether anything comes of the value `id`: loads, copies and sums of it count only when something else uses their result (the translator loads the address of a table it has
/// already followed and leaves it). A literal that happens to equal the id counts as a use.
bool ValueUsed(std::span<const u32> spv, u32 id, u32 depth = 0) {
    constexpr u32 OpName = 5, OpDecorate = 71, OpLoad = 61, OpCompositeConstruct = 80, OpCompositeExtract = 81, OpCopyObject = 83, OpBitcast = 124, OpIAdd = 128;
    if (depth > 8) {
        return true;
    }
    for (size_t at = 5; at < spv.size();) {
        const u32 n = spv[at] >> 16, op = spv[at] & 0xffff;
        if (n == 0 || at + n > spv.size()) {
            return true;
        }
        const auto w = spv.subspan(at, n);
        at += n;
        if (op == OpName || op == OpDecorate) {
            continue;
        }
        const bool passes_on = op == OpLoad || op == OpCompositeConstruct || op == OpCompositeExtract || op == OpCopyObject || op == OpBitcast || op == OpIAdd;
        for (size_t i = 1; i < n; ++i) {
            if (w[i] != id || (i == 2 && (passes_on || op == 65 || op == 66))) { // (its own definition)
                continue;
            }
            if (!passes_on || i < 3 || ValueUsed(spv, w[2], depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

/// Compiles the variant of the shader bound at `ctx` (mutex held)
void BuildLayout(u64 ctx, u64 shader, bool async, bool tags, Core::NativeDraw::UserLayout& out) {
    async ? Core::NativeDraw::BuildAsyncLayout(ctx, tags, out) : Core::NativeDraw::BuildUserLayout(ctx, 5, shader, 0x28, tags, out);
}

bool JobCensusOn();
void Compile(u64 ctx, u64 shader, Variant& v) {
    const u64 t0 = NowNs();
    const u64 gnm = Rd<u64>(shader, 0x120);
    const u64 regs = gnm + 8;
    BuildLayout(ctx, shader, v.async, false, v.layout);
    if (v.layout.unsupported_types != 0) {
        c_failed_unsupported_input.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // the program registers as the engine's Gnm block holds them (COMPUTE_PGM_LO, RSRC1, RSRC2, NUM_THREAD_X / Y / Z) and the user data
    std::array<u32, 80> words{};
    words[0x07] = Rd<u32>(regs, 16);
    words[0x08] = Rd<u32>(regs, 20);
    words[0x09] = Rd<u32>(regs, 24);
    words[0x0c] = Rd<u32>(regs, 0);
    words[0x12] = Rd<u32>(regs, 8);
    words[0x13] = Rd<u32>(regs, 12);
    std::memcpy(&words[0x40], v.layout.sgpr.data(), 16 * sizeof(u32));
    static_assert(sizeof(VkbAmdGpu::ComputeProgram) == sizeof(words));
    std::memcpy(&v.program, words.data(), sizeof(words));
    Core::NativeDispatch::DispatchInputs in{};
    in.num_thread_x = {v.program.num_thread_x.full, v.program.num_thread_x.partial};
    in.num_thread_y = {v.program.num_thread_y.full, v.program.num_thread_y.partial};
    in.num_thread_z = {v.program.num_thread_z.full, v.program.num_thread_z.partial};
    in.address = v.program.address;
    in.settings.num_vgprs = v.program.settings.num_vgprs;
    in.settings.num_sgprs = v.program.settings.num_sgprs;
    in.settings.fp_round_mode32 = static_cast<u32>(v.program.settings.fp_round_mode32);
    in.settings.fp_round_mode64 = static_cast<u32>(v.program.settings.fp_round_mode64);
    in.settings.fp_denorm_mode32 = static_cast<u32>(v.program.settings.fp_denorm_mode32);
    in.settings.fp_denorm_mode64 = static_cast<u32>(v.program.settings.fp_denorm_mode64);
    in.settings.dx10_clamp = v.program.settings.dx10_clamp;
    in.settings.ieee_mode = v.program.settings.ieee_mode;
    in.settings.scratch_en = v.program.settings.scratch_en;
    in.settings.num_user_regs = v.program.settings.num_user_regs;
    in.settings.tgid_enable = v.program.settings.tgid_enable;
    in.settings.lds_dwords = v.program.settings.lds_dwords;
    VkbShader::RuntimeInfo runtime{};
    runtime.Initialize(VkbShader::HwStage::Compute, VkbShader::SwStage::Compute);
    VkbVulkan::ShaderBoundary::FillComputeInfo(runtime, in);
    const VkbShader::ShaderParams params = VkbAmdGpu::GetParams(v.program);
    v.info = std::make_unique<VkbShader::Info>(VkbShader::HwStage::Compute, VkbShader::SwStage::Compute, params);
    v.info->pgm_base = params.Base();
    VkbShader::Backend::Bindings binding{};
    std::vector<u32> spv;
    // TLG_VKB_SHADER_MEMO / TLG_VKB_SHADER_PREBUILD (shader store): a program translated before with the same inputs, in this session (or an earlier one, on disk), is taken from the store, with
    // its write windows (they also depend on the local size, the salt); the debug census works on the translated program, so with it on every program is translated
    namespace Store = Core::Vkb::ShaderStore;
    const Store::Mode store_mode = Core::Vkb::FlatCensus::On() ? Store::Mode::Off : Store::GetMode();
    if (Core::Vkb::FlatCensus::On() && Store::GetMode() != Store::Mode::Off) {
        Store::NoteBypass();
    }
    const VkbShader::RuntimeInfo runtime_in = runtime;
    const Store::Inputs store_in{.params = params, .runtime = runtime_in, .start = binding, .salt = v.program.num_thread_x.full};
    Store::Translation stored;
    const bool found = store_mode != Store::Mode::Off && Store::Find(store_in, stored);
    if (!found || store_mode == Store::Mode::Check) {
        // TLG_VKB_SHADER_RECIPES: a program the store lacks also keeps its recipe (the guest memory the translation reads, recorded on this thread)
        Core::Vkb::ShaderRecipe::Recording recording{!found && store_mode != Store::Mode::Off && Store::OnDisk() && Core::Vkb::ShaderRecipe::On()};
        const u64 translate_t0 = NowNs();
        const auto program = VkbShader::TranslateProgram(params.code, *pools, *v.info, runtime, profile);
        if (v.info->translation_failed) {
            c_failed_translation.fetch_add(1, std::memory_order_relaxed);
            c_failed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        spv = VkbShader::Backend::SPIRV::EmitSPIRV(profile, runtime, program, binding);
        // (2026-11-21: the native parallel culling module for 0xa3c4525b was removed: it was decompiled from the game's shader and must not ship. To come back
        // made at run time from the player's own game files (a SPIR-V patch of the recompiled module: start = global id, stride = the whole grid).)
        // debug (tint hunt, 2026-11-16): TLG_VKB_DUMP_SPV=<shader hashes, hex, comma separated> writes each variant's module to log/vkb_spv/cs_<hash>_<n>.spv (compare with the
        // fork renderer's TLG_DUMP_SHADERS=1 dumps)
        static const std::vector<u64> dump_spv = [] { // comma separated hashes
            std::vector<u64> out;
            if (const char* e = std::getenv("TLG_VKB_DUMP_SPV")) {
                for (const char* p = e; *p != 0;) {
                    char* end = nullptr;
                    const u64 h = std::strtoull(p, &end, 16);
                    if (end == p) {
                        break;
                    }
                    out.push_back(h);
                    p = (*end == ',' || *end == '+') ? end + 1 : end;
                }
            }
            return out;
        }();
        if (std::ranges::find(dump_spv, v.info->pgm_hash) != dump_spv.end()) {
            static std::atomic<u32> dumped{0};
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_spv";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (FILE* f = std::fopen((dir / fmt::format("cs_{:08x}_{}.spv", v.info->pgm_hash, dumped.fetch_add(1))).string().c_str(), "wb")) {
                std::fwrite(spv.data(), sizeof(u32), spv.size(), f);
                std::fclose(f);
            }
        }
        if (Core::Vkb::FlatCensus::On()) { // note 77 census (debug)
            Core::Vkb::FlatCensus::Note(program, gnm, 0x28, v.async ? "cs_async" : "cs", v.info->pgm_hash);
        }
        v.windows = Core::Vkb::WriteWindow::Analyze(program, *v.info, v.program.num_thread_x.full);
        for (size_t i = 0; i < v.windows.size(); ++i) {
            if (const auto& w = v.windows[i]; w.valid) {
                LOG_INFO(Render_Vulkan, "vkb write window: shader {:#x} b{}: {}*wg + {}*lid + {}*cb[{}][{}] + [{}, {}] (local x {}){}", v.info->pgm_hash, i, w.a_wg, w.a_lid, w.k,
                         static_cast<s32>(w.cb_binding), w.cb_index, w.c_min, w.c_max, v.program.num_thread_x.full,
                         w.guarded ? fmt::format(", gid < {}", w.guard_immediate ? fmt::format("{}", w.guard_value) : fmt::format("cb[{}][{}]{}", w.guard_binding, w.guard_index, w.guard_signed ? " signed" : ""))
                                   : std::string{});
            }
        }
        if (!found) {
            Store::NoteBuild(params.hash, static_cast<u32>(VkbShader::HwStage::Compute));
            if (store_mode != Store::Mode::Off && Store::Keep(store_in, profile, *v.info, runtime, binding, spv, v.windows, NowNs() - translate_t0)) {
                recording.Take(store_in, *v.info, v.program.num_thread_x.full);
            }
        }
    }
    if (found && (store_mode != Store::Mode::Check || Store::Same(store_in, stored, *v.info, runtime, binding, spv, v.windows))) {
        v.info = std::move(stored.info);
        runtime = stored.runtime;
        binding = stored.end;
        spv = std::move(stored.spv);
        v.windows = std::move(stored.windows);
    }
    if (NativeCullOn() && std::ranges::find(WideLoopShaders, v.info->pgm_hash & 0xffffffffull) != WideLoopShaders.end()) {
        // section 35: patched after the store (the store keeps the plain translation)
        v.wide_plain = spv;
        if (WidenGridLoop(spv)) {
            v.grid_x = WideGrid;
            c_native_cull_modules.fetch_add(1, std::memory_order_relaxed);
        } else {
            v.wide_plain.clear();
            c_native_cull_failed.fetch_add(1, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "vkb wide loop: shader {:#x} does not have the loop shape, left as it is", v.info->pgm_hash);
        }
    }
    const vk::Device device = instance->GetDevice();
    v.module = VkbVulkan::CompileSPV(spv, device);
    Core::Vkb::ShaderDump::Keep(v.async ? Core::Vkb::ShaderDump::Stage::AsyncCompute : Core::Vkb::ShaderDump::Stage::Compute, v.info->pgm_hash, spv, params.code); // note 89
    // our layout: the module's ABI (storage buffers, then images, then samplers; one push-descriptor set; the push data block)
    u32 index = 0;
    boost::container::small_vector<vk::DescriptorSetLayoutBinding, 32> bindings;
    for (const auto& b : v.info->buffers) {
        (void)b;
        bindings.push_back({.binding = index++, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute});
    }
    for (const auto& image : v.info->images) {
        const u32 n = image.NumBindings(*v.info);
        v.multi_binding |= n != 1;
        bindings.push_back({.binding = index, .descriptorType = image.is_written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage,
                            .descriptorCount = n, .stageFlags = vk::ShaderStageFlagBits::eCompute});
        index += n;
    }
    for (const auto& s : v.info->samplers) {
        (void)s;
        bindings.push_back({.binding = index++, .descriptorType = vk::DescriptorType::eSampler, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute});
    }
    if (index >= instance->MaxPushDescriptors()) {
        c_too_many_bindings.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.set_layout = device.createDescriptorSetLayout({.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                                                     .bindingCount = static_cast<u32>(bindings.size()), .pBindings = bindings.data()}).value;
    const vk::PushConstantRange push{.stageFlags = vk::ShaderStageFlagBits::eCompute, .offset = 0, .size = sizeof(VkbShader::PushData)};
    v.pipeline_layout = device.createPipelineLayout({.setLayoutCount = 1, .pSetLayouts = &v.set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &push}).value;
    const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{.requiredSubgroupSize = 64};
    const vk::ComputePipelineCreateInfo ci{
        .stage = {.pNext = instance->IsSubgroupSize64Supported() ? &subgroup : nullptr, .stage = vk::ShaderStageFlagBits::eCompute, .module = v.module, .pName = "main"},
        .layout = v.pipeline_layout,
    };
    const auto [result, pipeline] = device.createComputePipeline(VK_NULL_HANDLE, ci);
    if (result != vk::Result::eSuccess) {
        c_failed_pipeline.fetch_add(1, std::memory_order_relaxed);
        c_failed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    v.pipeline = pipeline;
    // the slot map: the same layout with a tag per slot, flattened by the shader's own table walker
    Core::NativeDraw::UserLayout tagged;
    BuildLayout(ctx, shader, v.async, true, tagged);
    const std::span<const u32> real_ud = v.info->user_data;
    v.info->user_data = std::span<const u32>{tagged.sgpr.data(), tagged.sgpr.size()};
    v.info->RefreshFlatBuf();
    const std::vector<u32> flat = v.info->flattened_ud_buf;
    std::vector<u32> numbered; // the same walk with the words numbered
    {
        Core::NativeDraw::UserLayout numbers;
        Core::NativeDraw::t_number_the_tags = true;
        BuildLayout(ctx, shader, v.async, true, numbers);
        Core::NativeDraw::t_number_the_tags = false;
        v.info->user_data = std::span<const u32>{numbers.sgpr.data(), numbers.sgpr.size()};
        v.info->RefreshFlatBuf();
        numbered = v.info->flattened_ud_buf;
    }
    v.info->user_data = real_ud;
    v.info->RefreshFlatBuf();
    for (u32 i = 0; i < v.info->buffers.size(); ++i) {
        std::vector<std::pair<u32, u32>> read;
        if (v.info->buffers[i].buffer_type != VkbShader::BufferType::Flatbuf || !WordsRead(spv, i, read)) {
            continue;
        }
        v.flat_direct = true;
        for (const auto& [at, pointer] : read) {
            const u32 w = at < numbered.size() ? numbered[at] : 0;
            const u32 kind = w >> 20 & 0xf, slot = w >> 8 & 0xfff, word = w & 0xff;
            if ((w & 0xff000000u) != 0x5a000000u || kind < 1 || kind > 7 || kind == 5 || word >= 8) {
                if (!ValueUsed(spv, pointer)) {
                    continue; // loaded and left
                }
                if (JobCensusOn()) {
                    LOG_WARNING(Render_Vulkan, "flat word not from a slot: shader {:#x} async {} word {} of {} ({} read): {:#x}", v.info->pgm_hash, v.async, at, numbered.size(), read.size(), w);
                }
                v.flat_direct = false; // the long way
                break;
            }
            v.flat_words.push_back({static_cast<u16>(at), static_cast<u16>(slot), static_cast<u8>(kind), static_cast<u8>(word)});
        }
    }
    for (const auto& b : v.info->buffers) {
        Source s = SourceOf(b.sharp_fetch, flat, b.IsSpecial(), b.post_op == VkbShader::SharpFetchPostOp::OffsetByProgramBase);
        if (s.cls == Source::Class::ProgramConstant) {
            const Core::NativeDesc::BufferDesc d = Core::NativeDesc::BufferDescOf(b.GetSharp(*v.info)); // the shader's own memory: the same for every dispatch
            s.address = d.address;
            s.size = d.size;
        }
        v.has_flat |= b.buffer_type == VkbShader::BufferType::Flatbuf;
        v.buffers.push_back(s);
        (s.cls == Source::Class::Slot ? c_buf_slot : s.cls == Source::Class::Special ? c_buf_special : s.cls == Source::Class::ProgramConstant ? c_buf_constant : c_buf_unmapped)
            .fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& image : v.info->images) {
        const Source s = SourceOf(image.sharp_fetch, flat, false, false);
        v.images.push_back(s);
        v.image_types.push_back(Core::Vkb::ModuleViewType(image.GetSharp(*v.info).GetHostViewType(image.is_array)));
        (s.cls == Source::Class::Slot ? c_img_slot : c_img_unmapped).fetch_add(1, std::memory_order_relaxed);
    }
    for (const auto& sampler : v.info->samplers) {
        const Source s = SourceOf(sampler.sharp_fetch, flat, false, false);
        v.samplers.push_back(s);
        (s.cls == Source::Class::Slot ? c_smp_slot : c_smp_unmapped).fetch_add(1, std::memory_order_relaxed);
    }
    v.footprint = Stream::IsLanternShader(v.info->pgm_hash) && v.buffers.size() >= 2 && v.buffers[0].cls == Source::Class::Slot && v.buffers[0].kind == 3 &&
                  v.buffers[1].cls == Source::Class::Slot && v.buffers[1].kind == 1;
    v.ok = true;
    c_compiled.fetch_add(1, std::memory_order_relaxed);
    Core::Vkb::FrameNote(fmt::format("new compute variant: cs {:#x}{}", v.info ? v.info->pgm_hash : 0ull, v.async ? " async" : "")); // note 44
    c_compile_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
}

/// The engine object in slot `slot` of the compute stage's table of `kind` (UserLayout tags: 1 resource, 2 sampler, 3 constant buffer, 4 unordered access)
u64 SlotObject(u64 ctx, u32 kind, u32 slot, bool async) {
    u64 table = 0, limit = 0;
    switch (kind) {
    case 1: table = async ? 0x1d18 : 0x1980, limit = async ? 32 : 128; break;
    case 2: table = async ? 0x2178 : 0x2000, limit = 16; break;
    case 3: table = async ? 0x21f8 : 0x500, limit = 16; break;
    case 4: table = async ? 0x2118 : 0x2098, limit = 8; break;
    default: return 0;
    }
    if (slot >= limit) {
        return 0;
    }
    const u64 object = Rd<u64>(ctx, table + slot * 8);
    return object != 0 && IsHeapPointer(object) && (object & 7) == 0 ? object : 0;
}

/// Binds and records one dispatch of a compiled variant into the frame stream (mutex held)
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
void FrameDumpDispatch(u64 ctx, const Variant& v, std::vector<std::pair<u64, std::string>>& dump_views) {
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
        const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump";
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
        const Source& src = v.images[i];
        const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : 0;
        if (object == 0) {
            continue;
        }
        const u64 view_id = Rd<u64>(object, 0x10);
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
                const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump";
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


/// Lantern census (debug, TLG_VKB_LANTERN_CENSUS=1): the four particle shaders tabnul's lantern change skips the waits between (0x1171c360, 0xa4f2ed2d, 0x82c47ba4,
/// 0x7a83ef95; note 38: data-indexed read-modify-write). For an exact rule (a wait only where two dispatches really touch the same entries) the CPU must be able to read
/// each dispatch's index data before it runs. Per (shader, binding): binds, written by the shader, kept on our device (the CPU's copy is stale), overlapping a range some
/// compute dispatch wrote earlier (GPU-written), CPU-readable (none of these). Plus a binary dump of the first dispatches (log/lantern_census.bin): per dispatch its
/// shader, groups, the first 128 dwords of its constant buffer 0 and every read-only binding that is CPU-readable (its first 64 KB), for an offline overlap check.
namespace {
constexpr std::array<u64, 4> LanternShaders{0x1171c360, 0xa4f2ed2d, 0x82c47ba4, 0x7a83ef95};
bool LanternCensusOn() {
    static const bool on = [] { const char* e = std::getenv("TLG_VKB_LANTERN_CENSUS"); return e != nullptr && e[0] == '1'; }();
    return on;
}
struct LanternStat {
    u64 binds{}, written{}, on_device{}, gpu_written{}, cpu_readable{}, size_max{};
    u32 kind{}, slot{};
};
std::mutex lantern_mutex;
std::map<std::pair<u64, u32>, LanternStat> lantern_stats;
struct WrittenRange {
    u64 begin, end, submit;
};
std::vector<WrittenRange> lantern_written; ///< ranges compute dispatches wrote (any shader), newest last, kept 8 submits
u64 lantern_dispatches = 0, lantern_dumped = 0, lantern_bytes = 0;
std::set<std::pair<u64, u64>> lantern_snaps; ///< (submit, address) already written
std::vector<std::pair<u64, u64>> lantern_state; ///< the ranges the lantern shaders write (their particle state)
std::map<std::string, u64> lantern_readers; ///< other shaders that read those ranges: 'cs <hash> b<binding>' / 'draw vs <hash> ps <hash> s<stage> slot <n>'
u64 lantern_hit_base = 0; ///< the state range the last hit fell in
bool LanternStateHit(u64 address, u64 size) {
    for (const auto& [b, e] : lantern_state) {
        if (b < address + size && address < e) {
            lantern_hit_base = b;
            return true;
        }
    }
    return false;
}
std::FILE* lantern_file = nullptr;
void LanternNote(u64 hash, const Variant& v, const boost::container::small_vector<std::pair<u64, u64>, 16>& guest_of, u32 x, u32 y, u32 z) {
    const u64 submit = Core::Vkb::GraphicsSubmits();
    const bool lantern = std::find(LanternShaders.begin(), LanternShaders.end(), hash) != LanternShaders.end();
    std::scoped_lock lock{lantern_mutex};
    // every dispatch's written ranges (the GPU-written check)
    while (!lantern_written.empty() && lantern_written.front().submit + 8 < submit) {
        lantern_written.erase(lantern_written.begin());
    }
    if (lantern_written.size() > 200000) {
        lantern_written.erase(lantern_written.begin(), lantern_written.begin() + 100000);
    }
    if (!lantern) {
        for (u32 i = 0; i < guest_of.size() && i < v.info->buffers.size(); ++i) {
            if (v.info->buffers[i].is_written && guest_of[i].first != 0) {
                lantern_written.push_back({guest_of[i].first, guest_of[i].first + guest_of[i].second, submit});
            }
            if (guest_of[i].first != 0 && LanternStateHit(guest_of[i].first, guest_of[i].second)) {
                ++lantern_readers[fmt::format("cs {:#x} b{}{} reads {:#x}+{:#x} (state {:#x})", hash, i, v.info->buffers[i].is_written ? " W" : "", guest_of[i].first, guest_of[i].second, lantern_hit_base)];
            }
        }
        return;
    }
    ++lantern_dispatches;
    const bool dump = lantern_dumped < 40000;
    if (dump && lantern_file == nullptr) {
        const auto path = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "lantern_census.bin";
        lantern_file = std::fopen(path.string().c_str(), "wb");
    }
    std::vector<u8> record;
    const auto put = [&](const void* p, size_t n) { record.insert(record.end(), static_cast<const u8*>(p), static_cast<const u8*>(p) + n); };
    if (dump) {
        const u32 magic = 0x4c414e54; // 'LANT'
        put(&magic, 4);
        put(&submit, 8);
        put(&hash, 8);
        put(&x, 4), put(&y, 4), put(&z, 4);
    }
    u32 cb0_binding = ~0u;
    for (u32 i = 0; i < v.buffers.size() && i < guest_of.size() && i < v.info->buffers.size(); ++i) {
        const Source& src = v.buffers[i];
        const bool written = v.info->buffers[i].is_written;
        const u64 address = guest_of[i].first, size = guest_of[i].second;
        LanternStat& s = lantern_stats[{hash, i}];
        s.kind = src.cls == Source::Class::Slot ? src.kind : 100 + static_cast<u32>(src.cls);
        s.slot = src.slot;
        ++s.binds;
        s.size_max = std::max(s.size_max, size);
        if (src.cls == Source::Class::Slot && src.kind == 3 && src.slot == 0) {
            cb0_binding = i;
        }
        if (written) {
            ++s.written;
        }
        bool on_device = false, gpu_written = false;
        if (address != 0 && size != 0) {
            on_device = Core::Vkb::BufferOnDevice(address, size);
            for (const WrittenRange& r : lantern_written) {
                if (r.begin < address + size && address < r.end) {
                    gpu_written = true;
                    break;
                }
            }
        }
        s.on_device += on_device ? 1 : 0;
        s.gpu_written += gpu_written ? 1 : 0;
        const bool readable = !written && !on_device && !gpu_written && address != 0 && size != 0;
        s.cpu_readable += readable ? 1 : 0;
        if (written && address != 0) {
            lantern_written.push_back({address, address + size, submit});
            if (std::find(lantern_state.begin(), lantern_state.end(), std::pair<u64, u64>{address, address + size}) == lantern_state.end()) {
                lantern_state.push_back({address, address + size});
            }
        }
    }
    if (dump) {
        std::array<u32, 128> cb0{};
        if (cb0_binding == ~0u && !guest_of.empty() && guest_of[0].first != 0 && guest_of[0].second <= 4096) {
            cb0_binding = 0;
        }
        if (cb0_binding != ~0u && guest_of[cb0_binding].first != 0) {
            const u64 n = std::min<u64>(guest_of[cb0_binding].second, sizeof(cb0));
            std::memcpy(cb0.data(), reinterpret_cast<const void*>(guest_of[cb0_binding].first), n);
        }
        put(cb0.data(), sizeof(cb0));
        u32 count = 0;
        for (u32 i = 0; i < guest_of.size() && i < v.info->buffers.size(); ++i) {
            count += i != cb0_binding && guest_of[i].first != 0 ? 1 : 0;
        }
        put(&count, 4);
        for (u32 i = 0; i < guest_of.size() && i < v.info->buffers.size(); ++i) {
            if (i == cb0_binding || guest_of[i].first == 0) {
                continue;
            }
            const u64 address = guest_of[i].first, size = guest_of[i].second;
            const u32 written = v.info->buffers[i].is_written ? 1 : 0;
            const u32 device = Core::Vkb::BufferOnDevice(address, size) ? (Core::Vkb::BufferGpuWrites(address, size) ? 1u : 2u) : 0u;
            put(&i, 4), put(&address, 8), put(&size, 8), put(&written, 4), put(&device, 4);
            // a CPU-readable buffer's bytes once per submission (up to 8 MB; the file stops at 768 MB)
            if (!written && device != 1 && lantern_snaps.insert({submit, address}).second && lantern_bytes < (768ull << 20)) {
                const u32 bytes = static_cast<u32>(std::min<u64>(size, 8ull << 20));
                std::vector<u8> snap;
                const u32 smagic = 0x534e4150; // 'SNAP'
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&smagic), reinterpret_cast<const u8*>(&smagic) + 4);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&submit), reinterpret_cast<const u8*>(&submit) + 8);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&address), reinterpret_cast<const u8*>(&address) + 8);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(&bytes), reinterpret_cast<const u8*>(&bytes) + 4);
                snap.insert(snap.end(), reinterpret_cast<const u8*>(address), reinterpret_cast<const u8*>(address) + bytes);
                if (lantern_file != nullptr) {
                    std::fwrite(snap.data(), 1, snap.size(), lantern_file);
                }
                lantern_bytes += snap.size();
            }
        }
        if (lantern_file != nullptr) {
            std::fwrite(record.data(), 1, record.size(), lantern_file);
            if (++lantern_dumped % 500 == 0 || lantern_dumped == 40000) {
                std::fflush(lantern_file);
            }
        }
    }
    if (lantern_dispatches % 3000 == 1) {
        std::string text;
        for (const auto& [key, s] : lantern_stats) {
            text += fmt::format(" | {:#x} b{} k{} s{}: binds {} written {} device {} gpu_written {} cpu_readable {} max {}B", key.first, key.second, s.kind, s.slot, s.binds,
                                s.written, s.on_device, s.gpu_written, s.cpu_readable, s.size_max);
        }
        for (const auto& [name, n] : lantern_readers) {
            text += fmt::format(" || reader {}: {}", name, n);
        }
        LOG_WARNING(Render_Vulkan, "lantern census: {} dispatches, {} dumped{}", lantern_dispatches, lantern_dumped, text);
    }
}
} // namespace
/// Lantern census: a draw's buffer view reads the lantern shaders' particle state (called by the graphics side)
void LanternDrawReadImpl(u64 address, u64 size, u64 vs_hash, u64 ps_hash, u32 stage, u32 slot) {
    std::scoped_lock lock{lantern_mutex};
    if (LanternStateHit(address, size)) {
        ++lantern_readers[fmt::format("draw vs {:#x} ps {:#x} s{} slot {} reads {:#x}+{:#x} (state {:#x})", vs_hash, ps_hash, stage, slot, address, size, lantern_hit_base)];
    }
}
/// The append / consume counters of a dispatch that start at a value (GDS offset, value). Both contexts have them: the async one (PrepareDispatch 0246f8e0: GDS base
/// ctx + 0x22f8, UAVs + 0x2118, initial counts + 0x2158, cleared to -1 once written) and the device context (api-contract.md W7, FUN_0247dad0: GDS base ctx + 0x130b8,
/// UAVs + 0x2098, initial counts + 0x20d8, written before every dispatch until the UAVs are set again)
using CounterInits = boost::container::small_vector<std::pair<u64, u32>, 4>;
void CollectCounterInits(u64 ctx, u64 shader, bool async, CounterInits& out) {
    const u32 counter_base = Rd<u32>(ctx, async ? 0x22f8 : 0x130b8);
    const u64 uavs = async ? 0x2118 : 0x2098, inits = async ? 0x2158 : 0x20d8;
    for (u32 mask = Rd<u32>(shader, 0x100), index = 0; mask != 0 && index < 8; mask >>= 1, ++index) {
        if ((mask & 1) == 0) {
            continue;
        }
        const u64 view = Rd<u64>(ctx, uavs + index * 8);
        if (view == 0 || !IsHeapPointer(view) || Rd<u32>(view, 0x44) != 1 || (Rd<u8>(view, 0x50) & 2) == 0) {
            continue;
        }
        if (const u32 init = Rd<u32>(ctx, inits + index * 4); init != 0xffffffffu && counter_base + index * 4ull + 4 <= (64u << 10)) {
            out.push_back({counter_base + index * 4ull, init});
            c_gds_inits.fetch_add(1, std::memory_order_relaxed);
        }
    }
}
/// The engine's DMA packets for those counters, in our stream (inside a job)
void WriteCounterInits(vk::CommandBuffer cmd, const CounterInits& list) {
    for (const auto& [offset, init] : list) {
        Stream::Hazard(cmd, {Stream::BufferUse(Stream::GdsBuffer(), offset, 4, true)}, Stream::Agent::Transfer);
        cmd.fillBuffer(Stream::GdsBuffer(), offset, 4, init);
    }
}
/// Issue 66: an async dispatch left out (its shader is not built yet): the engine clears the start values after the call, so they are written here all the same.
void KeepCounterInits(u64 jcc, u64 shader) {
    CounterInits list;
    CollectCounterInits(jcc, shader, true, list);
    if (!list.empty()) {
        std::vector<Stream::Use> uses;
        for (const auto& [offset, init] : list) {
            uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), offset, 4, true));
        }
        Stream::DeferSaid(Stream::Work::Dispatch, std::move(uses), [list = std::move(list)](vk::CommandBuffer cmd) { WriteCounterInits(cmd, list); });
    }
}
std::atomic<u64> c_flat_direct{0}, c_flat_checked{0}, c_flat_different{0}, c_batch_kept{0}, c_batch_read{0}, c_batch_different{0};
struct Batch {
    u64 buffer{}, address{};
    u32 stamp{}, count{}, first{};
};
thread_local Batch t_batch; ///< NoteConstants: the last particle constants this thread wrote
/// TLG_VKB_COMPUTE_THREAD: one compute job as the engine's call left it. The compute thread makes it later out of `ctx`, a copy of the words of the engine's context that a job
/// reads (at their own places), with copies of the constant buffer objects in it: the engine gives those new memory for its next job.
struct DispatchJob;
struct Taken {
    static constexpr u32 Constants = 4, Memories = 24;
    struct Copied {
        u64 address{}, size{};
        Stream::Slice slice{};
    };
    u64 ctx{}, indirect{};
    u32 x{}, y{}, z{};
    u8 queue{};
    bool async{};
    u32 copied{}, memories{};
    Batch batch{};
    std::array<Copied, Constants> copies{};                 ///< constants outside the frame ring: their bytes at the call
    std::array<std::pair<u64, u64>, Memories> memory{};     ///< buffer object, its memory at the call
    std::unique_ptr<DispatchJob> expected;                  ///< (check) the job as the drawing thread makes it
};
thread_local bool t_runner = false;                         ///< this is the compute thread
thread_local Taken* t_taken = nullptr;                      ///< (the compute thread) the job being made
thread_local std::unique_ptr<DispatchJob>* t_keep = nullptr; ///< (check, the drawing thread) the job is made and handed back, not sent
std::atomic<u64> c_ct_renamed{0}, c_ct_not_taken{0}, c_ct_long_flat{0};
/// The engine memory of a buffer object: at the call, when the job was taken there
u64 MemoryOf(u64 buffer) {
    const u64 now = Rd<u64>(buffer, 0x30);
    if (t_taken != nullptr) {
        for (u32 i = 0; i < t_taken->memories; ++i) {
            if (t_taken->memory[i].first == buffer) {
                if (t_taken->memory[i].second != now) {
                    c_ct_renamed.fetch_add(1, std::memory_order_relaxed);
                }
                return t_taken->memory[i].second;
            }
        }
        c_ct_not_taken.fetch_add(1, std::memory_order_relaxed);
    }
    return now;
}
/// TLG_TRIMS bit 512: what a buffer view or buffer UAV in a slot answered, by the engine object, with every word the answer came from
struct ViewWords {
    u64 object{}, buffer{}, id{}, memory{};
    u32 srv{}, state{}, bytes{};
    std::array<u32, 3> range{}; ///< the view's own V#: base and records (ViewRange)
    std::array<u32, 2> base{};  ///< the buffer's V# (ViewRange)
    bool operator==(const ViewWords&) const = default;
};
struct RememberedView {
    ViewWords words{};
    u64 epoch{~0ull}, offset{}, size{}; ///< epoch: Vkb::BufferEpoch() at the answer
    Core::Vkb::BufferWindow window{};
};
std::array<std::array<RememberedView, 8192>, 2> remembered_views; ///< direct mapped by object (under `mutex`; the second one is the compute thread's own)
std::atomic<u64> c_view_kept{0}, c_view_asked{0}, c_view_checked{0}, c_view_different{0};
/// buffer is not 0 and bytes is not 0. True: `w`, `offset` and `size` are the answer of ViewRange and BufferOfObject
bool ViewWindow(u64 object, bool srv, u64 buffer, u64 memory, u64& offset, u64& size, Core::Vkb::BufferWindow& w) { // memory: MemoryOf(buffer)
    const u32 bytes = Rd<u32>(buffer, 0x180);
    const auto ask = [&](u64& o, u64& s, Core::Vkb::BufferWindow& out) {
        o = 0, s = bytes;
        Core::Vkb::ViewRange(object, srv, buffer, bytes, o, s);
        return Core::Vkb::BufferOfObjectFields(buffer, Rd<u64>(buffer, 0x10), memory, bytes, o, s, out);
    };
    if (!Core::Trims::On(Core::Trims::RememberViews)) {
        return ask(offset, size, w);
    }
    const u64 v = object + (srv ? 0x78 : 0x74);
    const ViewWords words{object, buffer, Rd<u64>(buffer, 0x10), memory, srv ? 1u : 0u, Rd<u32>(object, 0x44), bytes,
                          {Rd<u32>(v, 0), Rd<u32>(v, 4), Rd<u32>(v, 8)}, {Rd<u32>(buffer, 0x60), Rd<u32>(buffer, 0x64)}};
    RememberedView& r = remembered_views[t_runner ? 1 : 0][((object >> 4) ^ (object >> 17)) & (remembered_views[0].size() - 1)];
    const u64 epoch = Core::Vkb::BufferEpoch();
    const bool hit = r.epoch == epoch && r.words == words;
    if (hit && !Core::Trims::On(Core::Trims::FlatCheck)) [[likely]] {
        offset = r.offset, size = r.size, w = r.window;
        c_view_kept.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const bool ok = ask(offset, size, w);
    if (hit) { // test: both ways, the long answer is used
        c_view_checked.fetch_add(1, std::memory_order_relaxed);
        if (!ok || w.buffer != r.window.buffer || w.offset != r.window.offset || w.device != r.window.device || offset != r.offset || size != r.size) {
            if (c_view_different.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(Render_Vulkan, "remembered view: object {:#x} buffer {:#x} ({} bytes, {}): kept {}+{} range {}+{} device {}, now ok {} {}+{} range {}+{} device {}", object, buffer, bytes,
                          srv ? "srv" : "uav", reinterpret_cast<u64>(static_cast<VkBuffer>(r.window.buffer)), r.window.offset, r.offset, r.size, r.window.device, ok,
                          reinterpret_cast<u64>(static_cast<VkBuffer>(w.buffer)), w.offset, offset, size, w.device);
            }
        }
    }
    c_view_asked.fetch_add(1, std::memory_order_relaxed);
    if (ok && Core::Vkb::BufferEpoch() == epoch) { // (the lookup itself may have made a device copy: asked again next time)
        r = {words, epoch, offset, size, w};
    } else {
        r.epoch = ~0ull;
    }
    return ok;
}
/// TLG_TRIMS bit 128 (test): how many compute jobs a thread queues with no other stream job between them
enum Family : u32 { Particles, Cull, Wet, Skinning, Normals, Rest, Families };
constexpr u32 RunBuckets = 5; ///< 1, 2..3, 4..7, 8..15, 16 and more
std::array<std::atomic<u64>, RunBuckets> c_runs{};
std::array<std::array<std::atomic<u64>, RunBuckets>, Families> c_run_jobs{};
Family FamilyOf(u64 hash) {
    switch (hash) {
    case 0x1171c360: case 0xa4f2ed2d: case 0x82c47ba4: case 0x7a83ef95: return Particles;
    case 0xeb218825: case 0xa3c4525b: case 0x96d32d22: case 0xee29a0b1: case 0x1d99a308: return Cull;
    case 0xcdb2ad36: case 0x07d8296d: case 0x08d09057: case 0x3cc5f11c: return Wet;
    case 0xbdcd8c92: case 0xdca25e50: case 0xb5a91460: case 0x06b8f121: case 0x54e22353: case 0x46e97de8: case 0x2222f99c: return Skinning;
    case 0x48ff2aab: case 0x9a6cbac7: case 0xf9a5a832: return Normals;
    default: return Rest;
    }
}
void NoteRun(u64 hash) {
    thread_local u64 at = 0;
    thread_local u32 length = 0;
    thread_local std::array<u32, Families> in{};
    const u64 now = Stream::ThreadJobs();
    if (length != 0 && now != at + 1) { // something else went into the stream since the last job: that run is over
        const u32 bucket = length == 1 ? 0 : length <= 3 ? 1 : length <= 7 ? 2 : length <= 15 ? 3 : 4;
        c_runs[bucket].fetch_add(1, std::memory_order_relaxed);
        for (u32 f = 0; f < Families; ++f) {
            c_run_jobs[f][bucket].fetch_add(in[f], std::memory_order_relaxed);
        }
        length = 0, in = {};
    }
    ++length, ++in[FamilyOf(hash)];
    at = now;
}
nlohmann::json RunsReport() {
    constexpr const char* Names[Families] = {"particles", "cull", "wet", "skinning", "normals", "rest"};
    const auto row = [](const std::array<std::atomic<u64>, RunBuckets>& a) {
        return nlohmann::json::array({a[0].load(), a[1].load(), a[2].load(), a[3].load(), a[4].load()});
    };
    nlohmann::json jobs = nlohmann::json::object();
    for (u32 f = 0; f < Families; ++f) {
        jobs[Names[f]] = row(c_run_jobs[f]);
    }
    return {{"lengths", "1, 2-3, 4-7, 8-15, 16+"}, {"runs", row(c_runs)}, {"jobs_in_them", jobs}};
}
/// Where a dispatch's time goes (with the job census, under the compute mutex)
struct Phases {
    enum Kind : u32 { Key, Find, Start, Constant, View, Flat, Other, Footprint, Images, Samplers, Between, Queue, Count };
    static inline std::array<u64, Count> cycles{};
    static inline u64 first = 0, first_ns = 0;
    u64 at = 0;
    void Go() { at = __rdtsc(); if (first == 0) { first = at, first_ns = NowNs(); } }
    void Mark(Kind k) { if (at != 0) { const u64 n = __rdtsc(); cycles[k] += n - at, at = n; } }
};
thread_local Phases t_phases;
bool NoBarrier() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_NO_DISPATCH_BARRIER"); return e != nullptr && e[0] == '1'; }(); return on; } // kill-experiment
bool NoDispatch() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_NO_DISPATCH"); return e != nullptr && *e == '1'; }(); return on; } // kill experiment: everything but the dispatch
/// V4g: one dispatch, resolved on the engine's thread; its commands are recorded on the recording thread, in the order of the engine's calls
struct DispatchJob final : Stream::Job {
    static void* operator new(size_t) { return Stream::JobBlocks<sizeof(DispatchJob)>::Get(); }
    static void operator delete(void* p) { Stream::JobBlocks<sizeof(DispatchJob)>::Put(p); }
    VkbShader::PushData push{};
    vk::Pipeline pipeline{};
    vk::PipelineLayout layout{};
    vk::Buffer args_buffer{};
    u64 args_offset{};
    u32 x{}, y{}, z{};
    u64 sid{}, hash{};
    bool job_async{}, aa_cut{}, dump_buffers{};
    std::array<float, 2> aa_jitter{};
    decltype(Core::Vkb::FgCamera::Take(false)) fg_camera{};
    std::vector<std::pair<u64, std::string>> dump_views;
    CounterInits gds_inits;
    Stream::LanternFootprint lantern{};
    boost::container::small_vector<vk::DescriptorBufferInfo, 16> buffer_infos;
    /// (compute check) words of the long way's flat data that are the address of the walk's own temporary table: piece, word, table << 24 | dwords into it
    std::vector<std::array<u32, 3>> table_words;
    boost::container::small_vector<vk::DescriptorImageInfo, 16> image_infos;
    boost::container::small_vector<vk::DescriptorImageInfo, 8> sampler_infos;
    boost::container::small_vector<vk::DescriptorType, 16> image_types;
    boost::container::small_vector<u8, 16> stageable;
    boost::container::small_vector<Stream::Use, 32> uses;
    bool Says(std::vector<Stream::Use>& out) const override {
        for (const auto& [offset, init] : gds_inits) {
            out.push_back(Stream::BufferUse(Stream::GdsBuffer(), offset, 4, true));
        }
        out.insert(out.end(), uses.begin(), uses.end());
        return true;
    }
    [[nodiscard]] u64 Program() const override {
        return hash;
    }
    void Run(vk::CommandBuffer cmd) override {
        // the async context's append / consume counters that start at a value: our GDS gets it in front of the dispatch (the engine's DMA packet on the console)
        WriteCounterInits(cmd, gds_inits);
        if (hash == Core::Vkb::Aa::CombineCs && (Core::Vkb::Aa::FgInputsWanted() || Core::Vkb::Aa::SwitchDue())) [[unlikely]] { // F1: native AA writes the scene colour the combine reads
            Core::Vkb::Aa::BeforeCombine(cmd, aa_jitter, aa_cut, fg_camera);
        }
        // V4d: a barrier only when the dispatch touches what earlier work since the last barrier wrote (or writes what it read)
        if (!NoBarrier()) {
            Stream::SetHazardTag(hash);
            Stream::SetLanternFootprint(lantern.known || Stream::IsLanternShader(hash) ? &lantern : nullptr);
            Stream::SetJobAsync(job_async);
            Stream::Hazard(cmd, std::span<const Stream::Use>{uses.data(), uses.size()});
            Stream::SetJobAsync(false);
            Stream::SetLanternFootprint(nullptr);
        }
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipeline);
        for (u32 i = 0; i < buffer_infos.size() && i < stageable.size(); ++i) {
            if (stageable[i] != 0) {
                (void)Stream::StageRead(buffer_infos[i].buffer, buffer_infos[i].offset, buffer_infos[i].range);
            }
        }
        boost::container::small_vector<vk::WriteDescriptorSet, 32> writes;
        u32 binding = 0;
        for (u32 i = 0; i < buffer_infos.size(); ++i) {
            writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &buffer_infos[i]});
        }
        for (u32 i = 0; i < image_infos.size(); ++i) {
            writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = image_types[i], .pImageInfo = &image_infos[i]});
        }
        for (u32 i = 0; i < sampler_infos.size(); ++i) {
            writes.push_back({.dstBinding = binding++, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eSampler, .pImageInfo = &sampler_infos[i]});
        }
        if (!writes.empty()) {
            cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        }
        cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(push), &push);
        const u32 stamp = Stream::Stamp(cmd);
        if (NoDispatch()) {
        } else if (args_buffer) {
            cmd.dispatchIndirect(args_buffer, args_offset);
            c_indirect.fetch_add(1, std::memory_order_relaxed);
        } else {
            cmd.dispatch(x, y, z);
        }
        for (const auto& [id, name] : dump_views) {
            Core::Vkb::DumpView(cmd, id, name);
        }
        if (dump_buffers) {
            for (u32 i = 0; i < buffer_infos.size(); ++i) {
                Core::Vkb::DumpBuffer(cmd, buffer_infos[i].buffer, buffer_infos[i].offset, buffer_infos[i].range == VK_WHOLE_SIZE ? 0 : buffer_infos[i].range, fmt::format("cs_b{}", i));
            }
        }
        if (stamp != ~0u && Stream::Stamp(cmd) == stamp + 1) {
            std::scoped_lock timed_lock{timed_mutex};
            frame_timed.push_back({Stream::Generation(), sid, hash, stamp, x, y, z, args_buffer ? true : false});
        }
    }
};

/// TLG_VKB_JOB_CENSUS=1 (count only): which dispatches are the same as in an earlier picture: the same objects in the slots, the same flat user data
bool JobCensusOn() { static const bool on = [] { const char* e = std::getenv("TLG_VKB_JOB_CENSUS"); return e != nullptr && e[0] == '1'; }(); return on; }
struct JobCount { u64 n{}, same{}, flat{}, flat_same{}, flat_dwords{}, buffers{}, images{}, constants{}, constant_bytes{}, grid_same{}; bool async{}; };
struct JobSeen { u64 flat{}, grid{}, picture{}; };
std::map<u64, JobCount> job_counts; std::unordered_map<u64, JobSeen> job_seen; // (under the compute mutex)
void JobCensus(u64 ctx, const Variant& v, u32 x, u32 y, u32 z) {
    const auto mix = [](u64 h, u64 w) { return (h ^ w) * 0x100000001b3ull + (h >> 29); };
    JobCount& c = job_counts[v.info ? v.info->pgm_hash : 0];
    u64 h = reinterpret_cast<u64>(&v);
    ++c.n, c.buffers += v.buffers.size(), c.images += v.images.size(), c.async = v.async;
    for (const auto* list : {&v.buffers, &v.images, &v.samplers}) {
        for (const Source& src : *list) {
            const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : src.address;
            h = mix(h, object);
            if (src.cls == Source::Class::Slot && object != 0) {
                h = mix(h, Rd<u64>(object, 0x10));
                if (src.kind == 3) { ++c.constants, c.constant_bytes += Rd<u32>(object, 0x180); }
                if ((src.kind == 1 || src.kind == 4) && list == &v.buffers) { const u64 b = Rd<u64>(object, 0x30); h = mix(mix(h, b), b != 0 ? Rd<u64>(b, 0x30) : 0); }
            }
        }
    }
    const u64 picture = Core::DebugServer::PresentCount(), grid = u64{x} << 40 ^ u64{y} << 20 ^ z;
    u64 f = 1;
    if (v.has_flat) { for (const u32 w : v.info->flattened_ud_buf) { f = mix(f, w); } ++c.flat, c.flat_dwords += v.info->flattened_ud_buf.size(); }
    auto [it, fresh] = job_seen.try_emplace(h);
    if (!fresh && it->second.picture + 4 >= picture) { ++c.same, c.grid_same += it->second.grid == grid, c.flat_same += v.has_flat && it->second.flat == f; }
    it->second = {f, grid, picture};
}
nlohmann::json JobCensusReport() {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& [h, c] : job_counts) { out.push_back({fmt::format("{:x}", h), c.async, c.n, c.same, c.flat, c.flat_same, c.flat_dwords, c.buffers, c.images, c.constants, c.constant_bytes, c.grid_same}); }
    nlohmann::json phases = nlohmann::json::object();
    constexpr const char* Names[Phases::Count] = {"key", "find", "start", "constants", "views", "flat", "other", "footprint", "images", "samplers", "between", "queue"};
    const double per_us = static_cast<double>(__rdtsc() - Phases::first) / std::max(1.0, static_cast<double>(NowNs() - Phases::first_ns) / 1e3);
    for (u32 i = 0; i < Phases::Count; ++i) { phases[Names[i]] = static_cast<double>(Phases::cycles[i]) / per_us; }
    return {{"us_by_phase", phases}, {"hash_async_n_same_flat_flatsame_flatdwords_buffers_images_constants_constantbytes_gridsame", out}, {"pictures", Core::DebugServer::PresentCount()}};
}
/// False: left out before anything was queued.
std::atomic<u64> c_ct_checked{0}, c_ct_different{0}, c_ct_address_words{0};
/// (check) The job the compute thread made against the one the drawing thread makes at the call
void CompareJobs(const Variant& v, const DispatchJob& a, const DispatchJob& b) {
    c_ct_checked.fetch_add(1, std::memory_order_relaxed);
    const auto differs = [&](const char* what, u64 at, u64 mine, u64 theirs) {
        if (c_ct_different.fetch_add(1, std::memory_order_relaxed) < 24) {
            LOG_ERROR(Render_Vulkan, "compute thread: shader {:#x} async {}: {} {} is {:#x}, at the call {:#x}", a.hash, a.job_async, what, at, mine, theirs);
        }
    };
    if (a.pipeline != b.pipeline || a.layout != b.layout || a.hash != b.hash || a.job_async != b.job_async) {
        return differs("the program", 0, a.hash, b.hash);
    }
    if (a.x != b.x || a.y != b.y || a.z != b.z || a.args_buffer != b.args_buffer || a.args_offset != b.args_offset) {
        return differs("the size (x)", 0, a.x, b.x);
    }
    if (std::memcmp(&a.push, &b.push, sizeof(a.push)) != 0) {
        return differs("a push word", 0, 0, 0);
    }
    if (a.queue != b.queue || a.late_data != b.late_data) {
        return differs("the queue", 0, a.queue, b.queue);
    }
    if (a.buffer_infos.size() != b.buffer_infos.size() || a.uses.size() != b.uses.size() || a.image_infos.size() != b.image_infos.size() ||
        a.sampler_infos.size() != b.sampler_infos.size() || a.gds_inits.size() != b.gds_inits.size() || a.stageable != b.stageable || a.image_types != b.image_types) {
        return differs("the number of things bound", 0, a.buffer_infos.size(), b.buffer_infos.size());
    }
    const VkBuffer ring = static_cast<VkBuffer>(Stream::HostRingBuffer());
    for (u32 i = 0; i < a.buffer_infos.size(); ++i) {
        const auto &p = a.buffer_infos[i], &q = b.buffer_infos[i];
        if (static_cast<VkBuffer>(p.buffer) == ring && static_cast<VkBuffer>(q.buffer) == ring && p.offset != q.offset) { // a piece of the upload ring each: the bytes count
            if (p.range != q.range) {
                return differs("the size of piece", i, p.range, q.range);
            }
            const u8 *mine = Stream::HostRingAt(p.offset), *theirs = Stream::HostRingAt(q.offset);
            if (i < v.info->buffers.size() && v.info->buffers[i].buffer_type == VkbShader::BufferType::Flatbuf && v.flat_direct && Core::Trims::On(Core::Trims::FlatDirect)) {
                for (const Variant::FlatWord& f : v.flat_words) { // (only these are written)
                    if (const u32 m = reinterpret_cast<const u32*>(mine)[f.at], t = reinterpret_cast<const u32*>(theirs)[f.at]; m != t) {
                        return differs("flat word", f.at, m, t);
                    }
                }
            } else if (std::memcmp(mine, theirs, p.range) != 0) {
                u64 at = 0;
                while (at + 4 < p.range && *reinterpret_cast<const u32*>(mine + at) == *reinterpret_cast<const u32*>(theirs + at)) {
                    at += 4;
                }
                const bool flat = i < v.info->buffers.size() && v.info->buffers[i].buffer_type == VkbShader::BufferType::Flatbuf;
                // an address of the walk's own table differs from walk to walk by its nature: equal when both jobs have it at the same place of their table
                const auto address_of = [](const DispatchJob& j, u32 piece, u32 word) -> u64 {
                    for (const auto& [p_, w_, where] : j.table_words) {
                        if (p_ == piece && w_ == word) {
                            return u64{where} + 1;
                        }
                    }
                    return 0;
                };
                for (; at + 4 <= p.range; at += 4) {
                    if (*reinterpret_cast<const u32*>(mine + at) == *reinterpret_cast<const u32*>(theirs + at)) {
                        continue;
                    }
                    const u64 m = address_of(a, i, static_cast<u32>(at / 4));
                    if (m == 0 || m != address_of(b, i, static_cast<u32>(at / 4))) {
                        break;
                    }
                    c_ct_address_words.fetch_add(1, std::memory_order_relaxed);
                }
                if (at + 4 > p.range) {
                    continue;
                }
                return differs(flat ? "flat data (the long way), piece * 1000000 + word" : "the bytes of piece, piece * 1000000 + word", u64{i} * 1000000 + at / 4,
                               *reinterpret_cast<const u32*>(mine + at), *reinterpret_cast<const u32*>(theirs + at));
            }
            continue;
        }
        if (p.buffer != q.buffer || p.range != q.range) {
            return differs("the buffer of binding", i, reinterpret_cast<u64>(static_cast<VkBuffer>(p.buffer)), reinterpret_cast<u64>(static_cast<VkBuffer>(q.buffer)));
        }
        if (p.offset != q.offset) {
            return differs("the offset of binding", i, p.offset, q.offset);
        }
    }
    for (u32 i = 0; i < a.uses.size(); ++i) {
        const Stream::Use &p = a.uses[i], &q = b.uses[i];
        if (p.handle != q.handle || p.begin != q.begin || p.end != q.end || p.write != q.write) {
            return differs("use", i, p.begin, q.begin);
        }
    }
    for (u32 i = 0; i < a.image_infos.size(); ++i) {
        if (a.image_infos[i] != b.image_infos[i]) {
            return differs("image", i, 0, 0);
        }
    }
    for (u32 i = 0; i < a.sampler_infos.size(); ++i) {
        if (a.sampler_infos[i] != b.sampler_infos[i]) {
            return differs("sampler", i, 0, 0);
        }
    }
    for (u32 i = 0; i < a.gds_inits.size(); ++i) {
        if (a.gds_inits[i] != b.gds_inits[i]) {
            return differs("counter", i, a.gds_inits[i].second, b.gds_inits[i].second);
        }
    }
    const Stream::LanternFootprint &l = a.lantern, &k = b.lantern;
    if (l.known != k.known || l.record_begin != k.record_begin || l.record_end != k.record_end || l.slot_count != k.slot_count ||
        !std::equal(l.slots.begin(), l.slots.begin() + std::min<u32>(l.slot_count, static_cast<u32>(l.slots.size())), k.slots.begin())) {
        return differs("the particle records", 0, l.record_begin, k.record_begin);
    }
}
/// The setting feather_count (100 all, 50 every second, 33 every third): the culling program that visits only those, for the camera and the lamps alike. The others are not drawn; how
/// they move, their wetness and dirt go on. Always the same ones, so nothing flickers.
std::atomic<u64> c_fewer_dispatches{0}, c_fewer_failed{0};
vk::Pipeline FeatherPipeline(Variant& v) {
    const int percent = TlgSettings::Get().feather_count.load(std::memory_order_relaxed);
    const u32 n = percent >= 100 ? 1 : percent >= 50 ? 2 : 3;
    if (n == 1) {
        return v.pipeline;
    }
    static std::mutex making; // (two threads may ask for the first time at once)
    std::scoped_lock lock{making};
    vk::Pipeline& made = v.every[n - 2];
    if (!made && !std::exchange(v.every_tried[n - 2], true)) {
        std::vector<u32> spv = v.wide_plain;
        if (WidenGridLoop(spv, n)) {
            const vk::Device device = instance->GetDevice();
            const vk::ShaderModule module = VkbVulkan::CompileSPV(spv, device);
            const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{.requiredSubgroupSize = 64};
            const auto [result, pipeline] = device.createComputePipeline(VK_NULL_HANDLE, {
                .stage = {.pNext = instance->IsSubgroupSize64Supported() ? &subgroup : nullptr, .stage = vk::ShaderStageFlagBits::eCompute, .module = module, .pName = "main"},
                .layout = v.pipeline_layout,
            });
            device.destroyShaderModule(module);
            made = result == vk::Result::eSuccess ? pipeline : vk::Pipeline{};
        }
        if (!made) {
            c_fewer_failed.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!made) {
        return v.pipeline;
    }
    c_fewer_dispatches.fetch_add(1, std::memory_order_relaxed);
    return made;
}
/// `held`: the lock of the variants. The compute thread comes without it (it reads only what never changes in a finished variant) and takes it for the long way of the flat user data;
/// it is given back before the job goes into the stream: a full stream waits for the resolver, that for the compute thread, and that may want this lock
bool Record(u64 ctx, u64 shader, Variant& v, u32 x, u32 y, u32 z, u64 indirect_address, std::unique_lock<std::mutex>& held) {
    Core::TestDelay::XtickTag(v.info != nullptr ? v.info->pgm_hash : shader); // stage 2 cross-tick probe: reads below belong to this program
    if (v.grid_x != 0 && indirect_address == 0 && x == 1 && y == 1 && z == 1) {
        x = v.grid_x;
        c_native_cull_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    if (Core::Vkb::FillReadersOn() || Core::Vkb::R3dTraceSize() != 0) {
        Core::Vkb::CensusTag((1ull << 63) | shader); // note 49 census: compute, the engine's shader id
    }
    if (v.multi_binding) {
        c_skip_multi_binding.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const u64 t0 = DispatchTimesOn() ? NowNs() : 0; // note 60: no clock reads per dispatch with the timers off
    const bool kept = v.footprint && Core::Trims::On(Core::Trims::KeepBatch);
    const u64 alignment = instance->StorageMinAlignment();
    std::unique_ptr<DispatchJob> job{new DispatchJob}; // filled in place, as a draw's (note 48): not made aside and moved three times
    VkbShader::PushData& push = job->push;
    TlgSettings::LeafAoLive(push.xoffset, push.yoffset); // the leaf ambient occlusion pass reads them (PushData::LeafAoStrengthIndex/RadiusIndex)
    auto& buffer_infos = job->buffer_infos;
    auto& image_infos = job->image_infos;
    const vk::CommandBuffer cmd{}; // V4g: resolved here; its commands are recorded by the recording thread (the job below)
    auto& uses = job->uses; // V4d: what the dispatch reads and writes
    CounterInits& gds_inits = job->gds_inits; // GDS offset, start value
    auto& stageable = job->stageable; // V4h: per buffer binding, read only in place
    // buffers: the engine objects' live ranges, ours in device memory for a buffer the GPU writes (V2f), else where they are in guest memory; the remainder of the offset below
    // the storage alignment goes through the push data
    // R5 (note 38): per binding, its guest range and its entry in `uses` (the written range is narrowed below when the shader proves a write window)
    boost::container::small_vector<std::pair<u64, u64>, 16> guest_of(v.buffers.size(), {0, 0});
    boost::container::small_vector<u32, 16> use_of(v.buffers.size(), ~0u);
    // issue 91: clear, sum up, normalize: each body's normals go through one scratch of the game's, here through one of its own (NormalsScratch), so the bodies need not wait for each other
    constexpr u64 ClearNormal = 0x48ff2aab, CalculateNormal = 0x9a6cbac7, NormalizeNormal = 0xf9a5a832;
    static std::atomic<u64> scratch_address{0};
    static std::atomic<u32> scratch_body{0};
    const u64 program = v.info->pgm_hash;
    const bool normals = program == ClearNormal || program == CalculateNormal || program == NormalizeNormal;
    const auto bind_window = [&](u32 index, u64 address, u64 size, const Core::Vkb::BufferWindow& of_game) {
        Core::Vkb::BufferWindow w = of_game;
        if (normals) {
            if (program == ClearNormal) {
                const bool own = Core::TestDelay::CardLanes() && Core::TestDelay::CardWaves() && w.device && w.offset == 0;
                scratch_address.store(own ? address : 0, std::memory_order_relaxed);
                scratch_body.fetch_add(1, std::memory_order_relaxed);
            }
            if (address == scratch_address.load(std::memory_order_relaxed)) {
                if (const vk::Buffer own = Stream::NormalsScratch(scratch_body.load(std::memory_order_relaxed), size); own) {
                    w.buffer = own;
                }
            }
        }
        if (index < guest_of.size()) {
            guest_of[index] = {address, size};
            use_of[index] = static_cast<u32>(uses.size());
        }
        const u64 aligned = w.offset & ~(alignment - 1);
        push.buf_offsets[index] = static_cast<u8>(w.offset - aligned);
        buffer_infos.push_back({w.buffer, aligned, size + (w.offset - aligned)});
        stageable.resize(buffer_infos.size());
        stageable.back() = !w.device && !v.info->buffers[index].is_written ? 1 : 0;
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, size, v.info->buffers[index].is_written));
        Core::Vkb::NoteBind(0, w, size, v.info->buffers[index].is_written);
        if (Core::Vkb::R3dTraceSize() != 0 && size == Core::Vkb::R3dTraceSize()) { // debug R3d trace: the traced buffer bound to a compute shader
            static std::mutex last_mutex;
            static std::map<std::pair<u64, u32>, std::pair<u64, u64>> last; // (shader, binding) -> (address, binds)
            bool changed = false;
            u64 count = 0;
            {
                std::scoped_lock lock{last_mutex};
                auto& [a, c] = last[{shader, index}];
                changed = a != address;
                a = address;
                count = ++c;
            }
            if (changed || count % 10 == 0) {
                LOG_WARNING(Render_Vulkan, "vkb R3d trace: compute {:#x} binding {} at {:#x} ({} bytes): written {}, device copy {}, bind #{} submit {}", shader, index, address, size,
                            v.info->buffers[index].is_written, w.device, count, Core::Vkb::GraphicsSubmits());
            }
            // the input's device copy as the dispatch sees it, at a few of its binds after a first-bind copy (its 3rd, 30th and 300th bind of that buffer)
            static std::unordered_map<u64, u32> binds_of;
            static std::mutex binds_mutex;
            u32 n = 0;
            {
                std::scoped_lock lock{binds_mutex};
                n = ++binds_of[address];
            }
            static const bool dump_on = [] { const char* e = std::getenv("TLG_VKB_R3D_DUMP"); return e != nullptr && e[0] == '1'; }();
            if (dump_on && !v.info->buffers[index].is_written && w.device && (n == 3 || n == 30 || n == 300)) {
                const Core::Vkb::BufferWindow dw = w;
                const u64 bytes = size, at = address, submit = Core::Vkb::GraphicsSubmits();
                Stream::Defer(Stream::Work::Other, [dw, bytes, at, n, submit](vk::CommandBuffer cmd) {
                    Core::Vkb::DumpBuffer(cmd, dw.buffer, dw.offset, bytes, fmt::format("r3d/{:x}_s{}_dev_bind{}", at, submit, n));
                });
            }
        }
        return true;
    };
    const auto bind_range = [&](u32 index, u64 address, u64 size) {
        Core::Vkb::BufferWindow w;
        return Core::Vkb::FindBuffer(address, size, w) && bind_window(index, address, size, w);
    };
    // R7 (note 56): a constant buffer renamed outside the frame ring: its bytes copied now, at the dispatch
    const auto copy_at_dispatch = [&](u32 index, u64 address, u64 size) {
        Core::TestDelay::TwinRead(4, address, size); // stage 2 census: R7 copy at the dispatch
        Stream::Slice slice{};
        for (u32 i = 0; t_taken != nullptr && i < t_taken->copied; ++i) { // (copied at the call)
            if (t_taken->copies[i].address == address && t_taken->copies[i].size == size) {
                slice = t_taken->copies[i].slice;
            }
        }
        if (slice.data == nullptr) {
            slice = Stream::HostRing(size, alignment);
            std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
        }
        if (index < guest_of.size()) {
            guest_of[index] = {address, size};
        }
        push.buf_offsets[index] = 0;
        buffer_infos.push_back({slice.buffer, slice.offset, size});
        stageable.resize(buffer_infos.size());
        stageable.back() = 0;
        return true;
    };
    // R7 (note 56): a slot's buffer by its engine object (constant buffer: where the engine renamed it; buffer view and buffer UAV: their buffer, whole, from offset 0)
    const auto bind_object = [&](u32 index, const Source& src) {
        const u64 object = SlotObject(ctx, src.kind, src.slot, v.async);
        if (object == 0) {
            return false;
        }
        Core::Vkb::BufferWindow w;
        if (src.kind == 3) {
            const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32;
            const u64 size = Rd<u32>(object, 0x180);
            if (address == 0 || size == 0) {
                return false;
            }
            if (Core::Vkb::ConstantInRing(address, size, w)) {
                Core::TestDelay::TwinRead(7, address, size); // stage 2 census: compute frame-ring constants
                return bind_window(index, address, size, w);
            }
            if (!v.info->buffers[index].is_written && size <= 65536 && !Core::Vkb::R7NoCopy()) {
                Core::Vkb::NoteConstantCopied();
                return copy_at_dispatch(index, address, size);
            }
            Core::TestDelay::TwinRead(8, address, size); // stage 2 census: compute constants bound in place
            return bind_range(index, address, size);
        }
        const bool view = (src.kind == 1 && (Rd<u32>(object, 0x44) == 1 || Rd<u32>(object, 0x44) == 0xb)) || (src.kind == 4 && Rd<u32>(object, 0x44) == 1);
        const u64 buffer = view ? Rd<u64>(object, 0x30) : 0;
        const u64 bytes = buffer != 0 ? Rd<u32>(buffer, 0x180) : 0;
        if (bytes == 0) {
            return false;
        }
        u64 offset = 0, size = bytes; // api-contract.md V4 / review A6: the view's own range of its buffer (SRV kind 1, UAV kind 4)
        const u64 memory = MemoryOf(buffer);
        const bool found = ViewWindow(object, src.kind == 1, buffer, memory, offset, size, w);
        if (src.kind == 1 && !v.info->buffers[index].is_written) {
            Core::TestDelay::TwinRead(9, memory + offset, size); // stage 2 census: compute read-only buffer view
        }
        return found && bind_window(index, memory + offset, size, w);
    };
    t_phases.Mark(Phases::Start);
    for (u32 i = 0; i < v.buffers.size(); ++i) {
        const Source& src = v.buffers[i];
        const auto& desc = v.info->buffers[i];
        bool ok = false;
        if (src.cls == Source::Class::Slot) {
            ok = bind_object(i, src);
        } else if (src.cls == Source::Class::ProgramConstant) {
            ok = src.size != 0 && bind_range(i, src.address, src.size);
        } else if (src.cls == Source::Class::Special) {
            switch (desc.buffer_type) {
            case VkbShader::BufferType::GdsBuffer:
                buffer_infos.push_back({Stream::GdsBuffer(), 0, VK_WHOLE_SIZE});
                if (v.async && (Core::TestDelay::QuestionWays() & Core::TestDelay::QuestionTogether) != 0) { // the counters it adds to, by their places (as CollectCounterInits)
                    const u32 counter_base = Rd<u32>(ctx, 0x22f8);
                    bool any = false;
                    for (u32 mask = Rd<u32>(shader, 0x100), index = 0; mask != 0 && index < 8; mask >>= 1, ++index) {
                        const u64 view = (mask & 1) != 0 ? Rd<u64>(ctx, 0x2118 + index * 8) : 0;
                        if (view != 0 && IsHeapPointer(view) && Rd<u32>(view, 0x44) == 1 && (Rd<u8>(view, 0x50) & 2) != 0) {
                            uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), counter_base + index * 4ull, 4, desc.is_written));
                            any = true;
                        }
                    }
                    if (any) {
                        ok = true;
                        break;
                    }
                }
                uses.push_back(Stream::BufferUse(Stream::GdsBuffer(), 0, VK_WHOLE_SIZE, desc.is_written));
                ok = true;
                break;
            case VkbShader::BufferType::Flatbuf: {
                if (v.flat_direct && Core::Trims::On(Core::Trims::FlatDirect)) {
                    const u64 bytes = std::max<u64>(v.info->flattened_ud_buf.size() * sizeof(u32), 16);
                    const Stream::Slice slice = Stream::HostRing(bytes, alignment);
                    u32* const words = static_cast<u32*>(static_cast<void*>(slice.data));
                    bool all = true;
                    for (const Variant::FlatWord& f : v.flat_words) {
                        u32 w = 0;
                        all &= Core::NativeDraw::ComputeDescriptorWord(ctx, v.async, f.kind, f.slot, f.word, w);
                        words[f.at] = w;
                    }
                    if (all) [[likely]] {
                        if (Core::Trims::On(Core::Trims::FlatCheck)) {
                            const std::unique_lock for_live = held.owns_lock() ? std::unique_lock<std::mutex>{} : std::unique_lock{mutex};
                            BuildLayout(ctx, shader, v.async, false, v.live);
                            v.info->user_data = std::span<const u32>{v.live.sgpr.data(), v.live.sgpr.size()};
                            v.info->RefreshFlatBuf();
                            for (const Variant::FlatWord& f : v.flat_words) {
                                c_flat_checked.fetch_add(1, std::memory_order_relaxed);
                                if (words[f.at] != v.info->flattened_ud_buf[f.at] && c_flat_different.fetch_add(1, std::memory_order_relaxed) < 20) {
                                    LOG_ERROR(Render_Vulkan, "flat word: shader {:#x} async {} word {} (kind {} slot {} word {}): {:#x}, the long way {:#x}", v.info->pgm_hash, v.async, f.at, f.kind, f.slot,
                                              f.word, words[f.at], v.info->flattened_ud_buf[f.at]);
                                }
                            }
                        }
                        buffer_infos.push_back({slice.buffer, slice.offset, bytes});
                        c_flat_direct.fetch_add(1, std::memory_order_relaxed);
                        ok = true;
                        break;
                    }
                }
                // RESIDUAL (stated in the plan's notes): the flat user data is the shader's own table walk over descriptor words, rebuilt from the engine objects per dispatch
                const std::unique_lock for_live = held.owns_lock() ? std::unique_lock<std::mutex>{} : std::unique_lock{mutex};
                if (t_runner) {
                    c_ct_long_flat.fetch_add(1, std::memory_order_relaxed);
                }
                BuildLayout(ctx, shader, v.async, false, v.live);
                v.info->user_data = std::span<const u32>{v.live.sgpr.data(), v.live.sgpr.size()};
                v.info->RefreshFlatBuf();
                if ((t_taken != nullptr && t_taken->expected) || t_keep != nullptr) { // (check only) the compute thread, and the check's other side
                    const auto& flat = v.info->flattened_ud_buf;
                    for (u32 w = 0; w + 1 < flat.size(); ++w) {
                        for (u32 k = 0; k < v.live.tables.size(); ++k) {
                            const u64 begin = reinterpret_cast<u64>(v.live.tables[k]->data()), end = begin + v.live.tables[k]->size() * sizeof(u32);
                            const u64 value = u64{flat[w + 1]} << 32 | flat[w];
                            if (value >= begin && value < end && ((value - begin) & 3) == 0) {
                                job->table_words.push_back({static_cast<u32>(buffer_infos.size()), w, k << 24 | static_cast<u32>((value - begin) / 4)});
                                job->table_words.push_back({static_cast<u32>(buffer_infos.size()), w + 1, k << 24});
                            }
                        }
                    }
                }
                const u64 bytes = std::max<u64>(v.info->flattened_ud_buf.size() * sizeof(u32), 16);
                const Stream::Slice slice = Stream::HostRing(bytes, alignment);
                std::memset(slice.data, 0, bytes);
                std::memcpy(slice.data, v.info->flattened_ud_buf.data(), v.info->flattened_ud_buf.size() * sizeof(u32));
                buffer_infos.push_back({slice.buffer, slice.offset, bytes});
                c_flat_rebuilt.fetch_add(1, std::memory_order_relaxed);
                ok = true;
                break;
            }
            case VkbShader::BufferType::SharedMemory: {
                const u64 groups = indirect_address != 0 ? 0 : static_cast<u64>(x) * y * z;
                const u64 bytes = static_cast<u64>(v.program.SharedMemSize()) * groups;
                if (bytes == 0 || bytes > (8ull << 20)) {
                    c_skip_shared_memory.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                const Stream::Slice slice = Stream::HostRing(bytes, alignment);
                std::memset(slice.data, 0, bytes);
                buffer_infos.push_back({slice.buffer, slice.offset, bytes});
                ok = true;
                break;
            }
            default:
                c_skip_special.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        if (!ok) {
            c_skip_buffer.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        t_phases.Mark(src.cls == Source::Class::Slot ? (src.kind == 3 ? Phases::Constant : Phases::View) : desc.buffer_type == VkbShader::BufferType::Flatbuf ? Phases::Flat : Phases::Other);
    }
    if (LanternCensusOn() && v.info) {
        LanternNote(v.info->pgm_hash, v, guest_of, x, y, z);
    }
    // lantern waits, exact rule: the records this dispatch processes (constant buffer binding 0: count at dword 104, first at 106; thread i takes record first + i while
    // i < count) and the particle slot each names (binding 1, the CPU-written emitter records of 60 dwords: slot at dword 6); all four shaders have this layout
    Stream::LanternFootprint& lantern = job->lantern;
    if (v.footprint && guest_of[0].first != 0 && guest_of[0].second >= 107 * 4 && guest_of[1].first != 0 && indirect_address == 0) {
        u32 count = 0, first = 0;
        const u64 constants = kept ? SlotObject(ctx, 3, v.buffers[0].slot, v.async) : 0;
        if (constants != 0 && t_batch.buffer == constants && t_batch.stamp == Rd<u32>(constants, 0x160) && t_batch.address == guest_of[0].first) {
            count = t_batch.count, first = t_batch.first; // as they were written: the memory they went to is slow to read right after
            c_batch_kept.fetch_add(1, std::memory_order_relaxed);
            if (Core::Trims::On(Core::Trims::FlatCheck) &&
                (count != *reinterpret_cast<const u32*>(guest_of[0].first + 104 * 4) || first != *reinterpret_cast<const u32*>(guest_of[0].first + 106 * 4))) {
                c_batch_different.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            count = *reinterpret_cast<const u32*>(guest_of[0].first + 104 * 4);
            first = *reinterpret_cast<const u32*>(guest_of[0].first + 106 * 4);
            c_batch_read.fetch_add(1, std::memory_order_relaxed);
        }
        const u32 n = count; // (every record the guard lets through: a superset of what the threads reach, so the footprint is never too small)
        bool ok = n <= 4096 && (static_cast<u64>(first) + n) * 240 <= guest_of[1].second;
        for (u32 g = 0; ok && g < n; ++g) {
            const u32 slot = *reinterpret_cast<const u32*>(guest_of[1].first + (static_cast<u64>(first + g) * 60 + 6) * 4);
            if (slot == 0) {
                continue;
            }
            if (lantern.slot_count == lantern.slots.size()) {
                ok = false; // more slots than the footprint holds: keep the wait
                break;
            }
            lantern.slots[lantern.slot_count++] = slot;
        }
        lantern.known = ok;
        lantern.record_begin = first, lantern.record_end = first + n;
    }
    t_phases.Mark(Phases::Footprint);
    if (WriteWindowsOn() && !v.windows.empty()) {
        const auto read_cb = [&](u32 binding, u32 index, u64& out) {
            if (binding >= guest_of.size() || guest_of[binding].first == 0 || (static_cast<u64>(index) + 1) * 4 > guest_of[binding].second) {
                return false;
            }
            out = *reinterpret_cast<const u32*>(guest_of[binding].first + static_cast<u64>(index) * 4);
            return true;
        };
        for (u32 i = 0; i < v.windows.size() && i < use_of.size(); ++i) {
            if (!v.windows[i].valid || use_of[i] == ~0u || use_of[i] >= uses.size()) {
                continue;
            }
            Stream::Use& u = uses[use_of[i]];
            const u64 misalign = u.begin - (u.begin & ~(alignment - 1));
            u64 lo = 0, hi = 0;
            if ((misalign & 3) != 0 || u.end == ~0ull ||
                !Core::Vkb::WriteWindow::Evaluate(v.windows[i], v.program.num_thread_x.full, indirect_address != 0 ? 0u : x, read_cb, lo, hi)) {
                c_window_whole.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const u64 size = u.end - u.begin;
            const u64 b = std::min(lo * 4, size), e = std::min(hi * 4, size);
            u.end = u.begin + e;
            u.begin = u.begin + std::min(b, e);
            c_window_narrowed.fetch_add(1, std::memory_order_relaxed);
            if (u.begin == u.end) {
                c_window_empty.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    // images: our view of the engine view in the slot (its image in the general layout)
    for (u32 i = 0; i < v.images.size(); ++i) {
        const Source& src = v.images[i];
        const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : 0;
        vk::ImageView view{};
        vk::Image image{};
        if (object == 0 || !Core::Vkb::ViewForCompute(Rd<u64>(object, 0x10), v.image_types[i], cmd, view, &image)) {
            c_skip_image.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        image_infos.push_back({{}, view, vk::ImageLayout::eGeneral});
        uses.push_back(Stream::ImageUse(image, v.info->images[i].is_written));
    }
    t_phases.Mark(Phases::Images);
    // samplers: ours from the engine sampler's description
    auto& sampler_infos = job->sampler_infos;
    const Core::Vkb::Aa::SamplerLook look = v.samplers.empty() && Core::Trims::On(Core::Trims::KeepBatch) ? Core::Vkb::Aa::SamplerLook{} : Core::Vkb::Aa::LookFor(0); // issue 42: compute gets the anisotropy setting, never the scene bias (their rule)
    for (u32 si = 0; si < v.samplers.size(); ++si) {
        const Source& src = v.samplers[si];
        const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : 0;
        const bool compare = si < v.info->samplers.size() && v.info->samplers[si].is_depth;
        const Core::Vkb::Aa::SamplerLook own = Core::Vkb::Aa::ForSampler(look, compare);
        const vk::Sampler sampler = object != 0 ? Core::Vkb::SamplerFor(object, compare, own.bias_q, own.aniso) : vk::Sampler{};
        if (!sampler) {
            c_skip_sampler.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        sampler_infos.push_back({sampler, {}, vk::ImageLayout::eUndefined});
    }
    t_phases.Mark(Phases::Samplers);
    vk::Buffer args_buffer{};
    u64 args_offset = 0;
    if (indirect_address != 0) {
        Core::Vkb::BufferWindow w;
        if (!Core::Vkb::FindBuffer(indirect_address, 12, w) || (w.offset & 3) != 0) {
            c_skip_indirect_args.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        args_buffer = w.buffer, args_offset = w.offset;
        uses.push_back(Stream::BufferUse(w.buffer, w.offset, 12, false));
    }
    auto& image_types = job->image_types;
    for (u32 i = 0; i < image_infos.size(); ++i) {
        image_types.push_back(v.info->images[i].is_written ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eSampledImage);
    }
    // append / consume counters that start at a value: our GDS gets it in front of the dispatch (the engine's DMA packet on the console)
    CollectCounterInits(ctx, shader, v.async, gds_inits);
    // api-contract.md W7 census (debug): device dispatches with a counter UAV
    if (!v.async && Core::Vkb::ContractCensusOn()) {
        for (u32 index = 0; index < 8; ++index) {
            const u64 view = Rd<u64>(ctx, 0x2098 + index * 8);
            if (view != 0 && IsHeapPointer(view) && Rd<u32>(view, 0x44) == 1 && (Rd<u8>(view, 0x50) & 2) != 0) {
                Core::Vkb::ContractNote(Rd<u32>(ctx, 0x20d8 + index * 4) != 0xffffffffu ? "W7 device dispatch with a counter UAV and an initial count"
                                                                                          : "W7 device dispatch with a counter UAV, count kept");
            }
        }
    }
    const std::unique_lock for_log = DevLog::On() && !held.owns_lock() ? std::unique_lock{mutex} : std::unique_lock<std::mutex>{};
    static std::unordered_map<u64, bool> logged_shaders; // a developer dump (Vkb::DevLog): what each new shader binds; the shaders are counted at their first variant
    if (const u64 sid = Rd<u64>(shader, 0x10); DevLog::On() && !logged_shaders[sid]) {
        logged_shaders[sid] = true;
        std::string text;
        for (u32 i = 0; i < v.buffers.size(); ++i) {
            const auto& d = v.info->buffers[i];
            text += fmt::format(" b{}[{} k{} s{} type{} {} {}B]", i, static_cast<u32>(v.buffers[i].cls), v.buffers[i].kind, v.buffers[i].slot, static_cast<u32>(d.buffer_type),
                                d.is_written ? "W" : "R", i < buffer_infos.size() ? buffer_infos[i].range : 0);
        }
        for (u32 i = 0; i < v.images.size(); ++i) {
            const u64 object = v.images[i].cls == Source::Class::Slot ? SlotObject(ctx, v.images[i].kind, v.images[i].slot, v.async) : 0;
            text += fmt::format(" i{}[k{} s{} {} {}]", i, v.images[i].kind, v.images[i].slot, v.info->images[i].is_written ? "W" : "R",
                                object != 0 ? Core::Vkb::DescribeView(Rd<u64>(object, 0x10)) : std::string("no view")); // note 41: what each image is
        }
        for (u32 i = 0; i < v.samplers.size(); ++i) {
            const u64 object = v.samplers[i].cls == Source::Class::Slot ? SlotObject(ctx, v.samplers[i].kind, v.samplers[i].slot, v.async) : 0;
            text += fmt::format(" s{}[s{} {}{}]", i, v.samplers[i].slot, Core::Vkb::DescribeSampler(object), v.info->samplers[i].is_depth ? " cmp" : ""); // note 41
        }
        LOG_INFO(Render_Vulkan, "vkb bindings: shader {} hash {:#x} groups {}x{}x{} lds {} B:{}", sid, v.info->pgm_hash, x, y, z, v.program.SharedMemSize(), text);
    }
    // V4g: the commands, on the recording thread (in the order of the engine's calls)
    // note 41, debug only: TLG_VKB_IMAGE_DUMP_CS=<shader hash> (TLG_VKB_IMAGE_DUMP_AT=<graphics submit>, default 2600; TLG_VKB_IMAGE_DUMP_NTH=<n>, default 0: the n-th
    // such dispatch from then on) dumps its images right after the dispatch, once
    std::vector<std::pair<u64, std::string>> dump_views;
    {
        static const u64 dump_cs = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_CS"); return e != nullptr ? std::strtoull(e, nullptr, 16) : 0ull; }();
        static const u64 dump_at = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_AT"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 2600ull; }();
        static const u64 dump_nth = [] { const char* e = std::getenv("TLG_VKB_IMAGE_DUMP_NTH"); return e != nullptr ? std::strtoull(e, nullptr, 10) : 0ull; }();
        static std::atomic<u64> seen{0};
        if (dump_cs != 0 && v.info && v.info->pgm_hash == dump_cs && Core::Vkb::GraphicsSubmits() >= dump_at && seen.fetch_add(1) == dump_nth) {
            for (u32 i = 0; i < v.images.size(); ++i) {
                const Source& src = v.images[i];
                const u64 object = src.cls == Source::Class::Slot ? SlotObject(ctx, src.kind, src.slot, v.async) : 0;
                if (object != 0) {
                    dump_views.push_back({Rd<u64>(object, 0x10), fmt::format("cs_i{}_k{}_s{}{}", i, src.kind, src.slot, v.info->images[i].is_written ? "_W" : "")});
                }
            }
            LOG_INFO(Render_Vulkan, "vkb image dump: dispatch of {:#x} groups {}x{}x{} async {}: {} images", dump_cs, x, y, z, v.async, dump_views.size());
            // the buffers as the engine's memory holds them now (what the CPU wrote; a buffer the GPU writes is not current here)
            const auto dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            for (u32 i = 0; i < guest_of.size(); ++i) {
                if (guest_of[i].first != 0 && guest_of[i].second != 0 && guest_of[i].second <= (64ull << 20)) {
                    if (FILE* f = std::fopen((dir / fmt::format("cs_b{}_{:#x}_{}B.raw", i, guest_of[i].first, guest_of[i].second)).string().c_str(), "wb")) {
                        std::fwrite(reinterpret_cast<const void*>(guest_of[i].first), 1, guest_of[i].second, f);
                        std::fclose(f);
                    }
                }
            }
        }
    }
    const bool dump_buffers = !dump_views.empty(); // the TLG_VKB_IMAGE_DUMP_CS dump only (the frame dump takes images alone)
    FrameDumpDispatch(ctx, v, dump_views);
    if (v.info->pgm_hash == Core::Vkb::Aa::CombineCs) [[unlikely]] {
        Core::Vkb::Aa::FollowMenu(); // live AA switching: the in-game Anti-aliasing choice, read in game order
    }
    const bool aa_combine = v.info->pgm_hash == Core::Vkb::Aa::CombineCs && Core::Vkb::Aa::On();
    const bool fg_combine = v.info->pgm_hash == Core::Vkb::Aa::CombineCs && Core::Vkb::Aa::FgInputsWanted(); // F2b: an AA, or frame generation without one
    const std::array<float, 2> aa_jitter = aa_combine ? Core::Vkb::Aa::OnCombineQueued() : std::array<float, 2>{};
    const bool aa_cut = fg_combine && Core::Vkb::Aa::TakeFrameCut(); // K4: the frame's camera cut, taken in game order with its jitter
    auto fg_camera = fg_combine ? Core::Vkb::FgCamera::Take(aa_cut) : nullptr; // F2b G2: its camera for DLSS frame generation (null when FG is off)
    t_phases.Mark(Phases::Between);
    job->work = Stream::Work::Dispatch;
    job->aa_jitter = aa_jitter, job->aa_cut = aa_cut, job->fg_camera = std::move(fg_camera);
    job->dump_views = std::move(dump_views), job->dump_buffers = dump_buffers;
    job->pipeline = v.grid_x != 0 && x == v.grid_x ? FeatherPipeline(v) : v.pipeline, job->layout = v.pipeline_layout;
    job->args_buffer = args_buffer, job->args_offset = args_offset;
    job->x = x, job->y = y, job->z = z;
    job->sid = Rd<u64>(shader, 0x10), job->hash = v.info->pgm_hash, job->job_async = v.async;
    if (t_keep != nullptr) [[unlikely]] {
        *t_keep = std::move(job);
        return true;
    }
    if (t_taken != nullptr && t_taken->expected) [[unlikely]] {
        CompareJobs(v, *job, *t_taken->expected);
    }
    if (held.owns_lock()) {
        held.unlock();
    }
    Stream::Enqueue(std::move(job));
    t_phases.Mark(Phases::Queue);
    if (Core::Trims::On(Core::Trims::FlatCheck)) [[unlikely]] {
        NoteRun(v.info->pgm_hash);
    }
    if (JobCensusOn()) [[unlikely]] {
        const std::scoped_lock again{mutex};
        JobCensus(ctx, v, x, y, z);
    }
    c_recorded.fetch_add(1, std::memory_order_relaxed);
    if (v.async) {
        c_async_recorded.fetch_add(1, std::memory_order_relaxed);
    }
    Core::Vkb::Census::Work(v.async ? 2 : 1, v.info ? v.info->pgm_hash : 0, x, y, z);
    // the glitch marker's and the frame walk's draw table: one row per dispatch (count / instances = groups x / y; draw class 3 compute)
    if (Core::Marker::Enabled()) {
        Core::Marker::NoteRow({.vs_hash = v.info ? v.info->pgm_hash : 0ull,
                               .frame = static_cast<u32>(Core::DebugServer::PresentCount()),
                               .count = x,
                               .instances = y,
                               .kind = static_cast<u8>(indirect_address != 0 ? 3 : 2),
                               .draw_class = 3,
                               .flags = static_cast<u8>(2 | (v.async ? 4 : 0))});
    }
    if (DispatchTimesOn()) {
        c_record_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
    }
    return true;
}

// ---- Runs of compute jobs on a thread of their own (TLG_VKB_COMPUTE_THREAD=1, 2 also checks; live /test_delay?compute_thread=)
// Nearly all compute jobs of a picture come in runs of 8 and more with nothing between them (counted: 97 %). The drawing thread only copies what a job reads of the engine's context and
// goes on; before its next other job goes into the stream (or after RunJobs jobs) the run gets a place there, and the compute thread makes the jobs into it, with the same code.
// What stays on the drawing thread: jobs the game waits for (the physics question), the picture's combine (it takes the frame's state), shaders that write images (a new image's first
// layout change has to come with its first use in the stream) and every shader's first job.
constexpr u32 RunJobs = 32, MostRuns = 16;
constexpr u64 CtxStride = 0x1080; ///< the copies of a run's device contexts lie over one another this far apart: the words a job reads do not meet (checked below)
/// An async context's copy is a block of its own: its layout also reads the global table's address (+ 0x118) and the shader's table (+ 0x138, up to 0x600 words; BuildAsyncLayout)
constexpr u64 AsyncCtxBytes = 0x2300;
struct Piece {
    u32 from, bytes;
};
constexpr std::array<Piece, 3> AsyncPieces{{{0x118, 8}, {0x1940, 8}, {0x1d10, AsyncCtxBytes - 0x1d10}}};
constexpr std::array<Piece, 6> DevicePieces{{{0x500, 0x80}, {0x1980, 0x400}, {0x2000, 0x100}, {0x4670, 8}, {0x12f30, 8}, {0x130b8, 8}}};
/// Two device context jobs of a run: their words lie at the same address only if two different places are the same after division by the stride
constexpr bool PiecesMeet() {
    std::array<bool, CtxStride / 8> taken{};
    for (u32 at = 0; at < 0x13100; at += 8) {
        bool read = false;
        for (const Piece& p : DevicePieces) {
            read = read || (at >= p.from && at < p.from + p.bytes);
        }
        if (read && taken[at % CtxStride / 8]) {
            return true;
        }
        taken[at % CtxStride / 8] |= read;
    }
    return false;
}
static_assert(!PiecesMeet());
struct Run {
    std::unique_ptr<u8[]> contexts, async_contexts;
    std::array<u8*, RunJobs> constants{}; ///< per job, Taken::Constants copies of engine buffer objects, in the game's heap (our backend tells engine objects by their address)
    std::array<Taken, RunJobs> jobs;
    u32 count{};
    Stream::Splice* splice{};
    Core::Vkb::Aa::FrameState aa{};
    u32 twin_image{};
    u64 xtick_gen{};
};
enum Kept : u32 { KeptNew, KeptStays, KeptState, KeptConstant, KeptViews, KeptNoRun, KeptCount };
struct ComputeThreadState {
    std::mutex m;
    std::vector<Run*> free_runs;
    u32 made{};
    std::deque<Run*> sent;
    std::atomic<u32> news{0}, asleep{0};
    bool started{};
    std::atomic<u64> runs{0}, jobs{0}, faults{0}, work_ns{0}, wakes{0};
    std::array<std::atomic<u64>, KeptCount> kept{};
};
ComputeThreadState& CT() {
    static ComputeThreadState state;
    return state;
}
thread_local bool t_draws = false; ///< the game's drawing thread
thread_local Run* t_run = nullptr; ///< its open run
/// Mode 3, the default: by itself. The compute thread pays where the drawing thread is what a picture waits for (heaviest scene, RTX 4090: +7 to +9 % pictures), and costs a little where it is
/// not (spears: 0 to -3 %). So: on when the drawing thread works more than 88 % of the time, off again below 82 %, twice in a row. Looked at every 0.7 s, on that thread itself (NoteFlip)
constexpr u32 ModeAuto = 3, AutoOnAbove = 88, AutoOffBelow = 82; // (with it on the heaviest scene still shows 93 %, for its pictures get shorter; spears 78 %, without it 69 to 78 %)
std::atomic<bool> auto_on{false};
std::atomic<u32> auto_busy{0}; ///< the last look, percent
std::atomic<u64> auto_changes{0};
u32 WantedMode() {
    static const u32 env = [] { const char* e = std::getenv("TLG_VKB_COMPUTE_THREAD"); return e != nullptr && e[0] >= '0' && e[0] <= '3' ? static_cast<u32>(e[0] - '0') : std::thread::hardware_concurrency() >= 12 ? ModeAuto : 0u; }(); // (few processor threads: no thread more)
    const int live = Core::TestDelay::ComputeThread();
    return live >= 0 ? std::min<u32>(static_cast<u32>(live), ModeAuto) : env;
}
u32 RunMode() { // 0 off, 1 on, 2 check
    const u32 mode = WantedMode();
    return mode != ModeAuto ? mode : auto_on.load(std::memory_order_relaxed) ? 1u : 0u;
}
/// Processor time of the calling thread
u64 ThreadCpuNs() {
#ifdef _WIN32
    FILETIME made, gone, kernel, user;
    if (GetThreadTimes(GetCurrentThread(), &made, &gone, &kernel, &user) == 0) {
        return 0;
    }
    const auto ticks = [](const FILETIME& t) { return static_cast<u64>(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100;
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<u64>(t.tv_sec) * 1'000'000'000 + static_cast<u64>(t.tv_nsec);
#endif
}
/// Which shaders may go, by the engine's shader object (the drawing thread's own table): known after a shader's first job
struct ShaderKind {
    u64 shader{}, sid{};
    bool goes{};
};
constexpr u32 KindProbes = 4;
thread_local std::unique_ptr<std::array<ShaderKind, 2048 + KindProbes>> t_kinds;
ShaderKind* KindOf(u64 shader, bool make) {
    if (!t_kinds) {
        t_kinds = std::make_unique<std::array<ShaderKind, 2048 + KindProbes>>();
    }
    const u64 sid = Rd<u64>(shader, 0x10);
    ShaderKind* const at = &(*t_kinds)[((shader >> 4) ^ (shader >> 15)) & 2047];
    for (u32 i = 0; i < KindProbes; ++i) {
        if (at[i].shader == shader && at[i].sid == sid) {
            return &at[i];
        }
    }
    if (!make) {
        return nullptr;
    }
    ShaderKind* place = &at[sid % KindProbes];
    for (u32 i = 0; i < KindProbes; ++i) {
        if (at[i].shader == 0) {
            place = &at[i];
            break;
        }
    }
    *place = {shader, sid, false};
    return place;
}
void NoteKind(u64 shader, const Variant& v) {
    if (!t_draws || t_runner || RunMode() == 0 || !v.ok || !v.info || KindOf(shader, false) != nullptr) {
        return;
    }
    const u64 hash = v.info->pgm_hash;
    bool goes = !v.multi_binding && hash != 0xe15f3156 && hash != 0x9369a7f3 /* the physics question */ && hash != Core::Vkb::Aa::CombineCs;
    for (const auto& image : v.info->images) {
        goes = goes && !image.is_written;
    }
    KindOf(shader, true)->goes = goes;
}
Run* GetRun() {
    ComputeThreadState& ct = CT();
    {
        std::scoped_lock lock{ct.m};
        if (!ct.free_runs.empty()) {
            Run* const run = ct.free_runs.back();
            ct.free_runs.pop_back();
            return run;
        }
        if (ct.made == MostRuns) {
            return nullptr;
        }
        ++ct.made;
    }
    auto run = std::make_unique<Run>();
    run->contexts = std::make_unique<u8[]>(0x13100 + u64{RunJobs} * CtxStride);
    run->async_contexts = std::make_unique<u8[]>(u64{RunJobs} * AsyncCtxBytes);
    using GuestMalloc = u64(PS4_SYSV_ABI*)(u64); // the game's malloc (libc thunk 0x024bdc18), on the engine's thread
    const u64 block = reinterpret_cast<GuestMalloc>(Core::NativeGuest::Global(0x024bdc18))(u64{RunJobs} * Taken::Constants * 0x200 + 0x40);
    if (!IsHeapPointer(block)) {
        return nullptr; // (counted as made: not asked again for ever)
    }
    for (u32 i = 0; i < RunJobs; ++i) {
        run->constants[i] = reinterpret_cast<u8*>(((block + 0x3f) & ~u64{0x3f}) + u64{i} * Taken::Constants * 0x200);
    }
    return run.release();
}
void PutRun(Run* run) {
    run->count = 0;
    std::scoped_lock lock{CT().m};
    CT().free_runs.push_back(run);
}
void MakeTaken(Taken& j) {
    t_taken = &j;
    t_batch = j.batch;
    const Core::Vkb::QueueScope queue_scope{j.queue};
    j.async ? DispatchAsync(j.ctx, j.x, j.y, j.z) : Dispatch(j.ctx, j.x, j.y, j.z, j.indirect);
    t_taken = nullptr;
}
void ComputeThreadMain() {
    Common::SetCurrentThreadName("vkb:Compute");
    ComputeThreadState& ct = CT();
    t_runner = true;
    for (;;) {
        const u32 seen = ct.news.load(std::memory_order_seq_cst);
        Run* run = nullptr;
        {
            std::scoped_lock lock{ct.m};
            if (!ct.sent.empty()) {
                run = ct.sent.front();
                ct.sent.pop_front();
            }
        }
        if (run == nullptr) { // a short look (the next run is often near), then asleep
            bool came = false;
            for (u32 i = 0, n = Core::TestDelay::ComputeSpin(); i < n && !came; ++i) {
                came = ct.news.load(std::memory_order_relaxed) != seen;
                _mm_pause();
            }
            if (!came) {
                ct.asleep.store(1, std::memory_order_seq_cst);
                ct.news.wait(seen, std::memory_order_seq_cst);
                ct.asleep.store(0, std::memory_order_seq_cst);
            }
            continue;
        }
        const u64 t0 = NowNs();
        Stream::SinkTo(run->splice);
        Core::TestDelay::TwinImageThread(true, run->twin_image);
        Core::TestDelay::XtickThread(true, run->xtick_gen);
        Core::Vkb::Aa::UseFrameState(&run->aa);
        for (u32 i = 0; i < run->count; ++i) {
            if (!Core::NativeDraw::GuardedCall([](void* p) { MakeTaken(*static_cast<Taken*>(p)); }, &run->jobs[i])) {
                t_taken = nullptr;
                ct.faults.fetch_add(1, std::memory_order_relaxed);
            }
            run->jobs[i].expected.reset();
        }
        Core::Vkb::Aa::UseFrameState(nullptr);
        Core::TestDelay::XtickThread(false, 0);
        Core::TestDelay::TwinImageThread(false, ~0u);
        Stream::SinkTo(nullptr);
        Stream::CloseSplice(run->splice);
        run->splice = nullptr;
        ct.work_ns.fetch_add(NowNs() - t0, std::memory_order_relaxed);
        PutRun(run);
    }
}
/// The open run goes: its place in the stream is here. Called by the stream before this thread's next job, and when the run is full
void SendRun() {
    Run* const run = std::exchange(t_run, nullptr);
    Stream::CallBeforeNextJob(nullptr);
    if (run == nullptr) {
        return;
    }
    if (run->count == 0) {
        PutRun(run);
        return;
    }
    ComputeThreadState& ct = CT();
    run->aa = Core::Vkb::Aa::TakeFrameState();
    run->twin_image = Core::TestDelay::TwinImageNow();
    run->xtick_gen = Core::TestDelay::XtickGenNow();
    bool asks = false; // (the drawing thread made some of the question itself: the question's later jobs stay behind this run)
    for (u32 i = 0; i < run->count; ++i) {
        asks |= run->jobs[i].queue == 1;
    }
    run->splice = Stream::OpenSpliceNoHook(asks);
    run->splice->label = 12; // census: the wait by kind
    ct.runs.fetch_add(1, std::memory_order_relaxed);
    ct.jobs.fetch_add(run->count, std::memory_order_relaxed);
    {
        std::scoped_lock lock{ct.m};
        ct.sent.push_back(run);
        if (!ct.started) {
            ct.started = true;
            std::thread{ComputeThreadMain}.detach();
        }
    }
    ct.news.fetch_add(1, std::memory_order_seq_cst);
    if (ct.asleep.load(std::memory_order_seq_cst) != 0) {
        ct.wakes.fetch_add(1, std::memory_order_relaxed);
        ct.news.notify_one();
    }
}
/// May this job go to the compute thread at all?
bool MayGo(u64 shader) {
    ComputeThreadState& ct = CT();
    const ShaderKind* const kind = KindOf(shader, false);
    if (kind == nullptr || !kind->goes) {
        ct.kept[kind == nullptr ? KeptNew : KeptStays].fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (Core::FrameWalk::DebuggerMode() || frame_dump.armed.load(std::memory_order_relaxed) || JobCensusOn() || LanternCensusOn() || DispatchTimesOn() ||
        Core::Vkb::FillReadersOn() || Core::Vkb::R3dTraceSize() != 0 || Core::Vkb::ContractCensusOn() || Core::Vkb::LateDataNow() ||
        !Stream::RecorderOn()) { // without the recording thread nobody takes a placeholder's jobs
        ct.kept[KeptState].fetch_add(1, std::memory_order_relaxed); // tools that want the jobs in the order of the calls; data the game still writes
        return false;
    }
    return true;
}
/// Takes the job into the open run (or a new one). False: nothing is taken, the caller makes it here
bool Take(u64 ctx, bool async, u64 shader, u32 x, u32 y, u32 z, u64 indirect, std::unique_ptr<DispatchJob> expected) {
    ComputeThreadState& ct = CT();
    const auto keep = [&](Kept why) {
        ct.kept[why].fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    Stream::CloseDrawBatch(Stream::Work::Dispatch); // the draws so far come first (and the run before them, if one is open)
    if (t_run == nullptr) {
        t_run = GetRun();
        if (t_run == nullptr) {
            return keep(KeptNoRun);
        }
        Stream::CallBeforeNextJob(&SendRun);
    }
    Run& run = *t_run;
    const u32 n = run.count;
    Taken& j = run.jobs[n];
    const u64 copy = async ? reinterpret_cast<u64>(run.async_contexts.get()) + u64{n} * AsyncCtxBytes : reinterpret_cast<u64>(run.contexts.get()) + u64{n} * CtxStride;
    const auto take_pieces = [&](const auto& pieces) {
        for (const Piece p : pieces) {
            std::memcpy(reinterpret_cast<void*>(copy + p.from), reinterpret_cast<const void*>(ctx + p.from), p.bytes);
        }
    };
    async ? take_pieces(AsyncPieces) : take_pieces(DevicePieces);
    if (async) {
        if (const u32 words = Rd<u16>(shader, 0x130); words <= 0x600) { // (more: the layout refuses the shader without reading)
            std::memcpy(reinterpret_cast<void*>(copy + 0x138), reinterpret_cast<const void*>(ctx + 0x138), words * sizeof(u32));
        }
    }
    // the constant buffers: a copy of each object as it is now
    j.copied = 0, j.memories = 0, j.batch = {};
    u32 used = 0;
    for (u32 mask = Rd<u32>(shader, 0xe0) & 0xffffu; mask != 0; mask &= mask - 1) {
        const u64 slot = copy + (async ? 0x21f8 : 0x500) + u64{static_cast<u32>(std::countr_zero(mask))} * 8;
        const u64 object = *reinterpret_cast<const u64*>(slot);
        if (object == 0) {
            continue;
        }
        if (!IsHeapPointer(object) || (object & 7) != 0 || used == Taken::Constants) {
            return keep(KeptConstant);
        }
        const u64 address = static_cast<u64>(Rd<u32>(object, 0x60)) | static_cast<u64>(Rd<u32>(object, 0x64) & 0xffu) << 32, size = Rd<u32>(object, 0x180);
        Core::Vkb::BufferWindow w;
        if (address != 0 && size != 0 && !Core::Vkb::ConstantInRing(address, size, w)) { // (Record copies its bytes at the dispatch: that is now)
            if (size > 65536 || Core::Vkb::R7NoCopy()) {
                return keep(KeptConstant);
            }
            const Stream::Slice slice = Stream::HostRing(size, instance->StorageMinAlignment());
            std::memcpy(slice.data, reinterpret_cast<const void*>(address), size);
            j.copies[j.copied++] = {address, size, slice};
        }
        u8* const clone = run.constants[n] + u64{used++} * 0x200;
        std::memcpy(clone, reinterpret_cast<const void*>(object), 0x200);
        *reinterpret_cast<u64*>(slot) = reinterpret_cast<u64>(clone);
        if (t_batch.buffer == object) {
            j.batch = t_batch;
            j.batch.buffer = reinterpret_cast<u64>(clone);
        }
    }
    // the buffers behind the views: the memory they have now
    const auto view = [&](u64 slot) {
        const u64 object = *reinterpret_cast<const u64*>(slot);
        if (object == 0 || !IsHeapPointer(object) || (object & 7) != 0) {
            return true;
        }
        if (const u32 type = Rd<u32>(object, 0x44); type != 1 && type != 0xb) {
            return true;
        }
        const u64 buffer = Rd<u64>(object, 0x30);
        if (buffer == 0) {
            return true;
        }
        if (j.memories == Taken::Memories) {
            return false;
        }
        j.memory[j.memories++] = {buffer, Rd<u64>(buffer, 0x30)};
        return true;
    };
    bool all = true;
    for (u32 half = 0; half < (async ? 1u : 2u); ++half) {
        for (u64 bits = async ? Rd<u32>(shader, 0xf0) : Rd<u64>(shader, 0xf0 + half * 8); bits != 0; bits &= bits - 1) {
            all = all && view(copy + (async ? 0x1d18 : 0x1980) + (half * 64 + static_cast<u32>(std::countr_zero(bits))) * 8);
        }
    }
    for (u32 bits = Rd<u32>(shader, 0x100) & 0xffu; bits != 0; bits &= bits - 1) {
        all = all && view(copy + (async ? 0x2118 : 0x2098) + static_cast<u32>(std::countr_zero(bits)) * 8);
    }
    if (!all) {
        return keep(KeptViews);
    }
    j.ctx = copy, j.indirect = indirect, j.x = x, j.y = y, j.z = z;
    j.queue = Core::Vkb::CurrentQueue(), j.async = async;
    j.expected = std::move(expected);
    if (++run.count == RunJobs) {
        SendRun();
    }
    return true;
}
/// At the start of a call: true, the job is taken
bool GoesToThread(u64 ctx, bool async, u64 shader, u32 x, u32 y, u32 z, u64 indirect) {
    if (t_runner || t_keep != nullptr) {
        return false;
    }
    const u32 mode = t_draws ? RunMode() : 0;
    if (mode != 0 && instance != nullptr && MayGo(shader)) {
        std::unique_ptr<DispatchJob> made;
        if (mode == 2) { // made here too, not sent: what the compute thread makes must be the same
            t_keep = &made;
            async ? DispatchAsync(ctx, x, y, z) : Dispatch(ctx, x, y, z, indirect);
            t_keep = nullptr;
        }
        if (Take(ctx, async, shader, x, y, z, indirect, std::move(made))) {
            return true;
        }
    }
    Stream::RunBeforeNextJob(); // made here: the open run first (now, not under the lock of the variants)
    return false;
}
nlohmann::json ComputeThreadReport() {
    ComputeThreadState& ct = CT();
    return {{"mode", RunMode()}, {"by_itself", WantedMode() == ModeAuto}, {"drawing_thread_busy", auto_busy.load()}, {"changes", auto_changes.load()}, {"runs", ct.runs.load()}, {"jobs", ct.jobs.load()}, {"faults", ct.faults.load()}, {"work_ms", static_cast<double>(ct.work_ns.load()) / 1e6},
            {"wakes", ct.wakes.load()}, {"checked", c_ct_checked.load()}, {"different", c_ct_different.load()}, {"memory_moved_since_the_call", c_ct_renamed.load()},
            {"memory_not_taken", c_ct_not_taken.load()}, {"flat_the_long_way", c_ct_long_flat.load()}, {"table_address_words_left_out", c_ct_address_words.load()},
            {"kept", {{"first_job_of_a_shader", ct.kept[KeptNew].load()}, {"shader_stays", ct.kept[KeptStays].load()}, {"tool_or_late_data", ct.kept[KeptState].load()},
                      {"constants", ct.kept[KeptConstant].load()}, {"too_many_views", ct.kept[KeptViews].load()}, {"no_free_run", ct.kept[KeptNoRun].load()}}}};
}

} // namespace

void DrawingThread() {
    t_draws = true;
    thread_local u64 wall_before = 0, cpu_before = 0;
    const u64 now = NowNs();
    if (now - wall_before < 700'000'000) {
        return;
    }
    const u64 cpu = ThreadCpuNs();
    if (wall_before != 0 && now - wall_before < 2'000'000'000) { // (longer: a loading screen or a stop, not a measure)
        const u32 busy = static_cast<u32>(std::min<u64>(100 * (cpu - cpu_before) / (now - wall_before), 100));
        const bool on = auto_on.load(std::memory_order_relaxed), want = busy > (on ? AutoOffBelow : AutoOnAbove);
        auto_busy.store(busy, std::memory_order_relaxed);
        thread_local u32 in_a_row = 0; // (one look alone may be a loading screen's end)
        in_a_row = on != want ? in_a_row + 1 : 0;
        if (in_a_row == 2) {
            auto_on.store(want, std::memory_order_relaxed);
            auto_changes.fetch_add(1, std::memory_order_relaxed);
            in_a_row = 0;
        }
    }
    wall_before = now, cpu_before = cpu;
}

void Dispatch(u64 ctx, u32 x, u32 y, u32 z, u64 indirect_address) {
    const Core::AnswerTrace::AskCall ask_call;
    if (!t_runner && t_keep == nullptr) { // (the game's call, not the compute thread's making of it)
        c_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 shader = Rd<u64>(ctx, 0x4670);
    if (shader == 0 || Rd<u64>(shader, 0x120) == 0) {
        c_no_shader.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (indirect_address == 0 && (x == 0 || y == 0 || z == 0)) {
        return;
    }
    if (GoesToThread(ctx, false, shader, x, y, z, indirect_address)) {
        return;
    }
    const u64 k0 = DispatchTimesOn() ? NowNs() : 0;
    if (JobCensusOn()) {
        t_phases.Go();
    }
    KnownJob known;
    const bool remember = Core::Trims::On(Core::Trims::KnownVariants);
    if (remember) {
        CollectKnown(ctx, shader, false, known);
    }
    u64 key = remember ? 0 : VariantKey(ctx, shader);
    t_phases.Mark(Phases::Key);
    if (DispatchTimesOn()) {
        c_key_ns.fetch_add(NowNs() - k0, std::memory_order_relaxed);
    }
    std::unique_lock lock{mutex};
    if (!Ready()) {
        return;
    }
    bool fresh = false;
    std::unique_ptr<Variant>& found = *VariantAt(ctx, shader, remember ? &known : nullptr, key, false, fresh);
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        found = std::make_unique<Variant>();
        if (++variants_per_shader[Rd<u64>(shader, 0x10)] == 1) {
            DevLog::Count(DevLog::Kind::ComputeShaderBindings); // the shaders the developer dump "vkb bindings" describes
        }
        Compile(ctx, shader, *found);
    }
    if (!found->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    Variant& v = *found; // (stays where it is; `it` may not be used after the lock)
    NoteKind(shader, v);
    if (Core::FrameWalk::DebuggerMode() && found->info) [[unlikely]] { // note 89: the shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDispatch(found->info->pgm_hash, found->async);
    }
    static const bool no_record = [] { const char* e = std::getenv("TLG_VKB_NO_RECORD"); return e != nullptr && *e == '1'; }(); // kill experiment: compile only (V3a)
    // note 71 bound only: TLG_VKB_TEST_SKIP_HASHES=hex,... skips the device-context dispatches of those shaders (the async ones: TLG_VKB_TEST_SKIP_ASYNC_HASHES); the picture is wrong
    static const std::vector<u64> skip_device = [] {
        std::vector<u64> out;
        if (const char* e = std::getenv("TLG_VKB_TEST_SKIP_HASHES")) {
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
    if (!skip_device.empty() && Core::TestDelay::SkipList() && found->info && std::find(skip_device.begin(), skip_device.end(), found->info->pgm_hash) != skip_device.end()) {
        return;
    }
    if (Core::TestDelay::SkipDispatch(u64{x} * y * z, indirect_address != 0, found->info ? found->info->pgm_hash : 0)) { // K3 kill experiment only (off unless set)
        return;
    }
    if (!no_record) {
        t_phases.Mark(Phases::Find);
        if (t_runner) {
            lock.unlock();
        }
        (void)Record(ctx, shader, v, x, y, z, indirect_address, lock); // (left out: the device context's start values stay for the next dispatch)
    }
}

void NoteConstants(u64 buffer, u64 source) {
    if (Rd<u32>(buffer, 0x180) != 0x1f0) {
        return;
    }
    t_batch = {.buffer = buffer, .address = static_cast<u64>(Rd<u32>(buffer, 0x60)) | static_cast<u64>(Rd<u32>(buffer, 0x64) & 0xffu) << 32, .stamp = Rd<u32>(buffer, 0x160),
               .count = Rd<u32>(source, 104 * 4), .first = Rd<u32>(source, 106 * 4)};
}

void DispatchAsync(u64 jcc, u32 x, u32 y, u32 z) {
    const Core::AnswerTrace::AskCall ask_call;
    if (!t_runner && t_keep == nullptr) { // (the game's call, not the compute thread's making of it)
        c_async_dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    static const bool no_async = [] { const char* e = std::getenv("TLG_VKB_NO_ASYNC_DISPATCH"); return e != nullptr && e[0] == '1'; }(); // note 34 bound only: what overlap could hide
    if (no_async) {
        return;
    }
    const u64 shader = Rd<u64>(jcc, 0x1d10);
    if (shader == 0 || !IsHeapPointer(shader) || Rd<u64>(shader, 0x120) == 0 || x == 0 || y == 0 || z == 0) {
        c_no_shader.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (GoesToThread(jcc, true, shader, x, y, z, 0)) {
        return;
    }
    if (JobCensusOn()) {
        t_phases.Go();
    }
    KnownJob known;
    const bool remember = Core::Trims::On(Core::Trims::KnownVariants);
    if (remember) {
        CollectKnown(jcc, shader, true, known);
    }
    u64 key = remember ? 0 : AsyncVariantKey(jcc, shader);
    t_phases.Mark(Phases::Key);
    std::unique_lock lock{mutex};
    if (!Ready()) {
        return;
    }
    bool fresh = false;
    std::unique_ptr<Variant>& found = *VariantAt(jcc, shader, remember ? &known : nullptr, key, true, fresh);
    if (!fresh) {
        c_found.fetch_add(1, std::memory_order_relaxed);
    } else {
        found = std::make_unique<Variant>();
        found->async = true;
        if (++variants_per_shader[Rd<u64>(shader, 0x10)] == 1) {
            DevLog::Count(DevLog::Kind::ComputeShaderBindings); // the shaders the developer dump "vkb bindings" describes
        }
        Compile(jcc, shader, *found);
        if (!found->ok && (found->layout.unsupported_types >> 31) != 0) {
            c_async_unsupported.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (!found->ok) {
        c_skip_not_compiled.fetch_add(1, std::memory_order_relaxed);
        lock.unlock();
        if (t_keep == nullptr) {
            KeepCounterInits(jcc, shader);
        }
        return;
    }
    Variant& v = *found; // (stays where it is; `it` may not be used after the lock)
    NoteKind(shader, v);
    if (Core::FrameWalk::DebuggerMode() && found->info) [[unlikely]] { // note 89: the shaders of the scene for the freeze
        Core::Vkb::ShaderDump::NoteDispatch(found->info->pgm_hash, found->async);
    }
    // note 39 bound only: TLG_VKB_TEST_SKIP_ASYNC_HASHES=hex,hex,... skips the async dispatches of those shaders (the picture is wrong)
    static const std::vector<u64> skip_hashes = [] {
        std::vector<u64> out;
        if (const char* e = std::getenv("TLG_VKB_TEST_SKIP_ASYNC_HASHES")) {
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
    if (!skip_hashes.empty() && found->info && std::find(skip_hashes.begin(), skip_hashes.end(), found->info->pgm_hash) != skip_hashes.end()) {
        return;
    }
    if (Core::TestDelay::SkipDispatch(u64{x} * y * z, false, found->info ? found->info->pgm_hash : 0)) { // K3 kill experiment only (off unless set)
        return;
    }
    t_phases.Mark(Phases::Find);
    if (t_runner) {
        lock.unlock();
    }
    if (!Record(jcc, shader, v, x, y, z, 0, lock)) {
        if (lock.owns_lock()) {
            lock.unlock();
        }
        if (t_keep == nullptr) {
            KeepCounterInits(jcc, shader);
        }
    }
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
            {"folder", (Common::FS::GetUserPath(Common::FS::PathType::LogDir) / "vkb_image_dump").string()}};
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
        // a submission begun earlier may finish later (several recorders, the send order of issue 85): its jobs stay until its own stamps come (64: one without stamps)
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
    const u64 compiled = c_compiled.load(), dispatches = c_dispatches.load();
    u64 shaders = 0, most = 0;
    {
        std::scoped_lock lock{mutex};
        shaders = variants_per_shader.size();
        for (const auto& [id, n] : variants_per_shader) {
            most = std::max<u64>(most, n);
        }
    }
    nlohmann::json census;
    if (JobCensusOn()) {
        std::scoped_lock lock{mutex};
        census = JobCensusReport();
    }
    return {{"dispatches", dispatches},
            {"job_census", census},
            {"known_variant", {{"kept", c_known_kept.load()}, {"asked", c_known_asked.load()}, {"checked", c_known_checked.load()}, {"different", c_known_different.load()}}},
            {"remembered", {{"kept", c_view_kept.load()}, {"asked", c_view_asked.load()}, {"checked", c_view_checked.load()}, {"different", c_view_different.load()}}},
            {"runs", RunsReport()},
            {"compute_thread", ComputeThreadReport()},
            {"flat_direct", {{"jobs", c_flat_direct.load()}, {"words_checked", c_flat_checked.load()}, {"words_different", c_flat_different.load()}}},
            {"particle_batch", {{"kept", c_batch_kept.load()}, {"read_back", c_batch_read.load()}, {"different", c_batch_different.load()}}},
            {"variant_found", c_found.load()},
            {"shaders", shaders},
            {"most_variants_of_one_shader", most},
            {"compiled", compiled},
            {"native_cull", {{"on", NativeCullOn()}, {"modules", c_native_cull_modules.load()}, {"dispatches", c_native_cull_dispatches.load()}, {"failed", c_native_cull_failed.load()}, {"fewer_feathers", c_fewer_dispatches.load()}, {"fewer_feathers_failed", c_fewer_failed.load()}}},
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
            {"skipped", {{"not_compiled", c_skip_not_compiled.load()}, {"image_per_mip_bindings", c_skip_multi_binding.load()}, {"buffer", c_skip_buffer.load()},
                         {"image", c_skip_image.load()}, {"image_view_type", c_skip_image_type.load()}, {"sampler", c_skip_sampler.load()},
                         {"indirect_arguments", c_skip_indirect_args.load()}, {"shared_memory", c_skip_shared_memory.load()}, {"other_special", c_skip_special.load()}}},
            {"stream", Stream::Report()},
            {"gpu_time", GpuTimeReport()}};
}

bool LanternCensusActive() {
    return LanternCensusOn();
}
void LanternDrawRead(u64 address, u64 size, u64 vs_hash, u64 ps_hash, u32 stage, u32 slot) {
    LanternDrawReadImpl(address, size, vs_hash, ps_hash, stage, slot);
}
} // namespace Core::Vkb::Compute
