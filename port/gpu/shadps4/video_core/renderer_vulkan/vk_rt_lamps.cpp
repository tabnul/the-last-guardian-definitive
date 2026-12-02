// SPDX-License-Identifier: GPL-2.0-or-later
// tlg (proof of concept): lamp and torch light with ray traced shadows, see vk_rt_lamps.h.

#include "video_core/renderer_vulkan/vk_rt_lamps.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>

#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#ifdef _WIN32
extern "C" __declspec(dllimport) short __stdcall GetAsyncKeyState(int);
#endif

namespace Vulkan {

namespace {
// clang-format off
static const u32 kFullSpv[] =
#include "rt_shaders/rt_full.vert.inc"
;
static const u32 kPtSpv[] =
#include "rt_shaders/rt_pt.frag.inc"
;
static const u32 kPtcSpv[] =
#include "rt_shaders/rt_ptc.frag.inc"
;
static const u32 kGlowSpv[] =
#include "rt_shaders/rt_glow.frag.inc"
;
static const u32 kMeterSpv[] =
#include "rt_shaders/rt_meter.frag.inc"
;
static const u32 kPdepthSpv[] =
#include "rt_shaders/rt_pdepth.frag.inc"
;
// clang-format on

constexpr u32 kCutBase = 8u << 20;  ///< vertices: opaque draws below, cut-out draws above
constexpr u32 kTotal = 12u << 20;   ///< vertices in the capture buffer
constexpr u32 kDwords = 92, kMaxRecords = 256;
constexpr u32 kSlot = 1280, kSlots = 4;
constexpr u32 kLampHash = 0x88a0a0cbu;

void MemBarrier(vk::CommandBuffer cmd) {
    const vk::MemoryBarrier2 mb{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
        .dstStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .dstAccessMask = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead};
    cmd.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &mb});
}

