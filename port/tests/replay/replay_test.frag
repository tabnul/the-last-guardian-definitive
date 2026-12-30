// SPDX-License-Identifier: GPL-2.0-or-later
// test_replay.cpp: the colour the constants give
#version 460
layout(std430, binding = 0) readonly buffer Constants { uint red, green, blue; };
layout(location = 0) out vec4 colour;
void main() { colour = vec4(red, green, blue, 255) / 255.0; }
