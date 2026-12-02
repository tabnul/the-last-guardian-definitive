#version 460
// RT path trace: this frame's view distance at the light's size, kept for the next frame (its history check: is the surface the same one?)
layout(binding = 0) uniform sampler2D depth_tex;
layout(push_constant) uniform P {
    vec4 gi;
    vec4 fit;  // x: A, y: B
    vec4 misc; // yz: 1 / extent (the light's size)
    vec4 lens;
    vec4 pt;
    vec4 pt2;
    vec4 pt3;
    vec4 pt4;
} pc;
layout(location = 0) out vec4 o;
void main() {
    const vec2 scale = pc.misc.yz * vec2(textureSize(depth_tex, 0));
    const float d = texelFetch(depth_tex, ivec2(gl_FragCoord.xy * scale), 0).r;
    const float w = pc.fit.y / (d - pc.fit.x);
    const bool ok = w > 0.0 && w < 1e6 && d > 0.0 && d < 1.0;
    o = vec4(ok ? w : -1.0);
}