/// general 4x4 inverse (column-major)
bool Invert(const float* m, float* inv) {
    float t[16];
    t[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    t[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    t[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    t[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    t[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    t[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    t[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    t[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    t[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    t[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    t[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    t[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    t[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    t[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    t[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    t[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const float det = m[0] * t[0] + m[1] * t[4] + m[2] * t[8] + m[3] * t[12];
    if (!(std::fabs(det) > 1e-12f)) {
        return false;
    }
    for (int i = 0; i < 16; ++i) {
        inv[i] = t[i] / det;
    }
    return true;
}

/// column-major r = a * b
void Mul(const float* a, const float* b, float* r) {
    for (int c = 0; c < 4; ++c) {
        for (int k = 0; k < 4; ++k) {
            float v = 0.0f;
            for (int i = 0; i < 4; ++i) {
                v += a[i * 4 + k] * b[c * 4 + i];
            }
            r[c * 4 + k] = v;
        }
    }
}
} // namespace

RtLamps::RtLamps(const Instance& instance_, Scheduler& scheduler_,
                 VideoCore::TextureCache& texture_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, texture_cache{texture_cache_},
      runtime{runtime_} {
    on = instance.IsRtLamps();
    if (const char* e = std::getenv("TLG_RT_PT")) {
        s.mode = static_cast<float>(std::atof(e));
    }
    std::printf("RT lamps: %s (start mode %g)\n", on ? "on" : "off (no ray tracing)", s.mode);
}

bool RtLamps::Make(vk::DeviceSize size, VkBufferUsageFlags usage, bool host, VkBuffer& b,
                   VmaAllocation& a, void** mapped) {
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                .size = size,
                                .usage = usage,
                                .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VmaAllocationCreateInfo alloc{};
    alloc.usage = host ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (host) {
        alloc.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocationInfo info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &ci, &alloc, &b, &a, &info) != VK_SUCCESS) {
        return false;
    }
    if (mapped != nullptr) {
        *mapped = info.pMappedData;
    }
    return true;
}

bool RtLamps::Init() {
    if (ready || failed) {
        return ready;
    }
    failed = true;
    const vk::Device dev = instance.GetDevice();
    const auto addr = [&](VkBuffer b) { return dev.getBufferAddress({.buffer = vk::Buffer{b}}); };
    const VkBufferUsageFlags xfb_usage =
        VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    if (!Make(u64{kTotal} * 16, xfb_usage, false, xfb, xfb_a, nullptr)) {
        std::printf("RT lamps: capture buffer failed\n");
        return false;
    }
    verts_addr = addr(xfb);
    const vk::AccelerationStructureGeometryKHR geo{
        .geometryType = vk::GeometryTypeKHR::eTriangles,
        .geometry = {.triangles =
                         vk::AccelerationStructureGeometryTrianglesDataKHR{
                             .vertexFormat = vk::Format::eR32G32B32Sfloat,
                             .vertexData = {.deviceAddress = verts_addr},
                             .vertexStride = 16,
                             .maxVertex = kCutBase - 1,
                             .indexType = vk::IndexType::eNoneKHR}},
        .flags = vk::GeometryFlagBitsKHR::eOpaque};
    vk::AccelerationStructureGeometryKHR geo_cut = geo;
    geo_cut.geometry.triangles.vertexData.deviceAddress = verts_addr + u64{kCutBase} * 16;
    geo_cut.geometry.triangles.maxVertex = kTotal - kCutBase - 1;
    geo_cut.flags = {};
    const std::array<vk::AccelerationStructureGeometryKHR, 2> geos{geo, geo_cut};
    const vk::AccelerationStructureBuildGeometryInfoKHR bi{
        .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 2,
        .pGeometries = geos.data()};
    const std::array<u32, 2> max_prims{kCutBase / 3, (kTotal - kCutBase) / 3};
    const auto bs = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, bi, max_prims);
    const VkBufferUsageFlags as_usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    if (!Make(bs.accelerationStructureSize, as_usage, false, blas_buf, blas_a, nullptr)) {
        return false;
    }
    blas = dev.createAccelerationStructureKHR(
                  vk::AccelerationStructureCreateInfoKHR{
                      .buffer = vk::Buffer{blas_buf},
                      .size = bs.accelerationStructureSize,
                      .type = vk::AccelerationStructureTypeKHR::eBottomLevel})
               .value;
    blas_scratch = bs.buildScratchSize;
    void* m = nullptr;
    const VkBufferUsageFlags build_in =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    if (!Make(sizeof(VkAccelerationStructureInstanceKHR), build_in, true, inst, inst_a, &m) ||
        m == nullptr) {
        return false;
    }
    VkAccelerationStructureInstanceKHR in{};
    in.transform.matrix[0][0] = in.transform.matrix[1][1] = in.transform.matrix[2][2] = 1.0f;
    in.mask = 0xff;
    in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR |
               VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
    in.accelerationStructureReference = dev.getAccelerationStructureAddressKHR(
        vk::AccelerationStructureDeviceAddressInfoKHR{.accelerationStructure = blas});
    std::memcpy(m, &in, sizeof(in));
    inst_addr = addr(inst);
    const vk::AccelerationStructureGeometryKHR tgeo{
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry = {.instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                         .data = {.deviceAddress = inst_addr}}}};
    const vk::AccelerationStructureBuildGeometryInfoKHR ti{
        .type = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1,
        .pGeometries = &tgeo};
    const u32 one = 1;
    const auto ts = dev.getAccelerationStructureBuildSizesKHR(
        vk::AccelerationStructureBuildTypeKHR::eDevice, ti, one);
    if (!Make(ts.accelerationStructureSize, as_usage, false, tlas_buf, tlas_a, nullptr)) {
        return false;
    }
    tlas = dev.createAccelerationStructureKHR(
                  vk::AccelerationStructureCreateInfoKHR{
                      .buffer = vk::Buffer{tlas_buf},
                      .size = ts.accelerationStructureSize,
                      .type = vk::AccelerationStructureTypeKHR::eTopLevel})
               .value;
    if (!Make(blas_scratch + ts.buildScratchSize + 512,
              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false,
              scratch, scratch_a, nullptr)) {
        return false;
    }
    scratch_addr = (addr(scratch) + 255) & ~u64{255};
    void* lm = nullptr;
    if (!Make(kSlot * kSlots, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true, lamp_buf, lamp_a, &lm) ||
        lm == nullptr) {
        return false;
    }
    lamp_ptr = static_cast<u8*>(lm);
    std::array<vk::DescriptorSetLayoutBinding, 8> sb{};
    for (u32 i = 0; i < 8; ++i) {
        sb[i] = {i,
                 i == 1   ? vk::DescriptorType::eAccelerationStructureKHR
                 : i == 2 || i == 4 ? vk::DescriptorType::eUniformBuffer
                                    : vk::DescriptorType::eCombinedImageSampler,
                 1, vk::ShaderStageFlagBits::eFragment};
    }
    dsl = dev.createDescriptorSetLayout(
                 vk::DescriptorSetLayoutCreateInfo{
                     .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
                     .bindingCount = 8,
                     .pBindings = sb.data()})
              .value;
    const vk::PushConstantRange pcr{vk::ShaderStageFlagBits::eFragment, 0, 128};
    layout = dev.createPipelineLayout(vk::PipelineLayoutCreateInfo{.setLayoutCount = 1,
                                                                    .pSetLayouts = &dsl,
                                                                    .pushConstantRangeCount = 1,
                                                                    .pPushConstantRanges = &pcr})
                 .value;
    sampler = dev.createSampler(vk::SamplerCreateInfo{.magFilter = vk::Filter::eNearest,
                                                      .minFilter = vk::Filter::eNearest})
                  .value;
    std::printf("RT lamps: ray scene buffers made (capture %u MB, BLAS %llu MB, scratch %llu MB)\n",
                u32((u64{kTotal} * 16) >> 20),
                (unsigned long long)(bs.accelerationStructureSize >> 20),
                (unsigned long long)((blas_scratch + ts.buildScratchSize) >> 20));
    failed = false;
    ready = true;
    return true;
}

RtLamps::Xfb RtLamps::OnDraw(u32 colors, bool scene_depth, bool tri_list, bool plain_vs,
                             bool cut_out, u32 indices, u32 instances) {
    if (!on || s.mode < 0.5f || xfb == VkBuffer{} || colors >= 32 ||
        ((static_cast<u32>(s.capmask) >> colors) & 1u) == 0 || !scene_depth || !tri_list ||
        !plain_vs || indices < 3 || instances < 1) {
        return {};
    }
    const u64 n = u64{indices / 3} * 3 * instances;
    u32& c = cut_out ? cut_cursor : cursor;
    const u32 room = cut_out ? kTotal - kCutBase : kCutBase;
    if (c + n > room) {
        ++draws_full;
        return {};
    }
    const u64 base = (cut_out ? kCutBase : 0u) + c;
    c += static_cast<u32>(n);
    ++draws_taken;
    return {true, vk::Buffer{xfb}, base * 16, n * 16};
}

void RtLamps::OnLampBuffer(VAddr address, u64 size, bool gpu_written) {
    if (address == 0) {
        return;
    }
    if (lamp_draws < 3) {
        lamp_sizes += " " + std::to_string(size) + (gpu_written ? "(gpu)" : "");
    }
    if (gpu_written) {
        return; // never read a GPU-written buffer here (a download and a full wait)
    }
    if (size == 688) {
        std::memcpy(draw_vm, reinterpret_cast<const void*>(address + 80), sizeof(draw_vm));
        draw_vm_ok = true;
    }
    if (size >= kDwords * 4 && size % (kDwords * 4) == 0 && size > best_size) {
        best = address, best_size = size;
    }
}

void RtLamps::OnLampGpuBuffer(vk::Buffer buffer, u64 offset, u64 size) {
    if (size >= kDwords * 4 && size % (kDwords * 4) == 0) {
        std::scoped_lock lk{lamp_mu};
        if (size > gpu_size) {
            gpu_src = buffer, gpu_off = offset, gpu_size = size;
        }
    }
}

void RtLamps::EndLampDraw() {
    if (best == 0 && gpu_src) {
        // The lamp list is GPU-written: copy it on the GPU into one of three readable buffers,
        // and take the one copied two lamp passes ago (done by now).
        const u64 bytes = std::min<u64>(gpu_size, u64{kMaxRecords} * kDwords * 4);
        bool ok = true;
        for (u32 i = 0; i < 3 && ok; ++i) {
            if (!rb[i]) {
                ok = Make(u64{kMaxRecords} * kDwords * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                          rb[i], rb_a[i], &rb_ptr[i]) &&
                     rb_ptr[i] != nullptr;
                if (ok) {
                    std::memset(rb_ptr[i], 0, u64{kMaxRecords} * kDwords * 4);
                }
            }
        }
        if (ok) {
            scheduler.EndRendering();
            const vk::CommandBuffer cmd = scheduler.CommandBuffer();
            const vk::MemoryBarrier2 before{
                .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
                .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead};
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &before});
            cmd.copyBuffer(gpu_src, vk::Buffer{rb[rb_slot]},
                           vk::BufferCopy{gpu_off, 0, bytes});
            const vk::MemoryBarrier2 after{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead};
            cmd.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &after});
            rb_n[rb_slot] = static_cast<u32>(bytes / (kDwords * 4));
            rb_slot = (rb_slot + 1) % 3;
            if (++rb_done >= 3) {
                vmaInvalidateAllocation(instance.GetAllocator(), rb_a[rb_slot], 0, VK_WHOLE_SIZE);
                best = reinterpret_cast<VAddr>(rb_ptr[rb_slot]);
                best_size = u64{rb_n[rb_slot]} * kDwords * 4;
            }
            if (rb_done == 3) {
                std::printf("RT lamps: lamp list copied on the GPU (%llu bytes, %u records)\n",
                            (unsigned long long)gpu_size, rb_n[rb_slot]);
            }
        }
    }
    gpu_src = vk::Buffer{}, gpu_off = 0, gpu_size = 0;
    if (lamp_draws++ < 3) {
        std::printf("RT lamps: lamp pass %llu, record buffer %llu bytes, camera %s; buffers:%s\n",
                    (unsigned long long)lamp_draws, (unsigned long long)best_size,
                    draw_vm_ok ? "found" : "not found", lamp_sizes.c_str());
        lamp_sizes.clear();
    }
    if (best != 0) {
        const u32 n = std::min<u32>(static_cast<u32>(best_size / (kDwords * 4)), kMaxRecords);
        const u32* src = reinterpret_cast<const u32*>(best);
        std::scoped_lock lk{lamp_mu};
        records.assign(src, src + n * kDwords);
        count = n;
        if (draw_vm_ok) {
            std::memcpy(vm, draw_vm, sizeof(vm));
            vm_ok = true;
        }
    }
    best = 0, best_size = 0, draw_vm_ok = false;
}

void RtLamps::Load() {
    static const char* path = std::getenv("TLG_RT_PTLIVE");
    static u32 tick = 0;
    if (path == nullptr || tick++ % 30 != 0) {
        return;
    }
    static std::filesystem::file_time_type seen{};
    std::error_code ec;
    const auto when = std::filesystem::last_write_time(path, ec);
    if (ec || when == seen) {
        return;
    }
    seen = when;
    std::FILE* f = std::fopen(path, "r");
    if (f == nullptr) {
        return;
    }
    char key[64];
    float v = 0;
    const std::pair<const char*, float*> keys[] = {
        {"mode", &s.mode}, {"reach", &s.reach}, {"rays", &s.rays}, {"bias", &s.bias},
        {"ao", &s.ao}, {"ao_reach", &s.ao_reach}, {"glow", &s.glow}, {"glow_thr", &s.glow_thr},
        {"lamp", &s.lamp_k}, {"widen", &s.widen}, {"soft", &s.soft}, {"sky", &s.sky_k},
        {"exposure", &s.exposure}, {"floor", &s.floor}, {"albedo_gain", &s.albedo_gain},
        {"debug", &s.debug}, {"div", &s.div}, {"glight", &s.glight}, {"grays", &s.grays},
        {"gnear", &s.gnear}, {"gthr", &s.gthr}, {"gsat", &s.gsat}, {"rexposure", &s.rexposure},
        {"autob", &s.autob}, {"hist", &s.hist}, {"blur", &s.blur}, {"stride", &s.stride},
        {"hidden", &s.hidden}, {"capmask", &s.capmask}, {"gpull", &s.gpull}, {"tl", &s.tl},
        {"tlx", &s.tlx}, {"tly", &s.tly}, {"tlz", &s.tlz}, {"tlr", &s.tlr}, {"ysign", &s.ysign},
        {"zsign", &s.zsign}, {"aslot", &s.aslot}};
    while (std::fscanf(f, " %63[^=]=%f", key, &v) == 2) {
        for (const auto& [name, dst] : keys) {
            if (std::strcmp(name, key) == 0) {
                *dst = v;
            }
        }
    }
    std::fclose(f);
    std::printf("RT lamps settings: mode %g capmask 0x%x reach %g rays %g ao %g lamp %g widen %g "
                "glow light %g (rays %g) exposure %g / %g auto %g hist %g blur %g debug %g div %g "
                "ysign %g zsign %g test lamp %g at %g %g %g\n",
                s.mode, u32(s.capmask), s.reach, s.rays, s.ao, s.lamp_k, s.widen, s.glight,
                s.grays, s.exposure, s.rexposure, s.autob, s.hist, s.blur, s.debug, s.div,
                s.ysign, s.zsign, s.tl, s.tlx, s.tly, s.tlz);
}

void RtLamps::Keys() {
#ifdef _WIN32
    static bool was = false;
    const bool down = (GetAsyncKeyState(0x71) & 0x8000) != 0; // F2
    if (down && !was) {
        const bool shift = (GetAsyncKeyState(0x10) & 0x8000) != 0;
        const bool ctrl = (GetAsyncKeyState(0x11) & 0x8000) != 0;
        if (shift || ctrl) {
            const float k = shift ? 1.25f : 0.8f;
            (s.mode > 1.5f ? s.rexposure : s.exposure) *= k;
            std::printf("RT lamps: brightness x%.2f (added %g, replace %g)\n", k, s.exposure,
                        s.rexposure);
        } else {
            // off -> light added -> light replaced -> light only
            if (s.mode < 0.5f) {
                s.mode = 1, s.debug = 0;
            } else if (s.mode < 1.5f) {
                s.mode = 2, s.debug = 0;
            } else if (s.debug < 2.5f) {
                s.debug = 3;
            } else {
                s.mode = 0, s.debug = 0;
            }
            std::printf("RT lamps: F2 -> mode %g debug %g\n", s.mode, s.debug);
        }
    }
    was = down;
#endif
}

u32 RtLamps::Lamps(const std::array<float, 4>& lens) {
    slot = (slot + 1) % kSlots;
    float* out = reinterpret_cast<float*>(lamp_ptr + slot * kSlot);
    std::memset(out, 0, kSlot);
    u32 shown = 0, in_front = 0;
    static u32 said = 0;
    const bool log = said++ % 600 == 0;
    std::scoped_lock lk{lamp_mu};
    if (vm_ok) {
        for (u32 i = 0; i < count && shown < 16; ++i) {
            const float* f = reinterpret_cast<const float*>(records.data() + i * kDwords);
            if (f[51] <= 0.0f || f[60] + f[61] + f[62] <= 0.0f) {
                continue;
            }
            bool twice = false;
            for (u32 j = 0; j < i && !twice; ++j) {
                const float* g = reinterpret_cast<const float*>(records.data() + j * kDwords);
                twice = g[48] == f[48] && g[49] == f[49] && g[50] == f[50] && g[51] == f[51];
            }
            if (twice) {
                continue;
            }
            float* l = out + 4 + shown * 16;
            const float px = f[48], py = f[49], pz = f[50];
            l[0] = px * vm[0] + py * vm[4] + pz * vm[8] + vm[12];
            l[1] = px * vm[1] + py * vm[5] + pz * vm[9] + vm[13];
            l[2] = -(px * vm[2] + py * vm[6] + pz * vm[10] + vm[14]);
            l[3] = f[51];
            const float k = f[64] > 0.0f ? f[64] : 1.0f;
            l[4] = f[60] * k, l[5] = f[61] * k, l[6] = f[62] * k;
            const bool spot = f[56] > 0.0f && f[56] < 0.9999f;
            l[7] = spot ? 1.0f : 0.0f;
            const float dx = f[52], dy = f[53], dz = f[54];
            l[8] = dx * vm[0] + dy * vm[4] + dz * vm[8];
            l[9] = dx * vm[1] + dy * vm[5] + dz * vm[9];
            l[10] = -(dx * vm[2] + dy * vm[6] + dz * vm[10]);
            const float lo = std::min(f[56], f[57] > 0.0f ? f[57] : f[56]),
                        hi = std::max(f[56], f[57]);
            l[11] = lo, l[12] = hi > lo ? hi : std::min(lo + 0.02f, 1.0f);
            if (l[2] > 0.1f) {
                l[13] = l[0] * lens[0] / l[2] * 0.5f + 0.5f;
                l[14] = l[1] * lens[1] / l[2] * lens[2] * 0.5f + 0.5f;
                l[15] = 1.0f;
                ++in_front;
            }
            if (log) {
                std::printf("RT lamp %u: view %.2f %.2f %.2f reach %.1f col %.2f %.2f %.2f spot %d "
                            "screen %.3f %.3f%s\n",
                            i, l[0], l[1], l[2], l[3], l[4], l[5], l[6], int(spot), l[13], l[14],
                            l[15] > 0.5f ? "" : " (behind)");
            }
            ++shown;
        }
    }
    if (s.tl > 0.0f && shown < 16) {
        float* l = out + 4 + shown * 16;
        l[0] = s.tlx, l[1] = s.tly, l[2] = s.tlz, l[3] = s.tlr;
        l[4] = s.tl, l[5] = s.tl * 0.6f, l[6] = s.tl * 0.3f, l[7] = 0.0f;
        if (l[2] > 0.1f) {
            l[13] = l[0] * lens[0] / l[2] * 0.5f + 0.5f;
            l[14] = l[1] * lens[1] / l[2] * lens[2] * 0.5f + 0.5f;
            l[15] = 1.0f;
        }
        ++shown;
    }
    out[0] = static_cast<float>(shown);
    out[1] = s.glight, out[2] = s.grays, out[3] = s.gnear;
    if (log) {
        std::printf("RT lamps: %u lamps used (%u in front) of %u records, lamp passes seen %llu, "
                    "camera %s\n",
                    shown, in_front, count, (unsigned long long)lamp_draws,
                    vm_ok ? "known" : "not known");
    }
    return slot * kSlot;
}

void RtLamps::Reproj(float* out) {
    float now[16];
    bool now_ok = false;
    {
        std::scoped_lock lk{lamp_mu};
        now_ok = vm_ok;
        std::memcpy(now, vm, sizeof(now));
    }
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float inv[16];
    if (now_ok && prev_ok && Invert(now, inv)) {
        float t[16];
        Mul(prev_vm, inv, t);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                m[c * 4 + r] = t[c * 4 + r] * ((r == 2) != (c == 2) ? -1.0f : 1.0f);
            }
        }
    }
    if (now_ok) {
        std::memcpy(prev_vm, now, sizeof(now));
        prev_ok = true;
    }
    std::memcpy(out, m, sizeof(m));
    out[16] = have_hist ? 1.0f : 0.0f;
    out[17] = s.hist, out[18] = s.hidden, out[19] = s.gpull;
}

bool RtLamps::Image(vk::CommandBuffer cmd, VkFormat format, u32 w, u32 h, VkImage& image,
                    VmaAllocation& a, vk::ImageView& view, bool clear_meter) {
    const VkImageCreateInfo ici{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    view = vk::ImageView{};
    if (vmaCreateImage(instance.GetAllocator(), &ici, &alloc, &image, &a, nullptr) != VK_SUCCESS) {
        return false;
    }
    const auto r = instance.GetDevice().createImageView(vk::ImageViewCreateInfo{
        .image = vk::Image{image},
        .viewType = vk::ImageViewType::e2D,
        .format = static_cast<vk::Format>(format),
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}});
    if (r.result != vk::Result::eSuccess) {
        return false;
    }
    view = r.value;
    const vk::ImageMemoryBarrier ib{
        .dstAccessMask = vk::AccessFlagBits::eColorAttachmentWrite |
                         vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eUndefined,
        .newLayout = vk::ImageLayout::eGeneral,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = vk::Image{image},
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1}};
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
                        vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, ib);
    if (clear_meter) {
        cmd.clearColorImage(vk::Image{image}, vk::ImageLayout::eGeneral,
                            vk::ClearColorValue{std::array<float, 4>{1.0f, 1.0f, 0.0f, 1.0f}},
                            vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        MemBarrier(cmd);
    }
    return true;
}

/// blend: 0 = plain RGB (RGBA for float32 pictures), 4 = rgb + picture * a, 5 = RGBA as is,
/// 6 = mixed into what is there (history 0.85)
vk::Pipeline RtLamps::FullPipe(const u32* spv, size_t size, vk::Format format, u32 blend) {
    const vk::Device dev = instance.GetDevice();
    const auto module = [&](const u32* code, size_t bytes) {
        return dev.createShaderModule(vk::ShaderModuleCreateInfo{.codeSize = bytes, .pCode = code})
            .value;
    };
    const vk::ShaderModule vm_ = module(kFullSpv, sizeof(kFullSpv)), fm = module(spv, size);
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{
        {{.stage = vk::ShaderStageFlagBits::eVertex, .module = vm_, .pName = "main"},
         {.stage = vk::ShaderStageFlagBits::eFragment, .module = fm, .pName = "main"}}};
    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{.topology =
                                                          vk::PrimitiveTopology::eTriangleList};
    const vk::PipelineViewportStateCreateInfo vp{.viewportCount = 1, .scissorCount = 1};
    const vk::PipelineRasterizationStateCreateInfo rs{.cullMode = vk::CullModeFlagBits::eNone,
                                                      .lineWidth = 1.0f};
    const vk::PipelineMultisampleStateCreateInfo ms{.rasterizationSamples =
                                                        vk::SampleCountFlagBits::e1};
    const vk::PipelineDepthStencilStateCreateInfo ds{};
    const auto rgb = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                     vk::ColorComponentFlagBits::eB;
    vk::PipelineColorBlendAttachmentState att{.colorWriteMask = rgb};
    if (format == vk::Format::eR32G32B32A32Sfloat || blend == 5) {
        att.colorWriteMask = rgb | vk::ColorComponentFlagBits::eA;
    }
    float history = 0.0f;
    if (blend == 4) {
        att = vk::PipelineColorBlendAttachmentState{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOne,
            .dstColorBlendFactor = vk::BlendFactor::eSrcAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eZero,
            .dstAlphaBlendFactor = vk::BlendFactor::eOne,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = rgb};
    }
    if (blend == 6) {
        history = 0.85f;
        att = vk::PipelineColorBlendAttachmentState{
            .blendEnable = true,
            .srcColorBlendFactor = vk::BlendFactor::eOneMinusConstantAlpha,
            .dstColorBlendFactor = vk::BlendFactor::eConstantAlpha,
            .colorBlendOp = vk::BlendOp::eAdd,
            .srcAlphaBlendFactor = vk::BlendFactor::eOneMinusConstantAlpha,
            .dstAlphaBlendFactor = vk::BlendFactor::eConstantAlpha,
            .alphaBlendOp = vk::BlendOp::eAdd,
            .colorWriteMask = rgb | vk::ColorComponentFlagBits::eA};
    }
    vk::PipelineColorBlendStateCreateInfo cb{.attachmentCount = 1, .pAttachments = &att};
    cb.blendConstants[3] = history;
    const std::array<vk::DynamicState, 2> dyn{vk::DynamicState::eViewport,
                                              vk::DynamicState::eScissor};
    const vk::PipelineDynamicStateCreateInfo dy{.dynamicStateCount = 2,
                                                .pDynamicStates = dyn.data()};
    const vk::PipelineRenderingCreateInfo ri{.colorAttachmentCount = 1,
                                             .pColorAttachmentFormats = &format};
    const vk::GraphicsPipelineCreateInfo ci{.pNext = &ri,
                                            .stageCount = 2,
                                            .pStages = stages.data(),
                                            .pVertexInputState = &vi,
                                            .pInputAssemblyState = &ia,
                                            .pViewportState = &vp,
                                            .pRasterizationState = &rs,
                                            .pMultisampleState = &ms,
                                            .pDepthStencilState = &ds,
                                            .pColorBlendState = &cb,
                                            .pDynamicState = &dy,
                                            .layout = layout};
    const auto r = dev.createGraphicsPipeline({}, ci);
    dev.destroyShaderModule(vm_);
    dev.destroyShaderModule(fm);
    if (r.result != vk::Result::eSuccess) {
        std::printf("RT lamps: pipeline failed (%s)\n", vk::to_string(r.result).c_str());
        return {};
    }
    return r.value;
}

void RtLamps::Shade(VideoCore::ImageId frame_id, VideoCore::ImageId depth_id,
                    const std::array<float, 4>& proj) {
    const u32 tris = cursor / 3, cut_tris = cut_cursor / 3;
    cursor = 0, cut_cursor = 0;
    if (!on) {
        return;
    }
    Load();
    Keys();
    static u32 said = 0;
    const bool log = said++ % 300 == 0;
    if (log) {
        std::printf("RT lamps: frame: %u + %u cut-out triangles captured (%llu draws, %llu left "
                    "out: buffer full), proj %g %g %g %g, mode %g\n",
                    tris, cut_tris, (unsigned long long)draws_taken,
                    (unsigned long long)draws_full, proj[0], proj[1], proj[2], proj[3], s.mode);
        draws_taken = 0, draws_full = 0;
    }
    if (s.mode < 0.5f || !frame_id || !depth_id || !Init()) {
        return;
    }
    // The scene constant search (camera motion) finds no camera in this game version: then the
    // game's fixed lens (vertical scale 2.54) and depth mapping (z = 1.00005 w - 0.1, the same in
    // every scene; measured on the new renderer's captured clip positions).
    const bool cam = proj[0] != 0.0f && proj[1] != 0.0f;
    auto& frame_img = texture_cache.GetImage(frame_id);
    auto& depth = texture_cache.GetImage(depth_id);
    const auto dfmt = depth.info.pixel_format;
    const auto ffmt = frame_img.info.pixel_format;
    const u32 w = frame_img.info.size.width, h = frame_img.info.size.height;
    VideoCore::Image* albedo_img = nullptr;
    if (albedo_id && albedo_id != frame_id && albedo_id != depth_id) {
        auto& a = texture_cache.GetImage(albedo_id);
        if (a.info.size.width == w && a.info.size.height == h &&
            (a.usage_flags & vk::ImageUsageFlagBits::eSampled)) {
            albedo_img = &a;
        }
    }
    if ((dfmt != vk::Format::eD32Sfloat && dfmt != vk::Format::eD32SfloatS8Uint) ||
        depth.info.size.width != w || depth.info.size.height != h ||
        !(frame_img.usage_flags & vk::ImageUsageFlagBits::eSampled) ||
        !(frame_img.usage_flags & vk::ImageUsageFlagBits::eColorAttachment)) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::printf("RT lamps: skipped (depth %s %ux%u, frame %s %ux%u)\n",
                        vk::to_string(dfmt).c_str(), depth.info.size.width,
                        depth.info.size.height, vk::to_string(ffmt).c_str(), w, h);
        }
        return;
    }
    // lens: x scale, y scale, y flip; fit: depth -> distance (distance = b / (depth - a))
    const float ly = cam ? proj[1] : 2.54f;
    const float lx = cam ? proj[0] : ly * float(h) / float(std::max(w, 1u));
    const std::array<float, 4> lens{lx, ly, s.ysign, 3.0f};
    const float fit_a = cam ? proj[2] : 1.0000492f;
    const float fit_b = cam ? s.zsign * proj[3] : -0.10000495f;
    static bool told = false;
    if (!told) {
        told = true;
        std::printf("RT lamps: lens %g %g, depth fit %g %g (%s)\n", lx, ly, fit_a, fit_b,
                    cam ? "game camera" : "no game camera: fixed values");
    }
    const u32 lamp_off = Lamps(lens);
    Reproj(reinterpret_cast<float*>(lamp_ptr + lamp_off + 1040));

    const vk::Device device = instance.GetDevice();
    const auto make_view = [&](VideoCore::Image& img, vk::Format f, vk::ImageAspectFlags aspect) {
        return device
            .createImageView({.image = img.GetImage(),
                              .viewType = vk::ImageViewType::e2D,
                              .format = f,
                              .subresourceRange = {aspect, 0, 1, 0, 1}})
            .value;
    };
    const vk::ImageView dview = make_view(depth, dfmt, vk::ImageAspectFlagBits::eDepth);
    const vk::ImageView fview = make_view(frame_img, ffmt, vk::ImageAspectFlagBits::eColor);
    const vk::ImageView aview =
        albedo_img ? make_view(*albedo_img, albedo_img->info.pixel_format,
                               vk::ImageAspectFlagBits::eColor)
                   : vk::ImageView{};

    scheduler.EndRendering();
    const auto all_stage = vk::PipelineStageFlagBits2::eAllCommands;
    const auto all_access = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
    runtime.Transit(&depth, vk::ImageLayout::eGeneral, all_stage, all_access);
    runtime.Transit(&frame_img, vk::ImageLayout::eGeneral, all_stage, all_access);
    if (albedo_img) {
        runtime.Transit(albedo_img, vk::ImageLayout::eGeneral, all_stage, all_access);
    }
    runtime.FlushBarriers();
    const vk::CommandBuffer cmd = scheduler.CommandBuffer();

    // pictures and pipelines (once; the light pictures again when the size changes)
    const u32 div = static_cast<u32>(std::clamp(s.div, 1.0f, 4.0f));
    const u32 raw_w = std::max(w / div, 1u), raw_h = std::max(h / div, 1u);
    if (!hview[0] || tw != raw_w || th != raw_h) {
        have_hist = false;
        if (!Image(cmd, VK_FORMAT_R16G16B16A16_SFLOAT, raw_w, raw_h, himg[0], ha[0], hview[0]) ||
            !Image(cmd, VK_FORMAT_R16G16B16A16_SFLOAT, raw_w, raw_h, himg[1], ha[1], hview[1]) ||
            !Image(cmd, VK_FORMAT_R32_SFLOAT, raw_w, raw_h, pdimg, pda, pdview)) {
            on = false;
            return;
        }
        tw = raw_w, th = raw_h, cur = 0;
        std::printf("RT lamps: light pictures %ux%u (frame %ux%u %s, albedo %s)\n", raw_w, raw_h,
                    w, h, vk::to_string(ffmt).c_str(),
                    albedo_img ? vk::to_string(albedo_img->info.pixel_format).c_str() : "none");
    }
    if (!glow_view && !Image(cmd, VK_FORMAT_R32G32B32A32_SFLOAT, 64, 16, glow_img, glow_a,
                             glow_view)) {
        on = false;
        return;
    }
    if (!meter_view &&
        !Image(cmd, VK_FORMAT_R16G16B16A16_SFLOAT, 1, 1, meter_img, meter_a, meter_view, true)) {
        on = false;
        return;
    }
    if (!raw_pipe) {
        raw_pipe = FullPipe(kPtSpv, sizeof(kPtSpv), vk::Format::eR16G16B16A16Sfloat, 5);
        pdepth_pipe = FullPipe(kPdepthSpv, sizeof(kPdepthSpv), vk::Format::eR32Sfloat, 5);
        glow_pipe = FullPipe(kGlowSpv, sizeof(kGlowSpv), vk::Format::eR32G32B32A32Sfloat, 0);
        meter_pipe = FullPipe(kMeterSpv, sizeof(kMeterSpv), vk::Format::eR16G16B16A16Sfloat, 0);
    }
    if (!comp_pipe || comp_format != ffmt) {
        comp_pipe = FullPipe(kPtcSpv, sizeof(kPtcSpv), ffmt, 4);
        comp_format = ffmt;
        std::printf("RT lamps: pipelines made for %s\n", vk::to_string(ffmt).c_str());
    }
    if (!raw_pipe || !pdepth_pipe || !glow_pipe || !meter_pipe || !comp_pipe) {
        on = false;
        return;
    }

    // the ray scene of this frame
    MemBarrier(cmd);
    if (tris > 0) {
        const vk::AccelerationStructureGeometryKHR geo{
            .geometryType = vk::GeometryTypeKHR::eTriangles,
            .geometry = {.triangles =
                             vk::AccelerationStructureGeometryTrianglesDataKHR{
                                 .vertexFormat = vk::Format::eR32G32B32Sfloat,
                                 .vertexData = {.deviceAddress = verts_addr},
                                 .vertexStride = 16,
                                 .maxVertex = kCutBase - 1,
                                 .indexType = vk::IndexType::eNoneKHR}},
            .flags = vk::GeometryFlagBitsKHR::eOpaque};
        vk::AccelerationStructureGeometryKHR geo_cut = geo;
        geo_cut.geometry.triangles.vertexData.deviceAddress = verts_addr + u64{kCutBase} * 16;
        geo_cut.geometry.triangles.maxVertex = kTotal - kCutBase - 1;
        geo_cut.flags = {};
        const std::array<vk::AccelerationStructureGeometryKHR, 2> geos{geo, geo_cut};
        const vk::AccelerationStructureBuildGeometryInfoKHR bi{
            .type = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastBuild,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = blas,
            .geometryCount = 2,
            .pGeometries = geos.data(),
            .scratchData = {.deviceAddress = scratch_addr}};
        const std::array<vk::AccelerationStructureBuildRangeInfoKHR, 2> br{
            {{.primitiveCount = tris}, {.primitiveCount = cut_tris}}};
        const vk::AccelerationStructureBuildRangeInfoKHR* brp = br.data();
        cmd.buildAccelerationStructuresKHR(1, &bi, &brp);
        MemBarrier(cmd);
        const vk::AccelerationStructureGeometryKHR tgeo{
            .geometryType = vk::GeometryTypeKHR::eInstances,
            .geometry = {.instances = vk::AccelerationStructureGeometryInstancesDataKHR{
                             .data = {.deviceAddress = inst_addr}}}};
        const vk::AccelerationStructureBuildGeometryInfoKHR ti{
            .type = vk::AccelerationStructureTypeKHR::eTopLevel,
            .flags = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
            .mode = vk::BuildAccelerationStructureModeKHR::eBuild,
            .dstAccelerationStructure = tlas,
            .geometryCount = 1,
            .pGeometries = &tgeo,
            .scratchData = {.deviceAddress = (scratch_addr + blas_scratch + 255) & ~u64{255}}};
        const vk::AccelerationStructureBuildRangeInfoKHR tr{.primitiveCount = 1};
        const vk::AccelerationStructureBuildRangeInfoKHR* trp = &tr;
        cmd.buildAccelerationStructuresKHR(1, &ti, &trp);
        MemBarrier(cmd);
        built = true;
    }
    if (!built) {
        device.destroyImageView(dview);
        device.destroyImageView(fview);
        if (aview) {
            device.destroyImageView(aview);
        }
        return;
    }

    const bool replace = s.mode > 1.5f, auto_b = replace && s.autob > 0.5f;
    const std::array<float, 32> pc{s.reach, s.ao, s.rays, s.bias,
                                   fit_a, fit_b, lens[2], 0.0f,
                                   static_cast<float>(frame++ % 64), 1.0f / w, 1.0f / h, 1.0f,
                                   lens[0], lens[1], auto_b ? 1.0f : 0.0f, lens[3],
                                   s.glow, s.glow_thr, s.lamp_k, s.widen,
                                   s.debug, s.ao_reach, s.soft, s.floor,
                                   0.0f, 0.0f, 0.0f, 0.0f,
                                   s.sky_k, replace ? s.rexposure : s.exposure, s.mode,
                                   s.albedo_gain};
    std::array<float, 32> pc_raw = pc;
    pc_raw[9] = 1.0f / raw_w, pc_raw[10] = 1.0f / raw_h;
    const vk::ImageView hnow = hview[cur], hbefore = hview[cur ^ 1u];
    const vk::ImageView albedo = aview ? aview : fview;
    const vk::DescriptorImageInfo di{sampler, dview, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo ci{sampler, fview, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo li{sampler, hnow, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo hi{sampler, hbefore, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo pdi{sampler, pdview, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo al{sampler, albedo, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo gi{sampler, glow_view, vk::ImageLayout::eGeneral};
    const vk::DescriptorImageInfo mi{sampler, meter_view, vk::ImageLayout::eGeneral};
    const vk::WriteDescriptorSetAccelerationStructureKHR wa{.accelerationStructureCount = 1,
                                                            .pAccelerationStructures = &tlas};
    const vk::DescriptorBufferInfo lb{vk::Buffer{lamp_buf}, lamp_off, 16 + 16 * 64 + 80};
    const auto img = [](u32 b, const vk::DescriptorImageInfo* i) {
        return vk::WriteDescriptorSet{.dstBinding = b,
                                      .descriptorCount = 1,
                                      .descriptorType = vk::DescriptorType::eCombinedImageSampler,
                                      .pImageInfo = i};
    };
    const auto pass = [&](vk::ImageView target, u32 pw, u32 ph, vk::AttachmentLoadOp load,
                          vk::Pipeline pipe, std::span<const vk::WriteDescriptorSet> writes,
                          const float* push) {
        const vk::RenderingAttachmentInfo att{.imageView = target,
                                              .imageLayout = vk::ImageLayout::eGeneral,
                                              .loadOp = load,
                                              .storeOp = vk::AttachmentStoreOp::eStore};
        cmd.beginRendering(vk::RenderingInfo{.renderArea = {{0, 0}, {pw, ph}},
                                             .layerCount = 1,
                                             .colorAttachmentCount = 1,
                                             .pColorAttachments = &att});
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0, writes);
        cmd.pushConstants(layout, vk::ShaderStageFlagBits::eFragment, 0, 128, push);
        cmd.setViewport(0, vk::Viewport{0.0f, 0.0f, float(pw), float(ph), 0.0f, 1.0f});
        cmd.setScissor(0, vk::Rect2D{{0, 0}, {pw, ph}});
        cmd.draw(3, 1, 0, 0);
        cmd.endRendering();
        MemBarrier(cmd);
    };
    // 0. glowing pixels as lights (torch flames, lanterns), before our light is on the picture
    {
        std::array<float, 32> pg = pc;
        pg[16] = s.gsat, pg[17] = s.gthr;
        const std::array<vk::WriteDescriptorSet, 2> gw{img(0, &di), img(3, &ci)};
        pass(glow_view, 64, 16, vk::AttachmentLoadOp::eDontCare, glow_pipe, gw, pg.data());
    }
    // 1. the light with shadow rays, at the light pictures' size, mixed with the history
    {
        const std::array<vk::WriteDescriptorSet, 7> sw{
            img(0, &di),
            vk::WriteDescriptorSet{.pNext = &wa,
                                   .dstBinding = 1,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eAccelerationStructureKHR},
            img(3, &ci),
            vk::WriteDescriptorSet{.dstBinding = 4,
                                   .descriptorCount = 1,
                                   .descriptorType = vk::DescriptorType::eUniformBuffer,
                                   .pBufferInfo = &lb},
            img(5, &gi), img(6, &hi), img(7, &pdi)};
        pass(hnow, raw_w, raw_h, vk::AttachmentLoadOp::eDontCare, raw_pipe, sw, pc_raw.data());
    }
    // 2. this frame's view distance for the next frame's history check
    {
        const std::array<vk::WriteDescriptorSet, 1> pw{img(0, &di)};
        pass(pdview, raw_w, raw_h, vk::AttachmentLoadOp::eDontCare, pdepth_pipe, pw,
             pc_raw.data());
        have_hist = true;
    }
    // 3. auto brightness (replace mode)
    if (auto_b) {
        const std::array<vk::WriteDescriptorSet, 3> mw{img(0, &li), img(3, &ci), img(5, &al)};
        pass(meter_view, 1, 1, vk::AttachmentLoadOp::eLoad, meter_pipe, mw, pc.data());
    }
    // 4. onto the frame
    {
        std::array<float, 32> pc_comp = pc;
        pc_comp[8] = s.stride, pc_comp[15] = s.blur;
        const std::array<vk::WriteDescriptorSet, 4> bw{img(0, &di), img(3, &li), img(5, &al),
                                                       img(6, &mi)};
        pass(fview, w, h, vk::AttachmentLoadOp::eLoad, comp_pipe, bw, pc_comp.data());
    }
    cur ^= 1u;
    if (log) {
        std::printf("RT lamps: shaded %ux%u (light %ux%u), lens %g %g y %g, fit %g %g\n", w, h,
                    raw_w, raw_h, lens[0], lens[1], lens[2], fit_a, fit_b);
    }
    scheduler.DeferOperation([device, dview, fview, aview] {
        device.destroyImageView(dview);
        device.destroyImageView(fview);
        if (aview) {
            device.destroyImageView(aview);
        }
    });
}

} // namespace Vulkan
