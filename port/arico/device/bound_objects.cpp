// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/bound_objects.h"

#include <algorithm>
#include <cstddef>
#include <memory>

#include "arico/binding/game_array.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/shader_binary.h"
#include "arico/device/guest_memory.h"

namespace Core::Device::Bound {

using namespace Binding;
using NativeDraw::Rd;

namespace {
constexpr u64 Prime = 0x100000001b3ull;
constexpr u32 ComputeStage = 5;

/// A word of the description a resource was made from
template <class Description>
u32 Described(u64 resource, u64 field) {
    return Rd<u32>(resource + offsetof(GraphicsTexture, width) + field);
}

/// The class of the views a compute shader's masks name, empty slots left out
u64 MixViews(u64 h, u64 context, u64 shader) {
    ForEachSlot(ViewsUsed(shader), [&](u32 slot) {
        if (const u64 object = ViewInSlot(context, ComputeStage, slot); object != 0) {
            h = Mix(Mix(h, slot), ClassOf(object));
        }
    });
    return h;
}
u64 WriteViewInSlot(u64 context, u32 slot) {
    return Rd<u64>(ItemAt<u64>(context + offsetof(GraphicsContext, compute_write_views), slot));
}
u8 VertexRegisters(u64 vertex_shader) {
    return Rd<u8>(BinaryOf(vertex_shader) + offsetof(VertexShaderBinary, first_registers));
}
} // namespace

u64 NumberOf(u64 object) {
    return object != 0 ? Rd<u64>(object + offsetof(GraphicsView, id)) : 0;
}

u64 ClassOf(u64 object) {
    if (object == 0) {
        return 0x51;
    }
    if (!IsHeapPointer(object)) {
        return 0x52; // not an object of the game: a slot the shader does not use can hold anything
    }
    const u32 kind = Rd<u32>(object + offsetof(GraphicsView, kind));
    u64 h = Mix(0, kind);
    u64 resource = object;
    if (kind >= 22 && kind <= 25) { // a view
        h = Mix(h, Rd<u32>(object + offsetof(GraphicsView, format)));
        h = Mix(h, Rd<u32>(object + offsetof(GraphicsView, dimension)));
        resource = Rd<u64>(object + offsetof(GraphicsView, texture));
    }
    if (resource == 0 || !IsHeapPointer(resource)) {
        return h;
    }
    const u32 shape = Rd<u32>(resource + offsetof(GraphicsTexture, kind));
    h = Mix(h, shape);
    switch (shape) {
    case 1:
        h = Mix(h, Described<BufferDescription>(resource, offsetof(BufferDescription, more_flags)));
        return Mix(h, Described<BufferDescription>(resource, offsetof(BufferDescription, structure_size)));
    case 2:
        h = Mix(h, Described<RowTextureDescription>(resource, offsetof(RowTextureDescription, format)));
        return Mix(h, Described<RowTextureDescription>(resource, offsetof(RowTextureDescription, layer_count)) > 1);
    case 3:
        h = Mix(h, Described<TextureDescription>(resource, offsetof(TextureDescription, format)));
        h = Mix(h, Described<TextureDescription>(resource, offsetof(TextureDescription, layer_count)) > 1);
        return Mix(h, Described<TextureDescription>(resource, offsetof(TextureDescription, sample_count)) > 1);
    case 4: return Mix(h, Described<VolumeTextureDescription>(resource, offsetof(VolumeTextureDescription, format)));
    default: return h;
    }
}

u64 ClassOfKnown(u64 object) {
    if (object == 0 || !IsHeapPointer(object)) {
        return ClassOf(object);
    }
    struct Entry {
        u64 object{}, number{~0ull}, found{};
    };
    thread_local std::unique_ptr<std::array<Entry, 4096>> table;
    if (!table) {
        table = std::make_unique<std::array<Entry, 4096>>();
    }
    const u64 number = NumberOf(object);
    Entry& e = (*table)[((object >> 3) ^ (object >> 15) ^ number) & 4095];
    if (e.object != object || e.number != number) {
        e = {object, number, ClassOf(object)};
    }
    return e.found;
}

u64 BinaryOf(u64 shader) {
    return Rd<u64>(shader + offsetof(GraphicsShader, binary));
}
u64 RegistersOf(u64 shader) {
    return BinaryOf(shader) + offsetof(VertexShaderBinary, registers);
}
u32 FirstVertexRegister(u64 vertex_shader) {
    return VertexRegisters(vertex_shader) & 0xfu;
}
u32 IndirectRegisters(u64 vertex_shader) {
    constexpr u32 FirstOfStage = 0x4c; // the vertex stage's registers begin here
    const u32 both = VertexRegisters(vertex_shader), vertex = both & 0xf, instance = both >> 4;
    return (vertex == 0 ? 0 : vertex + FirstOfStage) | (instance == 0 ? 0 : instance + FirstOfStage) << 16;
}
std::array<u64, 2> ViewsUsed(u64 shader) {
    return Rd<std::array<u64, 2>>(shader + offsetof(GraphicsShader, views_used));
}
u32 WriteViewsUsed(u64 shader) {
    return Rd<u32>(shader + offsetof(GraphicsShader, write_views_used));
}

DrawShaders ReadDrawShaders(u64 context) {
    return {.vertex = Rd<u64>(context + offsetof(GraphicsContext, vertex_shader)), .pixel = Rd<u64>(context + offsetof(GraphicsContext, pixel_shader))};
}
bool OtherStages(u64 context, u64 vertex_shader) {
    constexpr u32 ReducedDraws = 0x200;
    return Rd<u64>(vertex_shader + offsetof(GraphicsShader, second_form)) != 0 || Rd<u64>(context + offsetof(GraphicsContext, more_shaders[0])) != 0 ||
           Rd<u64>(context + offsetof(GraphicsContext, more_shaders[1])) != 0 || Rd<u32>(context + offsetof(GraphicsContext, draw_mode)) == ReducedDraws;
}
u64 VertexLayout(u64 context) {
    return Rd<u64>(context + offsetof(GraphicsContext, vertex_layout));
}
u64 DepthView(u64 context) {
    return Rd<u64>(context + offsetof(GraphicsContext, depth_view));
}
u64 ViewInSlot(u64 context, u32 stage, u32 slot) {
    return Rd<u64>(ItemAt<u64>(context + ShaderViewsOfStage(stage), slot));
}
u64 DescriptionOf(u64 view) {
    return view + offsetof(GraphicsView, format);
}

void ReadDrawWords(u64 context, u32 kind, const DrawShaders& shaders, DrawWords& w) {
    const u64 vs = shaders.vertex, ps = shaders.pixel, layout = VertexLayout(context), depth = DepthView(context);
    const u64 blend = Rd<u64>(context + offsetof(GraphicsContext, blend_state)), raster = Rd<u64>(context + offsetof(GraphicsContext, rasterizer_state)),
              depth_stencil = Rd<u64>(context + offsetof(GraphicsContext, depth_stencil_state));
    w[0] = vs, w[1] = NumberOf(vs), w[2] = ps, w[3] = NumberOf(ps);
    w[4] = layout, w[5] = layout != 0 ? Rd<u64>(vs + offsetof(GraphicsShader, fetch_object)) : 0;
    w[6] = blend, w[7] = NumberOf(blend), w[8] = raster, w[9] = NumberOf(raster), w[10] = depth_stencil, w[11] = NumberOf(depth_stencil);
    w[12] = depth, w[13] = NumberOf(depth);
    w[14] = Rd<u64>(context + offsetof(GraphicsContext, stencil_reference)) | u64{Rd<u32>(context + offsetof(GraphicsContext, topology))} << 8 | u64{kind} << 40 |
            u64{Rd<u64>(context + offsetof(GraphicsContext, last_target_view)) != 0} << 44;
    w[15] = Rd<u64>(context + offsetof(GraphicsContext, blend_factors[0])), w[16] = Rd<u64>(context + offsetof(GraphicsContext, blend_factors[2]));
    const auto viewport = Rd<std::array<u64, 3>>(context + offsetof(GraphicsContext, viewports));
    static_assert(sizeof(ViewportRect) == sizeof(viewport));
    w[17] = viewport[0], w[18] = viewport[1], w[19] = viewport[2];
    u64 targets = 0;
    for (const u64 view : Rd<std::array<u64, 8>>(context + offsetof(GraphicsContext, target_views))) {
        targets = (targets ^ view) * Prime;
    }
    w[20] = targets;
    for (u32 stage = 0; stage < 2; ++stage) {
        const u64 shader = stage == 0 ? vs : ps;
        u64 h = 0x84222325ull + stage;
        if (shader != 0) {
            ForEachSlot(ViewsUsed(shader), [&](u32 slot) {
                const u64 object = ViewInSlot(context, stage, slot);
                h = (h ^ object ^ (u64{slot} << 56)) * Prime;
                h = (h ^ NumberOf(object)) * Prime;
            });
        }
        w[21 + stage] = h;
    }
    w[23] = ps != 0 ? BinaryOf(ps) : 0; // the fixed state reads what the pixel shader writes from it
}

u64 ComputeShader(u64 context, bool async) {
    return Rd<u64>(context + (async ? offsetof(AsyncContext, compute_shader) : offsetof(GraphicsContext, compute_shader)));
}

u64 ComputeKey(u64 context, u64 shader) {
    u64 h = Mix(0x7c, NumberOf(shader));
    const u64 binary = BinaryOf(shader);
    const u32 count = std::min<u32>(Rd<u8>(binary + offsetof(VertexShaderBinary, input_usage_count)), 40);
    for (u32 i = 0; i < count; ++i) {
        const auto use = Rd<ShaderInputUse>(ItemAt<ShaderInputUse>(binary + offsetof(VertexShaderBinary, tables), i));
        switch (use.type) {
        case 0: h = Mix(h, ClassOf(ViewInSlot(context, ComputeStage, use.slot))); break;
        case 4: h = Mix(h, ClassOf(WriteViewInSlot(context, use.slot))); break;
        case 19: h = MixViews(h, context, shader); break; // a table of views: only the slots the shader says it uses, the others can hold anything
        case 25:
            ForEachSlot({WriteViewsUsed(shader) & 0xff, 0}, [&](u32 slot) {
                if (const u64 object = WriteViewInSlot(context, slot); object != 0) {
                    h = Mix(Mix(h, slot), ClassOf(object));
                }
            });
            break;
        default: h = Mix(h, use.type); break; // constant buffers and samplers do not change the compiled code
        }
    }
    return h;
}

u64 AsyncComputeKey(u64 context, u64 shader) {
    u64 h = Mix(0xa5c, NumberOf(shader));
    ForEachSlot({static_cast<u32>(ViewsUsed(shader)[0]), 0},
                [&](u32 slot) { h = Mix(Mix(h, slot), ClassOf(Rd<u64>(ItemAt<u64>(context + offsetof(AsyncContext, compute_inputs), slot)))); });
    ForEachSlot({WriteViewsUsed(shader), 0},
                [&](u32 slot) { h = Mix(Mix(h, 0x100 + slot), ClassOf(Rd<u64>(ItemAt<u64>(context + offsetof(AsyncContext, compute_outputs), slot)))); });
    return h;
}

void PartOfBuffer(u64 view, bool reads, u64 buffer, u64 bytes, u64& offset, u64& size) {
    offset = 0, size = bytes;
    if (view == 0 || buffer == 0 || bytes == 0) {
        return;
    }
    const auto shown = Rd<std::array<u32, 4>>(view + (reads ? offsetof(ShaderView, buffer_descriptor) : offsetof(GpuOutputView, buffer_descriptor)));
    const auto whole = Rd<std::array<u32, 4>>(buffer + offsetof(GraphicsTexture, buffer_descriptor));
    const auto start = [](const std::array<u32, 4>& d) { return u64{d[0]} | u64{d[1] & 0xfffu} << 32; };
    const u32 stride = (shown[1] >> 16) & 0x3fffu;
    const u64 length = stride != 0 ? u64{shown[2]} * stride : u64{shown[2]};
    if (start(shown) < start(whole) || start(shown) >= start(whole) + bytes || length == 0) {
        return;
    }
    offset = start(shown) - start(whole);
    size = std::min(length, bytes - offset);
}

} // namespace Core::Device::Bound
