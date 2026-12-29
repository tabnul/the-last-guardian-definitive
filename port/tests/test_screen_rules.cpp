// SPDX-License-Identifier: GPL-2.0-or-later
// The rules of the screen the game sees (arico/output/screen_rules.h): which display buffers are accepted, and what the game reads back.
#include <cassert>
#include <cstring>

#include "arico/output/screen_rules.h"

using namespace Core::ScreenRules;

int main() {
    // what the game registers: 16:9 buffers in tiles or lines
    const BufferSettings good{.texels = Texels::Rgba8Srgb, .order = 0, .shape = 0, .width = 1920, .height = 1080, .pitch = 1920, .option = 0, .spare0 = 0, .spare1 = 0};
    assert(Check(good) == Ok);
    const auto with = [&](auto change) {
        BufferSettings settings = good;
        change(settings);
        return static_cast<u32>(Check(settings));
    };
    assert(with([](auto& s) { s.order = 1; }) == 0);
    assert(with([](auto& s) { s.order = 2; }) == 0x80290007);
    assert(with([](auto& s) { s.order = -1; }) == 0x80290007);
    assert(with([](auto& s) { s.shape = 1; }) == 0x80290008);
    assert(with([](auto& s) { s.width = 1921; }) == 0x80290004);
    assert(with([](auto& s) { s.spare0 = 1; }) == 0x80290001);
    assert(with([](auto& s) { s.spare1 = 1; }) == 0x80290001);
    assert(with([](auto& s) { s.spare1 = 1; s.shape = 1; s.width = 1921; }) == 0x80290001); // the first wrong thing counts

    // sixteen buffers in all, and no trick with negative or huge numbers
    assert(Fits(0, 16) && Fits(3, 3) && Fits(16, 0) && Fits(13, 3));
    assert(!Fits(14, 3) && !Fits(-1, 2) && !Fits(0, 17) && !Fits(0, -1) && !Fits(0x7fffffff, 0x7fffffff));

    // which buffers are read as sRGB
    assert(ReadAsSrgb(Texels::Bgra8Srgb) && ReadAsSrgb(Texels::Rgba8Srgb));
    assert(!ReadAsSrgb(Texels::Rgb10Srgb) && !ReadAsSrgb(Texels::Rgb10Hdr) && !ReadAsSrgb(Texels::Rgba16Float));
    assert(NameOf(Texels::Rgb10Hdr) == "RGB10 HDR10" && NameOf(static_cast<Texels>(7)) == "unknown");

    // before the first flip
    const FlipState state{};
    assert(state.shown == 0 && state.argument == -1 && state.buffer == -1 && state.waiting == 0);
    s64 argument{};
    std::memcpy(&argument, reinterpret_cast<const char*>(&state) + 0x18, sizeof(argument));
    assert(argument == -1);

    // the event a shown flip gives: the event's number below, the flip's argument above it
    assert(FlipNews(0) == 6 && FlipNews(5) == 0x50006 && FlipNews(-1) == 0xffffffffffff0006);
    return 0;
}
