// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/device/fetch_maker.h"

#include <array>
#include <atomic>
#include <bit>
#include <mutex>

#include "arico/binding/game_addresses.h"
#include "arico/binding/game_image.h"
#include "arico/binding/graphics_context.h"
#include "arico/binding/graphics_state.h"
#include "arico/binding/graphics_device.h"
#include "arico/binding/shader_binary.h"
#include "base/log.h"

namespace Core::Device {

namespace {

using Binding::FetchObject;
using Binding::InGame;
using NativeDraw::Rd;
using Element = Binding::VertexLayoutState::Element;

constexpr u32 kMaxElements = 32;
constexpr u32 kTableEntries = 0x80; ///< the game keeps room for this many entries in the two tables it works with

std::atomic<u64> made{0};
std::mutex making;

/// How the elements step: per vertex, per instance, or one of at most two other rates
struct Steps {
    std::array<u32, kMaxElements> modes{};
    std::array<u32, 2> rates{1, 1};
};

bool ReadSteps(const Binding::VertexLayoutState& layout, Steps& steps) {
    u32 known = 0;
    for (u32 i = 0; i < layout.element_count; ++i) {
        const Element& element = layout.elements[i];
        if (element.per_instance == 0 || element.instance_step == 1) {
            steps.modes[i] = element.per_instance == 0 ? 0 : 1;
            continue;
        }
        u32 index = 0;
        while (index < known && steps.rates[index] != element.instance_step) {
            ++index;
        }
        if (index == steps.rates.size()) {
            return false; // a third rate: the registers have room for two
        }
        if (index == known) {
            steps.rates[known++] = element.instance_step;
        }
        steps.modes[i] = 2 + index;
    }
    return true;
}

/// Where the program finds its registers and how long it gets
struct Shape {
    u16 bytes;
    u8 first_register;       ///< the first scalar register after those the shader gets from outside
    u8 descriptors_per_load; ///< how many buffer descriptors fit beside it
    u8 inputs;
    u8 vertex_offset_register;
    u8 instance_offset_register;
    u32 program_word;
};

Shape ShapeOf(const Binding::VertexShaderBinary& binary) {
    const u32 resources = binary.registers[2];
    const u32 user = binary.registers[3];
    const u32 counts = Rd<u32>(reinterpret_cast<u64>(&binary), offsetof(Binding::VertexShaderBinary, input_count));
    const auto bit = [user](u32 index) { return user >> index & 1; };
    const u32 taken = (user >> 1 & 0x1f) + bit(0) + bit(7) + bit(8) + bit(9) + bit(10) + bit(11) + bit(12) + bit(24) + (bit(7) | bit(12));
    const u32 first = (taken + 3) & ~3u;
    const u32 room = ((resources >> 3 & 0x78) + 8 - first) >> 2;
    const u32 grown = room == 0 ? 1 : 0; // no room: the shader gets one more block of registers
    const u32 per_load = room + 2 * grown;
    const u32 inputs = counts & 0xff;
    const u32 vertex_offset = counts >> 24 & 0xf;
    const u32 instance_offset = counts >> 28;
    const u32 single = inputs + (vertex_offset != 0 ? 1 : 0) + (instance_offset != 0 ? 1 : 0) + (inputs + per_load - 1) / per_load;
    return {.bytes = static_cast<u16>(single * 4 + inputs * 8 + 0xc),
            .first_register = static_cast<u8>(first),
            .descriptors_per_load = static_cast<u8>(per_load),
            .inputs = static_cast<u8>(inputs),
            .vertex_offset_register = static_cast<u8>(vertex_offset),
            .instance_offset_register = static_cast<u8>(instance_offset),
            .program_word = (((resources >> 6) + grown) & 0xf) << 6 | 0x3000000};
}

u64 Make(u64 shader, u64 layout_object) {
    const auto& layout = *reinterpret_cast<const Binding::VertexLayoutState*>(layout_object);
    const u64 binary_address = Rd<u64>(shader, offsetof(Binding::GraphicsShader, binary));
    if (binary_address == 0 || layout.element_count > kMaxElements) {
        return 0;
    }
    Steps steps;
    if (!ReadSteps(layout, steps)) {
        return 0;
    }
    const auto& binary = *reinterpret_cast<const Binding::VertexShaderBinary*>(binary_address);
    const Shape shape = ShapeOf(binary);
    const u64 device = Binding::GameVariable<u64>(Binding::At::GraphicsLibraryDevice);

    const auto allocate = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(InGame(Binding::At::AllocateCardMemory));
    const u64 code = allocate(device, shape.bytes, 0x100, Binding::kFetchProgramMemory);
    if (code == 0) {
        return 0;
    }
    alignas(16) std::array<u32, kTableEntries> places{};
    alignas(16) std::array<u32, kTableEntries> place_modes{};
    const u64 elements = layout_object + offsetof(Binding::VertexLayoutState, elements);
    const u64 semantics = binary_address + offsetof(Binding::VertexShaderBinary, tables) + sizeof(u32) * binary.input_usage_count;
    const auto match = reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, const u32*, u32*, u32*)>(InGame(Binding::At::MatchVertexInputs));
    match(elements, layout.element_count, shader + offsetof(Binding::GraphicsShader, inputs), semantics, shape.inputs, steps.modes.data(), places.data(), place_modes.data());

