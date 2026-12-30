// SPDX-License-Identifier: GPL-2.0-or-later
// Checks that stop the program: what they guard cannot go on. The exit code tells the launcher why (23 = a check, 24 = out of memory, 25 = the graphics card was lost).
#pragma once

#include "base/log.h"

namespace Base {

constexpr int StopCheck = 23, StopOutOfMemory = 24, StopCardLost = 25;

/// Writes the last line and ends the program with `code`.
[[noreturn]] void Stop(int code = StopCheck);

} // namespace Base

#define ASSERT_CODE_MSG(condition, code, ...)                          \
    do {                                                               \
        if (!(condition)) [[unlikely]] {                               \
            LOG_CRITICAL(Debug, "Assertion Failed!\n" __VA_ARGS__);    \
            ::Base::Stop(code);                                        \
        }                                                              \
    } while (false)
#define ASSERT_MSG(condition, ...) ASSERT_CODE_MSG(condition, ::Base::StopCheck, __VA_ARGS__)
#define ASSERT(condition) ASSERT_CODE_MSG(condition, ::Base::StopCheck, "{}", #condition)
#define UNREACHABLE_MSG(...)                                       \
    do {                                                           \
        LOG_CRITICAL(Debug, "Unreachable code!\n" __VA_ARGS__);    \
        ::Base::Stop();                                            \
    } while (false)
#define UNREACHABLE() UNREACHABLE_MSG("")

/// For debug builds only: the condition is not even evaluated in a normal build.
#ifdef _DEBUG
#define DEBUG_ASSERT(condition) ASSERT(condition)
#else
#define DEBUG_ASSERT(condition) static_cast<void>(0)
#endif
