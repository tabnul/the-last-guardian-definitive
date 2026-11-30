// SPDX-License-Identifier: GPL-2.0-or-later
// Engine ownership plan A17f (2026-11-30, documents/tlg/native plan/engine/engine-ownership-plan.md, a17-breakdown.md): effects and
// environment tasks done by our code. TLG_LEGACY_ENGINE_EFFECTS=1 gives them back to the engine; TLG_EFFECTS_OFF=<part,...> per part.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NativeEffects {

/// Task:WindSwingTick (ghidra 0x012502f0): unless the wind settings switch it off, every swinging object (class 0x069f3558) that is
/// active is stepped (0x01e68040, frame time in xmm0); those that care (+ 0x34 bit 2) first learn whether Trico is farther than 5.7 m
/// (+ 0x178 bit 0). Call hook "effects_wind_swing".
u64 PS4_SYSV_ABI WindSwingTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:AreaFxTick (ghidra 0x01250760): with time running, every area effect (class 0x06883b30) stepped by 0x018a4d30. Call hook
/// "effects_area_fx".
u64 PS4_SYSV_ABI AreaFxTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:CondorMiscColorExtPrepareTick / Task:CondorMiscColorExtTick (ghidra 0x01251550 / 0x012517e0): with time running, under the class
/// lock, Trico's colour extensions (class 0x06838618) prepared (0x013d9f70) / stepped (0x013da030). Call hooks "effects_color_prepare",
/// "effects_color_tick".
u64 PS4_SYSV_ABI ColorPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64);
u64 PS4_SYSV_ABI ColorTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:WaterSamplerTick (ghidra 0x0124fd60): the frame's water samplers gathered (dead ones dropped), then every water body (class
/// 0x06885dc8) samples them under the class lock (our callback; the body's vtable + 0x48). Call hook "effects_water_sampler".
u64 PS4_SYSV_ABI WaterSamplerTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:ElectricityEffectManagerTick (ghidra 0x01249340): the electricity manager's pending effects handed on, finished ones removed,
/// then while time runs every electric link stepped: phases and sparks advanced, its node chain laid between its two ends in the
/// "_effect" layer. Call hook "effects_electricity".
u64 PS4_SYSV_ABI ElectricityTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// Task:DynamicLightManagerTask (ghidra 0x0124e810): while time runs, the light manager's lists settled, then every live flickering
/// light stepped: noise colour / intensity / position jitter written to its node. Call hook "effects_dynamic_light".
u64 PS4_SYSV_ABI DynamicLightTick(u64, u64, u64, u64, u64, u64, u64, u64);

/// The hook handler for a name, or 0.
u64 FindHandler(const char* name);

/// Counters for the zpassgen report ("effects").
nlohmann::json Report();

} // namespace Core::NativeEffects