    Binding::FetchProgramRequest request{.bytes = shape.bytes,
                                         .first_register = shape.first_register,
                                         .descriptors_per_load = shape.descriptors_per_load,
                                         .input_total = shape.inputs,
                                         .program_word = shape.program_word,
                                         .step_modes = reinterpret_cast<u64>(place_modes.data()),
                                         .input_count = shape.inputs,
                                         .vertex_offset_register = shape.vertex_offset_register,
                                         .instance_offset_register = shape.instance_offset_register,
                                         .input_usage_count = binary.input_usage_count,
                                         .inputs = semantics,
                                         .input_usage = binary_address + offsetof(Binding::VertexShaderBinary, tables),
                                         .element_count = layout.element_count,
                                         .places = reinterpret_cast<u64>(places.data())};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, Binding::FetchProgramRequest*)>(InGame(Binding::At::WriteFetchProgram))(code, &request);

    // the object comes from the game's own memory, as the game gives it back when the shader goes
    const u64 object = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(InGame(Binding::At::OperatorNew))(sizeof(FetchObject));
    if (object == 0) {
        return 0;
    }
    auto& ids = *reinterpret_cast<u64*>(InGame(Binding::At::GraphicsObjectIds));
    *reinterpret_cast<FetchObject*>(object) = {.function_table = InGame(Binding::At::FetchObjectFunctions),
                                               .references = 1,
                                               .id = std::atomic_ref{ids}.fetch_add(1),
                                               .kind = Binding::kFetchObjectKind,
                                               .owner = 0,
                                               .place = 0xffffffff00000000ull,
                                               .program = code,
                                               .program_word = request.program_word,
                                               .step_rates = {steps.rates[0], steps.rates[1]}};
    std::atomic_ref{*reinterpret_cast<u64*>(device + offsetof(Binding::GraphicsDevice, live_views))}.fetch_add(1);
    return object;
}

} // namespace

void EnsureFetchObject(u64 context) {
    const u64 shader = Rd<u64>(context, offsetof(Binding::GraphicsContext, vertex_shader));
    const u64 layout = Rd<u64>(context, offsetof(Binding::GraphicsContext, vertex_layout));
    if (shader == 0 || layout == 0) {
        return;
    }
    std::atomic_ref slot{*reinterpret_cast<u64*>(shader + offsetof(Binding::GraphicsShader, fetch_object))};
    if (slot.load(std::memory_order_acquire) != 0) [[likely]] {
        return;
    }
    std::lock_guard lock{making};
    if (slot.load(std::memory_order_acquire) != 0) {
        return;
    }
    const u64 object = Make(shader, layout);
    if (object == 0) {
        static std::atomic<u32> reports{0};
        if (reports.fetch_add(1, std::memory_order_relaxed) < 8) {
            LOG_ERROR(Render_Vulkan, "no fetch object for vertex shader {:#x} with input layout {:#x}: its draws have no vertices", shader, layout);
        }
        return;
    }
    slot.store(object, std::memory_order_release);
    made.fetch_add(1, std::memory_order_relaxed);
}

u64 FetchObjectsMade() {
    return made.load(std::memory_order_relaxed);
}

} // namespace Core::Device
