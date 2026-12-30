// SPDX-License-Identifier: GPL-2.0-or-later
// test_replay.cpp: one triangle over the whole viewport, its corners from a vertex buffer; the anti-aliasing's shift is added the way the translated shaders do it
#version 460
layout(location = 0) in vec2 corner;
layout(push_constant) uniform ShaderInputs { vec2 offset; } inputs;
void main() { gl_Position = vec4(corner + inputs.offset, 0.5, 1.0); }
