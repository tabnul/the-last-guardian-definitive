// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <string_view>
#include "base/types.h"

// The TLG fork has a large measurement layer (per-phase command processor timers, readback
// statistics, reuse counters) behind this interface. This port keeps only the call sites: every
// function here is empty and inlined away, so they cost nothing. NowNs and the thread flag are real
// because the code also uses them for hang checks and thread decisions.
