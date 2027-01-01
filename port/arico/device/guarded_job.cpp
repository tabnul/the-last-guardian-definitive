// SPDX-License-Identifier: GPL-2.0-or-later
#include "arico/device/guarded_job.h"

#include "arico/binding/game_image.h"

namespace Core::Device {

bool RunGuardedJob(void (*job)(void*), void* argument) {
    return NativeDraw::GuardedCall(job, argument);
}

} // namespace Core::Device
