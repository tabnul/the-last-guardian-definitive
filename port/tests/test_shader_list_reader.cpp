// SPDX-License-Identifier: GPL-2.0-or-later
// The shipped shader list (port/shader-list/shaders.tlgsl) as Arico's own reader reads it (arico/vk/native_vkb_list_file.h): the number of
// programs and pipeline keys, a fingerprint of every value in them, and that a damaged list is refused.
// A new list changes them: check it with the game's list tools, then put the numbers this test prints here.
//   shader-list-reader-test [LIST]
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "arico/vk/native_vkb_list_file.h"
#include "arico/vk/native_vkb_pipeline_warm.h"
#include "arico/vk/native_vkb_shader_list.h"

#undef NDEBUG
#include <cassert>

namespace {
using namespace Core::Vkb;

/// FNV-1a over every value, in reading order
struct Print {
    u64 value = 0xcbf29ce484222325ull;
    void Bytes(const void* data, size_t size) {
        const auto* p = static_cast<const u8*>(data);
        for (size_t i = 0; i < size; ++i) {
            value = (value ^ p[i]) * 0x100000001b3ull;
        }
    }
    void Number(u64 n) {
        Bytes(&n, sizeof(n));
    }
    template <typename T>
    void All(const std::vector<T>& v) {
        Number(v.size());
        for (const auto& x : v) {
            Number(static_cast<u64>(x));
        }
    }
    void Text(std::string_view text) {
        Number(text.size());
        Bytes(text.data(), text.size());
    }
};

u64 Entries(const ListFile::List& list) {
    Print p;
    for (const auto& s : list.sources) {
        p.Number(s.kind);
        p.All(s.ident);
    }
    for (const auto& e : list.entries) {
        for (const u64 n : {u64{e.hw_stage}, u64{e.sw_stage}, e.pgm_hash, e.perm_idx, e.pgm_base, u64{e.source}, e.offset, u64{e.length},
                            u64{e.crc}}) {
            p.Number(n);
        }
        p.All(e.user_data);
        p.All(e.vs_copy);
        p.All(e.flat);
        for (const auto& [name, value] : ListFile::NamedFields(e)) {
            p.Text(name);
            p.Number(value);
        }
        p.Number(e.fetch ? 1 : 0);
        if (e.fetch) {
            p.Number(e.fetch->size);
            p.Number(static_cast<u8>(e.fetch->vertex_offset_sgpr));
            p.Number(static_cast<u8>(e.fetch->instance_offset_sgpr));
            for (const auto& a : e.fetch->attributes) {
                static_assert(sizeof(a) == 9);
                p.Bytes(&a, sizeof(a));
            }
        }
        for (const auto& [address, bytes] : e.regions) {
            p.Number(address);
            p.All(bytes);
        }
    }
    return p.value;
}

u64 Keys(const ListFile::List& list) {
    Print p;
    static_assert(sizeof(ListFile::GraphicsKey) % sizeof(u64) == 0); // numbers only: no padding
    for (const auto& k : list.keys) {
        p.Bytes(&k, sizeof(k));
    }
    for (const auto& k : list.other_keys) {
        p.All(k);
    }
    return p.value;
}

std::vector<u8> ReadAll(const std::filesystem::path& path) {
    std::ifstream f{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{}};
}

bool Refused(const std::vector<u8>& bytes) {
    const std::filesystem::path path = "shader-list-reader-test.tlgsl";
    {
        std::ofstream f{path, std::ios::binary | std::ios::trunc};
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        assert(f);
    }
    std::string error;
    const auto list = ListFile::Read(path, error);
    std::filesystem::remove(path);
    return !list && !error.empty();
}
} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR);
#endif
    const std::filesystem::path path = argc > 1 ? argv[1] : TLG_SHIPPED_SHADER_LIST;
    std::string error;
    const auto list = ListFile::Read(path, error);
    if (!list) {
        std::fprintf(stderr, "the shipped shader list: %s\n", error.c_str());
        return 1;
    }
    // the same list as the engine's own inputs: every entry it can build, and the graphics keys it can use
    size_t converted = 0;
    for (const auto& e : list->entries) {
        std::string why;
        converted += ShaderList::Convert(e, why) ? 1 : 0;
    }
    std::map<std::string, u64> left;
    const size_t usable_keys = PipelineWarm::ReadListKeys(*list, left).size();
    const u64 entries_print = Entries(*list), keys_print = Keys(*list);
    std::printf("sources %zu, entries %zu (converted %zu, %#llx), graphics keys %zu (usable %zu, %#llx), compute keys %u, own keys %zu, "
                "refused %u\n",
                list->sources.size(), list->entries.size(), converted, static_cast<unsigned long long>(entries_print), list->keys.size(),
                usable_keys, static_cast<unsigned long long>(keys_print), list->compute_keys, list->other_keys.size(), list->keys_refused);
    std::fflush(stdout);
    assert(list->sources.size() == 847);
    assert(list->entries.size() == 1119 && converted == 1119);
    assert(list->keys.size() == 813 && usable_keys == 809);
    assert(list->compute_keys == 101 && list->other_keys.size() == 26 && list->keys_refused == 0);
    assert(entries_print == 0x54bc98d9f57f0b3eull);
    assert(keys_print == 0x9a7e821413e8131ull);

    // damage: refused with a reason
    const auto good = ReadAll(path);
    assert(!Refused(good));
    auto bad = good;
    bad[0] ^= 1; // the mark at the start
    assert(Refused(bad));
    bad = good;
    bad[8] = 2; // an older list version
    assert(Refused(bad));
    bad = good;
    bad[24] ^= 1; // the id of the field lists
    assert(Refused(bad));
    bad = good;
    bad[bad.size() / 2] ^= 0x10; // the packed contents
    assert(Refused(bad));
    bad = good;
    bad.resize(bad.size() - 100); // cut short
    assert(Refused(bad));
    assert(Refused({}));
    std::puts("shader list reader test passed");
    return 0;
}
