// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What a shader reads, from the game's own tables: its user data, the vertex elements, the fetch object.

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <string>
#include "arico/binding/shader_binary.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/graphics_view.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_state.h"
#include "arico/binding/game_image.h"
#include "arico/device/shader_inputs.h"

namespace Core::NativeDraw {

namespace {

/// `pointer` when it can be one of the game's objects, 0 when it cannot (a slot left over from an earlier use).
inline u64 Obj(u64 pointer) {
    return pointer != 0 && !(IsHeapPointer(pointer) && (pointer & 7) == 0) ? 0 : pointer;
}

// Descriptors of the objects bound in the context's tables (api stage 0 = vertex, 1 = pixel).
/// Writes up to `max_dwords` of the descriptor of shader resource slot `slot`; returns the descriptor size in dwords.
u32 ResourceDescriptor(u64 ctx, u32 stage, u32 slot, u32* out, u32 max_dwords) {
    const u64 view = Obj(Rd<u64>(ctx, Binding::ShaderViewsOfStage(stage) + slot * 8));
    u32 size = 0;
    if (view) {
        const u32 kind = Rd<u32>(view, offsetof(Binding::GraphicsView, dimension));
        const bool buffer = kind == 1 || kind == 0xb;
        size = buffer ? 4 : 8;
        const u64 src = view + (buffer ? offsetof(Binding::ShaderView, buffer_descriptor) : offsetof(Binding::ShaderView, descriptor));
        for (u32 i = 0; i < size && i < max_dwords; ++i) {
            out[i] = Rd<u32>(src, i * 4);
        }
    }
    for (u32 i = size; i < max_dwords; ++i) {
        out[i] = 0;
    }
    return size;
}

/// Unordered access view `slot` of the compute stage (V# for buffers, T# for textures).
u32 UavDescriptor(u64 ctx, u32 slot, u32* out, u32 max_dwords) {
    const u64 view = slot < 8 ? Rd<u64>(ctx, offsetof(Binding::GraphicsContext, compute_write_views) + slot * 8) : 0;
    u32 size = 0;
    if (view) {
        const bool buffer = Rd<u32>(view, offsetof(Binding::GraphicsView, dimension)) == 1;
        size = buffer ? 4 : 8;
        const u64 src = view + (buffer ? offsetof(Binding::GpuOutputView, buffer_descriptor) : offsetof(Binding::GpuOutputView, descriptor));
        for (u32 i = 0; i < size && i < max_dwords; ++i) {
            out[i] = Rd<u32>(src, i * 4);
        }
    }
    for (u32 i = size; i < max_dwords; ++i) {
        out[i] = 0;
    }
    return size;
}

void ConstBufferDescriptor(u64 ctx, u32 stage, u32 slot, u32* out) {
    const u64 buffer = Obj(Rd<u64>(ctx, Binding::ConstantBuffersOfStage(stage) + slot * 8));
    for (u32 i = 0; i < 4; ++i) {
        out[i] = buffer ? Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, buffer_descriptor) + i * 4) : 0;
    }
}

void SamplerDescriptor(u64 ctx, u32 stage, u32 slot, u32* out) {
    const u64 sampler = Obj(Rd<u64>(ctx, Binding::SamplersOfStage(stage) + slot * 8));
    for (u32 i = 0; i < 4; ++i) {
        out[i] = sampler ? Rd<u32>(sampler, offsetof(Binding::SamplerState, descriptor) + i * 4) : 0;
    }
}

/// The slots of a table that this shader really uses, from the masks the game keeps in the shader. The other slots hold nothing of use.
std::array<u64, 2> EngineUsedSlots(u64 shader, u32 type) {
    switch (type) {
    case 19:
        return {Rd<u64>(shader, offsetof(Binding::GraphicsShader, views_used[0])), Rd<u64>(shader, offsetof(Binding::GraphicsShader, views_used[1]))};
    case 22:
        return {Rd<u32>(shader, offsetof(Binding::GraphicsShader, constant_buffers_used)) & 0xffffu, 0};
    case 21:
        return {Rd<u32>(shader, offsetof(Binding::GraphicsShader, samplers_used)) & 0xffffu, 0};
    default:
        return {Rd<u32>(shader, offsetof(Binding::GraphicsShader, write_views_used)) & 0xffu, 0};
    }
}

