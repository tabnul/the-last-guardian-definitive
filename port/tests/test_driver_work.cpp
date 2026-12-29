// SPDX-License-Identifier: GPL-2.0-or-later
// Draws and dispatches the game writes into its own command buffer (arico/device/driver_work.h), and the Map of a texture, whose dispatch we replace with our own copy
// (arico/device/texture_map.h).
#include <cassert>
#include <string>
#include <thread>
#include <vector>

#include "arico/device/contents.h"
#include "arico/device/driver_work.h"
#include "arico/device/texture_map.h"

namespace {
struct Write {
    u64 texture;
    u32 subresource;
    const u8* data;
    u32 row_bytes, slice_bytes, width, height;
};
std::vector<Write> writes;
bool write_answer = true;

struct Told {
    std::string kind;
    u64 place;
    bool lost;
    u64 calls;
};
std::vector<Told> told;
} // namespace

namespace Core::Device::Hook {
bool WriteTexture(u64 texture, u32 subresource, const u8* data, u32 row_bytes, u32 slice_bytes, u32 width, u32 height) {
    writes.push_back({texture, subresource, data, row_bytes, slice_bytes, width, height});
    return write_answer;
}
} // namespace Core::Device::Hook

using namespace Core::Device;

/// What the hook of the game's Map does: the game's function runs (here: it writes one dispatch) and hands out a block.
static void Map(u64 resource, u64 texture, const u8* block, u64 place) {
    FinishTextureMap();
    DriverWork::Promise promise;
    DriverWork::Note("dispatch", place);
    OpenTextureMap({.resource = resource, .texture = texture, .block = block, .subresource = 1, .row_bytes = 64, .slice_bytes = 256, .width = 32, .height = 8}, promise.Take());
}

static void Check(u64 calls, u64 done, u64 lost) {
    const DriverWork::Counts total = DriverWork::Total();
    assert(total.calls == calls && total.done_by_us == done && total.lost == lost && total.Waiting() == calls - done - lost);
}

int main() {
    DriverWork::ReportTo([](const DriverWork::Call& call, bool lost, u64 calls) { told.push_back({call.kind, call.place, lost, calls}); });
    const u8 block[256]{};

    // the dispatch of a texture Map waits for our copy, which happens when the processor is done with the block
    Map(0x10, 7, block, 0x100);
    assert(TextureMapOpenFor(0x10) && !TextureMapOpenFor(0x20) && writes.empty() && told.empty());
    Check(1, 0, 0);
    FinishTextureMap();
    assert(!TextureMapOpenFor(0x10) && writes.size() == 1);
    assert(writes[0].texture == 7 && writes[0].subresource == 1 && writes[0].data == block && writes[0].row_bytes == 64 && writes[0].slice_bytes == 256);
    assert(writes[0].width == 32 && writes[0].height == 8);
    Check(1, 1, 0);
    assert(told.size() == 1 && !told[0].lost && told[0].kind == "dispatch" && told[0].place == 0x100);
    FinishTextureMap(); // nothing open: nothing written twice
    assert(writes.size() == 1);

    // the next Map of the thread finishes the one before
    Map(0x10, 7, block, 0x100);
    Map(0x20, 8, block, 0x100);
    assert(writes.size() == 2 && writes[1].texture == 7 && TextureMapOpenFor(0x20));
    FinishTextureMap();
    assert(writes.size() == 3 && writes[2].texture == 8);
    Check(3, 3, 0);
    assert(told.size() == 1);

    // our copy was refused: the dispatch is lost, and that is told
    write_answer = false;
    Map(0x10, 7, block, 0x100);
    FinishTextureMap();
    Check(4, 3, 1);
    assert(told.size() == 2 && told[1].lost && told[1].calls == 1);

    // a promise nobody settles: lost
    {
        DriverWork::Promise promise;
        DriverWork::Note("draw", 0x200);
        Check(5, 3, 1);
    }
    Check(5, 3, 2);
    assert(told.size() == 3 && told[2].lost && told[2].place == 0x200);

    // more calls than a promise holds: the rest is lost at once, never forgotten
    {
        DriverWork::Promise promise;
        for (u32 i = 0; i <= DriverWork::Held::Most; ++i) {
            DriverWork::Note("draw", 0x300);
        }
        Check(10, 3, 3);
        DriverWork::Settle(promise.Take(), true);
    }
    Check(10, 7, 3);

    // without a promise, or on another thread than the promise's, a call is lost; told at the 1st, 10th and 100th
    told.clear();
    {
        DriverWork::Promise promise;
        std::thread([] {
            for (u32 i = 0; i < 100; ++i) {
                DriverWork::Note("dispatch", 0x400);
            }
        }).join();
    }
    Check(110, 7, 103);
    assert(told.size() == 3 && told[0].calls == 1 && told[1].calls == 10 && told[2].calls == 100 && told[2].lost);
    return 0;
}
