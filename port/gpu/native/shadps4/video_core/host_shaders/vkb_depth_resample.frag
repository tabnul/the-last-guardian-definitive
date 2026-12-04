// SPDX-License-Identifier: GPL-2.0-or-later
// VKB shadow resolution (native_vkb_shadow_proxy.cpp): nearest resample of one layer of a depth image between a shadow map and its bigger proxy, for depth
// formats without blit support. The same sampling as the normal renderer's depth_resample.frag (depth only).

#version 450 core
#extension GL_EXT_samplerless_texture_functions : require

layout (binding = 0, set = 0) uniform texture2D src_depth;

layout (location = 0) in vec2 uv;

void main() {
    const ivec2 size = textureSize(src_depth, 0);
    const ivec2 coord = min(ivec2(uv * vec2(size)), size - 1);
    gl_FragDepth = texelFetch(src_depth, coord, 0).r;
}
