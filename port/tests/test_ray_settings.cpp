// SPDX-License-Identifier: GPL-2.0-or-later
// The settings of ray tracing in their file: every row there and back, and what a damaged file does.
#include <algorithm>
#include <cassert>
#include <set>
#include <string>

#include "platform/settings/ray_settings.h"

using namespace RaySettings;

int main() {
    std::set<std::string> keys;
    std::set<size_t> places;
    Values changed;
    for (const Row& row : Rows()) {
        Values standard;
        assert(row.offset < sizeof(Values) && row.offset % sizeof(float) == 0 && row.low < row.high);
        assert(row.In(standard) >= row.low && row.In(standard) <= row.high);
        assert(keys.insert(row.key).second && places.insert(row.offset).second);
        row.In(changed) = row.format == nullptr ? 1 - row.In(standard) : (row.low + row.high) / 2;
    }
    // no setting without a row, but for the width of the kinds that shine all around
    constexpr size_t NoCone = KindCount - 2;
    assert(places.size() + NoCone == sizeof(Values) / sizeof(float));

    Values back = Read(Write(changed));
    for (const Row& row : Rows()) {
        assert(row.In(back) == row.In(changed));
    }

    const Values damaged = Read("sun=0\r\nnonsense\nunknown=3\nrange=\nstrength=1e30\nreach=nan");
    assert(damaged.sun == 0 && damaged.range == Values{}.range);
    const auto strength = std::ranges::find(Rows(), "strength", &Row::key), reach = std::ranges::find(Rows(), "reach", &Row::key);
    assert(damaged.strength == strength->high && damaged.reach == reach->low);
    assert(Write(Read("")) == Write(Values{}));
}
