// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/frame/ray_scene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <utility>

#include "arico/binding/game_array.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/light_volume.h"
#include "arico/binding/native_guest.h"
#include "arico/binding/render_device.h"
#include "arico/binding/render_texture.h"
#include "arico/binding/render_view.h"
#include "arico/device/device_interface.h"
#include "arico/device/frame_features.h"
#include "arico/device/ray_lighting.h"
#include "arico/frame/native_render_scene.h"

namespace Core::Frame {
namespace {

using namespace Core::Binding;
using NativeGuest::R;
using Matrix = std::array<double, 16>;

constexpr u32 MostLamps = 256; // of each list
constexpr s32 MaskParts = 4;   // the shadow mask's colours: one for each lamp with a shadow map, and the next one for the sun

/// False: it has no inverse
[[nodiscard]] bool Invert(Matrix from, Matrix& to) {
    to = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (u32 column = 0; column < 4; ++column) {
        u32 best = column;
        for (u32 row = column + 1; row < 4; ++row) {
            best = std::abs(from[row * 4 + column]) > std::abs(from[best * 4 + column]) ? row : best;
        }
        const double pivot = from[best * 4 + column];
        if (std::abs(pivot) < 1e-12) {
            return false;
        }
        for (u32 i = 0; i < 4; ++i) {
            std::swap(from[best * 4 + i], from[column * 4 + i]), std::swap(to[best * 4 + i], to[column * 4 + i]);
            from[column * 4 + i] /= pivot, to[column * 4 + i] /= pivot;
        }
        for (u32 row = 0; row < 4; ++row) {
            const double times = from[row * 4 + column];
            for (u32 i = 0; i < 4 && row != column; ++i) {
                from[row * 4 + i] -= times * from[column * 4 + i], to[row * 4 + i] -= times * to[column * 4 + i];
            }
        }
    }
    return true;
}

/// The game multiplies a row with its matrix. Taken apart around the eye, because a float is too coarse for places far from the world's middle.
[[nodiscard]] bool CameraOf(u64 view, u64 mask, Device::RayCamera& out) {
    Matrix to_screen, back;
    for (u32 i = 0; i < 16; ++i) {
        to_screen[i] = R<float>(view + offsetof(RenderView, view_projection) + 4ull * i);
    }
    if (!Invert(to_screen, back) || back[11] == 0) {
        return false;
    }
    const std::array<double, 3> eye{back[8] / back[11], back[9] / back[11], back[10] / back[11]};
    for (u32 i = 0; i < 4; ++i) {
        to_screen[12 + i] += eye[0] * to_screen[i] + eye[1] * to_screen[4 + i] + eye[2] * to_screen[8 + i];
    }
    if (!Invert(to_screen, back)) {
        return false;
    }
    for (u32 i = 0; i < 16; ++i) {
        out.to_screen[i] = static_cast<float>(to_screen[i]);
        out.to_place[i] = static_cast<float>(back[i]);
    }
    out.eye = {static_cast<float>(eye[0]), static_cast<float>(eye[1]), static_cast<float>(eye[2])};
    out.size = {R<u32>(mask + offsetof(TargetSet, width)), R<u32>(mask + offsetof(TargetSet, height))};
    out.jitter = Device::Rules().TakePassFrame().jitter;
    return out.size[0] != 0 && out.size[1] != 0;
}

/// Not a shadow, reflection or secondary view
[[nodiscard]] bool MainView(u64 view) {
    const u64 output = R<u64>(view + offsetof(RenderView, output));
    return output != 0 && R<u32>(output + offsetof(ViewOutput, view_kind)) == 0;
}

[[nodiscard]] std::array<float, 3> Three(u64 address) {
    std::array<float, 3> out{};
    for (u32 i = 0; i < 3; ++i) {
        out[i] = R<float>(address + 4ull * i);
    }
    return out;
}

[[nodiscard]] bool GivesLight(const Device::RayLamp& lamp) {
    const float sum = lamp.colour[0] + lamp.colour[1] + lamp.colour[2];
    return lamp.reach > 0 && std::isfinite(lamp.reach) && sum > 0 && std::isfinite(sum);
}

/// The lamps with a cone, a mask or a shadow; the plain ones are in a list of their own
void AddVolumes(u64 rd, u64 view, std::vector<Device::RayLamp>& out) {
    const u64 list = view + offsetof(RenderView, lights);
    const u64 data = R<u64>(list + offsetof(GameArray, data));
    const u32 count = data == 0 ? 0 : std::min(R<u32>(list + offsetof(GameArray, count)), MostLamps);
    for (u32 i = 0; i < count; ++i) {
        const u64 volume = data + sizeof(LightVolume) * i;
        if ((R<u32>(volume + offsetof(LightVolume, light_flags)) & 0x20) != 0) {
            continue; // shines a pattern: the game's light can only be taken out of the picture where its shape is known
        }
        Device::RayLamp lamp{.position = Three(volume + offsetof(LightVolume, light_matrix) + 12 * sizeof(float)),
                             .reach = R<float>(volume + offsetof(LightVolume, radius)),
                             .colour = Three(volume + offsetof(LightVolume, faded_colour)),
                             .shadow = (R<u32>(volume + offsetof(LightVolume, light_flags)) & 2) != 0};
        const s32 slot = NativeRenderScene::SpotSlot(rd, volume);
        lamp.slot = slot < MaskParts ? slot : -1;
        lamp.fill = !(R<float>(volume + offsetof(LightVolume, shape_values) + 2 * sizeof(float)) > 0);
        const std::array<float, 3> back = Three(volume + offsetof(LightVolume, direction));
        lamp.direction = {-back[0], -back[1], -back[2]};
        lamp.cone_end = std::max(R<float>(volume + offsetof(LightVolume, cone_cosine)), -1.0f);
        lamp.cone_slope = R<float>(volume + offsetof(LightVolume, cone_edge_scale));
        lamp.falloff = R<float>(volume + offsetof(LightVolume, falloff));
        lamp.nearest = R<float>(volume + offsetof(LightVolume, nearest));
        lamp.limit = R<float>(volume + offsetof(LightVolume, far_distance));
        const bool twice = std::ranges::any_of(out, [&](const Device::RayLamp& other) {
            return other.position == lamp.position && other.reach == lamp.reach && other.direction == lamp.direction;
        });
        if (!twice && GivesLight(lamp)) {
            out.push_back(lamp);
        }
    }
}

void AddPoints(u64 view, std::vector<Device::RayLamp>& out) {
    const u64 list = view + offsetof(RenderView, point_lights);
    const u64 data = R<u64>(list + offsetof(GameArray, data));
    const u32 count = data == 0 ? 0 : std::min(R<u32>(list + offsetof(GameArray, count)), MostLamps);
    for (u32 i = 0; i < count; ++i) {
        const u64 point = data + sizeof(PointLightRecord) * i;
        Device::RayLamp lamp{.position = Three(point + offsetof(PointLightRecord, position)), .reach = R<float>(point + offsetof(PointLightRecord, radius)),
                             .colour = Three(point + offsetof(PointLightRecord, colour))};
        lamp.falloff = R<float>(point + offsetof(PointLightRecord, falloff));
        lamp.nearest = R<float>(point + offsetof(PointLightRecord, nearest));
        for (u32 plane = 0; plane < 2; ++plane) {
            const u64 shape = point + offsetof(PointLightRecord, shapes) + 4 * sizeof(float) * plane;
            lamp.cuts[plane] = {.way = Three(shape), .edge = R<float>(shape + 3 * sizeof(float))};
        }
        lamp.cut_floor = R<float>(point + offsetof(PointLightRecord, cut_floor));
        lamp.cut_both = R<float>(point + offsetof(PointLightRecord, cut_both));
        if (GivesLight(lamp)) {
            out.push_back(lamp);
        }
    }
}

[[nodiscard]] Device::ViewId ViewOf(u64 view) { return {R<u64>(view + offsetof(GraphicsView, id))}; }

/// False: the record holds no direction
[[nodiscard]] bool ToSun(u64 view, std::array<float, 3>& out) {
    // the game's record points the way the light travels
    float square = 0;
    for (u32 i = 0; i < 3; ++i) {
        out[i] = -R<float>(view + offsetof(RenderView, sun) + offsetof(SunRecord, direction) + 4ull * i);
        square += out[i] * out[i];
    }
    if (!(square > 0.25f && square < 2.25f)) {
        return false;
    }
    for (float& part : out) {
        part /= std::sqrt(square);
    }
    return true;
}

} // namespace

void RaySunShadow(u64 rd, u64 view, u64 mask, u64 depth_view, bool again) {
    if (!MainView(view) || !Device::Rays().WantsSun()) {
        return;
    }
    const s32 channel = R<s32>(rd + offsetof(RenderDevice, shadowed_light_count));
    if (channel < 0 || channel >= MaskParts || R<u32>(view + offsetof(RenderView, sun) + offsetof(SunRecord, casts_shadow)) == 0) {
        return; // the game leaves this sun without a shadow
    }
    Device::SunPass pass{.channel = static_cast<u32>(channel), .again = again};
    if (!CameraOf(view, mask, pass.camera)) {
        return;
    }
    if (!ToSun(view, pass.to_sun)) {
        return;
    }
    pass.depth = ViewOf(depth_view);
    pass.mask = ViewOf(R<u64>(mask + offsetof(TargetSet, target_views)));
    Device::Rays().Sun(pass);
}

void RayCornerShade(u64 view, u64 targets, u64 depth_view, u64 shade_view) {
    if (!MainView(view) || !Device::Rays().WantsCorners()) {
        return;
    }
    Device::CornerPass pass;
    if (!CameraOf(view, targets, pass.camera)) {
        return;
    }
    pass.depth = ViewOf(depth_view);
    pass.shade = ViewOf(shade_view);
    Device::Rays().Corners(pass);
}

void RayLampLight(u64 rd, u64 view, u64 lights, u64 mask, u64 depth_view, u64 surface_view) {
    if (!MainView(view) || !Device::Rays().WantsLamps()) {
        return;
    }
    Device::LampPass pass;
    if (!CameraOf(view, lights, pass.camera)) {
        return;
    }
    AddVolumes(rd, view, pass.lamps);
    AddPoints(view, pass.lamps);
    pass.depth = ViewOf(depth_view);
    pass.light = ViewOf(R<u64>(lights + offsetof(TargetSet, target_views)));
    pass.surface = ViewOf(surface_view);
    pass.mask = ViewOf(R<u64>(mask + offsetof(TargetSet, target_views)));
    Device::Rays().Lamps(pass);
}

void RayBounceLight(u64 view, u64 lights, u64 depth_view, u64 surface_view) {
    if (!MainView(view) || !Device::Rays().WantsBounce()) {
        return;
    }
    Device::BouncePass pass;
    if (!CameraOf(view, lights, pass.camera)) {
        return;
    }
    const u64 sun = view + offsetof(RenderView, sun);
    if (R<u32>(sun + offsetof(SunRecord, on)) != 0 && ToSun(view, pass.to_sun)) {
        for (u32 i = 0; i < 3; ++i) {
            pass.sun_colour[i] = R<float>(sun + offsetof(SunRecord, colour) + 4ull * i);
        }
    }
    pass.depth = ViewOf(depth_view);
    pass.light = ViewOf(R<u64>(lights + offsetof(TargetSet, target_views)));
    pass.surface = ViewOf(surface_view);
    Device::Rays().Bounce(pass);
}

void RayGuides(u64 view, u64 lights, u64 depth_view, u64 normal_view, u64 surface_view, u64 matter_view) {
    if (!MainView(view) || !Device::Rays().WantsGuides()) {
        return;
    }
    Device::GuidePass pass;
    if (!CameraOf(view, lights, pass.camera)) {
        return;
    }
    pass.depth = ViewOf(depth_view);
    pass.normal = ViewOf(normal_view);
    pass.surface = ViewOf(surface_view);
    pass.matter = ViewOf(matter_view);
    Device::Rays().Guides(pass);
}

} // namespace Core::Frame
