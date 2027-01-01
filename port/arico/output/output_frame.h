// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>

#include "base/types.h"
#include "arico/vk/vk_common.h"

/// The one input of the output chain: everything that works on a finished picture (anti-aliasing, upscalers, sharpening, frame generation, HDR, menus) takes a
/// Frame and nothing else about how the picture was drawn. The files in this folder include no header of arico/binding/ (port/tests/test_boundaries.py).
namespace Core::Vkb::Output {

/// One picture with the view a feature reads or writes it through
struct Image {
    vk::Image image{};
    vk::ImageView view{}; ///< depth: a view of the depth aspect
    vk::Format format{};  ///< the format the picture is read as (the view's)
    vk::ImageAspectFlags aspect{};
    u32 width{}, height{};
    vk::ImageUsageFlags usage{}; ///< what the image was made with; only FSR 3.1 asks for it
};

/// The frame's camera: 4x4 matrices row-major for row vectors (clip = view * view_to_clip), without the anti-aliasing jitter; world position and unit axes;
/// near / far, vertical field of view (radians), width / height. Same layout as TlgDlssFgCamera (dlss_bridge/tlg_dlss_bridge.h, ABI 3); the DLSS glue checks it
struct Camera {
    float view_to_clip[4][4];
    float clip_to_view[4][4];
    float clip_to_prev_clip[4][4];
    float prev_clip_to_clip[4][4];
    float position[3];
    float up[3];
    float right[3];
    float forward[3];
    float near_plane;
    float far_plane;
    float fov;
    float aspect;
};

struct CameraFrame {
    Camera camera;
    bool depth_inverted; ///< depth 1 is near (from the projection)
};

/// One finished frame on its way to the screen. The maker fills what the feature it calls reads; an image left empty is not there.
/// Images are in layout General unless the feature says otherwise.
struct Frame {
    Image color;     ///< the finished colour the feature reads
    Image depth;     ///< the scene's depth, at the render size
    Image motion_uv; ///< the game's own motion target: UV units, current - previous, unjittered
    Image motion;    ///< the same motion in render pixels, previous - current
    Image output;    ///< where the feature writes its result
    /// The finished frame before its interface was drawn. The game draws its interface into the picture itself, so there is no interface layer of its own:
    /// frame generation finds the interface by comparing this with `color`.
    Image no_interface;
    u64 no_interface_source{}; ///< the display buffer `no_interface` is a copy of (its image handle)

    Image albedo, shine, normal;   ///< what the surfaces are like (vk/ray_guides.h), for ray reconstruction; without an image: not this frame
    std::array<float, 2> jitter{}; ///< the offset this frame's geometry had (render pixels, FSR's sign convention)
    bool reset{};                  ///< the frame does not continue the one before it (camera cut, gap, first frame): no history may be used
    bool hdr{};                    ///< `color` holds HDR values: the scene colour, or the game's PQ signal. False: the finished 8-bit frame
    bool color_linear{};           ///< reading `color` through its view gives linear values (an sRGB view)
    float frame_ms{};              ///< time since the frame before it
    float sharpness{};             ///< the feature's own sharpening, 0..1 (0: none)
    std::shared_ptr<const CameraFrame> camera; ///< null: none was read
};

/// What FSR asks of the camera (its depth reconstruction and disocclusion)
struct Lens {
    float near_plane, far_plane, fov;
};
/// The game's own camera, or fixed stand-ins when none was read
inline Lens LensOf(const Frame& frame) {
    return frame.camera ? Lens{frame.camera->camera.near_plane, frame.camera->camera.far_plane, frame.camera->camera.fov} : Lens{0.1f, 3000.0f, 1.0f};
}

} // namespace Core::Vkb::Output