/// Where the table of input uses starts in the binary of a shader of this stage.
constexpr u64 InputUsesOf(u32 stage) {
    return stage == 1 ? offsetof(Binding::PixelShaderBinary, tables) : offsetof(Binding::VertexShaderBinary, tables);
}

/// See UserLayout in shader_inputs.h: the words the table of input uses describes, each put where the shader expects it (registers, tables behind pointers, the table that
/// goes on where the registers end), with the descriptors of the bound objects or with a tag per slot. Compile time only.
void BuildUserLayoutImpl(u64 ctx, u32 stage, u64 shader, bool tags, UserLayout& out) {
    out = {};
    const u64 binary = shader ? Rd<u64>(shader, offsetof(Binding::GraphicsShader, binary)) : 0;
    if (binary == 0) {
        return;
    }
    const u64 uses = binary + InputUsesOf(stage);
    const auto use = [uses](u32 index) { return Rd<Binding::ShaderInputUse>(uses, index * sizeof(Binding::ShaderInputUse)); };
    if (Rd<u8>(shader, offsetof(Binding::GraphicsShader, has_resource_table)) != 0) {
        // A shader that wants a table of its own instead of the slots: the words of that table are not placed here. Said once per shader, to learn whether the game has any.
        static std::mutex srt_mutex;
        static std::unordered_set<u64> srt_seen;
        std::scoped_lock lock{srt_mutex};
        if (srt_seen.size() < 32 && srt_seen.insert(shader).second) {
            std::string text = fmt::format("a shader with a table of its own: stage {} shader {:#x} id {} words {} uses:", stage, shader, Rd<u64>(shader, offsetof(Binding::GraphicsShader, id)), Rd<u32>(shader, offsetof(Binding::GraphicsShader, resource_table_words)));
            for (u32 k = 0; k < Rd<u8>(binary, offsetof(Binding::VertexShaderBinary, input_usage_count)) && k < 40; ++k) {
                const auto e = use(k);
                text += fmt::format(" <{} s{} r{} f{}>", e.type, e.slot, e.start_register, e.flags);
            }
            TLG_LOG(CP, Warn, "{} ({} such shaders so far)", text, srt_seen.size());
        }
    }
    std::array<u32, 128> eud{};
    u32 eud_dwords = 0;
    s32 eud_ptr = -1;
    const auto tag = [](u32 kind, u32 slot, u32* words, u32 size) {
        for (u32 i = 0; i < size; ++i) {
            words[i] = 0x5a000000u | kind << 20 | slot << 8;
        }
    };
    const auto put = [&](u32 start, const u32* words, u32 size) {
        for (u32 i = 0; i < size; ++i) {
            const u32 reg = start + i;
            if (reg < 16) {
                out.sgpr[reg] = words[i];
            } else if (reg - 16 < eud.size()) {
                eud[reg - 16] = words[i];
                eud_dwords = std::max(eud_dwords, reg - 16 + 1);
            }
        }
    };
    const auto put_pointer = [&](u32 start, const u32* table) {
        const u64 address = reinterpret_cast<u64>(table);
        const u32 words[2] = {static_cast<u32>(address), static_cast<u32>(address >> 32)};
        put(start, words, 2);
    };
    const u32 count = Rd<u8>(binary, offsetof(Binding::VertexShaderBinary, input_usage_count));
    for (u32 i = 0; i < count && i < 40; ++i) {
        const auto e = use(i);
        const u32 type = e.type;
        const u32 slot = e.slot;
        const u32 start = e.start_register;
        const u32 flags = e.flags;
        std::array<u32, 8> words{};
        switch (type) {
        case 0: {
            const u32 size = (flags & 1) ? 8 : 4;
            tags ? tag(1, slot, words.data(), size) : (void)ResourceDescriptor(ctx, stage, slot, words.data(), size);
            put(start, words.data(), size);
            break;
        }
        case 1:
            tags ? tag(2, slot, words.data(), 4) : SamplerDescriptor(ctx, stage, slot, words.data());
            put(start, words.data(), 4);
            break;
        case 2:
            tags ? tag(3, slot, words.data(), 4) : ConstBufferDescriptor(ctx, stage, slot, words.data());
            put(start, words.data(), 4);
            break;
        case 4: {
            const u32 size = (flags & 1) ? 8 : 4;
            tags ? tag(4, slot, words.data(), size) : (void)UavDescriptor(ctx, slot, words.data(), size);
            put(start, words.data(), size);
            break;
        }
        case 27:
            eud_ptr = static_cast<s32>(start);
            break;
        case 18: { // the fetch shader (its code, never tagged: the translator reads it)
            const u64 vs = Rd<u64>(ctx, offsetof(Binding::GraphicsContext, vertex_shader));
            const u64 fetch = stage == 0 && vs != 0 ? FetchObjectOf(ctx, vs) : 0;
            const u64 address = fetch != 0 ? Rd<u64>(fetch, offsetof(Binding::FetchObject, program)) : 0;
            if (address == 0) {
                out.unsupported_types |= 1u << 18;
                break;
            }
            const u32 pointer_words[2] = {static_cast<u32>(address), static_cast<u32>(address >> 32)};
            put(start, pointer_words, 2);
            break;
        }
        case 26: { // the engine's global internal resource table (no shader of the game uses it)
            const u64 table = Rd<u64>(ctx, offsetof(Binding::GraphicsContext, global_table));
            const u32 pointer_words[2] = {static_cast<u32>(table), static_cast<u32>(table >> 32)};
            put(start, pointer_words, 2);
            break;
        }
        case 23: { // the vertex buffer table: one V# per element of the input layout (as the engine builds it), or a tag per element
            const u64 layout = stage == 0 ? Rd<u64>(ctx, offsetof(Binding::GraphicsContext, vertex_layout)) : 0;
            const u32 elements = layout ? Rd<u32>(layout, offsetof(Binding::VertexLayoutState, element_count)) : 0;
            if (layout == 0 || elements == 0 || elements > 32) {
                out.unsupported_types |= 1u << 23;
                break;
            }
            auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(elements * 4, 0u));
            const u64 format_table = Binding::InGame(Binding::At::VertexFormatTable);
            const u64 empty_descriptor = Binding::InGame(Binding::At::EmptyBufferDescriptor);
            for (u32 el = 0; el < elements; ++el) {
                u32* v = table.data() + el * 4;
                if (tags) {
                    tag(5, el, v, 4);
                    continue;
                }
                const u64 element = layout + offsetof(Binding::VertexLayoutState, elements) + el * sizeof(Binding::VertexLayoutState::Element);
                const u32 vertex_slot = Rd<u32>(element, offsetof(Binding::VertexLayoutState::Element, slot));
                const u64 buffer = vertex_slot < 32 ? Rd<u64>(ctx, offsetof(Binding::GraphicsContext, vertex_buffers) + vertex_slot * 8) : 0;
                if (buffer == 0) {
                    for (u32 k = 0; k < 4; ++k) {
                        v[k] = Rd<u32>(empty_descriptor, k * 4);
                    }
                    continue;
                }
                const u32 stride = Rd<u32>(ctx, offsetof(Binding::GraphicsContext, vertex_strides) + vertex_slot * 4);
                const u64 address = u64(Rd<u32>(ctx, offsetof(Binding::GraphicsContext, vertex_offsets) + vertex_slot * 4)) + Rd<u32>(element, offsetof(Binding::VertexLayoutState::Element, offset)) + Rd<u64>(buffer, offsetof(Binding::GraphicsTexture, memory));
                const u32 format = Rd<u32>(format_table, Rd<u32>(element, offsetof(Binding::VertexLayoutState::Element, format)) * 4);
                u32 extra = 0;
                if ((format & 0x800) < 0x800 && ((format & 0xff) - 1) < 0xe) {
                    const u32 shifted = (format & 0xf) << 15;
                    if ((format & 0xf00) == 0x700) {
                        extra = shifted;
                    }
                    if ((format & 0xfe) != 6) {
                        extra = shifted;
                    }
                }
                v[0] = static_cast<u32>(address);
                v[1] = (stride & 0x3fff) << 16 | static_cast<u32>(address >> 32) & 0xfff;
                v[2] = stride != 0 ? Rd<u32>(buffer, offsetof(Binding::GraphicsTexture, width)) / stride : 0;
                v[3] = (format >> 12 & 0xfff) | extra | (format & 0x700) << 4 | 0x20000000;
            }
            put_pointer(start, table.data());
            break;
        }
        case 19:
        case 25:
        case 21:
        case 22: {
            const u32 limit = type == 19 ? 128u : type == 25 ? 8u : 16u;
            const u32 entry = type == 19 || type == 25 ? 8 : 4;
            const u32 kind = type == 19 ? 1 : type == 21 ? 2 : type == 22 ? 3 : 4;
            const auto used = EngineUsedSlots(shader, type);
            u32 slots = 1;
            for (u32 s = 0; s < limit; ++s) {
                if (((used[s >> 6] >> (s & 63)) & 1) != 0) {
                    slots = s + 1;
                }
            }
            auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(slots * entry, 0u));
            for (u32 s = 0; s < slots; ++s) {
                u32* w = table.data() + s * entry;
                if (tags) {
                    tag(kind, s, w, entry);
                } else if (type == 19) {
                    (void)ResourceDescriptor(ctx, stage, s, w, 8);
                } else if (type == 25) {
                    (void)UavDescriptor(ctx, s, w, 8);
                } else if (type == 22) {
                    ConstBufferDescriptor(ctx, stage, s, w);
                } else {
                    SamplerDescriptor(ctx, stage, s, w);
                }
            }
            put_pointer(start, table.data());
            break;
        }
        default:
            out.unsupported_types |= 1u << (type & 31);
            break;
        }
    }
    if (eud_ptr >= 0) {
        auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(std::max(eud_dwords, 1u), 0u));
        std::copy_n(eud.begin(), eud_dwords, table.begin());
        put_pointer(static_cast<u32>(eud_ptr), table.data());
    }
}

