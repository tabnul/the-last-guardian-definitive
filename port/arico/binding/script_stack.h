// SPDX-FileCopyrightText: Copyright 2026 tlg_pc
// SPDX-License-Identifier: GPL-2.0-or-later
// The value stack of the game's script machine: its top, and the values just below it. The records are in script.h.

#pragma once

#include <cstddef>

#include "arico/binding/native_guest.h"
#include "arico/binding/script.h"

namespace Core::NativeGuest {

/// Address of the first free value.
inline u64 ScriptTop(u64 vm) {
    return R<u64>(vm + offsetof(Binding::ScriptVm, stack_top));
}
inline void SetScriptTop(u64 vm, u64 top) {
    W<u64>(vm + offsetof(Binding::ScriptVm, stack_top), top);
}
inline u64 ScriptStackBase(u64 vm) {
    return R<u64>(vm + offsetof(Binding::ScriptVm, stack_base));
}
/// The value just below `top`: the one pushed last.
inline u64 ValueBelow(u64 top) {
    return top - sizeof(Binding::ScriptValue);
}
/// The value after `value`.
inline u64 ValueAbove(u64 value) {
    return value + sizeof(Binding::ScriptValue);
}
/// Where the content of a value lies, behind its type.
inline u64 ValueContent(u64 value) {
    return value + offsetof(Binding::ScriptValue, value);
}
inline void DropScriptValue(u64 vm) {
    SetScriptTop(vm, ValueBelow(ScriptTop(vm)));
}

} // namespace Core::NativeGuest
