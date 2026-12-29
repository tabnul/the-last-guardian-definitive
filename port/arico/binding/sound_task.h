// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: sound task. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"
#include "arico/binding/ray_probe.h"
#include "arico/binding/recursive_lock.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/sound_objects.h"

namespace Core::Binding {

struct SoundTask {
    u8 unused_000[0x98];
    u32 mute_change_pending;
    u32 mute_wanted;
    RecursiveLock lock;
    SoundPool pools[6]; ///< [0], [3], [5]: PooledObject; [1], [4]: PooledSound; [2]: PooledTicker
    GameArray debug_drawn; ///< objects that draw themselves in the sound debug view
    GameArray voices; ///< addresses of SoundVoice
    u64 contact_queue; ///< the contacts of the physics step, each a ContactEvent
    GameArray attached; ///< addresses of AttachedEmitter
    GameArray attached_to_add;
    GameArray attached_to_remove;
    u8 unused_288[0x8];
    RayProbe attached_probe; ///< the last probe of an attached emitter
    GameArray emitters; ///< addresses of SoundEmitter
    GameArray emitters_to_add;
    GameArray emitters_to_remove;
    u8 unused_388[0x8];
    RayProbe emitter_probes[0x80]; ///< from the emitters to the listener
    u8 unused_5b90[0x70];
    GameArray nearby; ///< of NearbySound
    u8 unused_5c18[0x8];
    RayProbe tail_probes[4]; ///< from points of Trico's tail down
    Float4 tail_positions[4]; ///< where the tail_probes start
    u32 timed_lock;
    u8 unused_5f24[0x4];
    u64 timed_sounds; ///< the TimedSounds, 0 = none
};
static_assert(offsetof(SoundTask, mute_change_pending) == 0x98);
static_assert(offsetof(SoundTask, mute_wanted) == 0x9c);
static_assert(offsetof(SoundTask, lock) == 0xa0);
static_assert(offsetof(SoundTask, pools) == 0xb8);
static_assert(offsetof(SoundTask, debug_drawn) == 0x208);
static_assert(offsetof(SoundTask, voices) == 0x220);
static_assert(offsetof(SoundTask, contact_queue) == 0x238);
static_assert(offsetof(SoundTask, attached) == 0x240);
static_assert(offsetof(SoundTask, attached_to_add) == 0x258);
static_assert(offsetof(SoundTask, attached_to_remove) == 0x270);
static_assert(offsetof(SoundTask, attached_probe) == 0x290);
static_assert(offsetof(SoundTask, emitters) == 0x340);
static_assert(offsetof(SoundTask, emitters_to_add) == 0x358);
static_assert(offsetof(SoundTask, emitters_to_remove) == 0x370);
static_assert(offsetof(SoundTask, emitter_probes) == 0x390);
static_assert(offsetof(SoundTask, nearby) == 0x5c00);
static_assert(offsetof(SoundTask, tail_probes) == 0x5c20);
static_assert(offsetof(SoundTask, tail_positions) == 0x5ee0);
static_assert(offsetof(SoundTask, timed_lock) == 0x5f20);
static_assert(offsetof(SoundTask, timed_sounds) == 0x5f28);

} // namespace Core::Binding
