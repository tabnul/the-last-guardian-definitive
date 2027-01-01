// SPDX-FileCopyrightText: Copyright 2026 IFreemz (shadps4_dlss bridge), tlg contributors
// SPDX-License-Identifier: MIT
//
// C interface between tlg and tlg_dlss.dll (Linux: libtlg_dlss.so). The port contains no NVIDIA
// code: it loads the bridge at run time when it is present (next to tlg-probe, with
// nvngx_dlss.dll / libnvidia-ngx-dlss.so.<version>) and keeps its other upscalers when it is
// absent. Adapted from IFreemz/shadPS4-Bloodborne-DLSS-FSR.

#pragma once

#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TLG_DLSS_BRIDGE_ABI 4

typedef void (*TlgDlssLogFn)(int warning, const char* message);

typedef struct TlgDlssImage {
    VkImage image;
    VkImageView view;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width;
    uint32_t height;
} TlgDlssImage;

typedef struct TlgDlssFeature {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    int32_t quality; // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    int32_t depth_inverted;
    uint32_t preset; // NVSDK_NGX_DLSS_Hint_Render_Preset value, 0 = driver default
    int32_t hdr;     // 1: linear HDR colour with automatic exposure, 2: without, 0: tonemapped colour
    int32_t reconstruct; // 1: DLSS Ray Reconstruction, needs hdr 1 and the three surface images
} TlgDlssFeature;

typedef struct TlgDlssEvaluate {
    TlgDlssImage color;  // sampled
    TlgDlssImage depth;  // sampled, hardware depth
    TlgDlssImage motion; // sampled, render-resolution pixels, current to previous
    TlgDlssImage output; // storage, general layout
    float jitter_x;
    float jitter_y;
    int32_t reset;
    float frame_ms;
    float sharpness; // 0..1; 0 leaves the output unsharpened
    // For ray reconstruction only, all sampled and as large as the colour
    TlgDlssImage albedo; // linear
    TlgDlssImage shine;  // the share of light that is mirrored toward the eye, linear
    TlgDlssImage normal; // world space, the roughness in w
} TlgDlssEvaluate;

// ABI 3: the camera of the frame, as NVIDIA's DLSS-FG guide asks (section 6, "Required Input Engine
// Data"): 4x4 matrices row-major for row vectors (clip = view * view_to_clip), WITHOUT the
// temporal AA jitter; world-space position and unit axes; near / far plane distances, the vertical
// field of view in radians, the view's width / height.
typedef struct TlgDlssFgCamera {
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
} TlgDlssFgCamera;

typedef struct TlgDlssFgEvaluate {
    TlgDlssImage backbuffer; // sampled, the finished frame
    TlgDlssImage depth;      // sampled, hardware depth
    TlgDlssImage motion;     // sampled, pixels, current to previous
    TlgDlssImage output;     // storage, general layout, same size and format as backbuffer
    int32_t reset;
    int32_t hdr;
    // ABI 3
    TlgDlssImage hudless;          // sampled, the finished frame before the interface; image 0: none
    const TlgDlssFgCamera* camera; // null: a stand-in camera (all motion in the motion vectors)
    int32_t depth_inverted;        // 1: 1 is near
} TlgDlssFgEvaluate;

typedef struct TlgDlssApi {
    uint32_t abi;
    // UTF-16 paths: the directory with nvngx_dlss.dll, and a writable data directory.
    int32_t (*Configure)(const wchar_t* dll_directory, const wchar_t* data_directory,
                         TlgDlssLogFn log);
    // Vulkan extensions NGX needs. The arrays stay valid until Shutdown.
    int32_t (*InstanceExtensions)(uint32_t* count, const VkExtensionProperties** extensions);
    int32_t (*DeviceExtensions)(VkInstance instance, VkPhysicalDevice physical, uint32_t* count,
                                const VkExtensionProperties** extensions);
    int32_t (*Initialize)(VkInstance instance, VkPhysicalDevice physical, VkDevice device,
                          PFN_vkGetInstanceProcAddr get_instance_proc,
                          PFN_vkGetDeviceProcAddr get_device_proc);
    int32_t (*CreateFeature)(VkCommandBuffer command, const TlgDlssFeature* feature);
    int32_t (*Evaluate)(VkCommandBuffer command, const TlgDlssEvaluate* evaluate);
    // The caller must have waited for the GPU work that used the feature.
    void (*ReleaseFeature)(void);
    void (*Shutdown)(void);
    // Frame generation (nvngx_dlssg). FgRequest goes before the extension queries.
    void (*FgRequest)(int32_t wanted);
    int32_t (*FgAvailable)(void);
    // render_width / render_height: the size of the depth and motion (0: the same as width / height)
    int32_t (*FgCreate)(VkCommandBuffer command, uint32_t width, uint32_t height, VkFormat format,
                        uint32_t render_width, uint32_t render_height);
    int32_t (*FgEvaluate)(VkCommandBuffer command, const TlgDlssFgEvaluate* evaluate);
    void (*FgRelease)(void);
    int32_t (*ReconstructAvailable)(void);
} TlgDlssApi;

typedef const TlgDlssApi* (*TlgDlssGetApiFn)(void);

#ifdef __cplusplus
}
#endif
