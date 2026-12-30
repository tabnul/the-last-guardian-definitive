// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: graphics state objects. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

/// what every state object starts with
struct GraphicsStateHeader {
    u8 unused_000[0x10];
    u64 id; ///< never used again, also after the object is gone
    u8 unused_018[0x14];
    u32 frame_stamp; ///< the frame that used it last
};
static_assert(offsetof(GraphicsStateHeader, id) == 0x10);
static_assert(offsetof(GraphicsStateHeader, frame_stamp) == 0x2c);
static_assert(sizeof(GraphicsStateHeader) == 0x30);

/// how a texture is sampled
struct SamplerState {
    GraphicsStateHeader header;
    u32 filter;
    u32 address[3];
    float lod_bias;
    u32 max_anisotropy;
    u32 comparison;
    float border[4];
    float min_lod;
    float max_lod;
    u32 descriptor[4]; ///< the words the graphics card reads
};
static_assert(offsetof(SamplerState, filter) == 0x30);
static_assert(offsetof(SamplerState, address) == 0x34);
static_assert(offsetof(SamplerState, lod_bias) == 0x40);
static_assert(offsetof(SamplerState, comparison) == 0x48);
static_assert(offsetof(SamplerState, min_lod) == 0x5c);
static_assert(offsetof(SamplerState, max_lod) == 0x60);
static_assert(offsetof(SamplerState, descriptor) == 0x64);

/// how a colour is mixed with what the target holds
struct BlendState {
    struct Target {
        u8 enabled;
        u8 unused_001[0x3];
        u32 source;
        u32 destination;
        u32 operation;
        u32 source_alpha;
        u32 destination_alpha;
        u32 operation_alpha;
        u8 write_mask; ///< the low four bits
        u8 unused_01d[0x3];
    };
    GraphicsStateHeader header;
    u8 alpha_to_coverage;
    u8 independent; ///< 0: target 0 counts for all
    u8 unused_032[0x2];
    Target targets[8];
};
static_assert(offsetof(BlendState, independent) == 0x31);
static_assert(offsetof(BlendState, targets) == 0x34);
static_assert(offsetof(BlendState::Target, write_mask) == 0x1c);
static_assert(sizeof(BlendState::Target) == 0x20);

/// how triangles become pixels
struct RasterizerState {
    GraphicsStateHeader header;
    u32 fill; ///< 2 = lines only
    u32 cull; ///< 1 none, 2 front, 3 back
    u8 front_counter_clockwise;
    u8 unused_039[0x3];
    s32 depth_bias;
    float depth_bias_clamp;
    float slope_scaled_depth_bias;
    u8 depth_clip;
};
static_assert(offsetof(RasterizerState, front_counter_clockwise) == 0x38);
static_assert(offsetof(RasterizerState, depth_bias) == 0x3c);
static_assert(offsetof(RasterizerState, depth_clip) == 0x48);

/// how a pixel is tested against the depth target
struct DepthStencilState {
    struct Face {
        u32 fail;
        u32 depth_fail;
        u32 pass;
        u32 function;
    };
    GraphicsStateHeader header;
    u32 depth_test;
    u32 depth_write; ///< bit 0
    u32 depth_function;
    u8 stencil_test; ///< bit 0
    u8 stencil_read_mask;
    u8 stencil_write_mask;
    u8 unused_03f;
    Face front;
    Face back;
};
static_assert(offsetof(DepthStencilState, stencil_test) == 0x3c);
static_assert(offsetof(DepthStencilState, front) == 0x40);
static_assert(offsetof(DepthStencilState, back) == 0x50);

/// where a vertex shader's inputs are in the vertex buffers
struct VertexLayoutState {
    struct Element {
        u8 unused_000[0xc];
        u32 format;
        u32 slot;
        u32 offset;
        u32 per_instance; ///< 1: read once an instance
        u32 instance_step;
    };
    GraphicsStateHeader header;
    Element elements[32];
    u32 element_count;
};
static_assert(sizeof(VertexLayoutState::Element) == 0x20);
static_assert(offsetof(VertexLayoutState, elements) == 0x30);
static_assert(offsetof(VertexLayoutState, element_count) == 0x430);

/// what a BlendState is made from
struct BlendRequest {
    u8 alpha_to_coverage;
    u8 independent; ///< 0: target 0 counts for all
    u8 unused_002[0x2];
    BlendState::Target targets[8];
};
static_assert(offsetof(BlendRequest, alpha_to_coverage) == 0x0);
static_assert(offsetof(BlendRequest, independent) == 0x1);
static_assert(offsetof(BlendRequest, targets) == 0x4);
static_assert(sizeof(BlendRequest) == 0x104);

} // namespace Core::Binding
