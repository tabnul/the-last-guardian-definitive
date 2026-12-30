// SPDX-License-Identifier: GPL-2.0-or-later
// The one reader of the TLG_* switches (arico/diag/switch_reader.h).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include "arico/diag/switch_reader.h"

using namespace Core::Diag;

namespace {
void Set(const char* name, const char* value) {
#ifdef _WIN32
    // _putenv_s cannot make an empty value; the tests of empty values are for Linux
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

// read while global variables are set up, before main(): the value is kept from here on
const bool before_main = On("TLG_MARKER", true);

static_assert(IsRegistered("TLG_MARKER") && !IsRegistered("TLG_NO_SUCH_SWITCH") && !IsRegistered("MARKER"));

void Unset() {
    assert(!IsSet("TLG_LOG") && Raw("TLG_LOG") == nullptr);
    for (const Off off : {Off::Zero, Off::ZeroText, Off::NotOne, Off::NoNumber}) {
        assert(On("TLG_LOG", true, off) && !On("TLG_LOG", false, off));
    }
    assert(!On("TLG_LOG", true, Off::Missing));
    assert(Int("TLG_LOG", 7) == 7 && U64("TLG_LOG", 8) == 8 && Hex("TLG_LOG", 9) == 9 && Float("TLG_LOG", 1.5) == 1.5);
    assert(Text("TLG_LOG", "x") == "x" && Mode("TLG_LOG", 2) == 2);
}

void OffRules() {
    struct Case {
        Name name;
        const char* env;
        const char* value;
        bool zero, zero_text, not_one, no_number;
    };
    const Case cases[] = {
        {"TLG_COUNTER_RING", "TLG_COUNTER_RING", "0", false, false, false, false},
        {"TLG_DARK_FRAMES", "TLG_DARK_FRAMES", "1", true, true, true, true},
        {"TLG_FLIGHT", "TLG_FLIGHT", "2", true, true, false, true},
        {"TLG_SITE_CENSUS", "TLG_SITE_CENSUS", "01", false, true, false, true},
        {"TLG_FRAMEWALK", "TLG_FRAMEWALK", "yes", true, true, false, false},
        {"TLG_UI_TRACE", "TLG_UI_TRACE", "0x10", false, true, false, true},
    };
    for (const Case& c : cases) {
        Set(c.env, c.value);
        for (const bool d : {false, true}) { // a set switch never gives the default
            assert(On(c.name, d) == c.zero);
            assert(On(c.name, d, Off::Zero) == c.zero);
            assert(On(c.name, d, Off::ZeroText) == c.zero_text);
            assert(On(c.name, d, Off::NotOne) == c.not_one);
            assert(On(c.name, d, Off::NoNumber) == c.no_number);
            assert(On(c.name, d, Off::Missing));
        }
    }
    assert(Mode("TLG_COUNTER_RING", 2) == 0 && Mode("TLG_DARK_FRAMES", 2) == 1 && Mode("TLG_FLIGHT", 0) == 2);
    assert(Mode("TLG_FRAMEWALK", 2) == 0);
}

void Empty() {
#ifndef _WIN32
    Set("TLG_LUA_DUMP", "");
    assert(IsSet("TLG_LUA_DUMP") && On("TLG_LUA_DUMP", false, Off::Missing));
    for (const Off off : {Off::Zero, Off::ZeroText, Off::NotOne, Off::NoNumber}) {
        assert(On("TLG_LUA_DUMP", true, off) && !On("TLG_LUA_DUMP", false, off));
    }
    assert(Int("TLG_LUA_DUMP", 7) == 7 && Text("TLG_LUA_DUMP", "x") == "x" && Mode("TLG_LUA_DUMP", 2) == 2);
#endif
}

void Numbers() {
    Set("TLG_EXTRA_FRAMES", "-12");
    assert(Int("TLG_EXTRA_FRAMES", 7) == -12);
    Set("TLG_TEST_DELAY_GPU_US", "5000000000");
    assert(U64("TLG_TEST_DELAY_GPU_US", 0) == 5000000000ull);
    Set("TLG_VKB_DUMP_SPV", "8000000000abcdef");
    assert(Hex("TLG_VKB_DUMP_SPV", 0) == 0x8000000000abcdefull);
    Set("TLG_VKB_BR_VERIFY", "0x1F");
    assert(Hex("TLG_VKB_BR_VERIFY", 0) == 0x1f);
    Set("TLG_CAPTURE_TEST", "2.5");
    assert(Float("TLG_CAPTURE_TEST", 0) == 2.5);
    Set("TLG_PROF_LEVEL", "text");
    assert(Int("TLG_PROF_LEVEL", 3) == 0 && Float("TLG_PROF_LEVEL", 3) == 0 && Text("TLG_PROF_LEVEL", "") == "text");
}

void KeepsTheFirstValue() {
    assert(before_main);
    Set("TLG_MARKER", "0");
    assert(On("TLG_MARKER", true));
    Set("TLG_PROF_GROUPS", "first");
    const char* first = Raw("TLG_PROF_GROUPS");
    Set("TLG_PROF_GROUPS", "second");
    assert(Raw("TLG_PROF_GROUPS") == first && Text("TLG_PROF_GROUPS", "") == "first");
}

void CurrentKeepsNothing() {
    assert(Current("TLG_GPU_USER_DIR") == nullptr);
    Set("TLG_GPU_USER_DIR", "one");
    assert(std::string_view{Current("TLG_GPU_USER_DIR")} == "one");
    Set("TLG_GPU_USER_DIR", "two");
    assert(std::string_view{Current("TLG_GPU_USER_DIR")} == "two");
    static_assert(Name{"TLG_GPU_USER_DIR"}.Spelling() == "TLG_GPU_USER_DIR");
}

void ManyThreadsGetOneValue() {
    Set("TLG_PROF_THREADS", "shared");
    std::vector<const char*> seen(16);
    {
        std::vector<std::jthread> threads;
        for (const char*& s : seen) {
            threads.emplace_back([&s] { s = Raw("TLG_PROF_THREADS"); });
        }
    }
    for (const char* s : seen) {
        assert(s != nullptr && s == seen[0]);
    }
}

// The three switches in the shader store's folder id. Another text here makes every player build the shaders again.
void ShaderStoreTexts() {
    assert(StoreIdText("TLG_CONST_OFFSET_FLOATRULE", nullptr) == ";TLG_CONST_OFFSET_FLOATRULE=<unset>");
    assert(StoreIdText("TLG_BLOCK1D", nullptr) == ";TLG_BLOCK1D=<unset>");
    assert(StoreIdText("TLG_VKB_CONTRACT", nullptr) == ";TLG_VKB_CONTRACT=<unset>");
    assert(StoreIdText("TLG_BLOCK1D", "") == ";TLG_BLOCK1D=");
    assert(StoreIdText("TLG_BLOCK1D", "0") == ";TLG_BLOCK1D=0");
}
} // namespace

int main() {
    Unset();
    OffRules();
    Empty();
    Numbers();
    KeepsTheFirstValue();
    CurrentKeepsNothing();
    ManyThreadsGetOneValue();
    ShaderStoreTexts();
    std::puts("switch reader: ok");
}
