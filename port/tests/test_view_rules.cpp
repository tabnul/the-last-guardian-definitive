// SPDX-License-Identifier: GPL-2.0-or-later
// Which part of a texture a view shows (arico/tracker/view_rules.h)
#include <cassert>
#include <cstdio>

#include "arico/tracker/view_rules.h"

using namespace Core;
using namespace Core::Tracker;
using Device::ViewDescription;
using Device::ViewKind;

namespace {

ViewedTexture Flat(u32 mips, u32 layers, bool cube = false) {
    return {.shape = {.kind = TextureShape::Kind::Flat, .width = 64, .height = 64, .mips = mips, .layers = layers}, .cube = cube};
}
ViewDescription View(ViewKind kind, u32 dimension, std::array<u32, 6> range) {
    ViewDescription view;
    view.kind = kind, view.dimension = dimension, view.range = range;
    return view;
}
ViewPart Part(const ViewDescription& view, const ViewedTexture& texture) {
    ViewPart part;
    assert(ViewedPart(view, texture, part));
    return part;
}

void TestWhole() {
    ViewDescription view;
    view.whole = true;
    assert((Part(view, Flat(7, 1)) == ViewPart{ViewShape::Flat, 0, 7, 0, 1, false}));
    assert((Part(view, Flat(7, 6, true)) == ViewPart{ViewShape::Cube, 0, 7, 0, 6, false}));
    assert((Part(view, Flat(1, 12, true)) == ViewPart{ViewShape::CubeArray, 0, 1, 0, 12, false}));
    view.kind = ViewKind::RenderTarget;
    assert((Part(view, Flat(1, 12, true)) == ViewPart{ViewShape::FlatArray, 0, 1, 0, 12, false}));
}

void TestRanges() {
    // all the rest, and more than there is
    assert((Part(View(ViewKind::ShaderResource, 4, {2, ~0u}), Flat(7, 1)) == ViewPart{ViewShape::Flat, 2, 5, 0, 1, false}));
    assert((Part(View(ViewKind::ShaderResource, 4, {5, 9}), Flat(7, 1)) == ViewPart{ViewShape::Flat, 5, 2, 0, 1, true}));
    assert((Part(View(ViewKind::ShaderResource, 4, {9, 1}), Flat(7, 1)) == ViewPart{ViewShape::Flat, 6, 1, 0, 1, true}));
    assert((Part(View(ViewKind::ShaderResource, 5, {0, 1, 2, ~0u}), Flat(7, 8)) == ViewPart{ViewShape::FlatArray, 0, 1, 2, 6, false}));
    // a depth view's flags come before its mip; the multisampled array has no mip
    assert((Part(View(ViewKind::DepthStencil, 3, {3, 1}), Flat(4, 1)) == ViewPart{ViewShape::Flat, 1, 1, 0, 1, false}));
    assert((Part(View(ViewKind::DepthStencil, 6, {3, 1, 2}), Flat(1, 4)) == ViewPart{ViewShape::FlatArray, 0, 1, 1, 2, false}));
    assert((Part(View(ViewKind::RenderTarget, 5, {1, 3, 1}), Flat(4, 6)) == ViewPart{ViewShape::FlatArray, 1, 1, 3, 1, false}));
    // buffers
    ViewPart part;
    assert(!ViewedPart(View(ViewKind::ShaderResource, 1, {}), Flat(1, 1), part));
    assert(!ViewedPart(View(ViewKind::UnorderedAccess, 1, {}), Flat(1, 1), part));
}

void TestCubesAndVolumes() {
    assert(Part(View(ViewKind::ShaderResource, 9, {0, 1}), Flat(1, 6, true)).shape == ViewShape::Cube);
    assert(Part(View(ViewKind::ShaderResource, 9, {0, 1}), Flat(1, 6)).shape == ViewShape::FlatArray);
    assert((Part(View(ViewKind::ShaderResource, 10, {0, 1, 6, 1}), Flat(1, 18, true)) == ViewPart{ViewShape::CubeArray, 0, 1, 6, 6, false}));
    const ViewedTexture volume{.shape = {.kind = TextureShape::Kind::Volume, .width = 32, .height = 32, .depth = 32, .mips = 3, .layers = 1}};
    assert((Part(View(ViewKind::UnorderedAccess, 8, {1, 4, 2}), volume) == ViewPart{ViewShape::Volume, 1, 1, 0, 1, false}));
}

void TestOtherShapes() {
    const ViewPart six{ViewShape::FlatArray, 0, 1, 0, 6}, one{ViewShape::FlatArray, 0, 1, 0, 1};
    assert(MayShowAs(six, ViewShape::Cube, true) && !MayShowAs(six, ViewShape::Cube, false) && !MayShowAs(six, ViewShape::Flat, true));
    assert(MayShowAs(one, ViewShape::Flat, false) && !MayShowAs(one, ViewShape::Cube, true));
    assert(MayShowAs({ViewShape::Cube, 0, 1, 0, 6}, ViewShape::FlatArray, true) && !MayShowAs({ViewShape::Volume}, ViewShape::FlatArray, false));
}

void TestChannels() {
    using C = Channel;
    assert((ViewChannels({0, 1, 2, 3}, 4, false) == std::array{C::Red, C::Green, C::Blue, C::Alpha}));
    assert((ViewChannels({0, 1, 2, 5}, 4, true) == std::array{C::Blue, C::Green, C::Red, C::One}));
    assert((ViewChannels({0, 4, 4, 4}, 1, false) == std::array{C::Red, C::Zero, C::Zero, C::Zero}));
    assert((ViewChannels({6, 6, 6, 6}, 1, false) == std::array{C::Red, C::Zero, C::Zero, C::One}));
    assert((ViewChannels({6, 6, 6, 6}, 4, true) == std::array{C::Red, C::Green, C::Blue, C::Alpha}));
}

} // namespace

int main() {
    TestWhole();
    TestRanges();
    TestCubesAndVolumes();
    TestOtherShapes();
    TestChannels();
    assert(FullMips(1, 1, 1) == 1 && FullMips(256, 1, 1) == 9 && FullMips(255, 3, 1) == 8);
    std::puts("view rules: ok");
}
