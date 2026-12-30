// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "base/types.h"

/// The list of locked animation extensions.
namespace Core::NativeDraw::LockList {

extern thread_local u64 t_ext; ///< the character animation extension whose job runs on this thread
/// The job on this thread registered its extension in the list.
void Registered();
/// The game cleared the list that `slot19` names.
void AfterListCleared(u64 slot19);

} // namespace Core::NativeDraw::LockList
