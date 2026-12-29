// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include "arico/device/stage_program.h"
#include "arico/device/stage_rate_rules.h"
#include "tools/shader-build/shader_recompiler/backend/bindings.h"
#include "tools/shader-build/shader_recompiler/frontend/copy_shader.h"
#include "tools/shader-build/shader_recompiler/frontend/tessellation.h"
#include "tools/shader-build/shader_recompiler/ir/attribute.h"
#include "tools/shader-build/shader_recompiler/ir/passes/srt.h"
#include "tools/shader-build/shader_recompiler/ir/reg.h"
#include "tools/shader-build/shader_recompiler/ir/type.h"
#include "tools/shader-build/shader_recompiler/resource.h"
#include "tools/shader-build/shader_recompiler/runtime_info.h"

namespace VkbShader {

using InfoPersistent = Core::Program::StageLists;
static_assert(static_cast<u32>(IR::ScalarReg::Max) == InfoPersistent::UserDataItself);

enum class Qualifier : u8 {
    None,
    Smooth,
    NoPerspective,
    PerVertex,
    Flat,
    Centroid,
    Sample,
};

/// What the game keeps of a program (Core::Program::StageInfo) and what only the translation needs.
struct Info : Core::Program::StageInfo {
    struct AttributeFlags {
        bool Get(IR::Attribute attrib, u32 comp = 0) const {
            return flags[Index(attrib)] & (1 << comp);
        }

        bool GetAny(IR::Attribute attrib) const {
            return flags[Index(attrib)];
        }

        void Set(IR::Attribute attrib, u32 comp = 0) {
            flags[Index(attrib)] |= (1 << comp);
        }

        u32 NumComponents(IR::Attribute attrib) const {
            return 4;
        }

        static size_t Index(IR::Attribute attrib) {
            return static_cast<size_t>(attrib);
        }

        std::array<u8, IR::NumAttributes> flags;
    };

    enum class ReadConstType {
        None = 0,
        Immediate = 1 << 0,
        Dynamic = 1 << 1,
    };

    struct Interpolation {
        Qualifier primary;
        Qualifier auxiliary;
    };

    AttributeFlags loads{};
    AttributeFlags stores{};

    ReadConstType readconst_types{};
    CopyShaderData gs_copy_data;
    u32 uses_patches{};

    bool has_storage_images{};
    bool has_discard{};
    bool has_image_gather{};
    bool has_image_query{};
    bool has_flatbuf{};
    bool uses_buffer_atomic_float_min_max{};
    bool uses_image_atomic_float_min_max{};
    bool uses_lane_id{};
    bool uses_shader_clock{};
    bool uses_group_quad{};
    bool uses_group_shuffle{};
    bool uses_group_ballot{};
    IR::Type shared_types{};
    bool uses_fp16{};
    bool uses_fp64{};
    bool uses_pack_10_11_11{};
    bool uses_unpack_10_11_11{};
    bool uses_buffer_int64_atomics{};
    bool uses_shared_int64_atomics{};
    bool stores_tess_level_outer{};
    bool stores_tess_level_inner{};
    bool translation_failed{};
    std::span<const Core::Program::RateRules::Rule> rate_rules; ///< corrections for frame rates above 30 (none for nearly every program)

    std::array<Interpolation, IR::NumParams> fs_interpolation{};

    Info() = default;
    Info(HwStage hardware, SwStage meant, Core::Program::ShaderParams params)
        : StageInfo(hardware, meant, params) {}
};
DECLARE_ENUM_FLAG_OPERATORS(Info::ReadConstType);

} // namespace VkbShader
