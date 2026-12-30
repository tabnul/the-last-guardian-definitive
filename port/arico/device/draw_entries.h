// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <nlohmann/json_fwd.hpp>
#include "base/types.h"

/// The game's draws and dispatches, and the ones our own pass code makes in their place.
namespace Core::NativeDraw {

/// The hook handler of this file named `name`, or 0.
u64 FindDrawHandler(const std::string& name);

/// N6.3i (cascade generator): issues `DrawIndexedCommon(ctx, count, first, 0, 1)` as the depth pass loop does at its call site, through the draw hook.
void IssueIndexedDraw(u64 ctx, u64 count, u64 first, u64 call_site, u64 a4, u64 a3 = 0);
/// P1 (parallel passes): an indexed draw from a private copy of the device context, on a thread other than the engine's
void IssueWorkerDraw(u64 ctx, u32 kind, u64 a1, u64 a2, u64 a3); ///< kind 0 indexed (count, first, a3), 2 indirect (argument buffer, offset)
/// P1: the engine-visible side effects of the bound targets and the thread's pending in-place Map, made on the engine's thread when a pass is handed to another thread
void HandOverTargets(u64 ctx);
nlohmann::json WorkerDrawStats();

/// Same for `DrawIndexedIndirect(ctx, argument buffer object, byte offset)` at the loop's indirect call site.
void IssueIndirectDraw(u64 ctx, u64 buffer, u64 offset, u64 call_site);
/// A7 (decal generator): the inlined `DrawIndexAuto` of the decal loop (`DrawLightBatch`, call site AfterDecalLoopAutoDraw): `PrepareDraw(ctx, 0, 1)` through the draw hook. The caller has set `ctx + 0x4724` (instances) and `ctx + 0x479c` (first vertex 0) and made the index buffer call.
void IssueInlineAutoDraw(u64 ctx, u32 count, u64 call_site);
/// True when an inlined auto draw of `count` vertices is one of ours (the loop's draw then reaches `NoteLoopDraw`).
[[nodiscard]] bool InlineAutoDrawTagged(u32 count);
/// B3 (skinning generator): `Dispatch(ctx, x, y, z)` as the loop makes it at its call site (return address `call_site`), through the dispatch hook. `fenced`: the context's fenced dispatch (virtual + 0x50) instead of the plain one (virtual + 0x58).
void IssueDispatch(u64 ctx, u64 x, u64 y, u64 z, bool fenced, u64 call_site, bool async = false);
/// The engine's indirect dispatch (`SetComputeState`): the group counts are read by the GPU from `buffer + offset`.
void IssueDispatchIndirect(u64 ctx, u64 buffer, u64 offset, u64 call_site);

/// The queue of the async compute context `jcc`.
u32 AsyncQueueOf(u64 jcc);

namespace Vkb {
/// The figures of the drawing code go to the debug report now ("vkb" and "vkb_objects"); while the game draws this happens once a second by itself
void PublishNow();
} // namespace Vkb

} // namespace Core::NativeDraw
