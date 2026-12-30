// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: wind. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"

namespace Core::Binding {

enum WindReceiverFlag : u32 {
    PushesAlongMotion = 2,
    ClearsAfterOneFrame = 0x1000, ///< gives its force, blood, dirt and water to one frame only
};

struct WindReceiver {
    u8 unused_000[0xc];
    u32 name_id;
    u8 unused_010[0x18];
    u64 node; ///< address of its SceneNode
    u32 enabled;
    u8 unused_034[0xc];
    u32 wind_flags; ///< bits of WindReceiverFlag, 0x800: not used
    u8 unused_044[0xc];
    float local_point[3];
    u8 unused_05c[0x4];
    float direction[4]; ///< its motion in the last frame is written here
    float outer_radius;
    float inner_radius;
    float strength;
    u8 unused_07c[0x4];
    u8 cleared_values[0x14]; ///< set to zero when it is made
    u8 unused_094[0xc];
    float last_position[4];
    u32 last_frame; ///< frame number the position was last taken
};
static_assert(offsetof(WindReceiver, name_id) == 0xc);
static_assert(offsetof(WindReceiver, node) == 0x28);
static_assert(offsetof(WindReceiver, enabled) == 0x30);
static_assert(offsetof(WindReceiver, wind_flags) == 0x40);
static_assert(offsetof(WindReceiver, local_point) == 0x50);
static_assert(offsetof(WindReceiver, direction) == 0x60);
static_assert(offsetof(WindReceiver, outer_radius) == 0x70);
static_assert(offsetof(WindReceiver, inner_radius) == 0x74);
static_assert(offsetof(WindReceiver, strength) == 0x78);
static_assert(offsetof(WindReceiver, cleared_values) == 0x80);
static_assert(offsetof(WindReceiver, last_position) == 0xa0);
static_assert(offsetof(WindReceiver, last_frame) == 0xb0);

} // namespace Core::Binding