/// See BuildAsyncLayout in shader_inputs.h.
void BuildAsyncLayoutImpl(u64 jcc, bool tags, UserLayout& out) {
    out = {};
    const auto valid = [](u64 pointer) { return IsHeapPointer(pointer) && (pointer & 7) == 0; };
    const u64 cs_obj = Rd<u64>(jcc, offsetof(Binding::AsyncContext, compute_shader));
    if (!valid(cs_obj) || !valid(Rd<u64>(cs_obj, offsetof(Binding::GraphicsShader, binary)))) {
        out.unsupported_types |= 1u << 31;
        return;
    }
    const u64 offs = cs_obj + Binding::AsyncShaderPlacesStart;
    const u32 table_dwords = Rd<u16>(offs, offsetof(Binding::AsyncShaderPlaces, table_words));
    if (table_dwords > 0x600) {
        out.unsupported_types |= 1u << 31;
        return;
    }
    auto& table = *out.tables.emplace_back(std::make_unique<std::vector<u32>>(std::max(table_dwords, 4u), 0u));
    std::memcpy(table.data(), reinterpret_cast<const void*>(jcc + offsetof(Binding::AsyncContext, table_words)), table_dwords * sizeof(u32));
    bool ok = true;
    const auto place = [&](u16 offset, const u32* source, u32 dwords) {
        if (offset == 0xffff) {
            return;
        }
        const u32 index = offset & 0x3fff;
        if ((offset & 0x8000) != 0) {
            if (index + dwords > 16) {
                ok = false;
                return;
            }
            std::copy_n(source, dwords, out.sgpr.begin() + index);
        } else if (index + dwords <= table_dwords) {
            std::copy_n(source, dwords, table.begin() + index);
        } else {
            ok = false;
        }
    };
    std::array<u32, 8> words{};
    const auto tag = [&](u32 kind, u32 slot, u32 dwords) {
        for (u32 k = 0; k < dwords; ++k) {
            words[k] = 0x5a000000u | kind << 20 | slot << 8;
        }
    };
    const auto read = [&](u64 address, u32 dwords) {
        for (u32 k = 0; k < dwords; ++k) {
            words[k] = Rd<u32>(address, k * 4);
        }
    };
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, samplers_used)), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // samplers
        if ((mask & 1) != 0) {
            const u64 sampler = Rd<u64>(jcc, offsetof(Binding::AsyncContext, samplers) + index * 8);
            if (!valid(sampler)) {
                ok = false;
                break;
            }
            tags ? tag(2, index, 4) : read(sampler + offsetof(Binding::SamplerState, descriptor), 4);
            place(Rd<u16>(offs, offsetof(Binding::AsyncShaderPlaces, samplers) + index * 2), words.data(), 4);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, constant_buffers_used)), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // constant buffers
        if ((mask & 1) != 0) {
            const u64 buffer = Rd<u64>(jcc, offsetof(Binding::AsyncContext, constant_buffers) + index * 8);
            if (!valid(buffer)) {
                ok = false;
                break;
            }
            tags ? tag(3, index, 4) : read(buffer + offsetof(Binding::GraphicsTexture, buffer_descriptor), 4);
            place(Rd<u16>(offs, offsetof(Binding::AsyncShaderPlaces, constant_buffers) + index * 2), words.data(), 4);
        }
    }
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, views_used)), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // shader resource views
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, offsetof(Binding::AsyncContext, compute_inputs) + index * 8);
            if (!valid(view)) {
                ok = false;
                break;
            }
            const u32 kind = Rd<u32>(view, offsetof(Binding::GraphicsView, dimension));
            const bool buffer = kind == 0xb || kind == 1;
            if (tags) {
                tag(1, index, buffer ? 4 : 8);
            } else if (buffer) { // the engine rewrites two fields of the V# first
                words[0] = Rd<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor));
                words[1] = (Rd<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[1])) & 0xffff0fffu) | 0xb000u;
                words[2] = Rd<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[2]));
                words[3] = (Rd<u32>(view, offsetof(Binding::ShaderView, buffer_descriptor[3])) & 0xc7ffffffu) | 0x18000000u;
            } else {
                read(view + offsetof(Binding::ShaderView, descriptor), 8);
            }
            place(Rd<u16>(offs, offsetof(Binding::AsyncShaderPlaces, views) + index * 2), words.data(), buffer ? 4 : 8);
        }
    }
    u32 counter_range = Rd<u32>(jcc, offsetof(Binding::AsyncContext, counter_range));
    for (u32 mask = Rd<u32>(cs_obj, offsetof(Binding::GraphicsShader, write_views_used)), index = 0; mask != 0 && ok; mask >>= 1, ++index) { // unordered access views
        if ((mask & 1) != 0) {
            const u64 view = Rd<u64>(jcc, offsetof(Binding::AsyncContext, compute_outputs) + index * 8);
            if (!valid(view)) {
                ok = false;
                break;
            }
            const bool buffer = Rd<u32>(view, offsetof(Binding::GraphicsView, dimension)) == 1;
            tags ? tag(4, index, buffer ? 4 : 8) : read(view + (buffer ? offsetof(Binding::GpuOutputView, buffer_descriptor) : offsetof(Binding::GpuOutputView, descriptor)), buffer ? 4 : 8);
            place(Rd<u16>(offs, offsetof(Binding::AsyncShaderPlaces, write_views) + index * 2), words.data(), buffer ? 4 : 8);
            if (buffer && (Rd<u8>(view, offsetof(Binding::GraphicsView, more_format[4])) & 2) != 0 && Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, counter_range_register)) != 0xff) {
                counter_range = Rd<u32>(jcc, offsetof(Binding::AsyncContext, counter_base)) << 16 | 0x10;
            }
        }
    }
    const auto pointer = [&](u32 start, u64 address) {
        if (start == 0xff) {
            return;
        }
        if (start + 2 > 16) {
            ok = false;
            return;
        }
        out.sgpr[start] = static_cast<u32>(address);
        out.sgpr[start + 1] = static_cast<u32>(address >> 32);
    };
    const u64 table_address = reinterpret_cast<u64>(table.data());
    pointer(Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, table_register)), table_address);
    static constexpr std::array<u64, 4> table_offsets{offsetof(Binding::AsyncShaderPlaces, first_part), offsetof(Binding::AsyncShaderPlaces, other_parts[0]),
                                                      offsetof(Binding::AsyncShaderPlaces, other_parts[1]), offsetof(Binding::AsyncShaderPlaces, other_parts[2])};
    for (u32 k = 0; k < 4; ++k) {
        pointer(Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, part_registers) + k), table_address + Rd<u16>(offs, table_offsets[k]) * 4ull);
    }
    pointer(Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, global_table_register)), Rd<u64>(jcc, offsetof(Binding::AsyncContext, global_table))); // the global table
    if (const u32 start = Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, counter_range_register)); start != 0xff) {
        start < 16 ? (void)(out.sgpr[start] = counter_range) : (void)(ok = false);
    }
    if (const u32 start = Rd<u8>(offs, offsetof(Binding::AsyncShaderPlaces, extra_word_register)); start != 0xff) {
        start < 16 ? (void)(out.sgpr[start] = Rd<u32>(jcc, offsetof(Binding::AsyncContext, extra_word))) : (void)(ok = false);
    }
    if (!ok) {
        out.unsupported_types |= 1u << 31;
    }
}

} // namespace

