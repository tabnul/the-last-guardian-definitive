// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine's part "Ai": the AI task (Ai2Tick), the names and the scripts' clean-up, our own versions of its busy functions. See ai_work.cpp.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine::AiWork {

/// On or off, between two steps (main thread)
void Switch(bool on);
/// Every result of ours compared with the game's own (/new_engine?ai_check=1)
void SetCheck(bool on);
/// /new_engine?ai_work=bits, live: 1 names, 2 the clean-up rests, 4 repeated path mesh questions, 16 script strings, 32 object nodes in script tables, 64 the scripts' object searches, 128 the camera's parameter walk (on by default but 32)
void SetWork(u32 bits);
void SetGcRest(s32 kb);
/// The scripts' garbage collector (native_scripts.cpp ScriptGc): true = not this frame, a whole round ended lately and the heap has not grown
[[nodiscard]] bool GcRests(s32 heap_kb);
/// The collector ran: `finished` = the round ended, with `heap_kb` left
void GcRan(bool finished, s32 heap_kb);
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine::AiWork
