// SPDX-License-Identifier: GPL-2.0-or-later
// The checks behind clears, copies and fills of the draw path (arico/tracker/copy_rules.h).
#include "arico/tracker/changed_pages.h"
#include "arico/tracker/copy_ring.h"
#include "arico/tracker/copy_rules.h"

#include <cassert>
#include <cmath>
#include <cstdio>

using namespace Core::Tracker;

int main() {
    using Kind = TextureShape::Kind;
    const TextureShape flat{.kind = Kind::Flat, .width = 100, .height = 30, .mips = 7, .layers = 6};
    const TextureShape volume{.kind = Kind::Volume, .width = 32, .height = 32, .depth = 32, .mips = 6};
    assert((flat.At(0) == Extent{100, 30, 1}) && (flat.At(3) == Extent{12, 3, 1}) && (flat.At(6) == Extent{1, 1, 1}) && (flat.At(40) == Extent{1, 1, 1}));
    assert((volume.At(2) == Extent{8, 8, 8}));
    assert((SubresourceAt(flat, 0) == Subresource{0, 0}) && (SubresourceAt(flat, 16) == Subresource{2, 2}));
    assert((SubresourceAt(TextureShape{.mips = 0}, 3) == Subresource{0, 3})); // no division by zero

    assert(MayCopy(flat, {1, 5}, flat, {1, 0}) == CopyVerdict::Copy);
    assert(MayCopy(flat, {1, 0}, flat, {0, 0}) == CopyVerdict::OtherExtent);
    assert(MayCopy(flat, {7, 0}, flat, {0, 0}) == CopyVerdict::OutOfRange);
    assert(MayCopy(flat, {0, 6}, flat, {0, 0}) == CopyVerdict::OutOfRange);
    assert(MayCopy(volume, {0, 9}, volume, {0, 0}) == CopyVerdict::Copy); // a volume has no layers to run out of
    assert(MayCopy(volume, {0, 0}, flat, {0, 0}) == CopyVerdict::WrongKind);
    TextureShape depth = flat;
    depth.depth_target = true;
    assert(MayCopy(depth, {0, 0}, flat, {0, 0}) == CopyVerdict::WrongKind);
    // another size, but the same at the mips named
    const TextureShape large{.kind = Kind::Flat, .width = 200, .height = 60, .mips = 8};
    assert(MayCopy(flat, {0, 0}, large, {1, 0}) == CopyVerdict::Copy);

    assert((WholeCopyCount(flat, flat) == Subresource{7, 6}));
    assert((WholeCopyCount(volume, volume) == Subresource{6, 1}));
    assert((WholeCopyCount(flat, large) == Subresource{0, 0}));

    assert(Overlap(0, 16, 8, 16) && Overlap(8, 16, 0, 16) && !Overlap(0, 8, 8, 8) && !Overlap(8, 8, 0, 8));

    assert(ClearDepth(-1.0f) == 0.0f && ClearDepth(2.0f) == 1.0f && ClearDepth(0.25f) == 0.25f && ClearDepth(std::nanf("")) == 0.0f);

    const PatternFill small = PatternGroups(4), exact = PatternGroups(256 * 4), more = PatternGroups(257 * 4);
    assert(small.words == 1 && small.groups_x == 1 && small.groups_y == 1);
    assert(exact.groups_x == 1 && more.groups_x == 2 && more.groups_y == 1);
    const PatternFill huge = PatternGroups(65536ull * 256 * 4);
    assert(huge.groups_x == 65535 && huge.groups_y == 2);

    // a compressed copy that stops between two blocks stops at the last whole one, unless both mips end there
    assert(InWholeBlocks(6, 6, 6, 4) == 6 && InWholeBlocks(6, 6, 12, 4) == 4 && InWholeBlocks(2, 2, 4, 4) == 0 && InWholeBlocks(8, 9, 9, 4) == 8 && InWholeBlocks(7, 9, 9, 1) == 7);

    // 10 x 6 texels of 4 bytes in rows of 64 bytes
    const RowLayout plain = LayoutOf({64, 0}, {10, 6, 1}, false, 4, 1, 1);
    assert(plain.bytes == 384 && plain.row_texels == 16 && plain.slice_rows == 6);
    // the same as blocks of 4 x 4 of 16 bytes: 3 columns, 2 lines
    const RowLayout blocks = LayoutOf({64, 0}, {10, 6, 1}, false, 16, 4, 4);
    assert(blocks.bytes == 128 && blocks.row_texels == 16 && blocks.slice_rows == 8);
    // every slice of a volume, with room between them
    const RowLayout slices = LayoutOf({64, 512}, {10, 6, 3}, true, 4, 1, 1);
    assert(slices.bytes == 1536 && slices.slice_rows == 8);
    assert(LayoutOf({64, 256}, {10, 6, 3}, true, 4, 1, 1).bytes == 0 && LayoutOf({32, 0}, {10, 6, 1}, false, 4, 1, 1).bytes == 0);
    assert(LayoutOf({0, 0}, {10, 6, 1}, false, 4, 1, 1).bytes == 0 && LayoutOf({66, 0}, {10, 6, 1}, false, 4, 1, 1).bytes == 0);

    std::vector<u8> page(10000, 1), before;
    using Runs = std::vector<ByteRun>;
    assert((ChangedPages(before, page.data(), page.size()) == Runs{{0, 10000}}) && ChangedPages(before, page.data(), page.size()).empty());
    page[4096] = 2, page[9999] = 2;
    assert((ChangedPages(before, page.data(), page.size()) == Runs{{4096, 5904}}) && before == page);
    page[0] = 3, page[8192] = 3;
    assert((ChangedPages(before, page.data(), page.size()) == Runs{{0, 4096}, {8192, 1808}}));

    // three copies in turn: the newest one that was sent is read
    CopyRing ring;
    assert(!ring.Newest(100));
    const CopyRing::Next first = ring.Begin(), second = ring.Begin();
    ring.Recorded(first.slot, first.serial, 5), ring.Recorded(second.slot, second.serial, 6);
    assert(ring.Newest(5) == first.slot && ring.Newest(6) == second.slot && !ring.Newest(4));
    (void)ring.Begin();
    const CopyRing::Next again = ring.Begin(); // the first slot once more: what it held must be done first, and is not read any more
    assert(again.slot == first.slot && again.busy_until == 5 && !ring.Newest(5));
    ring.Recorded(first.slot, first.serial, 9); // late news of the copy that was replaced
    assert(ring.At(again.slot).value == CopyRing::NotRecorded);
    std::puts("copy rules ok");
    return 0;
}
