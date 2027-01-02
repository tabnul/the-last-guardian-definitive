// SPDX-License-Identifier: GPL-2.0-or-later
// Which short sleeps of the game end earlier, and by how much (platform/core/libraries/kernel/lock_retry.h).
#include "platform/core/libraries/kernel/lock_retry.h"

#include <array>
#include <cassert>
#include <cstdio>

using namespace Libraries::Kernel;
using std::chrono::microseconds;
using std::chrono::nanoseconds;

int main() {
    constexpr nanoseconds lock_sleep = microseconds{100};
    static constexpr std::array<u64, 3> others{0x100, 0x200, 0x300};

    assert(!LockRetry::ForALock(lock_sleep, 0x150)); // off: every sleep lasts as long as asked
    LockRetry::other_waits = others;
    LockRetry::on.store(true);

    assert(LockRetry::ForALock(lock_sleep, 0x150));
    for (const u64 place : others) {
        assert(!LockRetry::ForALock(lock_sleep, place));
    }
    assert(LockRetry::other_sleeps == others.size());
    for (const nanoseconds asked : {nanoseconds{1'000}, nanoseconds{25'000}, nanoseconds{99'999}, nanoseconds{100'001}, nanoseconds{1'000'000}}) {
        assert(!LockRetry::ForALock(asked, 0x150)); // no lock sleeps so long
    }
    {
        const LockRetry::FullSleep not_a_lock;
        assert(!LockRetry::ForALock(lock_sleep, 0x150));
    }
    assert(LockRetry::ForALock(lock_sleep, 0x150));

    // a row: 2, 4, 8 ... us, never more than asked; after a pause it begins again
    const std::chrono::steady_clock::time_point start{std::chrono::hours{1}};
    auto now = start, end = std::chrono::steady_clock::time_point{};
    u32 in_row = 0;
    nanoseconds early{};
    for (const int us : {2, 4, 8, 16, 32, 64, 100, 100, 100}) {
        const auto wait = LockRetry::Sleep(lock_sleep, now, end, in_row);
        assert(wait == microseconds{us});
        early += lock_sleep - wait;
        end = now + wait;
        now = end + microseconds{1};
    }
    for (int i = 0; i < 100; ++i) { // (a long row does not run over)
        assert(LockRetry::Sleep(lock_sleep, now, end, in_row) == lock_sleep);
        end = now + lock_sleep;
        now = end;
    }
    assert(LockRetry::Sleep(lock_sleep, end + microseconds{20}, end, in_row) == microseconds{2});
    assert(LockRetry::saved_ns == static_cast<u64>((early + lock_sleep - microseconds{2}).count()));
    std::puts("lock retry: ok");
    return 0;
}