void BuildUserLayout(u64 ctx, u32 stage, u64 shader, bool tags, UserLayout& out) {
    BuildUserLayoutImpl(ctx, stage, shader, tags, out);
}
void BuildAsyncLayout(u64 jcc, bool tags, UserLayout& out) {
    BuildAsyncLayoutImpl(jcc, tags, out);
}
/// The hardware's data and number format of a Direct3D vertex format, from the game's own table
void VertexFormatOf(u32 dxgi, u32& data_format, u32& num_format) {
    const u64 format_table = Binding::InGame(Binding::At::VertexFormatTable);
    const u32 format = Rd<u32>(format_table, dxgi * 4);
    u32 extra = 0;
    if ((format & 0x800) < 0x800 && ((format & 0xff) - 1) < 0xe) {
        const u32 shifted = (format & 0xf) << 15;
        if ((format & 0xf00) == 0x700 || (format & 0xfe) != 6) {
            extra = shifted;
        }
    }
    const u32 word3 = (format >> 12 & 0xfff) | extra | (format & 0x700) << 4 | 0x20000000;
    num_format = (word3 >> 12) & 7;
    data_format = (word3 >> 15) & 0xf;
}
void UseVertexFormatTable(const u32* table) {
    SetImageBase(0);
    SetImageBase(reinterpret_cast<u64>(table) - Binding::InGame(Binding::At::VertexFormatTable));
}

u64 FetchObjectOf(u64 ctx, u64 vs) {
    // the fetch shader object belongs to the input layout; without a layout the game binds the shader with no fetch address
    return Rd<u64>(ctx, offsetof(Binding::GraphicsContext, vertex_layout)) != 0 ? Rd<u64>(vs, offsetof(Binding::GraphicsShader, fetch_object)) : 0;
}

} // namespace Core::NativeDraw
