// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The names the game gives its shaders, for the reports.

#include <set>
#include <cstring>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>
#include "arico/diag/native_debug_server.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_image.h"
#include "arico/binding/render_device.h"
#include "arico/binding/shader_tables.h"
#include "arico/diag/shader_names.h"

namespace Core::NativeDraw {

/// The names of the game's shader programs. The game loads its shaders class by class: it fills a ShaderDescription and compiles it with one of three functions, one
/// per kind of shader; the finished shader object goes into a table of the render device. The hook lets the game's function run and then reads the entries that are
/// new: their program address gets the name of the class. Published as `/stats` key `shader_names`.
struct ShaderName {
    u64 program{};      ///< code address >> 8, the figure the dispatch report lists
    u32 id{};           ///< the object's own id
    u32 tag{};          ///< NamedShader::tag
    u32 family{};
    u32 klass_index{};
    std::string file, entry, defines, first_resource;
};
std::mutex shader_names_mutex;
std::vector<ShaderName> shader_names;
std::set<u32> shader_names_seen_ids;

std::string ReadCString(u64 address, size_t limit) {
    std::string out;
    if (!IsHeapPointer(address) && address < ImageBase()) {
        return out;
    }
    for (size_t i = 0; i < limit; ++i) {
        const u8 c = Rd<u8>(address, i);
        if (c == 0) {
            break;
        }
        out.push_back(c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '?');
    }
    return out;
}

void PublishShaderNames();
template <u32 Family>
u64 PS4_SYSV_ABI ShaderClassCompile(u64 klass, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry(Family == 1 ? "ShaderClassCompile1" : Family == 2 ? "ShaderClassCompile2" : "ShaderClassCompile3");
    if (original == 0) {
        return 0;
    }
    // the compile function frees what it is given: read the class first
    std::string file, entry, defines;
    u32 index = 0;
    Guarded([&]() -> u64 {
        file = ReadCString(Rd<u64>(klass + offsetof(Binding::ShaderDescription, file_name)), 96);
        entry = ReadCString(Rd<u64>(klass + offsetof(Binding::ShaderDescription, entry_point)), 96);
        if (const u64 variants = Rd<u64>(klass + offsetof(Binding::ShaderDescription, defines)); variants != 0) {
            for (u32 i = 0; i < 32; ++i) {
                const u64 define = Binding::ItemAt<Binding::ShaderDefine>(variants, i);
                const std::string name = ReadCString(Rd<u64>(define + offsetof(Binding::ShaderDefine, name)), 48);
                if (name.empty()) {
                    break;
                }
                defines += (defines.empty() ? "" : " ") + name;
                if (const std::string value = ReadCString(Rd<u64>(define + offsetof(Binding::ShaderDefine, value)), 32); !value.empty()) {
                    defines += "=" + value;
                }
            }
        }
        index = Rd<u32>(klass + offsetof(Binding::ShaderDescription, class_index));
        return 0;
    });
    reinterpret_cast<GuestFunction6>(original)(klass, a1, a2, a3, a4, a5);
    Guarded([&]() -> u64 {
        const u64 device = Binding::GameVariable<u64>(Binding::At::RenderDevice);
        if (!IsHeapPointer(device)) {
            return 0;
        }
        std::scoped_lock lock{shader_names_mutex};
        // one table per kind of shader, an entry per class
        constexpr u64 TableStart = Family == 1   ? offsetof(Binding::RenderDevice, vertex_shaders)
                                   : Family == 2 ? offsetof(Binding::RenderDevice, pixel_shaders)
                                                 : offsetof(Binding::RenderDevice, compute_shaders);
        constexpr u32 TableEntries = Family == 1 ? 79 : Family == 2 ? 114 : 135;
        for (u32 i = 0; i < TableEntries; ++i) {
            const u64 object = Rd<u64>(Binding::ItemAt<Binding::ShaderSlot>(device + TableStart, i));
            if (!IsHeapPointer(object)) {
                continue;
            }
            const u32 id = Rd<u32>(object + offsetof(Binding::NamedShader, id)), tag = Rd<u32>(object + offsetof(Binding::NamedShader, tag));
            const u64 code = Rd<u64>(object + offsetof(Binding::NamedShader, code));
            if (code == 0 || (tag & 0xff) < 0xb || (tag & 0xff) > 0xd || !shader_names_seen_ids.insert(id).second) { // 0xb vertex, 0xc pixel, 0xd compute
                continue;
            }
            ShaderName n;
            n.program = code >> 8;
            n.id = id;
            n.tag = tag;
            n.family = Family;
            n.klass_index = index;
            n.file = file;
            n.entry = entry;
            n.defines = defines;
            n.first_resource = ReadCString(Rd<u64>(object + offsetof(Binding::NamedShader, first_resource_name)), 40);
            shader_names.push_back(std::move(n));
        }
        return 0;
    });
    PublishShaderNames();
    return 1;
}

/// The game's system shaders are loaded from files it keeps ready, by a set name, a name and a key; three of the outputs are the vertex, pixel and compute shader.
/// The two names and the key name every shader the call creates.
template <u32 Which>
u64 PS4_SYSV_ABI ShaderCacheLoad(u64 name1, u64 name2, u64 entry, u64 outputs, u64 a4, u64 a5, u64 ret) {
    static const u64 original = Core::GuestHooks::OriginalEntry(Which == 0 ? "ShaderCacheLoad0" : "ShaderCacheLoad1");
    if (original == 0) {
        return 0;
    }
    std::string first, second;
    u32 key = 0;
    Guarded([&]() -> u64 {
        first = ReadCString(name1, 64);
        second = ReadCString(name2, 64);
        key = Rd<u32>(entry + offsetof(Binding::StoredShaderRequest, key));
        return 0;
    });
    const u64 result = reinterpret_cast<GuestFunction6>(original)(name1, name2, entry, outputs, a4, a5);
    Guarded([&]() -> u64 {
        std::scoped_lock lock{shader_names_mutex};
        for (u32 slot = 1; slot <= 5; slot += 2) {
            const u64 object = Rd<u64>(Binding::ItemAt<u64>(outputs, slot));
            if (!IsHeapPointer(object)) {
                continue;
            }
            const u32 id = Rd<u32>(object + offsetof(Binding::NamedShader, id)), tag = Rd<u32>(object + offsetof(Binding::NamedShader, tag));
            const u64 code = Rd<u64>(object + offsetof(Binding::NamedShader, code));
            if (code == 0 || !shader_names_seen_ids.insert(id).second) {
                continue;
            }
            ShaderName n;
            n.program = code >> 8;
            n.id = id;
            n.tag = tag;
            n.family = 10 + Which;
            n.klass_index = key;
            n.file = first;
            n.entry = second;
            n.defines = slot == 1 ? "vs" : slot == 3 ? "ps" : "cs";
            n.first_resource = ReadCString(Rd<u64>(object + offsetof(Binding::NamedShader, first_resource_name)), 40);
            shader_names.push_back(std::move(n));
        }
        return 0;
    });
    PublishShaderNames();
    return 0x8000000000000000ull | (result & 0x7fffffffffffffffull);
}

void PublishShaderNames() {
    std::scoped_lock lock{shader_names_mutex};
    nlohmann::json list = nlohmann::json::array();
    for (const auto& n : shader_names) {
        list.push_back({{"program", fmt::format("{:#x}", n.program)}, {"id", n.id}, {"tag", fmt::format("{:#x}", n.tag)}, {"family", n.family}, {"class_index", n.klass_index},
                        {"file", n.file}, {"entry", n.entry}, {"defines", n.defines}, {"first_resource", n.first_resource}});
    }
    Core::DebugServer::Publish("shader_names", {{"count", shader_names.size()}, {"shaders", std::move(list)}});
}

u64 FindShaderNameHandler(const std::string& name) {
    if (name == "shader_cache_load_0") {
        return reinterpret_cast<u64>(&ShaderCacheLoad<0>);
    }
    if (name == "shader_cache_load_1") {
        return reinterpret_cast<u64>(&ShaderCacheLoad<1>);
    }
    if (name == "shader_class_compile_1") {
        return reinterpret_cast<u64>(&ShaderClassCompile<1>);
    }
    if (name == "shader_class_compile_2") {
        return reinterpret_cast<u64>(&ShaderClassCompile<2>);
    }
    if (name == "shader_class_compile_3") {
        return reinterpret_cast<u64>(&ShaderClassCompile<3>);
    }
    return 0;
}

} // namespace Core::NativeDraw
