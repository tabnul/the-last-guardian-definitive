// SPDX-License-Identifier: GPL-2.0-or-later
// Effects and
// environment tasks done by our code.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

namespace Core::NativeEffects {

/// Task:WindSwingTick: unless the wind settings switch it off, every swinging object (class WindSwingClassRecord) that is
/// active is stepped (StepHangingObject, frame time in xmm0); those that care (+ 0x34 bit 2) first learn whether Trico is farther than 5.7 m
/// (+ 0x178 bit 0). Call hook "effects_wind_swing".
u64 PS4_SYSV_ABI WindSwingTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:AreaFxTick: with time running, every area effect (class AreaEffectClass) stepped by AreaEffectStep. Call hook
/// "effects_area_fx".
u64 PS4_SYSV_ABI AreaFxTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:CondorMiscColorExtPrepareTick / Task:CondorMiscColorExtTick : with time running, under the class
/// lock, Trico's colour extensions (class ColorWalkClass) prepared (ColorPrepareStep) / stepped (ColorStep). Call hooks "effects_color_prepare",
/// "effects_color_tick".
u64 PS4_SYSV_ABI ColorPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI ColorTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:WaterSamplerTick: the frame's water samplers gathered (dead ones dropped), then every water body (class
/// WaterSamplerClassRecord) samples them under the class lock (our callback; the body's vtable + 0x48). Call hook "effects_water_sampler".
u64 PS4_SYSV_ABI WaterSamplerTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:ElectricityEffectManagerTick: the electricity manager's pending effects handed on, finished ones removed,
/// then while time runs every electric link stepped: phases and sparks advanced, its node chain laid between its two ends in the
/// "_effect" layer. Call hook "effects_electricity".
u64 PS4_SYSV_ABI ElectricityTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:DynamicLightManagerTask: while time runs, the light manager's lists settled, then every live flickering
/// light stepped: noise colour / intensity / position jitter written to its node. Call hook "effects_dynamic_light".
u64 PS4_SYSV_ABI DynamicLightTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// The hook handler for a name, or 0.
u64 FindHandler(const char* name);

/// Counters for the zpassgen report ("effects").
nlohmann::json Report();

} // namespace Core::NativeEffects
