// SPDX-License-Identifier: GPL-2.0-or-later
// Game systems and UI tasks done by our code. Written from the engine's code as it stands in the game program (asm and
// decompile side by side; no decompiler output copied).

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>
#include <immintrin.h>
#include <nlohmann/json.hpp>

#include "arico/binding/animation.h"
#include "arico/binding/game_addresses.h"
#include "arico/binding/shader_vector.h"
#include "arico/binding/sound_manager.h"
#include "arico/binding/overlay.h"
#include "arico/binding/ai.h"
#include "arico/binding/allocator.h"
#include "arico/binding/area_effects.h"
#include "arico/binding/bird_sight.h"
#include "arico/binding/body_fade.h"
#include "arico/binding/breakable_marker.h"
#include "arico/binding/class_registry.h"
#include "arico/binding/conditions.h"
#include "arico/binding/native_hooks.h"
#include "arico/binding/system_functions.h"
#include "arico/binding/task_graph.h"
#include "arico/binding/delayed_tasks.h"
#include "arico/binding/demo_manager.h"
#include "arico/binding/effects.h"
#include "arico/binding/environment.h"
#include "arico/binding/fur.h"
#include "arico/binding/game_app.h"
#include "arico/binding/game_array.h"
#include "arico/binding/game_state.h"
#include "arico/binding/guides.h"
#include "arico/binding/job.h"
#include "arico/binding/loading_overlay.h"
#include "arico/binding/menu_manager.h"
#include "arico/binding/missions.h"
#include "arico/binding/navigation.h"
#include "arico/binding/object_manager.h"
#include "arico/binding/play_state.h"
#include "arico/binding/resource_loading.h"
#include "arico/binding/scene_node.h"
#include "arico/binding/script.h"
#include "arico/binding/script_stack.h"
#include "arico/binding/small_animal_points.h"
#include "arico/binding/small_animals.h"
#include "arico/binding/spell.h"
#include "arico/binding/swing.h"
#include "arico/binding/system_places.h"
#include "arico/binding/texture.h"
#include "arico/binding/world.h"
#include "arico/diag/switch_reader.h"
#include "arico/diag/native_c_path.h"
#include "arico/binding/native_guest.h"
#include "arico/diag/native_log.h"
#include "arico/systems/native_frame_rates.h"
#include "arico/systems/native_systems.h"
#include "platform/settings/engine_preset.h"
#include "base/guest_memory.h"

namespace Core::NativeSystems {
using namespace Core::Binding;
using namespace Core::NativeGuest;
namespace {

float FrameTime() {
    return R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
}

std::atomic<u64> cond_runs{0}, cond_objects{0}, cond_dropped{0}, timer_runs{0}, timer_objects{0}, subtitle_runs{0}, animal_runs{0},
    animal_count{0}, animal_hidden{0}, animal_refreshes{0};

/// The engine's own: a condition evaluator (conditions + 0x38, count + 0x40) evaluates each (vtable + 0x28: condition, value,
/// evaluator), then from the back drops the finished ones (+ 0x28 bit 4) that only it holds (closing the gap).
u64 PS4_SYSV_ABI CondEvalEach(u64 o, u64 user) {
    const u64 body = R<u64>(o + offsetof(ConditionEvaluator, owner_node));
    if (body == 0 || (R<u8>(body + offsetof(SceneNode, state_flags)) & 1) == 0 || (R<u8>(o + offsetof(ConditionEvaluator, off_bits)) & 1) != 0) {
        return 1;
    }
    const s32 n = R<s32>(o + offsetof(ConditionEvaluator, conditions.count));
    if (n <= 0) {
        return 1;
    }
    cond_objects.fetch_add(1, std::memory_order_relaxed);
    const u32 value = R<u32>(user);
    for (s32 k = 0; k != n; ++k) {
        const u64 c = R<u64>(R<u64>(o + offsetof(ConditionEvaluator, conditions)) + 8ull * static_cast<u32>(k));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(c, offsetof(ConditionFunctions, check)))(c, value, o);
    }
    for (s32 i = n;; --i) {
        const u64 data = R<u64>(o + offsetof(ConditionEvaluator, conditions));
        const u64 at = data + 8ull * static_cast<u32>(i - 1);
        const u64 c = R<u64>(at);
        if ((R<u8>(c + offsetof(Condition, finish_bits)) & 0x10) != 0 && R<u32>(c + offsetof(Condition, references)) == 1) {
            if (const u64 d = R<u64>(at); d != 0) {
                W<u64>(at, 0);
                Release(d);
            }
            const u32 bytes = static_cast<u32>(R<s32>(o + offsetof(ConditionEvaluator, conditions.count)) - (i - 1)) * 8u - 8u;
            std::memmove(reinterpret_cast<void*>(R<u64>(o + offsetof(ConditionEvaluator, conditions)) + 8ull * static_cast<u32>(i - 1)),
                         reinterpret_cast<const void*>(R<u64>(o + offsetof(ConditionEvaluator, conditions)) + 8ull * static_cast<u32>(i)), bytes);
            W<s32>(o + offsetof(ConditionEvaluator, conditions.count), R<s32>(o + offsetof(ConditionEvaluator, conditions.count)) - 1);
            cond_dropped.fetch_add(1, std::memory_order_relaxed);
        }
        if (i <= 1) {
            break;
        }
    }
    return 1;
}

/// The engine's own: an active timer (+ 0x30) steps by its vtable + 0x48 with the frame time (xmm0).
u64 PS4_SYSV_ABI TimerEach(u64 o, u64 user) {
    if (R<u32>(o + offsetof(NodeObject, active)) != 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, offsetof(NodeObjectFunctions, step)))(o, R<float>(user));
        timer_objects.fetch_add(1, std::memory_order_relaxed);
    }
    return 1;
}

} // namespace

u64 PS4_SYSV_ABI CondEvalTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    cond_runs.fetch_add(1, std::memory_order_relaxed);
    u32 value = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number));
    ClassLock();
    CallA(At::Gather, R<u64>(Global(At::ConditionEvaluatorClassRecord)), reinterpret_cast<u64>(&CondEvalEach), reinterpret_cast<u64>(&value));
    ClassUnlock();
    return 1ull << 63;
}

u64 PS4_SYSV_ABI TimerExtTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    timer_runs.fetch_add(1, std::memory_order_relaxed);
    float dt = FrameTime();
    if (R<float>(Global(At::Number1EMinus05_5)) > dt) {
        return 1ull << 63;
    }
    ClassLock();
    CallA(At::Gather, R<u64>(Global(At::TimerExtensionClassRecord)), reinterpret_cast<u64>(&TimerEach), reinterpret_cast<u64>(&dt));
    ClassUnlock();
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SubtitleTick(u64 task, u64, u64, u64, u64, u64, u64, u64) {
    subtitle_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(task + offsetof(SubtitleTask, active)) == 0) {
        return 1ull << 63;
    }
    if (R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, paused)) == 0) {
        CallA(At::SubtitlePlayerBegin, task + offsetof(SubtitleTask, player));
    }
    CallA(At::SubtitlePlayerFinish, task + offsetof(SubtitleTask, player));
    return 1ull << 63;
}

u64 PS4_SYSV_ABI SmallAnimalPrepareTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    animal_runs.fetch_add(1, std::memory_order_relaxed);
    const float dt = FrameTime();
    if (0.f >= dt) {
        return 1ull << 63;
    }
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, small_animal_manager));
    const u64 animals = m + offsetof(SmallAnimalManager, animals);
    ArrayLock(animals);
    for (u32 i = 0; i < R<u32>(m + offsetof(SmallAnimalManager, animals.count)); ++i) {
        const u64 a = R<u64>(R<u64>(animals) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(a, offsetof(SmallAnimalFunctions, step)))(a, dt);
    }
    ArrayUnlock(animals);
    const s32 n = R<s32>(m + offsetof(SmallAnimalManager, animals.count));
    animal_count.fetch_add(n > 0 ? static_cast<u32>(n) : 0u, std::memory_order_relaxed);
    for (s32 i = n; i >= 1; --i) {
        const u64 a = R<u64>(R<u64>(animals) + 8ull * static_cast<u32>(i - 1));
        if (R<u8>(a + offsetof(SmallAnimal, hidden)) != 0) {
            CallA(At::DetachEntity, R<u64>(a + offsetof(SmallAnimal, owner_node)));
            animal_hidden.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const u64 queue = m + offsetof(SmallAnimalManager, refresh_queue);
    for (u32 i = 0; i < R<u32>(queue + offsetof(GameArray, count)); ++i) {
        const u64 o = R<u64>(R<u64>(queue) + 8ull * i);
        const u64 set = Vcall(o, offsetof(VolumeFunctions, set_state));
        const u32 state = static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(o, offsetof(VolumeFunctions, state)))(o));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(set)(o, state | 1);
        animal_refreshes.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseAllAndShrink(queue);
    return 1ull << 63;
}

namespace {
std::atomic<u64> limiter_runs{0}, limiter_switches{0};
/// A frame task by name (interned with create = 1, as the engine does), if it is a task (class TaskClass); the name reference dropped.
u64 TaskNamed(u64 text, u32 length) {
    const u64 hash = CallA(At::NameHash, Global(text));
    const u32 id = static_cast<u32>(CallA(At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{1}));
    const u64 task = NamedOfClass(id, At::TaskClass);
    NameUnref(id);
    return task;
}
} // namespace

u64 PS4_SYSV_ABI FramerateLimitterTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    limiter_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 g = R<u64>(Global(At::Game));
    W<u64>(g + offsetof(GameState, frame_time_stamp), CallA(At::ReadTsc)); // sceKernelReadTsc
    const u32 mode = (R<u32>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, mode_settings)) + offsetof(ModeSettings, mode_bits)) >> 3) & 1;
    if (R<u32>(g + offsetof(GameState, frame_rate_mode)) == mode) {
        return 1ull << 63;
    }
    W<u32>(g + offsetof(GameState, frame_rate_mode), mode);
    limiter_switches.fetch_add(1, std::memory_order_relaxed);
    const u64 lua = TaskNamed(At::TextTaskLuaTick, 0xc);           // Task:LuaTick
    const u64 gc = TaskNamed(At::TextTaskScriptMgrGc, 0x10);           // Task:ScriptMgrGc
    const u64 behind = TaskNamed(At::TextTaskBehindPhysicsScriptTick, 0x1c);       // Task:BehindPhysicsScriptTick
    const u64 transform = TaskNamed(At::TextTaskWorldTransform, 0x13);    // Task:WorldTransform
    const u64 editor = TaskNamed(At::TextTaskEditor, 0xb);        // Task:Editor
    const u64 objects = TaskNamed(At::TextTaskGameObjectManagerTick, 0x1a);      // Task:GameObjectManagerTick
    const u64 interests = TaskNamed(At::TextTaskAi2InterestsTick, 0x15);    // Task:Ai2InterestsTick
    // the two task orders: the same eight edges, made (TaskOrderMake) or unmade (TaskOrderUnmake) by mode; mode 1 swaps the two calls
    const u64 add = mode == 0 ? At::TaskOrderMake : At::TaskOrderUnmake, remove = mode == 0 ? At::TaskOrderUnmake : At::TaskOrderMake;
    if (editor != 0) {
        CallA(add, editor, lua);
    }
    CallA(add, R<u64>(g + offsetof(GameState, ordered_task)), lua);
    CallA(add, objects, lua);
    CallA(add, transform, lua);
    CallA(remove, lua, behind);
    CallA(add, gc, behind);
    CallA(add, gc, lua);
    CallA(remove, interests, gc);
    return 1ull << 63;
}

namespace {
std::atomic<u64> break_runs{0}, break_commands{0}, break_dropped{0};
}

// Trico registers attachment queries in table C. Order registration after the
// reset, so that a worker timing change cannot erase an unrecorded group.
namespace {
std::atomic<u64> sr2_adds{0}, sr2_refused{0}, sr2_missing{0};

bool SafeToOrder(u64 prepare, u64 trico) {
    // Refuse the new dependency if Trico is already a prerequisite of the
    // reset, or if we cannot check the entire active and staged graph.
    std::vector<u64> todo{prepare}, seen;
    while (!todo.empty()) {
        const u64 node = todo.back();
        todo.pop_back();
        if (node == trico || seen.size() >= 4096) {
            return false;
        }
        if (std::find(seen.begin(), seen.end(), node) != seen.end()) {
            continue;
        }
        seen.push_back(node);
        for (const u64 list : {node + offsetof(TaskNode, dependencies), node + offsetof(TaskNode, staged_dependencies)}) {
            const u32 count = R<u32>(list + offsetof(GameArray, count));
            const u64 data = R<u64>(list);
            if (count > 256 || (count != 0 && data == 0)) {
                return false;
            }
            for (u32 i = 0; i < count; ++i) {
                if (const u64 dep = R<u64>(data + 8ull * i); dep != 0) {
                    todo.push_back(dep);
                }
            }
        }
    }
    return true;
}
} // namespace

void Sr2EdgeCycle() {
    if (!Core::EnginePreset::TricoOrder()) {
        return;
    }
    // Resolve every cycle so level loads and graph rebuilds need no cached pointers.
    const u64 prepare = TaskNamed(At::TextTaskDelayPrepareTick, 0x15); // Task:DelayPrepareTick
    const u64 trico = TaskNamed(At::TextTaskTricoPhysicsExtTickAnimationPostPhysicsTick, 0x31);   // Task:TricoPhysicsExtTick_AnimationPostPhysicsTick
    if (prepare == 0 || trico == 0) {
        ++sr2_missing;
        return;
    }
    const u32 count = R<u32>(trico + offsetof(TaskNode, staged_dependencies.count));
    const u64 staged = R<u64>(trico + offsetof(TaskNode, staged_dependencies));
    if (count > 256 || (count != 0 && staged == 0)) {
        ++sr2_refused;
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        if (R<u64>(staged + 8ull * i) == prepare) {
            return;
        }
    }
    if (!SafeToOrder(prepare, trico)) {
        if (sr2_refused.fetch_add(1) == 0) {
            TLG_LOG(CP, Warn, "SR2 dependency refused because the task graph may contain a cycle");
        }
        return;
    }
    CallA(At::TaskOrderMake, trico, prepare); // a task dependency, staged for the next graph run
    ++sr2_adds;
}

u64 PS4_SYSV_ABI MissionCommandsBreakTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    break_runs.fetch_add(1, std::memory_order_relaxed);
    // the mission command list ([MissionCommandList] + 0x168, count + 0x170, lock + 0x17c): from the back, finished commands (+ 0x16 bit 1) only
    // the list holds are dropped (the last one moved into the gap); the rest copied with a reference each, then, outside the lock, each
    // copy gets its break step (StepBreakable)
    const u64 m = R<u64>(Global(At::MissionCommandList));
    const u64 list = m + offsetof(MissionCommands, break_commands);
    ArrayLock(list);
    for (s64 k = R<s32>(m + offsetof(MissionCommands, break_commands.count)); k >= 1; --k) {
        const u64 data = R<u64>(list);
        const u32 i = static_cast<u32>(k - 1);
        const u64 c = R<u64>(data + 8ull * i);
        if (R<u32>(c + offsetof(MissionCommand, references)) != 1 || (R<u8>(c + offsetof(MissionCommand, state_bits)) & 2) == 0) {
            continue;
        }
        const u32 last = R<u32>(m + offsetof(MissionCommands, break_commands.count)) - 1;
        if (i < last) {
            const u64 moved = R<u64>(data + 8ull * last);
            const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(data + 8ull * i)).exchange(moved);
            if (moved != old) {
                AddRef(moved);
                Release(old);
            }
        }
        const u64 tail = R<u64>(list) + 8ull * (R<u32>(m + offsetof(MissionCommands, break_commands.count)) - 1);
        if (const u64 o = R<u64>(tail); o != 0) {
            W<u64>(tail, 0);
            Release(o);
        }
        W<u32>(m + offsetof(MissionCommands, break_commands.count), R<u32>(m + offsetof(MissionCommands, break_commands.count)) - 1);
        break_dropped.fetch_add(1, std::memory_order_relaxed);
    }
    std::vector<u64> copies;
    copies.reserve(R<u32>(m + offsetof(MissionCommands, break_commands.count)));
    for (u32 i = 0, n = R<u32>(m + offsetof(MissionCommands, break_commands.count)); i < n; ++i) {
        const u64 c = R<u64>(R<u64>(list) + 8ull * i);
        copies.push_back(c);
        AddRef(c);
    }
    ArrayUnlock(list);
    for (const u64 c : copies) {
        AddRef(c);
        CallA(At::StepBreakable, c);
        Release(c);
    }
    for (const u64 c : copies) {
        Release(c);
    }
    break_commands.fetch_add(copies.size(), std::memory_order_relaxed);
    return 1ull << 63;
}

namespace {
std::atomic<u64> pre_runs{0}, pre_spawned{0}, pre_flocks{0}, pre_simple{0}, pre_instanced{0};

/// The view whose list takes render instances: the camera holder's own (+ 0x28) unless it defers to the app's current view (+ 0x134 bit 0).
u64 InstanceView() {
    const u64 holder = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, delayed_tasks));
    if ((R<u8>(holder + offsetof(DelayedTasks, gather_flags)) & 1) == 0) {
        return R<u64>(holder + offsetof(DelayedTasks, current_view));
    }
    const u64 app = R<u64>(Global(At::App));
    return R<u64>(app + offsetof(GameApp, frame_data) + 8ull * R<u32>(app + offsetof(GameApp, frame_data_index)));
}

/// 32 bytes appended to an engine array of 32-byte entries (data + 0x10, count + 0x18, capacity + 0x1c, allocator + 0x20 of `owner`;
/// growth count + min(count / 2 + 1, 0x20000), 16-byte aligned); returns the new entry's index.
u32 Push32(u64 owner, const void* entry) {
    const u32 index = R<u32>(owner + offsetof(AnimalDrawList, boxes.count));
    const u32 count = index + 1;
    W<u32>(owner + offsetof(AnimalDrawList, boxes.count), count);
    if (count > R<u32>(owner + offsetof(AnimalDrawList, boxes.capacity))) {
        u32 step = (count >> 1) + 1;
        step = step < 0x20000 ? step : 0x20000;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(owner + offsetof(AnimalDrawList, boxes.capacity), capacity);
        const u64 old = R<u64>(owner + offsetof(AnimalDrawList, boxes));
        u64 fresh;
        if (old != 0) {
            const u64 a = AllocatorOf(old);
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, old, u64{capacity} * sizeof(VisibleAnimal::box), 0x10, 1);
        } else {
            const u64 a = AllocatorAt(R<u32>(owner + offsetof(AnimalDrawList, boxes.allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, u64{capacity} * sizeof(VisibleAnimal::box), 0x10, 1);
        }
        W<u64>(owner + offsetof(AnimalDrawList, boxes), fresh);
    }
    std::memcpy(reinterpret_cast<void*>(R<u64>(owner + offsetof(AnimalDrawList, boxes)) + sizeof(VisibleAnimal::box) * index), entry, sizeof(VisibleAnimal::box));
    return index;
}
} // namespace

u64 PS4_SYSV_ABI SmallAnimalPreComputeTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    pre_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(At::App));
    if (0.f >= R<float>(app + offsetof(GameApp, scaled_step))) {
        return 1ull << 63;
    }
    const u64 m = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, small_animal_manager));
    // the frame's draw list for small animals (+ 0x110): reset (RayTestsReset), its bounds reset (FindAround with [NumberMinus1] in xmm0 and the
    // 16 bytes at SmallAnimalBounds), then every animal (+ 0xf8, count + 0x100) adds itself (vtable + 0xa8)
    CallA(At::RayTestsReset, R<u64>(m + offsetof(SmallAnimalManager, draw_list)));
    alignas(16) u8 bounds[16];
    std::memcpy(bounds, reinterpret_cast<const void*>(Global(At::SmallAnimalBounds)), 16);
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(At::FindAround))(R<u64>(m + offsetof(SmallAnimalManager, draw_list)) + offsetof(AnimalDrawList, bounds), reinterpret_cast<u64>(bounds),
                                                                               R<float>(Global(At::NumberMinus1)));
    for (u32 i = 0; i < R<u32>(m + offsetof(SmallAnimalManager, drawn_animals.count)); ++i) {
        const u64 a = R<u64>(R<u64>(m + offsetof(SmallAnimalManager, drawn_animals)) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(a, offsetof(SmallAnimalFunctions, draw)))(a, R<u64>(m + offsetof(SmallAnimalManager, draw_list)));
    }
    if (!(0.f >= R<float>(app + offsetof(GameApp, scaled_step)))) {
        // the flocks (+ 0x118, count + 0x120): made once around Trico ("Condor", created by name if missing): 11 flocks (0x140 bytes,
        // constructor FlockConstruct) placed at Trico's position plus each table offset (FlockPlaces, 32 bytes each: offset, direction) turned
        // by Trico's rotation (RotateVector), + 0x50 = 1, added by FlockListAdd
        if (R<u32>(m + offsetof(SmallAnimalManager, flocks.count)) == 0) {
            const u64 hash = CallA(At::NameHash, Global(At::CondorName));
            const u32 id = static_cast<u32>(CallA(At::NameId, Global(At::CondorName), hash & 0xffffffffu, u64{6}, u64{1}));
            const u64 condor = NamedLive(id);
            NameUnref(id);
            if (condor != 0) {
                for (u32 k = 0; k < 11; ++k) {
                    const u64 f = CallA(At::OperatorNew, u64{FlockBytes}); // operator new
                    CallA(At::FlockConstruct, f);
                    AddRef(f);
                    const float px = R<float>(condor + offsetof(SceneNode, position)), py = R<float>(condor + offsetof(SceneNode, position[1])), pz = R<float>(condor + offsetof(SceneNode, position[2]));
                    alignas(16) u8 rotation[16];
                    std::memcpy(rotation, reinterpret_cast<const void*>(condor + offsetof(TurnedNode, turned_rotation)), 16);
                    alignas(16) float turned[4];
                    const u64 table = Global(At::FlockPlaces) + sizeof(FlockPlace) * k;
                    CallA(At::RotateVector, reinterpret_cast<u64>(turned), table, reinterpret_cast<u64>(rotation));
                    W<float>(f + offsetof(AnimalFlock, position), px + turned[0]);
                    W<float>(f + offsetof(AnimalFlock, position[1]), py + turned[1]);
                    W<float>(f + offsetof(AnimalFlock, position[2]), pz + turned[2]);
                    W<float>(f + offsetof(AnimalFlock, position[3]), turned[3]);
                    alignas(16) u8 direction[16];
                    CallA(At::RotateVector, reinterpret_cast<u64>(direction), table + offsetof(FlockPlace, direction), reinterpret_cast<u64>(rotation));
                    std::memcpy(reinterpret_cast<void*>(f + offsetof(AnimalFlock, direction)), direction, 16);
                    W<u8>(f + offsetof(AnimalFlock, placed), 1);
                    u64 holder = f;
                    CallA(At::FlockListAdd, m + offsetof(SmallAnimalManager, flocks), reinterpret_cast<u64>(&holder));
                    Release(f);
                    pre_spawned.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // every flock stepped (FlockStep with a counted holder)
        for (u32 i = 0; i < R<u32>(m + offsetof(SmallAnimalManager, flocks.count)); ++i) {
            const u64 f = R<u64>(R<u64>(m + offsetof(SmallAnimalManager, flocks)) + 8ull * i);
            AddRef(f);
            u64 holder = f;
            CallA(At::FlockStep, m, reinterpret_cast<u64>(&holder));
            Release(f);
            pre_flocks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // the visible animals (+ 0x138, count + 0x140) under + 0x130: plain ones add their 32-byte box (+ 0x10) to the draw list; those with a
    // render instance (+ 0x50 set, + 0x53 clear, + 0x54 set) refresh it (AnimalInstanceRefresh, AnimalInstancePlace with the block below), swap its model
    // (+ 0x130 into instance + 0x10) and queue it on the view
    SpinLock(m + offsetof(SmallAnimalManager, visible_lock));
    for (u32 i = 0; i < R<u32>(m + offsetof(SmallAnimalManager, visible_animals.count)); ++i) {
        const u64 a = R<u64>(R<u64>(m + offsetof(SmallAnimalManager, visible_animals)) + 8ull * i);
        if (R<u8>(a + offsetof(VisibleAnimal, instance_this_frame)) == 0 || R<u8>(a + offsetof(VisibleAnimal, has_instance)) == 0 || R<u8>(a + offsetof(VisibleAnimal, plain_this_frame)) != 0) {
            alignas(16) u8 box[32];
            std::memcpy(box, reinterpret_cast<const void*>(a + offsetof(VisibleAnimal, box)), sizeof(VisibleAnimal::box));
            W<u32>(a + offsetof(VisibleAnimal, draw_index), Push32(R<u64>(m + offsetof(SmallAnimalManager, draw_list)), box));
            W<u16>(a + offsetof(VisibleAnimal, plain_this_frame), 0);
            pre_simple.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        const u64 instance = R<u64>(a + offsetof(VisibleAnimal, instance));
        CallA(At::AnimalInstanceRefresh, instance);
        alignas(16) u8 block[sizeof(AnimalConstants)] = {};
        std::memcpy(block + offsetof(AnimalConstants, fixed_values), reinterpret_cast<const void*>(Global(At::TextKnNKnNKnN)), sizeof(AnimalConstants::fixed_values));
        const u8 lit = R<u8>(a + offsetof(VisibleAnimal, lit));
        const u64 src = (lit != 0 && R<u8>(a + offsetof(VisibleAnimal, lit_pose_allowed)) != 0 && R<u8>(a + offsetof(VisibleAnimal, has_lit_pose)) != 0) ? a + offsetof(VisibleAnimal, lit_pose) : a + offsetof(VisibleAnimal, base_pose); // the lit pose or the base one
        std::memcpy(block, reinterpret_cast<const void*>(src), sizeof(float) * 14);
        std::memcpy(block + offsetof(AnimalConstants, pose[0xe]), reinterpret_cast<const void*>(ItemAt<float>(src, 0xe)), 4);
        const u32 model_index = R<u32>(instance + offsetof(AnimalInstance, model_index));
        W<u64>(reinterpret_cast<u64>(block) + offsetof(AnimalConstants, model_index), model_index);
        W<u32>(reinterpret_cast<u64>(block) + offsetof(AnimalConstants, lit), lit);
        std::memcpy(block + offsetof(AnimalConstants, position), reinterpret_cast<const void*>(a + offsetof(VisibleAnimal, position)), 16);
        W<float>(reinterpret_cast<u64>(block) + offsetof(AnimalConstants, centre[0]), R<float>(a + offsetof(VisibleAnimal, position_offset)) + R<float>(a + offsetof(VisibleAnimal, position)));
        W<float>(reinterpret_cast<u64>(block) + offsetof(AnimalConstants, centre[1]), R<float>(a + offsetof(VisibleAnimal, position_offset[1])) + R<float>(a + offsetof(VisibleAnimal, position[1])));
        W<float>(reinterpret_cast<u64>(block) + offsetof(AnimalConstants, centre[2]), R<float>(a + offsetof(VisibleAnimal, position[2])) + R<float>(a + offsetof(VisibleAnimal, position_offset[2])));
        W<u32>(reinterpret_cast<u64>(block) + offsetof(AnimalConstants, centre[3]), R<u32>(a + offsetof(VisibleAnimal, position[3])));
        const u64 model = R<u64>(a + offsetof(VisibleAnimal, model));
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(instance + offsetof(AnimalInstance, model))).exchange(model);
        if (model != old) {
            AddRef(model);
            Release(old);
        }
        W<u32>(a + offsetof(VisibleAnimal, draw_index), model_index);
        CallA(At::AnimalInstancePlace, R<u64>(a + offsetof(VisibleAnimal, instance)) + offsetof(AnimalInstance, constants), reinterpret_cast<u64>(block));
        CallA(At::PushToObjectList, InstanceView() + offsetof(GameView, point_list), R<u64>(a + offsetof(VisibleAnimal, instance)));
        pre_instanced.fetch_add(1, std::memory_order_relaxed);
    }
    SpinUnlock(m + offsetof(SmallAnimalManager, visible_lock));
    if (R<u32>(R<u64>(m + offsetof(SmallAnimalManager, draw_list)) + offsetof(AnimalDrawList, has_content)) != 0) {
        CallA(At::PushAddedObject, InstanceView() + offsetof(GameView, point_list), R<u64>(m + offsetof(SmallAnimalManager, draw_list))); // rsi = the draw list (asm; the decompile hides it)
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> menu_runs{0}, menu_debug_frames{0}, menu_paints{0};

/// Trico's paint colours: the engine builds two 8-entry tables ({ colour, float } each; A = Trico's colour, B = the spray material's)
/// on its stack from immediates in its code (PaintLoopStart-PaintLoopEnd). We read them from that code once, so no game data lives here.
struct PaintTables {
    u32 a_colour[8], b_colour[8];
    float a_value[8], b_value[8];
    bool ok;
};
const PaintTables& Paint() {
    static const PaintTables tables = [] {
        PaintTables t{};
        u8 frame[0x100] = {}; // the last bytes of its stack frame
        u32 stores = 0;
        for (u64 pc = Global(At::PaintLoopStart), end = Global(At::PaintLoopEnd); pc < end;) {
            const u8 op = R<u8>(pc), modrm = R<u8>(ItemAt<u8>(pc, 1));
            const bool byte_store = op == 0xc6, dword_store = op == 0xc7;
            if ((!byte_store && !dword_store) || (modrm != 0x45 && modrm != 0x85)) {
                return t; // not the expected code: leave ok false
            }
            const s32 disp = modrm == 0x45 ? static_cast<s8>(R<u8>(ItemAt<u8>(pc, 2))) : R<s32>(ItemAt<u8>(pc, 2));
            const u64 imm_at = ItemAt<u8>(pc, modrm == 0x45 ? 3 : 6);
            if (disp >= 0 || disp < -0x100) {
                return t;
            }
            if (byte_store) {
                frame[sizeof(frame) + disp] = R<u8>(imm_at);
                pc = ItemAt<u8>(imm_at, 1);
            } else {
                std::memcpy(frame + sizeof(frame) + disp, reinterpret_cast<const void*>(imm_at), 4);
                pc = ItemAt<u32>(imm_at, 1);
            }
            ++stores;
        }
        for (u32 i = 0; i < 8; ++i) {
            std::memcpy(&t.a_colour[i], frame + sizeof(frame) - Binding::PaintTricoColoursBelowFrame + 8 * i, 4);
            std::memcpy(&t.a_value[i], frame + sizeof(frame) - Binding::PaintTricoValuesBelowFrame + 8 * i, 4);
            std::memcpy(&t.b_colour[i], frame + sizeof(frame) - Binding::PaintSprayColoursBelowFrame + 8 * i, 4);
            std::memcpy(&t.b_value[i], frame + sizeof(frame) - Binding::PaintSprayValuesBelowFrame + 8 * i, 4);
        }
        t.ok = stores == 80;
        return t;
    }();
    return tables;
}

/// The live object of a name (interned with create = 1) when it is of the class in `class_global`; the name reference dropped.
u64 ObjectNamed(u64 text, u32 length, u64 class_global) {
    const u64 hash = CallA(At::NameHash, Global(text));
    const u32 id = static_cast<u32>(CallA(At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{1}));
    const u64 o = NamedOfClass(id, class_global);
    NameUnref(id);
    return o;
}
} // namespace

u64 PS4_SYSV_ABI MenuManagerTick(u64 menu, u64, u64, u64, u64, u64, u64, u64) {
    if (!Paint().ok) {
        return 0;
    }
    const u64 g = R<u64>(Global(At::Game));
    // the debug treasure-state overlay (a dev display, printed with varargs float calls) stays the engine's: such frames are handed back
    if (R<u64>(Global(At::TreasureOverlay)) != 0 && R<u32>(R<u64>(g + offsetof(GameState, hud)) + offsetof(Hud, debug_overlay)) != 0) {
        menu_debug_frames.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }
    menu_runs.fetch_add(1, std::memory_order_relaxed);
    SpinLock(menu + offsetof(MenuManager, lock));
    const u64 app = R<u64>(Global(At::App));
    if (R<u8>(menu + offsetof(MenuManager, skip_check_once)) != 0) {
        W<u8>(menu + offsetof(MenuManager, skip_check_once), 0);
    } else if (R<u32>(app + offsetof(GameApp, option_mode)) != 1 && R<u32>(app + offsetof(GameApp, option_n)) != 0) {
        W<u8>(menu + offsetof(MenuManager, check_passed), 1);
    }
    // whether a pending request (list + 0x1e8, walked by PopEvent with a counted cursor) names the paint request ([PaintRequestName])
    bool paint_request = false;
    if (const u64 list = R<u64>(menu + offsetof(MenuManager, requests)); list != 0) {
        u64 cursor = 0;
        while (static_cast<u32>(CallA(At::PopEvent, R<u64>(menu + offsetof(MenuManager, requests)), reinterpret_cast<u64>(&cursor))) != 0) {
            if (R<u32>(Global(At::PaintRequestName)) == R<u32>(cursor + offsetof(ScriptMessage, name))) {
                paint_request = true;
            }
        }
        if (cursor != 0) {
            const u64 c = cursor;
            cursor = 0;
            Release(c);
        }
    }
    if (R<u8>(menu + offsetof(MenuManager, check_done)) == 0 && R<u8>(menu + offsetof(MenuManager, check_passed)) != 0 && R<u32>(R<u64>(menu + offsetof(MenuManager, check_source)) + offsetof(MenuCheckSource, ready)) != 0) {
        CallA(At::MenuStep, menu);
    }
    // the menu state machine: a requested state (+ 0x210) becomes current (+ 0x20c; state 0 clears + 0xa0 and resets three parts); the
    // HUD mode ([Game] + 0x100 -> + 0x5c) follows; states 1-5 step (vtable + 0x98 .. + 0xb8) while they ask to go on
    u64 next = R<u32>(menu + offsetof(MenuManager, wanted_state));
    for (;;) {
        const s32 requested = static_cast<s32>(next);
        if (requested != -1) {
            W<s32>(menu + offsetof(MenuManager, state), requested);
            W<u32>(menu + offsetof(MenuManager, wanted_state), 0xffffffffu);
            if (requested == 0) {
                W<u64>(menu + offsetof(MenuManager, open_page), 0);
                CallA(At::MenuFirstPart, menu + offsetof(MenuManager, first_part[0]), u64{0});
                CallA(At::MenuSecondPart, menu + offsetof(MenuManager, second_part[0]));
                CallA(At::MenuThirdPart, menu + offsetof(MenuManager, third_part[0]));
            }
        }
        const u64 hud = R<u64>(g + offsetof(GameState, hud));
        const u32 state = R<u32>(menu + offsetof(MenuManager, state));
        bool hidden = state - 1 < 4;
        if (!hidden) {
            const u32 screen = R<u32>(R<u64>(g + offsetof(GameState, menu_mode)) + offsetof(MenuMode, mode));
            hidden = screen == 3 || R<u32>(menu + offsetof(MenuManager, hides_hud)) != 0 || screen == 4;
        }
        if (hidden) {
            W<u32>(hud + offsetof(Hud, shown_mode), 0);
        } else {
            const u32 id = R<u32>(R<u64>(R<u64>(g + offsetof(GameState, save_data)) + offsetof(SaveData, counters)) + offsetof(PlayCounters, hud_name));
            NameRefRaw(id);
            if (id == 0) {
                W<u32>(R<u64>(g + offsetof(GameState, hud)) + offsetof(Hud, shown_mode), 1);
            } else {
                NameUnref(id);
                W<u32>(R<u64>(g + offsetof(GameState, hud)) + offsetof(Hud, shown_mode), 2);
            }
        }
        const u32 current = R<u32>(menu + offsetof(MenuManager, state));
        if (current - 1 > 4) {
            next = R<u64>(menu + offsetof(MenuManager, wanted_state));
            break;
        }
        const u32 slot = offsetof(MenuFunctions, step_state) + 8 * (current - 1);
        u8 go_on;
        if (current == 5) {
            go_on = static_cast<u8>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Vcall(menu, slot))(menu, 0));
        } else {
            go_on = static_cast<u8>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(menu, slot))(menu));
        }
        next = R<u64>(menu + offsetof(MenuManager, wanted_state));
        if (go_on == 0) {
            break;
        }
    }
    const s32 pending = static_cast<s32>(next);
    if ((pending == -1 ? static_cast<s32>(R<u32>(menu + offsetof(MenuManager, state))) : pending) != 5) {
        while (static_cast<u8>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64)>(Vcall(menu, offsetof(MenuFunctions, step_state[4])))(menu, 1)) != 0) {
        }
    }
    W<s32>(menu + offsetof(MenuManager, wanted_state), pending);
    W<u8>(menu + offsetof(MenuManager, wanted_state_extra), static_cast<u8>(next >> 32));
    if ((R<u32>(menu + offsetof(MenuManager, state)) & ~1u) != 4) {
        VcallVoid(menu, offsetof(MenuFunctions, change_state));
        if (R<u32>(menu + offsetof(MenuManager, state)) == 0 && R<u32>(R<u64>(R<u64>(g + offsetof(GameState, save_data)) + offsetof(SaveData, counters)) + offsetof(PlayCounters, paint_allowed)) != 0) {
            // Trico's paint: the colour index (+ 0x224) moves with two buttons (App + 0xe7c bits 4 / 5); Trico's colour goes to the player
            // settings and his paint component (class PaintComponentClass on "condorA_model"), the spray material (class Materials) gets its colour
            menu_paints.fetch_add(1, std::memory_order_relaxed);
            u64 paint = 0;
            if (const u64 condor = ObjectNamed(At::CondorName, 6, At::NamedClass); condor != 0) {
                u32 index = 0;
                for (;;) {
                    const u64 c = CallA(At::NextComponentOfClass, condor, R<u64>(Global(At::RigEntityClass)), reinterpret_cast<u64>(&index));
                    if (c == 0) {
                        break;
                    }
                    if (CallA(At::Strstr, reinterpret_cast<u64>(NameTextOf(R<u32>(c + offsetof(SceneNode, name)))), Global(At::TextCondorAModel)) != 0) { // strstr
                        u32 from = 0;
                        paint = NextComponent(c, At::PaintComponentClass, from);
                        break;
                    }
                }
            }
            const PaintTables& t = Paint();
            u32 colour_index = R<u32>(menu + offsetof(MenuManager, paint_index));
            u32 buttons = R<u32>(app + offsetof(GameApp, pad_buttons));
            if ((buttons & 0x10) != 0) {
                colour_index = (colour_index + 1) & 7;
                W<u32>(menu + offsetof(MenuManager, paint_index), colour_index);
                buttons = R<u32>(app + offsetof(GameApp, pad_buttons));
            }
            if ((buttons & 0x20) != 0) {
                colour_index = (colour_index + 7) & 7;
                W<u32>(menu + offsetof(MenuManager, paint_index), colour_index);
            }
            const float shade = 0.f > t.a_value[colour_index] ? R<float>(Global(At::NumberMinus0_18)) : R<float>(Global(At::Number0_1_3));
            const u64 settings = R<u64>(R<u64>(g + offsetof(GameState, save_data)) + offsetof(SaveData, player_settings));
            W<float>(settings + offsetof(PlayerSettings, trico_shade), shade);
            W<u64>(R<u64>(R<u64>(g + offsetof(GameState, save_data)) + offsetof(SaveData, player_settings)) + offsetof(PlayerSettings, trico_colour), u64{t.a_colour[colour_index]} | 0x3f80000000000000ull);
            const u32 spray = R<u32>(menu + offsetof(MenuManager, paint_index));
            const u32 spray_colour = t.b_colour[spray];
            const float spray_value = t.b_value[spray];
            if (paint != 0) {
                W<u64>(paint + offsetof(PaintComponent, colour), R<u64>(R<u64>(R<u64>(g + offsetof(GameState, save_data)) + offsetof(SaveData, player_settings)) + offsetof(PlayerSettings, trico_colour)));
                if ((R<u32>(paint + offsetof(PaintComponent, paint_bits)) & 0x20000) == 0) {
                    W<u32>(paint + offsetof(PaintComponent, paint_bits), R<u32>(paint + offsetof(PaintComponent, paint_bits)) | 0x10000);
                } else {
                    CallA(At::TrophyRequest, R<u64>(app + offsetof(GameApp, trophy_queue)), Global(At::TextTROPHYPaintTrico)); // the trophy "TROPHY_Paint_Trico"
                }
            }
            if (const u64 material = ObjectNamed(At::TextGameMaterialsSMPrColorSpray01Lmat, 0x27, At::Materials); material != 0) {
                W<u32>(material + offsetof(SprayMaterial, colour), spray_colour);
                W<float>(material + offsetof(SprayMaterial, shade), spray_value);
            }
            if (R<u8>(menu + offsetof(MenuManager, paint_request_seen)) != 0) {
                W<u8>(menu + offsetof(MenuManager, paint_request_seen), 0);
            }
            if (paint_request) {
                if (paint != 0) {
                    W<u8>(paint + offsetof(PaintComponent, paint_bits[1]), R<u8>(paint + offsetof(PaintComponent, paint_bits[1])) | 0x20);
                }
                W<u8>(menu + offsetof(MenuManager, paint_request_seen), 1);
            }
        }
    }
    SpinUnlock(menu + offsetof(MenuManager, lock));
    return 1ull << 63;
}

namespace {
std::atomic<u64> mc_runs{0}, mc_commands{0}, mc_links{0}, mc_blends{0}, mc_blend_ends{0}, mc_ticks{0};

/// clear() of an engine array whose block owner is taken from the header's upper half without the kind check (as this engine code does).
void ShrinkRaw(u64 a, u64 align = 8) {
    const u32 capacity = R<u32>(a + offsetof(GameArray, capacity));
    W<u32>(a + offsetof(GameArray, count), 0);
    if (capacity == 0) {
        return;
    }
    W<u32>(a + offsetof(GameArray, capacity), 0);
    const u64 data = R<u64>(a);
    u64 fresh;
    if (data == 0) {
        const u64 owner = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, 0, align, 1);
    } else {
        const u64 owner = AllocatorAt(AllocatorIndexOf(data));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, 0, align, 1);
    }
    W<u64>(a, fresh);
}
/// A counted object pushed onto a mission list by the engine's MissionListPush (with a reference held around the call, as the engine does).
void PushHeld(u64 list, u64 o) {
    AddRef(o);
    u64 holder = o;
    CallA(At::MissionListPush, list, reinterpret_cast<u64>(&holder));
    Release(o);
}
/// From the back of a mission list: entries only the list holds that are finished (+ 0x16 bit 1) leave (the last one moved into the
/// gap); others get `step`.
template <class Step>
void SweepList(u64 list, Step step) {
    for (s64 k = R<s32>(list + offsetof(GameArray, count)); k >= 1; --k) {
        const u32 i = static_cast<u32>(k - 1);
        const u64 data = R<u64>(list);
        const u64 e = R<u64>(data + 8ull * i);
        if (R<u32>(e + offsetof(MissionCommand, references)) == 1 && (R<u8>(e + offsetof(MissionCommand, state_bits)) & 2) != 0) {
            const u32 last = R<u32>(list + offsetof(GameArray, count)) - 1;
            if (i < last) {
                const u64 moved = R<u64>(data + 8ull * last);
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(data + 8ull * i)).exchange(moved);
                if (moved != old) {
                    AddRef(moved);
                    Release(old);
                }
            }
            const u64 tail = R<u64>(list) + 8ull * (R<u32>(list + offsetof(GameArray, count)) - 1);
            if (const u64 o = R<u64>(tail); o != 0) {
                W<u64>(tail, 0);
                Release(o);
            }
            W<u32>(list + offsetof(GameArray, count), R<u32>(list + offsetof(GameArray, count)) - 1);
        } else {
            step(e);
        }
    }
}
/// The mission light blend (+ 0x148 node, from + 0x150, to + 0x158, duration + 0x160, time + 0x164): rotation slerped (nlerp when the
/// two are close), colour bytes and level mixed; at the end the node leaves the world and Lua's MissionCallback_Tick_Light(to's name)
/// is called.
void LightBlend(u64 mc) {
    const float duration = R<float>(mc + offsetof(MissionCommands, blend_duration));
    if (!Differs(duration, R<float>(mc + offsetof(MissionCommands, blend_time)))) {
        return;
    }
    mc_blends.fetch_add(1, std::memory_order_relaxed);
    const float stepped = R<float>(mc + offsetof(MissionCommands, blend_time)) + FrameTime();
    const float now = duration < stepped ? duration : stepped;
    W<float>(mc + offsetof(MissionCommands, blend_time), now);
    const u64 from = R<u64>(mc + offsetof(MissionCommands, blend_from)), to = R<u64>(mc + offsetof(MissionCommands, blend_to));
    float q0[4], q1[4];
    std::memcpy(q0, reinterpret_cast<const void*>(from + offsetof(LightNode, rotation)), 16);
    std::memcpy(q1, reinterpret_cast<const void*>(to + offsetof(LightNode, rotation)), 16);
    const auto dot = [&] { return (q1[1] * q0[1] + q1[0] * q0[0]) + (q1[2] * q0[2] + q1[3] * q0[3]); };
    const auto flip = [&] {
        for (float& v : q1) {
            v = -v;
        }
    };
    const float d = dot();
    if (!(d >= 0.f)) {
        flip();
    }
    const float f = now / duration;
    const float ad = std::fabs(d);
    const float one = R<float>(Global(At::Number1_14)), half = R<float>(Global(At::NumberMinus0_5_13)), three = R<float>(Global(At::NumberMinus3_13));
    const auto rsq = [&](float x) {
        const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
        return (r * r * x + three) * (r * half);
    };
    float out[4];
    if (!(ad >= R<float>(Global(At::Number0_95_3)))) {
        // slerp: theta = acos(clamp(|dot|)), weights sin(theta (1 - f)) / sin(theta) and sin(theta f) / sin(theta)
        const float low = R<float>(Global(At::NumberMinus1_7));
        const float clamped = ad < low ? low : (ad < one ? ad : one);
        const float theta = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(At::LibArcCosine))(clamped); // acosf
        const float inv = rsq(one - ad * ad);
        const auto fsin = reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::LibQuarterSine)); // _FSin
        const float a = fsin(theta * (one - f), 0, 0) * inv;
        const float b = fsin(theta * f, 0, 0) * inv;
        for (u32 k = 0; k < 4; ++k) {
            out[k] = b * q1[k] + a * q0[k];
        }
    } else {
        if (!(dot() >= 0.f)) {
            flip();
        }
        for (u32 k = 0; k < 4; ++k) {
            out[k] = (q1[k] - q0[k]) * f + q0[k];
        }
        const float len2 = (out[1] * out[1] + out[0] * out[0]) + (out[2] * out[2] + out[3] * out[3]);
        if (len2 > R<float>(Global(At::Number1EMinus10_3))) {
            const float k = rsq(len2);
            for (float& v : out) {
                v = k * v;
            }
        } else {
            std::memcpy(out, reinterpret_cast<const void*>(Global(At::LightBlendIdentity)), 16); // the identity rotation
        }
    }
    u64 node = R<u64>(mc + offsetof(MissionCommands, blend_light));
    if (Differs(out[0], R<float>(node + offsetof(LightNode, rotation))) || Differs(out[1], R<float>(node + offsetof(LightNode, rotation[1]))) || Differs(out[2], R<float>(node + offsetof(LightNode, rotation[2]))) ||
        Differs(out[3], R<float>(node + offsetof(LightNode, rotation[3])))) {
        std::memcpy(reinterpret_cast<void*>(node + offsetof(LightNode, rotation)), out, 16);
        W<u8>(node + offsetof(LightNode, dirty_bits), R<u8>(node + offsetof(LightNode, dirty_bits)) | 1);
        node = R<u64>(mc + offsetof(MissionCommands, blend_light));
    }
    const float g = one - f;
    const u32 c0 = R<u32>(from + offsetof(LightNode, colour)), c1 = R<u32>(to + offsetof(LightNode, colour));
    const auto mix = [&](u32 shift) {
        return static_cast<u32>(static_cast<s32>(static_cast<float>(static_cast<s32>((c1 >> shift) & 0xff)) * f +
                                                 static_cast<float>(static_cast<s32>((c0 >> shift) & 0xff)) * g));
    };
    W<u32>(node + offsetof(LightNode, colour), (mix(0) & 0xff) | ((mix(8) & 0xff) << 8) | ((mix(16) & 0xff) << 16) | (mix(24) << 24));
    W<float>(node + offsetof(LightNode, intensity), f * R<float>(to + offsetof(LightNode, intensity)) + g * R<float>(from + offsetof(LightNode, intensity)));
    if (Differs(R<float>(mc + offsetof(MissionCommands, blend_duration)), R<float>(mc + offsetof(MissionCommands, blend_time)))) {
        return;
    }
    mc_blend_ends.fetch_add(1, std::memory_order_relaxed);
    CallA(At::DetachEntity, R<u64>(mc + offsetof(MissionCommands, blend_light)));
    Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mc + offsetof(MissionCommands, blend_light))).exchange(0));
    W<u32>(to + offsetof(LightNode, light_bits), R<u32>(to + offsetof(LightNode, light_bits)) & ~1u);
    // Lua (Havok Script), under the script lock (App + 0x40: mutex + 8, owner + 0x10, depth + 0x18), as the engine does it inline
    const u64 lock = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager));
    const u64 self = CallA(At::ThreadSelf);
    if (R<u64>(lock + offsetof(ScriptManager, lock_owner)) != self) {
        CallA(At::MutexLock, lock + offsetof(ScriptManager, mutex));
        W<u64>(lock + offsetof(ScriptManager, lock_owner), self);
    }
    W<s32>(lock + offsetof(ScriptManager, lock_depth), R<s32>(lock + offsetof(ScriptManager, lock_depth)) + 1);
    const u64 vm = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager)) + offsetof(ScriptManager, vm_holder));
    const u64 L = vm != 0 ? R<u64>(vm + offsetof(VmHolder, state)) : 0;
    const u64 saved = ScriptTop(L) - ScriptStackBase(L);
    const u32 globals = R<u32>(L + offsetof(ScriptVm, globals_type));
    const u64 globals_value = R<u64>(L + offsetof(ScriptVm, globals));
    CallA(At::LuaPushString, L, Global(At::TextMissionCallbackTickLight), u64{0x1a}); // push "MissionCallback_Tick_Light"
    {
        const u64 top = ScriptTop(L);
        struct Pair {
            u64 type, value;
        };
        const Pair got = reinterpret_cast<Pair(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Global(At::LuaGetTable))(
            L, globals, globals_value, R<u32>(ValueBelow(top)), R<u64>(ValueContent(ValueBelow(top)))); // the global's value (rax, rdx)
        const u64 t = ScriptTop(L);
        W<u32>(ValueBelow(t), static_cast<u32>(got.type));
        W<u64>(ValueContent(ValueBelow(t)), got.value);
        SetScriptTop(L, t);
    }
    const u64 slot = ValueBelow(ScriptTop(L));
    if (slot >= ScriptStackBase(L) && (R<u32>(slot) & 0xf) - 9 <= 1) { // a function
        if (const char* s = NameTextOf(R<u32>(R<u64>(mc + offsetof(MissionCommands, blend_to)) + offsetof(SceneNode, name))); s != nullptr) {
            CallA(At::LuaPushString, L, reinterpret_cast<u64>(s), static_cast<u64>(CallA(At::Strlen, reinterpret_cast<u64>(s)))); // strlen
        } else {
            const u64 t = ScriptTop(L);
            W<u32>(t, 0); // nil
            SetScriptTop(L, ValueAbove(t));
        }
        if (static_cast<u32>(CallA(At::LuaPcall, L, u64{1}, u64{0}, u64{0})) != 0) { // pcall(1 argument)
            u64 message = 0;
            if (ValueBelow(ScriptTop(L)) >= ScriptStackBase(L)) {
                message = CallA(At::LuaToString, L, ValueBelow(ScriptTop(L)), u64{0}); // the error text
            }
            DropScriptValue(L);
            CallA(At::PrintLog, u64{0}, Global(At::ErrorFormat), message != 0 ? message : Global(At::UnknownError)); // the engine's log
        }
    }
    // settop(saved): the stack back to its height before the call, new slots nil
    const s64 index = static_cast<s64>(saved << 28) >> 28;
    const s32 slots = static_cast<s32>(saved >> 4);
    u64 top = ScriptTop(L);
    u64 target;
    if (slots < 0) {
        target = top + static_cast<u64>((static_cast<s64>(saved << 28) + 0x100000000ll) >> 28);
    } else {
        target = ScriptStackBase(L) + static_cast<u64>(index);
        for (; top < target; top += 0x10) {
            W<u32>(top, 0);
        }
    }
    SetScriptTop(L, target);
    const u64 unlock = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, script_manager));
    W<s32>(unlock + offsetof(ScriptManager, lock_depth), R<s32>(unlock + offsetof(ScriptManager, lock_depth)) - 1);
    if (R<s32>(unlock + offsetof(ScriptManager, lock_depth)) == 0) {
        W<u64>(unlock + offsetof(ScriptManager, lock_owner), 0);
        CallA(At::MutexUnlock, unlock + offsetof(ScriptManager, mutex));
    }
}
} // namespace

u64 PS4_SYSV_ABI MissionCommandsTick(u64 mc, u64, u64, u64, u64, u64, u64, u64) {
    mc_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. queued commands (+ 0x250: 16-byte { op, counted object }) under their lock: op != 0 adds the object to the running list (+ 0x180);
    // op 0 moves it from the running list to the finishing list (+ 0x198)
    const u64 queue = mc + offsetof(MissionCommands, queue), running = mc + offsetof(MissionCommands, running), finishing = mc + offsetof(MissionCommands, finishing);
    CallA(At::MissionQueueStep, queue);
    if (const u32 n = R<u32>(mc + offsetof(MissionCommands, queue.count)); n != 0) {
        for (u32 c = 0; c < n; ++c) {
            const u64 entry = R<u64>(queue) + sizeof(MissionOrder) * c;
            const u64 o = R<u64>(entry + offsetof(MissionOrder, command));
            mc_commands.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(entry) != 0) {
                CallA(At::MissionRunningStep, running);
                PushHeld(running, o);
                ArrayUnlock(running);
                continue;
            }
            CallA(At::MissionRunningStep, running);
            CallA(At::MissionRunningStep, finishing);
            AddRef(o);
            s32 found = -1;
            for (u32 k = 0; k < R<u32>(running + offsetof(GameArray, count)); ++k) {
                if (R<u64>(R<u64>(running) + 8ull * k) == o) {
                    found = static_cast<s32>(k);
                    break;
                }
            }
            Release(o);
            if (found >= 0) {
                const u64 at = R<u64>(running) + 8ull * static_cast<u32>(found);
                if (const u64 old = R<u64>(at); old != 0) {
                    W<u64>(at, 0);
                    Release(old);
                }
                std::memmove(reinterpret_cast<void*>(R<u64>(running) + 8ull * static_cast<u32>(found)),
                             reinterpret_cast<const void*>(R<u64>(running) + 8ull * static_cast<u32>(found) + 8),
                             static_cast<u32>(R<s32>(mc + offsetof(MissionCommands, running.count)) - found) * 8u - 8u);
                W<s32>(mc + offsetof(MissionCommands, running.count), R<s32>(mc + offsetof(MissionCommands, running.count)) - 1);
                PushHeld(finishing, o);
            }
            ArrayUnlock(finishing);
            ArrayUnlock(running);
        }
        for (u32 c = 0; c < R<u32>(mc + offsetof(MissionCommands, queue.count)); ++c) {
            const u64 at = R<u64>(queue) + sizeof(MissionOrder) * c + offsetof(MissionOrder, command);
            if (const u64 o = R<u64>(at); o != 0) {
                W<u64>(at, 0);
                Release(o);
            }
        }
    }
    ShrinkRaw(queue);
    ArrayUnlock(queue);
    // 2. the link records (+ 0xb0, 0xa8 bytes each) rebuilt from the link list (+ 0x98): a link whose two ends are both in one of the
    // groups (+ 0xc8, 24-byte { objects, count }) is recorded once
    CallA(At::MissionLinksResize, mc + offsetof(MissionCommands, link_records), u64{0});
    if (const u64 links = R<u64>(mc + offsetof(MissionCommands, links)); links != 0) {
        u64 cursor = 0;
        while (static_cast<u32>(CallA(At::PopEvent, R<u64>(mc + offsetof(MissionCommands, links)), reinterpret_cast<u64>(&cursor))) != 0) {
            struct alignas(8) {
                u32 name_a, name_b;
                u64 a, b;
                u8 block[sizeof(MissionLinkRecord::block)];
                u8 tail[16];
            } t{};
            CallA(At::MissionCommandCopy, reinterpret_cast<u64>(&t.a), cursor + offsetof(MissionLinkMessage, first)); // ends (counted) and the 0x80-byte block copied
            std::memcpy(t.tail, reinterpret_cast<const void*>(cursor + offsetof(MissionLinkMessage, tail)), 16);
            if (R<u64>(t.a + offsetof(NodeObject, owner_node)) != 0 && R<u64>(t.b + offsetof(NodeObject, owner_node)) != 0) {
                bool done = false;
                for (u32 g = 0; !done && g < R<u32>(mc + offsetof(MissionCommands, groups.count)); ++g) {
                    const u64 group = R<u64>(mc + offsetof(MissionCommands, groups)) + sizeof(GameArray) * g;
                    for (u32 k = 0, m = R<u32>(group + offsetof(GameArray, count)); k < m; ++k) {
                        const u64 p = R<u64>(R<u64>(group) + 8ull * k);
                        if (p != t.a && p != t.b) {
                            continue;
                        }
                        // append a record (+ 0xb0: data, count + 0xb8, capacity + 0xbc, allocator + 0xc0; growth cap 0x6186)
                        const u32 index = R<u32>(mc + offsetof(MissionCommands, link_records.count));
                        const u32 count = index + 1;
                        W<u32>(mc + offsetof(MissionCommands, link_records.count), count);
                        if (count > R<u32>(mc + offsetof(MissionCommands, link_records.capacity))) {
                            u32 grow = (count >> 1) + 1;
                            grow = grow < 0x6186 ? grow : 0x6186;
                            u32 capacity = grow + count;
                            capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
                            W<u32>(mc + offsetof(MissionCommands, link_records.capacity), capacity);
                            const u64 old = R<u64>(mc + offsetof(MissionCommands, link_records));
                            u64 fresh;
                            if (old != 0) {
                                const u64 a = AllocatorOf(old);
                                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(
                                    a, old, u64{capacity * u32{sizeof(MissionLinkRecord)}}, 8, 1);
                            } else {
                                const u64 a = AllocatorAt(R<u32>(mc + offsetof(MissionCommands, link_records.allocator)));
                                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(
                                    a, u64{capacity * u32{sizeof(MissionLinkRecord)}}, 8, 1);
                            }
                            W<u64>(mc + offsetof(MissionCommands, link_records), fresh);
                        }
                        const u64 r = R<u64>(mc + offsetof(MissionCommands, link_records)) + sizeof(MissionLinkRecord) * index;
                        NameRefRaw(t.name_a);
                        W<u32>(r, t.name_a);
                        NameRefRaw(t.name_b);
                        W<u32>(r + offsetof(MissionLinkRecord, second_name), t.name_b);
                        W<u64>(r + offsetof(MissionLinkRecord, first), t.a);
                        AddRef(t.a);
                        W<u64>(r + offsetof(MissionLinkRecord, second), t.b);
                        AddRef(t.b);
                        std::memcpy(reinterpret_cast<void*>(r + offsetof(MissionLinkRecord, block)), t.block, sizeof(MissionLinkRecord::block));
                        std::memcpy(reinterpret_cast<void*>(r + offsetof(MissionLinkRecord, tail)), t.tail, 16);
                        mc_links.fetch_add(1, std::memory_order_relaxed);
                        done = true;
                        break;
                    }
                }
            }
            if (const u64 b = t.b; b != 0) {
                t.b = 0;
                Release(b);
            }
            if (const u64 a = t.a; a != 0) {
                t.a = 0;
                Release(a);
            }
            NameUnref(t.name_b);
            NameUnref(t.name_a);
        }
        if (cursor != 0) {
            const u64 c = cursor;
            cursor = 0;
            Release(c);
        }
    }
    // 3. the groups cleared (ReleaseExtra each) and their array emptied
    for (u32 g = 0; g < R<u32>(mc + offsetof(MissionCommands, groups.count)); ++g) {
        CallA(At::ReleaseExtra, R<u64>(mc + offsetof(MissionCommands, groups)) + sizeof(GameArray) * g);
    }
    ShrinkToNothing(mc + offsetof(MissionCommands, groups));
    CallA(At::MissionCommandsFinish, mc);
    // 4. the light blend
    LightBlend(mc);
    // 5. finishing commands step (vtable + 0x48, from the back) and are let go
    CallA(At::MissionRunningStep, finishing);
    for (s64 k = R<s32>(mc + offsetof(MissionCommands, finishing.count)); k >= 1; --k) {
        VcallVoid(R<u64>(R<u64>(finishing) + 8ull * static_cast<u64>(k - 1)), offsetof(MissionCommandFunctions, step));
        mc_ticks.fetch_add(1, std::memory_order_relaxed);
    }
    ArrayUnlock(finishing);
    for (u32 k = 0; k < R<u32>(mc + offsetof(MissionCommands, finishing.count)); ++k) {
        const u64 at = R<u64>(finishing) + 8ull * k;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    ShrinkRaw(finishing);
    // 6. running commands: finished ones leave, the others step unless paused (+ 0x40)
    CallA(At::MissionRunningStep, running);
    SweepList(running, [](u64 e) {
        if (R<u32>(e + offsetof(MissionCommand, paused)) == 0) {
            VcallVoid(e, offsetof(MissionCommandFunctions, step));
            mc_ticks.fetch_add(1, std::memory_order_relaxed);
        }
    });
    ArrayUnlock(running);
    // 7. the third list (+ 0x1b0): finished ones leave, the others step outside its lock
    const u64 third = mc + offsetof(MissionCommands, stepped_unlocked);
    CallA(At::MissionThirdSweep, third);
    SweepList(third, [third](u64 e) {
        ArrayUnlock(third);
        VcallVoid(e, offsetof(MissionCommandFunctions, step));
        mc_ticks.fetch_add(1, std::memory_order_relaxed);
        CallA(At::MissionThirdSweep, third);
    });
    ArrayUnlock(third);
    // 8. timed entries (+ 0x1f0 -> + 0x28 list) count down (+ 0x28); those at their end removed (SoundListRemoveAt)
    if (R<u64>(mc + offsetof(MissionCommands, timed_holder)) != 0) {
        SpinLock(mc + offsetof(MissionCommands, timed_lock));
        const u64 timed = R<u64>(mc + offsetof(MissionCommands, timed_holder));
        for (s32 i = R<s32>(timed + offsetof(TimedHolder, entries.count)) - 1; i >= 0; --i) {
            const u64 e = R<u64>(R<u64>(timed + offsetof(TimedHolder, entries)) + 8ull * static_cast<u32>(i));
            const s32 left = R<s32>(e + offsetof(TimedEntry, frames_left));
            W<s32>(e + offsetof(TimedEntry, frames_left), left - 1);
            if (left < 2) {
                CallA(At::SoundListRemoveAt, timed + offsetof(TimedHolder, entries), static_cast<u64>(static_cast<u32>(i)));
            }
        }
        SpinUnlock(mc + offsetof(MissionCommands, timed_lock));
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> bh_runs{0}, bh_heads{0}, bh_cells{0}, bh_grids{0}, bh_probes{0}, bh_stamps{0};

float Fsin(float x, u32 quarter) { // the C library's _FSin: quarter 0 = sin, 1 = cos
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u64, u64)>(Global(At::LibQuarterSine))(x, quarter, 0);
}
float Gf(u64 address) {
    return R<float>(Global(address));
}
/// A grid cell (0x40 bytes): + 0 index, + 4 distance, + 0x10 direction, + 0x20 touched, + 0x24 far enough, + 0x30 weight.
void Stamp(u64 head, u64 cell, float dist) {
    if (!(dist >= R<float>(cell + offsetof(SightCell, distance)))) {
        W<float>(cell + offsetof(SightCell, distance), dist);
        W<u32>(cell + offsetof(SightCell, touched), 1);
        W<u32>(cell + offsetof(SightCell, far_enough), dist >= R<float>(head + offsetof(BirdSight, far_distance)) ? 1u : 0u);
    }
}
/// One head's grid (head = object + 0x4e8, state = head + 0x160).
void BirdHead(u64 head) {
    const u64 state = R<u64>(head + offsetof(BirdSight, source));
    u32 box[8];
    std::memcpy(box, reinterpret_cast<const void*>(head + offsetof(BirdSight, sweep_box)), sizeof(BirdSight::sweep_box));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64, float, float)>(Global(At::BirdSightTest))(
        state, reinterpret_cast<u64>(box), R<u64>(head + offsetof(BirdSight, sweep)), 0, 0x6000000, state + offsetof(SightSource, sweep_nodes[0]), state + offsetof(SightSource, sweep_results[0]), R<float>(state + offsetof(SightSource, sweep_limits[0])),
        R<float>(state + offsetof(SightSource, sweep_limits[1])));
    u8 pose[32];
    std::memcpy(pose, reinterpret_cast<const void*>(state), sizeof(Float4) * 2);
    const u32 f24 = R<u32>(state + offsetof(SightSource, across_angle)), across = R<u32>(state + offsetof(SightSource, cells_across)), down = R<u32>(state + offsetof(SightSource, cells_down)), f20 = R<u32>(state + offsetof(SightSource, down_angle));
    // 1. the cell block (re)made when the grid size changed
    if (const u64 old = R<u64>(head + offsetof(BirdSight, cells)); old == 0 || R<u32>(head + offsetof(BirdSight, cells_down)) != down || R<u32>(head + offsetof(BirdSight, cells_across)) != across) {
        if (old != 0) {
            CallA(At::DeleteArray, old); // delete[]
            W<u64>(head + offsetof(BirdSight, cells), 0);
        }
        const u64 tcb = GuestTcb();
        const u64 fallback = R<u64>(Global(At::Allocators));
        u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
        if (saved == 0) {
            saved = fallback;
            W<u64>(ThreadAllocatorPlace(tcb), fallback);
        }
        const u32 n = down * across;
        W<u64>(ThreadAllocatorPlace(tcb), fallback);
        const u64 cells = CallA(At::NewArray, u64{n} * sizeof(SightCell)); // new[] from the default allocator
        for (u32 i = 0; i < n; ++i) {
            const u64 c = cells + sizeof(SightCell) * i;
            W<u64>(c, 0);
            std::memset(reinterpret_cast<void*>(c + offsetof(SightCell, direction)), 0, sizeof(Float4) * 2);
            W<u32>(c + offsetof(SightCell, weight), 0);
        }
        W<u64>(head + offsetof(BirdSight, cells), cells);
        W<u64>(ThreadAllocatorPlace(tcb), saved);
        float fa, fd;
        std::memcpy(&fa, &f24, 4);
        std::memcpy(&fd, &f20, 4);
        const float half = Gf(At::Number0_5_2);
        W<u32>(head + offsetof(BirdSight, cells_down), down);
        W<u32>(head + offsetof(BirdSight, cells_across), across);
        W<u32>(head + offsetof(BirdSight, down_angle), f20);
        W<u32>(head + offsetof(BirdSight, across_angle), f24);
        W<u32>(head + offsetof(BirdSight, reach), R<u32>(state + offsetof(SightSource, reach)));
        W<float>(head + offsetof(BirdSight, cell_across_angle), fa / static_cast<float>(static_cast<s64>(across)));
        W<float>(head + offsetof(BirdSight, cell_down_angle), fd / static_cast<float>(static_cast<s64>(down)));
        W<float>(head + offsetof(BirdSight, half_across_angle), fa * half);
        W<float>(head + offsetof(BirdSight, half_down_angle), fd * half);
        W<u32>(head + offsetof(BirdSight, cell_count), n);
        bh_grids.fetch_add(1, std::memory_order_relaxed);
    }
    // 2. the pose and its rotation matrix (the quaternion's vector part negated)
    std::memcpy(reinterpret_cast<void*>(head + offsetof(BirdSight, pose_position)), pose, sizeof(Float4) * 2);
    const u32 sign = R<u32>(Global(At::SystemSignMask));
    alignas(16) u32 q[4] = {R<u32>(head + offsetof(BirdSight, pose_rotation)) ^ sign, R<u32>(head + offsetof(BirdSight, pose_rotation[1])) ^ sign, R<u32>(head + offsetof(BirdSight, pose_rotation[2])) ^ sign, R<u32>(head + offsetof(BirdSight, pose_rotation[3]))};
    alignas(16) u8 matrix[64];
    CallA(At::TurnByRotation, reinterpret_cast<u64>(matrix), reinterpret_cast<u64>(q));
    std::memcpy(reinterpret_cast<void*>(head + offsetof(BirdSight, matrix)), matrix, 64);
    // 3. every cell from the animation's samples: distance, touched, far enough, and its direction on the sphere
    const u32 count = R<u32>(head + offsetof(BirdSight, cells_down)) * R<u32>(head + offsetof(BirdSight, cells_across));
    bh_cells.fetch_add(count, std::memory_order_relaxed);
    if (count != 0) {
        const u64 samples = R<u64>(state + offsetof(SightSource, samples));
        const float half = Gf(At::Number0_5_2), scale = Gf(At::Number0_0174533);
        const float b0 = half * R<float>(head + offsetof(BirdSight, cell_down_angle)) - R<float>(head + offsetof(BirdSight, half_down_angle));
        const float a0 = half * R<float>(head + offsetof(BirdSight, cell_across_angle)) - R<float>(head + offsetof(BirdSight, half_across_angle));
        for (u32 i = 0; i < count; ++i) {
            const u64 c = R<u64>(head + offsetof(BirdSight, cells)) + sizeof(SightCell) * i;
            W<u32>(c, i);
            W<u32>(c + offsetof(SightCell, distance), R<u32>(samples + sizeof(SightSample) * i + offsetof(SightSample, distance)));
            W<u32>(c + offsetof(SightCell, touched), R<u32>(samples + sizeof(SightSample) * i + offsetof(SightSample, touched)));
            W<u32>(c + offsetof(SightCell, far_enough), R<float>(c + offsetof(SightCell, distance)) >= R<float>(head + offsetof(BirdSight, far_distance)) ? 1u : 0u);
            W<u32>(c + offsetof(SightCell, marks[0]), 0);
            W<u32>(c + offsetof(SightCell, marks[1]), 0);
            const u32 w = R<u32>(head + offsetof(BirdSight, cells_down));
            const u32 row = i / w, col = i % w;
            const float a = (static_cast<float>(static_cast<s64>(row)) * R<float>(head + offsetof(BirdSight, cell_across_angle)) + a0) * scale;
            const float b = (static_cast<float>(static_cast<s64>(col)) * R<float>(head + offsetof(BirdSight, cell_down_angle)) + b0) * scale;
            const float sa = Fsin(a, 0), cb = Fsin(b, 1);
            W<float>(c + offsetof(SightCell, direction), cb * sa);
            W<float>(c + offsetof(SightCell, direction[1]), Fsin(b, 0));
            const float ca = Fsin(a, 1);
            W<float>(c + offsetof(SightCell, direction[2]), Fsin(b, 1) * ca);
        }
    }
    // 4. weights: 20 for far cells, 15 for near, 5 less when touched, 2 less per near or touched neighbour (the engine's neighbour tests)
    const s32 total = static_cast<s32>(R<u32>(head + offsetof(BirdSight, cells_down)) * R<u32>(head + offsetof(BirdSight, cells_across)));
    for (s32 ci = 0; ci != total; ++ci) {
        const u64 data = R<u64>(head + offsetof(BirdSight, cells));
        const u64 c = data + sizeof(SightCell) * static_cast<u32>(ci);
        const s32 base = (R<u32>(c + offsetof(SightCell, far_enough)) == 1 ? 20 : 15) - (R<u32>(c + offsetof(SightCell, touched)) != 0 ? 5 : 0);
        W<s32>(c + offsetof(SightCell, weight), base);
        const s32 idx = R<s32>(c);
        const s32 w = R<s32>(head + offsetof(BirdSight, cells_down));
        s32 near = 0;
        const auto score = [&](s64 at) {
            const u64 e = R<u64>(head + offsetof(BirdSight, cells)) + static_cast<u64>(at) * sizeof(SightCell);
            near += (R<u32>(e + offsetof(SightCell, far_enough)) == 0 ? 1 : 0) + (R<u32>(e + offsetof(SightCell, touched)) == 1 ? 1 : 0);
        };
        if (idx >= 0) {
            const s32 n = R<s32>(head + offsetof(BirdSight, cells_across)) * w;
            if (idx < n) {
                const s32 row = idx / w;
                const s64 prev = static_cast<s64>(idx - 1), sw = w, sn = n;
                for (s64 k = 0; k < 3; ++k) {
                    if ((idx - 1 + static_cast<s32>(k)) / w != row) {
                        continue;
                    }
                    const s64 up = prev - sw + k, mid = prev + k, down_at = sw + prev + k;
                    if (up < sn && static_cast<u32>(w + 1) != static_cast<u32>(k) && up >= 0) {
                        score(up);
                    }
                    if (mid < sn && k != 1 && mid >= 0) {
                        score(mid);
                    }
                    if (down_at < sn && static_cast<u32>(w + static_cast<s32>(k) - 1) != 0 && down_at >= 0) {
                        score(down_at);
                    }
                }
            }
        }
        W<s32>(c + offsetof(SightCell, weight), base - 2 * near);
    }
    W<u32>(head + offsetof(BirdSight, weights_ready), 1);
    // 5. contact probes (+ 0x9c0, 0x30 bytes: centre + 0x10, + 0x1c, radius + 0x20) stamp their distance into the cell they point at and
    // its row / column neighbours
    const u32 probes = R<u32>(head + offsetof(BirdSight, probes.count));
    const s32 w = R<s32>(head + offsetof(BirdSight, cells_down));
    const float k00 = Gf(At::BirdSightNumberFirst), k04 = Gf(At::BirdSightNumberSecond), k08 = Gf(At::BirdSightNumberThird), k0c = Gf(At::BirdSightNumberFourth);
    alignas(16) float zero4[4];
    std::memcpy(zero4, reinterpret_cast<const void*>(Global(At::BirdSightZero)), 16);
    for (u32 p = 0; p < probes; ++p) {
        bh_probes.fetch_add(1, std::memory_order_relaxed);
        const u64 e = R<u64>(head + offsetof(BirdSight, probes)) + sizeof(SightProbe) * p;
        const float dx = R<float>(e + offsetof(SightProbe, centre)) - R<float>(head + offsetof(BirdSight, pose_position));
        const float dy = R<float>(e + offsetof(SightProbe, centre[1])) - R<float>(head + offsetof(BirdSight, pose_position[1]));
        const float dz = R<float>(e + offsetof(SightProbe, centre[2])) - R<float>(head + offsetof(BirdSight, pose_position[2]));
        const float len2 = (dy * dy + dx * dx) + dz * dz;
        float len = 0.f;
        if (len2 != 0.f) {
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
            len = (r * r * len2 + Gf(At::NumberMinus3_5)) * (r * Gf(At::NumberMinus0_5_5) * len2);
        }
        // the length vector with the engine's small-value guards (lane 0 by a compare mask, lanes 1-3 by unordered-low tests)
        const float d0 = len < k00 ? zero4[0] : len;
        const float d1 = !(len >= k04) ? zero4[1] : len;
        const float d2 = !(len >= k08) ? zero4[2] : len;
        const float d3 = !(len >= k0c) ? zero4[3] : len;
        const __m128 d = _mm_setr_ps(d0, d1, d2, d3);
        const __m128 rcp = _mm_rcp_ps(d);
        const __m128 one = _mm_loadu_ps(reinterpret_cast<const float*>(Global(At::FourOf1)));
        const __m128 inv = _mm_add_ps(rcp, _mm_mul_ps(rcp, _mm_sub_ps(one, _mm_mul_ps(d, rcp))));
        alignas(16) float unit[4];
        _mm_store_ps(unit, _mm_mul_ps(_mm_setr_ps(dx, dy, dz, R<float>(e + offsetof(SightProbe, centre[3]))), inv));
        const float sub = len - R<float>(e + offsetof(SightProbe, radius));
        const float dist = 0.f > sub ? 0.f : sub;
        if (dist >= R<float>(head + offsetof(BirdSight, reach))) {
            continue;
        }
        const float nx = !(len >= k00) ? 0.f : unit[0];
        const float ny = !(len >= k04) ? 0.f : unit[1];
        const float nz = !(len >= k08) ? 0.f : unit[2];
        const auto m = [&](u32 k) { return R<float>(ItemAt<float>(head + offsetof(BirdSight, matrix), k)); };
        const float a = (ny * m(4) + nx * m(0)) + nz * m(8);
        const float b = (ny * m(5) + nx * m(1)) + nz * m(9);
        const float cc = (ny * m(6) + nx * m(2)) + nz * m(10);
        const float l2 = (b * b + a * a) + cc * cc;
        float k = 0.f;
        if (l2 + Gf(At::NumberMinus1EMinus10_2) > 0.f) {
            const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(l2)));
            k = (r * r * l2 + Gf(At::NumberMinus3_5)) * (r * Gf(At::NumberMinus0_5_5));
        }
        alignas(16) float dir[4] = {k * a, k * b, k * cc, 1.f};
        const s32 cell = static_cast<s32>(CallA(At::BirdCellOf, head, reinterpret_cast<u64>(dir), u64{1}));
        if (cell < 0) {
            continue;
        }
        bh_stamps.fetch_add(1, std::memory_order_relaxed);
        const u64 cells = R<u64>(head + offsetof(BirdSight, cells));
        const auto angles = [&](float x, float y, float z, float* out) {
            alignas(16) float rot[4];
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float, float, float, float, float, float)>(Global(At::RotationBetween))(
                reinterpret_cast<u64>(rot), Gf(At::BirdForwardX), Gf(At::BirdForwardY), Gf(At::BirdForwardZ), x, y, z);
            CallA(At::EulerFromQuaternion, reinterpret_cast<u64>(out), reinterpret_cast<u64>(rot));
        };
        alignas(16) float hit[4], at[4];
        angles(nx, ny, nz, hit);
        const u64 cp = cells + sizeof(SightCell) * static_cast<u32>(cell);
        angles(R<float>(cp + offsetof(SightCell, direction)), R<float>(cp + offsetof(SightCell, direction[1])), R<float>(cp + offsetof(SightCell, direction[2])), at);
        s32 vert = hit[1] > at[1] ? 1 : -1;
        s32 horiz = hit[0] > at[0] ? -1 : 1;
        const s32 row = cell / w;
        const s32 row2 = (horiz + cell) / w;
        if (row != row2) {
            horiz = 0;
        }
        vert *= w;
        const auto at_cell = [&](s32 i) { return R<u64>(head + offsetof(BirdSight, cells)) + sizeof(SightCell) * static_cast<u32>(i); };
        if (cell != 0 && cell < R<s32>(head + offsetof(BirdSight, cell_count))) {
            Stamp(head, at_cell(cell), dist);
        }
        vert += cell;
        const s32 side = cell + horiz;
        if (row == row2 && side >= 0 && side < R<s32>(head + offsetof(BirdSight, cell_count))) {
            Stamp(head, at_cell(side), dist);
        }
        if (side != vert && vert >= 0 && vert < R<s32>(head + offsetof(BirdSight, cell_count))) {
            Stamp(head, at_cell(vert), dist);
        }
        const s32 corner = horiz + vert;
        if (row == row2 && corner >= 0 && corner < R<s32>(head + offsetof(BirdSight, cell_count))) {
            Stamp(head, at_cell(corner), dist);
        }
    }
    // 6. finish: BirdStepFinish, four jobs (BirdPartJob, part 1-4) plus our BirdWatcherAdd calls, then wait until all five are done
    CallA(At::BirdStepFinish, head);
    s32 done = 0;
    for (u32 part = 1; part <= 4; ++part) {
        Job(Global(At::BirdPartJob), 0, At::BirdPartJobFunctions, [&](u64 job) {
            W<u64>(job + offsetof(JobRecord, payload), head);
            W<u32>(job + offsetof(JobRecord, payload[1]), part);
            W<u64>(job + offsetof(JobRecord, payload[2]), reinterpret_cast<u64>(&done));
        });
    }
    if (const s32 n = R<s32>(head + offsetof(BirdSight, watchers.count)); n > 0) {
        const u64 target = R<u64>(head + offsetof(BirdSight, watched)) + offsetof(SightTarget, target);
        for (s32 i = 0; i < n; ++i) {
            CallA(At::BirdWatcherAdd, head, R<u64>(head + offsetof(BirdSight, watchers)) + sizeof(BirdWatcher) * static_cast<u32>(i), u64{0}, target);
        }
    }
    std::atomic_ref<s32> finished(done);
    finished.fetch_add(1);
    for (u32 tries = 0; finished.load() != 5;) {
        Backoff(tries);
    }
    W<u64>(head + offsetof(BirdSight, source), 0);
    W<u64>(head + offsetof(BirdSight, sweep), 0);
}
} // namespace

u64 PS4_SYSV_ABI BirdHeadPostAnimTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    bh_runs.fetch_add(1, std::memory_order_relaxed);
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } all{0, 0, 0, 0, 0};
    if (const u64 a = R<u64>(ThreadAllocatorPlace()); a != 0) {
        all.allocator = R<u32>(a + offsetof(HeapAllocator, table_index));
    }
    CallA(At::LiveObjectsOfClass, R<u64>(Global(At::ShapeComponentClass)), reinterpret_cast<u64>(&all));
    for (u32 i = 0; i < all.count; ++i) {
        const u64 o = R<u64>(all.data + 8ull * i);
        const u64 body = R<u64>(o + offsetof(BirdHeadOwner, owner_node));
        if (body == 0 || (R<u8>(body + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        const u64 head = R<u64>(o + offsetof(BirdHeadOwner, sight));
        if (head == 0 || R<u64>(head + offsetof(BirdSight, source)) == 0 || R<u64>(head + offsetof(BirdSight, sweep)) == 0) {
            continue;
        }
        bh_heads.fetch_add(1, std::memory_order_relaxed);
        BirdHead(head);
    }
    FreeBlock(all.data);
    return 1ull << 63;
}

namespace {
std::atomic<u64> dm_runs{0}, dm_idle{0}, dm_demos{0}, dm_links{0}, dm_unlinks{0}, dm_missing_names{0}, dm_switches{0};
} // namespace

u64 PS4_SYSV_ABI DemoManagerTick(u64 dm, u64, u64, u64, u64, u64, u64, u64) {
    dm_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the demo lists settled (new + 0xa0, dropped + 0xa8, live + 0xb0; link + 0x238; live array + 0xb8 under its lock + 0xcc)
    CallA(At::DemoListsSettle, dm + offsetof(DemoManager, demos.objects));
    Settle(dm, ListSet{offsetof(DemoManager, demos.fresh), offsetof(DemoManager, demos.dropped), offsetof(DemoManager, demos.live), offsetof(DemoManager, demos.objects), offsetof(DemoManager, demos.fresh_lock), offsetof(Demo, next)}, [](u64 node) { Release(node); }, [](u64) {});
    W<u32>(dm + offsetof(DemoManager, demos.live_count), R<u32>(dm + offsetof(DemoManager, demos.objects.count)));
    ArrayUnlock(dm + offsetof(DemoManager, demos.objects));
    // time stopped and not forced (+ 0x2e94 bit 4): nothing more this frame
    if (!Differs(0.f, FrameTime()) && (R<u8>(dm + offsetof(DemoManager, run_bits)) & 0x10) == 0) {
        dm_idle.fetch_add(1, std::memory_order_relaxed);
        return 1ull << 63;
    }
    CallA(At::DemoManagerFinish, dm);
    // 2. the linked actors (+ 0xd8 array; each holds a counted link + 0x80 to the live object named + 0x24 of class [NamedClass])
    for (u32 i = 0; i < R<u32>(dm + offsetof(DemoManager, linked_actors.count)); ++i) {
        const u64 e = R<u64>(R<u64>(dm + offsetof(DemoManager, linked_actors)) + 8ull * i);
        const u64 slot = e + offsetof(LinkedActor, object);
        if (const u64 cur = R<u64>(slot); cur != 0) {
            if ((R<u8>(cur + offsetof(SceneNode, state_flags)) & 1) == 0) { // gone: the link dropped
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(0));
                dm_unlinks.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        const u64 o = NamedOfClass(R<u32>(e + offsetof(LinkedActor, object_name)), At::NamedClass);
        if (o == 0 || (R<u8>(o + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(slot)).exchange(o);
        if (o != old) {
            AddRef(o);
            Release(old);
            dm_links.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // 3. the name slots of + 0xf0 cleared, its array emptied
    for (u32 i = 0; i < R<u32>(dm + offsetof(DemoManager, named_slots.count)); ++i) {
        const u64 e = R<u64>(R<u64>(dm + offsetof(DemoManager, named_slots)) + 8ull * i);
        if (R<u32>(e + offsetof(NamedSlot, name)) != 0) {
            NameSet(e + offsetof(NamedSlot, name), 0);
        }
    }
    ShrinkRaw(dm + offsetof(DemoManager, named_slots));
    // 4. the sequence player (+ 0xdc8) reset and fed every entry of the list at + 0x2e70
    CallA(At::ResetAnimationAreaB, dm + offsetof(DemoManager, sequence_player), u64{0});
    if (const u64 list = R<u64>(dm + offsetof(DemoManager, player_entries)); list != 0) {
        u64 cursor = 0;
        while (static_cast<u32>(CallA(At::PopEvent, R<u64>(dm + offsetof(DemoManager, player_entries)), reinterpret_cast<u64>(&cursor))) != 0) {
            CallA(At::NamesPushBack, dm + offsetof(DemoManager, sequence_player), cursor + offsetof(DemoPlayerEntry, name));
        }
        if (cursor != 0) {
            const u64 c = cursor;
            cursor = 0;
            Release(c);
        }
    }
    // 5. watched objects (+ 0x550, 0x18 bytes, counted object + 8) that are gone leave, from the back
    for (s32 i = R<s32>(dm + offsetof(DemoManager, watched_objects.count)) - 1; i >= 0; --i) {
        const u64 entry = R<u64>(dm + offsetof(DemoManager, watched_objects)) + sizeof(WatchedObject) * static_cast<u32>(i);
        const u64 o = R<u64>(entry + offsetof(WatchedObject, object));
        if (o != 0 && (R<u8>(o + offsetof(SceneNode, state_flags)) & 1) != 0) {
            continue;
        }
        if (o != 0) {
            W<u64>(entry + offsetof(WatchedObject, object), 0);
            Release(o);
        }
        const u64 at = R<u64>(dm + offsetof(DemoManager, watched_objects)) + sizeof(WatchedObject) * static_cast<u32>(i);
        std::memmove(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(at + sizeof(WatchedObject)),
                     static_cast<u32>((R<s32>(dm + offsetof(DemoManager, watched_objects.count)) - i - 1) * static_cast<s32>(sizeof(WatchedObject))));
        W<s32>(dm + offsetof(DemoManager, watched_objects.count), R<s32>(dm + offsetof(DemoManager, watched_objects.count)) - 1);
    }
    // 6. the 128 hash buckets of resource names (+ 0x138, chain + 0x18, text + 0): names with no live object of class [NamedClass]
    // are collected and handed to DemoNamesAdd (+ 0x130)
    {
        const u32 allocator = ThreadAllocatorIndex();
        u64 ids = 0;
        u32 count = 0, capacity = 0;
        for (u32 b = 0; b < 0x80; ++b) {
            for (u64 node = R<u64>(dm + offsetof(DemoManager, name_buckets) + 8ull * b); node != 0; node = R<u64>(node + offsetof(HashNode, next))) {
                const u64 text = R<u64>(node);
                u32 id = 0;
                if (text != 0 && R<u8>(text) != 0) {
                    const u32 hash = static_cast<u32>(CallA(At::NameHash, text));
                    const u64 length = CallA(At::Strlen, text);
                    id = static_cast<u32>(CallA(At::NameId, text, u64{hash}, length, u64{0}));
                }
                if (NamedOfClass(id, At::NamedClass) == 0) {
                    const u32 index = count++;
                    if (count > capacity) {
                        u32 step = (count >> 1) + 1;
                        step = step < 0x100000 ? step : 0x100000;
                        capacity = step + count;
                        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
                        if (ids != 0) {
                            const u64 a = AllocatorOf(ids);
                            ids = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, resize)))(a, ids, u64{capacity * 4u},
                                                                                                                4, 1);
                        } else {
                            const u64 a = AllocatorAt(allocator);
                            ids = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(a, offsetof(AllocatorFunctions, allocate)))(a, u64{capacity * 4u}, 4, 1);
                        }
                    }
                    NameRefRaw(id);
                    W<u32>(ids + 4ull * index, id);
                }
                NameUnref(id);
            }
        }
        dm_missing_names.fetch_add(count, std::memory_order_relaxed);
        for (u32 k = 0; k < count; ++k) {
            CallA(At::DemoNamesAdd, dm + offsetof(DemoManager, resource_names), reinterpret_cast<u64>(NameTextOf(R<u32>(ids + 4ull * k))));
        }
        for (u32 k = 0; k < count; ++k) {
            if (const u32 id = R<u32>(ids + 4ull * k); id != 0) {
                NameUnref(id);
                W<u32>(ids + 4ull * k, 0);
            }
        }
        FreeBlock(ids);
    }
    // 7. whether every live demo lets the world go on (0 when one is playing a cut that holds the player)
    u32 free_run = 1;
    if ((R<u8>(dm + offsetof(DemoManager, pause_bits)) & 1) == 0) {
        const u32 demos = R<u32>(dm + offsetof(DemoManager, demos.objects.count));
        for (u32 k = 0; k < demos; ++k) {
            const u64 d = R<u64>(R<u64>(dm + offsetof(DemoManager, demos.objects)) + 8ull * k);
            dm_demos.fetch_add(1, std::memory_order_relaxed);
            if (R<u32>(d + offsetof(Demo, wants_tick)) == 0) {
                continue;
            }
            W<u32>(d + offsetof(Demo, tick_state), 0);
            if ((R<u8>(d + offsetof(Demo, live_bits)) & 1) == 0 || static_cast<u32>(CallA(At::DemoReady, d, dm)) == 0) {
                continue;
            }
            const u64 cut = R<u64>(d + offsetof(Demo, cut));
            if (cut == 0 || (R<u8>(cut + offsetof(DemoCut, cut_bits)) & 1) == 0) {
                free_run = 0;
                continue;
            }
            const u32 n = R<u32>(d + offsetof(Demo, actors.count));
            const u32 player = n != 0 ? R<u32>(R<u64>(d + offsetof(Demo, manager)) + offsetof(DemoManager, player_name)) : 0;
            for (u32 j = 0; j < n; ++j) {
                if (R<u32>(R<u64>(R<u64>(d + offsetof(Demo, actors)) + 8ull * j) + offsetof(LinkedActor, object_name)) == player) {
                    free_run = 0;
                    break;
                }
            }
        }
    }
    // 8. the player's control component (class [LookAttachmentClass] on [Game] + 0x40 -> + 0x1e8) told when that changes
    const u64 holder = R<u64>(Global(At::Game)) + offsetof(GameState, player_manager);
    if (R<u32>(dm + offsetof(DemoManager, world_run_forced)) != 0) {
        free_run = 1;
    }
    bool tell = true;
    if (R<u32>(dm + offsetof(DemoManager, world_runs)) == free_run) {
        tell = false;
        if (free_run == 0) {
            if (const u64 p = R<u64>(R<u64>(holder) + offsetof(PlayerManager, player)); p != 0) {
                u32 next = 0;
                const u64 c = NextComponent(p, At::LookAttachmentClass, next);
                tell = c == 0 || R<u32>(c + offsetof(PlayerController, active)) != 0;
            }
        }
    }
    if (tell) {
        if (const u64 p = R<u64>(R<u64>(holder) + offsetof(PlayerManager, player)); p != 0) {
            u32 next = 0;
            if (const u64 c = NextComponent(p, At::LookAttachmentClass, next); c != 0) {
                W<u32>(c + offsetof(PlayerController, active), free_run);
                W<u32>(dm + offsetof(DemoManager, world_runs), free_run);
                dm_switches.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    W<u32>(dm + offsetof(DemoManager, last_watched_count), R<u32>(dm + offsetof(DemoManager, watched_objects.count)));
    W<u32>(dm + offsetof(DemoManager, run_count), R<u32>(dm + offsetof(DemoManager, run_count)) + 1);
    return 1ull << 63;
}

namespace {
std::atomic<u64> nv_runs{0}, nv_requests{0}, nv_no_id{0}, nv_curve{0}, nv_nodes{0}, nv_found{0}, nv_steps{0}, nv_boxes{0}, nv_child{0};

/// An entry appended to an engine array (data, count + 8, capacity + 0xc, allocator + 0x10) with this code's growth (count / 2 + 1, at
/// most `step_cap`) and the block owner from the header's upper half; the new entry's address.
u64 AppendRaw(u64 a, u32 size, u32 step_cap, u64 align) {
    const u32 index = R<u32>(a + offsetof(GameArray, count));
    const u32 count = index + 1;
    W<u32>(a + offsetof(GameArray, count), count);
    if (count > R<u32>(a + offsetof(GameArray, capacity))) {
        u32 step = (count >> 1) + 1;
        step = step < step_cap ? step : step_cap;
        u32 capacity = step + count;
        capacity = capacity < 0x1fffffff ? capacity : 0x1fffffff;
        W<u32>(a + offsetof(GameArray, capacity), capacity);
        const u64 data = R<u64>(a);
        u64 fresh;
        if (data == 0) {
            const u64 owner = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, u64{capacity * size}, align, 1);
        } else {
            const u64 owner = AllocatorAt(AllocatorIndexOf(data));
            fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, u64{capacity * size},
                                                                                                    align, 1);
        }
        W<u64>(a, fresh);
    }
    return R<u64>(a) + u64{size} * index;
}
/// The unit vector scale this code uses: rsqrt with one Newton step when |v|^2 + epsilon > 0, else 0 (|v|^2 summed y, x, then z).
float UnitScale(const float* v) {
    const float len2 = (v[1] * v[1] + v[0] * v[0]) + v[2] * v[2];
    if (!(len2 + Gf(At::NumberMinus1EMinus10_4) > 0.f)) {
        return 0.f;
    }
    const float r = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(len2)));
    return (r * r * len2 + Gf(At::NumberMinus3_8)) * (r * Gf(At::NumberMinus0_5_8));
}
/// A rotation from two axes (each normalised) and their third (their cross product), as a 4x4 the engine's QuaternionFromMatrix turns into a
/// quaternion (16 bytes at `out`). `aw` / `bw` are the raw fourth words of the two axis rows.
void AxesToQuat(u64 out, const float* a_in, u32 aw, const float* b_in, u32 bw) {
    const float ka = UnitScale(a_in);
    const float a[3] = {ka * a_in[0], ka * a_in[1], ka * a_in[2]};
    const float kb = UnitScale(b_in);
    const float b[3] = {kb * b_in[0], kb * b_in[1], kb * b_in[2]};
    alignas(16) u32 m[16];
    const float c[3] = {b[2] * a[1] - b[1] * a[2], b[0] * a[2] - b[2] * a[0], b[1] * a[0] - b[0] * a[1]};
    std::memcpy(&m[0], c, 12);
    m[3] = 0;
    std::memcpy(&m[4], a, 12);
    m[7] = aw;
    std::memcpy(&m[8], b, 12);
    m[11] = bw;
    std::memcpy(&m[12], reinterpret_cast<const void*>(Global(At::AxesLastRow)), 16);
    CallA(At::QuaternionFromMatrix, out, reinterpret_cast<u64>(m));
}
/// A navigation request's result fields reset to the engine's defaults (+ 0x60 .. + 0x11f).
void ResetRequest(u64 r) {
    W<u8>(r + offsetof(PointQuery, found), 0);
    std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, position)), reinterpret_cast<const void*>(Global(At::ResetRotationDefault)), sizeof(Float4) * 2);
    std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, second_axis)), reinterpret_cast<const void*>(Global(At::ResetAxisDefault)), 16);
    W<u32>(r + offsetof(PointQuery, place_words[0]), 0);
    W<u32>(r + offsetof(PointQuery, place_words[1]), 0);
    W<u32>(r + offsetof(PointQuery, place_words[2]), 0);
    W<u8>(r + offsetof(PointQuery, second_found), 0);
    std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, second_position)), reinterpret_cast<const void*>(Global(At::ResetRotationDefault)), sizeof(Float4) * 2);
    std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, second_place_second_axis)), reinterpret_cast<const void*>(Global(At::ResetAxisDefault)), 16);
    W<u32>(r + offsetof(PointQuery, second_place_words[0]), 0);
    W<u32>(r + offsetof(PointQuery, second_place_words[1]), 0);
    W<u32>(r + offsetof(PointQuery, second_place_words[2]), 0);
    std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, move)), reinterpret_cast<const void*>(Global(At::ResetRotationDefault)), sizeof(Float4) * 2);
    W<u8>(r + offsetof(PointQuery, from_curve), 0);
}
/// A request for a point of the area's navigation points (manager + 0x110: points + 0x10, links + 0x28, nodes + 0x58 of 0x80 bytes).
void PointRequest(u64 mgr, u64 r) {
    ResetRequest(r);
    const u64 m = R<u64>(mgr + offsetof(NaviPointManager, area));
    CallA(At::RayEntryFirstCallback, m + offsetof(NaviPointArea, points));
    CallA(At::SharedEntryCallback, m + offsetof(NaviPointArea, links));
    CallA(At::RayEntryLastCallback, m + offsetof(NaviPointArea, nodes));
    const u64 area = R<u64>(mgr + offsetof(NaviPointManager, area));
    const s32 want = R<s32>(r + offsetof(PointQuery, wanted_point));
    nv_nodes.fetch_add(R<u32>(area + offsetof(NaviPointArea, nodes.count)), std::memory_order_relaxed);
    for (u32 i = 0, n = R<u32>(area + offsetof(NaviPointArea, nodes.count)); i < n; ++i) {
        const u64 e = R<u64>(area + offsetof(NaviPointArea, nodes)) + sizeof(NaviNode) * i;
        if (want != R<s32>(e + offsetof(NaviNode, point))) {
            continue;
        }
        nv_found.fetch_add(1, std::memory_order_relaxed);
        const u64 p = R<u64>(area + offsetof(NaviPointArea, points)) + sizeof(NaviPoint) * static_cast<u64>(static_cast<s64>(want));
        const float f = R<float>(e + offsetof(NaviNode, along));
        W<u8>(r + offsetof(PointQuery, found), 1);
        W<float>(r + offsetof(PointQuery, position), f * R<float>(p + offsetof(NaviPoint, direction)) + R<float>(p));
        W<float>(r + offsetof(PointQuery, position[1]), f * R<float>(p + offsetof(NaviPoint, direction[1])) + R<float>(p + offsetof(NaviPoint, position[1])));
        W<float>(r + offsetof(PointQuery, position[2]), f * R<float>(p + offsetof(NaviPoint, direction[2])) + R<float>(p + offsetof(NaviPoint, position[2])));
        W<u32>(r + offsetof(PointQuery, position[3]), R<u32>(p + offsetof(NaviPoint, position[3])));
        std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, first_axis)), reinterpret_cast<const void*>(e), sizeof(Float4) * 2);
        W<u32>(r + offsetof(PointQuery, place_words[0]), R<u32>(e + offsetof(NaviNode, place_words[0])));
        W<u32>(r + offsetof(PointQuery, place_words[1]), R<u32>(e + offsetof(NaviNode, place_words[1])));
        W<u32>(r + offsetof(PointQuery, place_words[2]), R<u32>(e + offsetof(NaviNode, last_place_word)));
        const u64 link = R<u64>(R<u64>(R<u64>(mgr + offsetof(NaviPointManager, area)) + offsetof(NaviPointArea, links)) + 8ull * static_cast<u64>(static_cast<s64>(R<s32>(e + offsetof(NaviNode, link_index)))));
        const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(r + offsetof(PointQuery, link))).exchange(link);
        if (link != old) {
            AddRef(link);
            Release(old);
        }
        W<u8>(r + offsetof(PointQuery, from_curve), R<u8>(r + offsetof(PointQuery, asks_curve)));
        break;
    }
    const u64 done = R<u64>(mgr + offsetof(NaviPointManager, area));
    ArrayUnlock(done + offsetof(NaviPointArea, points));
    ArrayUnlock(done + offsetof(NaviPointArea, links));
    ArrayUnlock(done + offsetof(NaviPointArea, nodes));
}
/// A request for a frame of the request's own curve (+ 0x128: frames + 0x30 of 0xf0 bytes): the offset from the old position, the old
/// and new frame rotations, the frame copied.
void CurveRequest(u64 r) {
    float old_pos[3] = {R<float>(r + offsetof(PointQuery, position)), R<float>(r + offsetof(PointQuery, position[1])), R<float>(r + offsetof(PointQuery, position[2]))};
    const float old_a[3] = {R<float>(r + offsetof(PointQuery, first_axis)), R<float>(r + offsetof(PointQuery, first_axis[1])), R<float>(r + offsetof(PointQuery, first_axis[2]))};
    const float old_b[3] = {R<float>(r + offsetof(PointQuery, second_axis)), R<float>(r + offsetof(PointQuery, second_axis[1])), R<float>(r + offsetof(PointQuery, second_axis[2]))};
    const u32 old_aw = R<u32>(r + offsetof(PointQuery, first_axis[3])), old_bw = R<u32>(r + offsetof(PointQuery, second_axis[3]));
    ResetRequest(r);
    const u64 curve = R<u64>(r + offsetof(PointQuery, curve));
    CallA(At::FreeItemTestItems, curve + offsetof(PointCurve, frames));
    CallA(At::SharedEntryCallback, curve + offsetof(PointCurve, parts));
    CallA(At::FreeItemTestResults, curve + offsetof(PointCurve, ends));
    const u64 frames = R<u64>(r + offsetof(PointQuery, curve));
    const s32 want = R<s32>(r + offsetof(PointQuery, wanted_point));
    for (u32 i = 0, n = R<u32>(frames + offsetof(PointCurve, frames.count)); i < n; ++i) {
        const u64 e = R<u64>(frames + offsetof(PointCurve, frames)) + sizeof(CurveFrame) * i;
        if (want != R<s32>(e + offsetof(CurveFrame, point))) {
            continue;
        }
        nv_found.fetch_add(1, std::memory_order_relaxed);
        W<float>(r + offsetof(PointQuery, move), R<float>(e) - old_pos[0]);
        W<float>(r + offsetof(PointQuery, move[1]), R<float>(e + offsetof(CurveFrame, position[1])) - old_pos[1]);
        W<float>(r + offsetof(PointQuery, move[2]), R<float>(e + offsetof(CurveFrame, position[2])) - old_pos[2]);
        W<u32>(r + offsetof(PointQuery, move[3]), R<u32>(e + offsetof(CurveFrame, position[3])));
        alignas(16) u8 unused[16];
        AxesToQuat(reinterpret_cast<u64>(unused), old_a, old_aw, old_b, old_bw); // the engine computes and drops it
        const float a[3] = {R<float>(e + offsetof(CurveFrame, first_axis)), R<float>(e + offsetof(CurveFrame, first_axis[1])), R<float>(e + offsetof(CurveFrame, first_axis[2]))};
        const float b[3] = {R<float>(e + offsetof(CurveFrame, second_axis)), R<float>(e + offsetof(CurveFrame, second_axis[1])), R<float>(e + offsetof(CurveFrame, second_axis[2]))};
        alignas(16) u8 q[16];
        AxesToQuat(reinterpret_cast<u64>(q), a, R<u32>(e + offsetof(CurveFrame, first_axis[3])), b, R<u32>(e + offsetof(CurveFrame, second_axis[3])));
        std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, turn)), q, 16);
        W<u8>(r + offsetof(PointQuery, found), 1);
        std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, position)), reinterpret_cast<const void*>(e), sizeof(Float4) * 3);
        W<u32>(r + offsetof(PointQuery, place_words[0]), R<u32>(e + offsetof(CurveFrame, place_words[0])));
        W<u32>(r + offsetof(PointQuery, place_words[1]), R<u32>(e + offsetof(CurveFrame, place_words[1])));
        W<u32>(r + offsetof(PointQuery, place_words[2]), R<u32>(e + offsetof(CurveFrame, place_words[2])));
        if (R<u32>(e + offsetof(CurveFrame, has_second)) != 0) {
            W<u8>(r + offsetof(PointQuery, second_found), R<u32>(e + offsetof(CurveFrame, second_state)) == 1 ? 1 : 0);
            std::memcpy(reinterpret_cast<void*>(r + offsetof(PointQuery, second_position)), reinterpret_cast<const void*>(e + offsetof(CurveFrame, second_place)), sizeof(Float4) * 3);
            W<u32>(r + offsetof(PointQuery, second_place_words[0]), R<u32>(e + offsetof(CurveFrame, second_place_words[0])));
            W<u32>(r + offsetof(PointQuery, second_place_words[1]), R<u32>(e + offsetof(CurveFrame, second_place_words[1])));
            W<u32>(r + offsetof(PointQuery, second_place_words[2]), R<u32>(e + offsetof(CurveFrame, second_last_place_word)));
        }
        W<u8>(r + offsetof(PointQuery, from_curve), R<u8>(r + offsetof(PointQuery, asks_curve)));
        break;
    }
    const u64 done = R<u64>(r + offsetof(PointQuery, curve));
    ArrayUnlock(done + offsetof(PointCurve, frames));
    ArrayUnlock(done + offsetof(PointCurve, parts));
    ArrayUnlock(done + offsetof(PointCurve, ends));
}
} // namespace

u64 PS4_SYSV_ABI SmallAnimalNaviPointTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64) {
    nv_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. the debug child (+ 0x188) made when + 0x184 is 1, else taken down
    const u64 child_at = mgr + offsetof(NaviPointManager, debug_child);
    if (const u64 child = R<u64>(child_at); R<u32>(mgr + offsetof(NaviPointManager, debug_wanted)) == 1) {
        if (child == 0) {
            CallA(At::HashNodeChildDrop, child_at, u64{0}, u64{0});
            W<u32>(R<u64>(child_at) + offsetof(NaviPointDebug, debug_bits), R<u32>(R<u64>(child_at) + offsetof(NaviPointDebug, debug_bits)) & ~2u);
            nv_child.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (child != 0) {
        struct alignas(8) {
            u64 owner, two;
        } walk{child, 2};
        for (u32 b = 0; b < 0x80; ++b) {
            for (u64 node = R<u64>(child + offsetof(NaviPointDebug, buckets) + 8ull * b); node != 0; node = R<u64>(node + offsetof(HashNode, next))) {
                CallA(At::HashWalkStart, reinterpret_cast<u64>(&walk), R<u64>(node), R<u64>(node + offsetof(HashNode, value)));
            }
        }
        CallA(At::NaviDebugClear, child + offsetof(NaviPointDebug, drawn_items));
        CallA(At::EmitterDetach, child);
        Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(child_at)).exchange(0));
        nv_child.fetch_add(1, std::memory_order_relaxed);
    }
    const float dt = FrameTime();
    if (0.f >= dt) {
        return 1ull << 63;
    }
    // 2. queued point requests (+ 0x138 under + 0x130): curve frames (+ 0x54 set) or navigation points
    SpinLock(mgr + offsetof(NaviPointManager, request_lock));
    for (u32 i = 0; i < R<u32>(mgr + offsetof(NaviPointManager, requests.count)); ++i) {
        const u64 r = R<u64>(R<u64>(mgr + offsetof(NaviPointManager, requests)) + 8ull * i);
        nv_requests.fetch_add(1, std::memory_order_relaxed);
        if (R<s32>(r + offsetof(PointQuery, wanted_point)) == -1) {
            nv_no_id.fetch_add(1, std::memory_order_relaxed);
        }
        if (R<u8>(r + offsetof(PointQuery, from_curve)) != 0) {
            nv_curve.fetch_add(1, std::memory_order_relaxed);
            CurveRequest(r);
        } else {
            PointRequest(mgr, r);
        }
        W<s32>(r + offsetof(PointQuery, wanted_point), -1);
        W<u8>(r + offsetof(PointQuery, answered), 1);
    }
    for (u32 i = 0; i < R<u32>(mgr + offsetof(NaviPointManager, requests.count)); ++i) {
        const u64 at = R<u64>(mgr + offsetof(NaviPointManager, requests)) + 8ull * i;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
    }
    ShrinkRaw(mgr + offsetof(NaviPointManager, requests));
    SpinUnlock(mgr + offsetof(NaviPointManager, request_lock));
    // 3. listeners (+ 0xf8) told the area (vtable + 0xa0)
    for (u32 i = 0; i < R<u32>(mgr + offsetof(NaviPointManager, listeners.count)); ++i) {
        const u64 o = R<u64>(R<u64>(mgr + offsetof(NaviPointManager, listeners)) + 8ull * i);
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(o, offsetof(NodeObjectFunctions, area_changed)))(o, R<u64>(mgr + offsetof(NaviPointManager, area)));
    }
    // 4. the animals (+ 0xb0) copied with a reference under their lock, then the active ones (+ 0x30) step (vtable + 0x48) from the back
    {
        struct alignas(8) {
            u64 data;
            u32 count, capacity, allocator, lock;
        } held{0, 0, 0, ThreadAllocatorIndex(), 0};
        CallA(At::NaviAnimalsSettle, mgr + offsetof(NaviPointManager, animals));
        for (u32 i = 0; i < R<u32>(mgr + offsetof(NaviPointManager, animals.count)); ++i) {
            const u64 o = R<u64>(R<u64>(mgr + offsetof(NaviPointManager, animals)) + 8ull * i);
            W<u64>(AppendRaw(reinterpret_cast<u64>(&held), 8, 0x80000, 8), o);
            AddRef(o);
        }
        ArrayUnlock(mgr + offsetof(NaviPointManager, animals));
        for (s64 k = held.count; k >= 1; --k) {
            const u64 o = R<u64>(held.data + 8ull * static_cast<u64>(k - 1));
            if (R<u32>(o + offsetof(NodeObject, active)) != 0) {
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, offsetof(NodeObjectFunctions, step)))(o, dt);
                nv_steps.fetch_add(1, std::memory_order_relaxed);
            }
        }
        for (u32 i = 0; i < held.count; ++i) {
            const u64 at = held.data + 8ull * i;
            if (const u64 o = R<u64>(at); o != 0) {
                W<u64>(at, 0);
                Release(o);
            }
        }
        FreeBlock(held.data);
    }
    // 5. the live points (+ 0x98, under the engine's lock) step (vtable + 0x50) from the back
    CallA(At::NaviPointsSettle, mgr + offsetof(NaviPointManager, live_points));
    for (s64 k = R<s32>(mgr + offsetof(NaviPointManager, live_points.count)); k >= 1; --k) {
        const u64 o = R<u64>(R<u64>(mgr + offsetof(NaviPointManager, live_points)) + 8ull * static_cast<u64>(k - 1));
        if ((R<u8>(o + offsetof(SceneNode, state_flags)) & 1) != 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Vcall(o, offsetof(NodeObjectFunctions, live_point_step)))(o, dt);
            nv_steps.fetch_add(1, std::memory_order_relaxed);
        }
    }
    ArrayUnlock(mgr + offsetof(NaviPointManager, live_points));
    // 6. the blocking boxes (+ 0x168, 0x20 bytes) rebuilt from the gathered bodies (GatherWaterSamplers, 16-byte entries)
    ShrinkRaw(mgr + offsetof(NaviPointManager, blocking_boxes), 0x10);
    {
        struct alignas(8) {
            u64 data;
            u32 count, capacity, allocator, lock;
        } all{0, 0, 0, ThreadAllocatorIndex(), 0};
        CallA(At::GatherWaterSamplers, reinterpret_cast<u64>(&all));
        for (s32 i = static_cast<s32>(all.count) - 1; i >= 0; --i) {
            const u64 c = R<u64>(R<u64>(all.data + sizeof(GatheredObject) * static_cast<u32>(i)) + offsetof(GatheredBody, body));
            if (c == 0 || R<u32>(c + offsetof(BlockingBody, active)) == 0) {
                continue;
            }
            const u64 b = R<u64>(c + offsetof(BlockingBody, owner_node));
            if (b == 0) {
                continue;
            }
            const u64 slot = AppendRaw(mgr + offsetof(NaviPointManager, blocking_boxes), sizeof(Float4) * 2, 0x20000, 0x10);
            std::memcpy(reinterpret_cast<void*>(slot), reinterpret_cast<const void*>(b + offsetof(SceneNode, world_box_low)), sizeof(Float4) * 2);
            nv_boxes.fetch_add(1, std::memory_order_relaxed);
        }
        for (u32 i = 0; i < all.count; ++i) {
            const u64 at = all.data + sizeof(GatheredObject) * i;
            if (const u64 o = R<u64>(at); o != 0) {
                W<u64>(at, 0);
                Release(o);
            }
        }
        FreeBlock(all.data);
    }
    // 7. the cooldown (+ 0xd0) runs down to 0, the clock (+ 0xc8) runs on
    const float cool = R<float>(mgr + offsetof(NaviPointManager, cooldown));
    W<float>(mgr + offsetof(NaviPointManager, cooldown), 0.f < cool ? cool - dt : 0.f);
    W<float>(mgr + offsetof(NaviPointManager, clock), dt + R<float>(mgr + offsetof(NaviPointManager, clock)));
    return 1ull << 63;
}

namespace {
std::atomic<u64> env_runs{0}, env_enters{0}, env_leaves{0}, env_blends{0}, env_settled{0};

void CopyBytes(u64 to, u64 from, u32 n) {
    std::memmove(reinterpret_cast<void*>(to), reinterpret_cast<const void*>(from), n);
}
u64 AreaDefaults(u64 mgr) {
    return R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, area)) + offsetof(EnvironmentArea, defaults));
}
/// A parameter block filled from the area defaults.
void EnvDefaults(u64 mgr, u64 block) {
    const u64 area = AreaDefaults(mgr);
    for (const EnvironmentParameter& f : EnvironmentParameters) {
        CopyBytes(block + f.in_block, area + f.in_defaults, f.size);
    }
}
/// The live parameters ([mgr + 0xd0] + 0x38) from a volume's block: overridden fields from it, the rest from the area defaults.
void EnvOverride(u64 mgr, u64 source) {
    const u64 area = AreaDefaults(mgr);
    const u32 flags = R<u32>(source + offsetof(EnvironmentBlock, override_flags));
    for (const EnvironmentParameter& f : EnvironmentParameters) {
        const u64 from = (flags & f.bit) != 0 ? source + f.in_block : area + f.in_defaults;
        CopyBytes(R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, live_component)) + offsetof(EnvironmentComponent, block)) + f.in_block, from, f.size);
    }
}
u64 VcallU64(u64 o, u32 slot) {
    return reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(o, slot))(o);
}
/// The current volume's look applied through vtable + 0x68 (to the "environment" target or the world's other one), then mixed by
/// EnvironmentBlend into [mgr + 0xf8] with `weight`.
void EnvApply(u64 mgr, u64 volume, u64 flags, u64 target, u64 block, float* weight) {
    if ((flags & 8) != 0) {
        const u64 name_at = VcallU64(volume, offsetof(VolumeFunctions, target_name));
        const u32 env = InternFixed(Global(At::TextEnvironment), 0xb); // "environment"
        const u32 name = R<u32>(name_at);
        NameUnref(env);
        const u64 to = name == env ? target : R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, player_manager)) + offsetof(PlayerManager, player));
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(volume, offsetof(VolumeFunctions, blend)))(volume, to, reinterpret_cast<u64>(weight));
    }
    CallA(At::EnvironmentBlend, mgr, R<u64>(mgr + offsetof(EnvironmentManager, blended_block)), R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, live_component)) + offsetof(EnvironmentComponent, block)), block, reinterpret_cast<u64>(weight));
}
} // namespace

u64 PS4_SYSV_ABI EnvironmentMgrTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64) {
    env_runs.fetch_add(1, std::memory_order_relaxed);
    // 1. volume events (+ 0xe0): "Volume.Environment.enter" / ".leave" with the volume named + 0x10 (class [MessageTargetClass])
    if (R<u64>(mgr + offsetof(EnvironmentManager, events)) != 0) {
        u64 ev = 0;
        while (static_cast<u32>(CallA(At::PopEvent, R<u64>(mgr + offsetof(EnvironmentManager, events)), reinterpret_cast<u64>(&ev))) != 0) {
            const u32 enter = InternFixed(Global(At::TextVolumeEnvironmentEnter), 0x18);
            const u32 kind = R<u32>(ev + offsetof(ScriptMessage, name));
            NameUnref(enter);
            if (kind == enter) {
                const u64 vol = NamedOfClass(R<u32>(ev + offsetof(ScriptMessage, object_name)), At::MessageTargetClass);
                if (vol == 0) {
                    continue;
                }
                env_enters.fetch_add(1, std::memory_order_relaxed);
                if (static_cast<u32>(CallA(At::EnvironmentVolumeInside, mgr, vol)) != 0) {
                    W<u32>(mgr + offsetof(EnvironmentManager, blend_time), 0);
                    EnvDefaults(mgr, R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, live_component)) + offsetof(EnvironmentComponent, block)));
                } else if (R<u64>(mgr + offsetof(EnvironmentManager, current_volume)) != 0) {
                    u32 next = 0;
                    if (const u64 mine = NextComponent(vol, At::EnvironmentBlendClass, next); mine != 0) {
                        u32 next2 = 0;
                        const u64 current = NextComponent(R<u64>(mgr + offsetof(EnvironmentManager, current_volume)), At::EnvironmentBlendClass, next2);
                        if (current == 0 || 0.f >= R<float>(current + offsetof(EnvironmentComponent, blend_length))) {
                            EnvOverride(mgr, R<u64>(mine + offsetof(EnvironmentComponent, block)));
                        } else {
                            EnvDefaults(mgr, R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, live_component)) + offsetof(EnvironmentComponent, block)));
                        }
                    }
                }
                u64 mark = 0x3f800000ffff0000ull;
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(vol, offsetof(VolumeFunctions, set_mark_color)))(vol, reinterpret_cast<u64>(&mark));
                AddRef(vol);
                u64 held = vol;
                CallA(At::EnvironmentVolumesErase, mgr + offsetof(EnvironmentManager, volumes), reinterpret_cast<u64>(&held));
                Release(vol);
                continue;
            }
            const u32 leave = InternFixed(Global(At::TextVolumeEnvironmentLeave), 0x18);
            const u32 kind2 = R<u32>(ev + offsetof(ScriptMessage, name));
            NameUnref(leave);
            if (kind2 != leave) {
                continue;
            }
            env_leaves.fetch_add(1, std::memory_order_relaxed);
            const u64 vol = NamedOfClass(R<u32>(ev + offsetof(ScriptMessage, object_name)), At::MessageTargetClass);
            AddRef(vol);
            s32 index = -1;
            for (u32 k = 0; k < R<u32>(mgr + offsetof(EnvironmentManager, volumes.count)); ++k) {
                if (R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, volumes)) + 8ull * k) == vol) {
                    index = static_cast<s32>(k);
                    break;
                }
            }
            if (vol != 0) {
                Release(vol);
            }
            u32 count = R<u32>(mgr + offsetof(EnvironmentManager, volumes.count));
            if (index >= 0) {
                u64 mark = 0x3f800000ff00ff00ull;
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(vol, offsetof(VolumeFunctions, set_mark_color)))(vol, reinterpret_cast<u64>(&mark));
                const u64 at = R<u64>(mgr + offsetof(EnvironmentManager, volumes)) + 8ull * static_cast<u32>(index);
                if (const u64 o = R<u64>(at); o != 0) {
                    W<u64>(at, 0);
                    Release(o);
                }
                std::memmove(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(ItemAt<u64>(at, 1)),
                             static_cast<u32>(R<s32>(mgr + offsetof(EnvironmentManager, volumes.count)) - index) * 8u - 8u);
                count = R<u32>(mgr + offsetof(EnvironmentManager, volumes.count)) - 1;
                W<u32>(mgr + offsetof(EnvironmentManager, volumes.count), count);
            }
            const u64 current = R<u64>(mgr + offsetof(EnvironmentManager, current_volume));
            if (count == 0) {
                if (current == 0) {
                    continue;
                }
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + offsetof(EnvironmentManager, current_volume))).exchange(0));
                W<u32>(mgr + offsetof(EnvironmentManager, blend_time), 0);
                EnvDefaults(mgr, R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, live_component)) + offsetof(EnvironmentComponent, block)));
                continue;
            }
            if (current == vol) {
                Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + offsetof(EnvironmentManager, current_volume))).exchange(0));
            }
            for (u32 k = 0; k < R<u32>(mgr + offsetof(EnvironmentManager, volumes.count)); ++k) {
                if (static_cast<u32>(CallA(At::EnvironmentVolumeInside, mgr, R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, volumes)) + 8ull * k))) != 0) {
                    W<u32>(mgr + offsetof(EnvironmentManager, blend_time), 0);
                }
            }
        }
        if (ev != 0) {
            const u64 e = ev;
            ev = 0;
            Release(e);
        }
    }
    // 2. the eye adaptation level (area + 0x60): fixed from the camera, or eased toward the light's target
    const u64 globals = R<u64>(Global(At::Game));
    if (const u64 area = AreaDefaults(mgr); R<u32>(area + offsetof(EnvironmentDefaults, eye_level_fixed)) == 0) {
        if (R<u32>(mgr + offsetof(EnvironmentManager, adapts)) == 0) {
            const float v = R<float>(R<u64>(globals + offsetof(GameState, hud)) + offsetof(Hud, light_measure));
            const float a = (v + v) + Gf(At::Number0_9), floor = Gf(At::Number2_9);
            W<float>(area + offsetof(EnvironmentDefaults, eye_level), a > floor ? a : floor);
        } else {
            const float d = R<float>(R<u64>(mgr + offsetof(EnvironmentManager, area)) + offsetof(EnvironmentArea, adaptation_level));
            const float lo = R<float>(area + offsetof(EnvironmentDefaults, lowest_eye_level)), hi = R<float>(area + offsetof(EnvironmentDefaults, highest_eye_level));
            const float t = R<float>(R<u64>(globals + offsetof(GameState, hud)) + offsetof(Hud, light_measure)) * Gf(At::Number0_1_2) + Gf(At::Number0_05);
            const float g = R<float>(t > d ? area + offsetof(EnvironmentDefaults, speed_up) : area + offsetof(EnvironmentDefaults, speed_down));
            W<float>(Global(At::EyeSpeed), g);
            const float x = (t / d) * R<float>(area + offsetof(EnvironmentDefaults, eye_scale));
            const float capped = x < hi ? x : hi;
            const float target = x < lo ? lo : capped;
            W<float>(Global(At::EyeTarget), target);
            const float step = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step));
            const float level = R<float>(Global(At::EyeLevel));
            const float gs = g * step;
            const float den = gs + Gf(At::Number1_12);
            const float speed = (gs * g * (target - level) + R<float>(Global(At::EyeOffset))) / (den * den);
            W<float>(Global(At::EyeOffset), speed);
            const float now = speed * step + level;
            W<float>(Global(At::EyeLevel), now);
            W<float>(area + offsetof(EnvironmentDefaults, eye_level), !(now >= lo) ? lo : (now < hi ? now : hi));
        }
    }
    // 3. the blend toward the current volume's look ([mgr + 0xf8]), or the settled state
    const u64 target = R<u64>(R<u64>(globals + offsetof(GameState, player_manager)) + offsetof(PlayerManager, environment_target));
    if (target == 0) {
        return 1ull << 63;
    }
    {
        const u64 f8 = R<u64>(mgr + offsetof(EnvironmentManager, blended_block));
        W<u32>(f8 + offsetof(EnvironmentBlock, first_words[0]), 0);
        W<u32>(f8 + offsetof(EnvironmentBlock, first_words[1]), 0);
        std::memset(reinterpret_cast<void*>(f8 + offsetof(EnvironmentBlock, second_words[0])), 0, sizeof(EnvironmentBlock::second_words));
        std::memset(reinterpret_cast<void*>(f8 + offsetof(EnvironmentBlock, third_words[0])), 0, 0x10);
        W<u32>(f8 + offsetof(EnvironmentBlock, middle_word), 0);
        std::memset(reinterpret_cast<void*>(f8 + offsetof(EnvironmentBlock, later_words[0])), 0, 0x40);
        W<u64>(f8 + offsetof(EnvironmentBlock, last_word), 0);
    }
    u64 comp;
    if (const u64 cur = R<u64>(mgr + offsetof(EnvironmentManager, current_volume)); cur != 0) {
        u32 next = 0;
        comp = NextComponent(cur, At::EnvironmentBlendClass, next);
    } else {
        comp = R<u64>(mgr + offsetof(EnvironmentManager, default_component));
    }
    const float one = Gf(At::Number1_12);
    bool blending = false;
    float f = one;
    bool settled = false;
    if (const float len = R<float>(comp + offsetof(EnvironmentComponent, blend_length)); 0.f >= len) {
        settled = !(one > R<float>(mgr + offsetof(EnvironmentManager, last_blend_time)));
    } else {
        const float r = R<float>(mgr + offsetof(EnvironmentManager, blend_time)) / (len * Gf(At::Number0_0333333_2));
        if (!(r >= 0.f)) {
            blending = true;
            f = 0.f;
        } else if (r >= one) {
            settled = !(one > R<float>(mgr + offsetof(EnvironmentManager, last_blend_time)));
        } else {
            blending = true;
            f = r;
        }
    }
    if (settled) {
        env_settled.fetch_add(1, std::memory_order_relaxed);
        if (const u64 cur = R<u64>(mgr + offsetof(EnvironmentManager, current_volume)); cur != 0) {
            const u64 area = AreaDefaults(mgr);
            u32 next = 0;
            const u64 c1 = NextComponent(cur, At::EnvironmentBlendClass, next);
            const u64 ed = R<u64>(c1 + offsetof(EnvironmentComponent, block));
            if (ed != 0) {
                u32 next2 = 0;
                const u64 c2 = NextComponent(R<u64>(mgr + offsetof(EnvironmentManager, current_volume)), At::EnvironmentBlendClass, next2);
                const u64 other = R<u64>(c2 + offsetof(EnvironmentComponent, block));
                float weight = 1.f;
                const u64 v = R<u64>(mgr + offsetof(EnvironmentManager, current_volume));
                if (const u64 vflags = VcallU64(v, offsetof(VolumeFunctions, state)); (vflags & 8) == 0) {
                    for (const EnvironmentParameter& fl : EnvironmentParameters) {
                        CopyBytes(R<u64>(mgr + offsetof(EnvironmentManager, blended_block)) + fl.in_block, ed + fl.in_block, fl.size);
                    }
                } else {
                    EnvApply(mgr, v, vflags, target, other, &weight);
                }
                const u32 flags = R<u32>(ed + offsetof(EnvironmentBlock, override_flags));
                for (const EnvironmentParameter& fl : EnvironmentParameters) {
                    if ((flags & fl.bit) != 0) {
                        CopyBytes(area + fl.in_defaults, R<u64>(mgr + offsetof(EnvironmentManager, blended_block)) + fl.in_block, fl.size);
                    }
                }
            }
        }
        const u64 g40 = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, player_manager));
        W<float>(AreaDefaults(mgr) + offsetof(EnvironmentDefaults, player_factor), R<float>(g40 + offsetof(PlayerManager, environment_factors[1])) * R<float>(g40 + offsetof(PlayerManager, environment_factors[0])));
        return 1ull << 63;
    }
    env_blends.fetch_add(1, std::memory_order_relaxed);
    if (const u64 cur = R<u64>(mgr + offsetof(EnvironmentManager, current_volume)); cur == 0) {
        EnvDefaults(mgr, R<u64>(mgr + offsetof(EnvironmentManager, blended_block)));
    } else {
        u32 next = 0;
        const u64 c = NextComponent(cur, At::EnvironmentBlendClass, next);
        const u64 ed = R<u64>(c + offsetof(EnvironmentComponent, block));
        float weight = 1.f;
        EnvApply(mgr, cur, VcallU64(cur, offsetof(VolumeFunctions, state)), target, ed, &weight);
        W<u32>(R<u64>(mgr + offsetof(EnvironmentManager, blended_block)) + offsetof(EnvironmentBlock, override_flags), R<u32>(ed + offsetof(EnvironmentBlock, override_flags)));
    }
    const float was = R<float>(mgr + offsetof(EnvironmentManager, blend_time));
    W<float>(mgr + offsetof(EnvironmentManager, last_blend_time), was);
    alignas(4) float pick_one = 1.f, pick_zero = 0.f, w = 1.f;
    const float* use;
    if (R<u32>(mgr + offsetof(EnvironmentManager, skips_blend)) != 0) {
        W<u32>(mgr + offsetof(EnvironmentManager, blend_time), 0x47d2f000);
        use = &pick_one;
    } else {
        W<float>(mgr + offsetof(EnvironmentManager, blend_time), was + FrameTime());
        w = one;
        if (blending) {
            const float twice = f + f;
            if (twice >= one) {
                w = ((twice + Gf(At::NumberMinus1_6)) * (twice + Gf(At::NumberMinus3_12)) + Gf(At::NumberMinus1_6)) * Gf(At::NumberMinus0_5_12);
            } else {
                w = twice * f;
            }
        }
        const float* below = !(w >= one) ? &w : &pick_one;
        use = w >= 0.f ? below : &pick_zero;
    }
    CallA(At::EnvironmentApply, mgr, R<u64>(R<u64>(mgr + offsetof(EnvironmentManager, live_component)) + offsetof(EnvironmentComponent, block)), R<u64>(mgr + offsetof(EnvironmentManager, blended_block)), reinterpret_cast<u64>(use));
    return 1ull << 63;
}

namespace {
std::atomic<u64> gd_ns{0}, gd_runs{0}, gd_guides{0}, gd_removed{0}, gd_switches{0}, gd_panels{0}, gd_icons{0};

/// A guide's C++ pointer-to-member callback (function + `fn`, this-adjustment + `adj`, counted from GuideCallbackBase): a virtual one (odd value) is
/// looked up in the object's vtable. Returns the low byte (a bool).
u32 GuidePmf(u64 g, u32 fn, u32 adj) {
    u64 f = R<u64>(g + fn);
    const u64 self = g + GuideCallbackBase + R<u64>(g + adj);
    if ((f & 1) != 0) {
        f = R<u64>(R<u64>(self) + f - 1);
    }
    return static_cast<u32>(reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(f)(self)) & 0xff;
}
/// The fade toward the guide's count-based alpha (+ 0xc8 shown of + 0xcc; + 0x17 forces full): fade A fields + 0x90 .. + 0xa4 set;
/// whether the alpha changes.
bool GuideFadeSetup(u64 g) {
    const float cur = static_cast<float>(R<u8>(g + offsetof(Guide, colour[3])));
    float target = Gf(At::Number255_3);
    if (R<u8>(g + offsetof(Guide, full_alpha)) == 0) {
        const s32 shown = R<s32>(g + offsetof(Guide, shown_left)), total = R<s32>(g + offsetof(Guide, shown_total));
        if (shown <= 0) {
            target = 0.f;
        } else if (total >= 2) {
            const float v = static_cast<float>(shown - 1) / static_cast<float>(total - 1) * Gf(At::Number100) + Gf(At::Number155);
            target = static_cast<float>(static_cast<u8>(static_cast<s32>(v)));
        }
    }
    const float d = target - cur;
    const bool changed = Differs(d, 0.f);
    W<u8>(g + offsetof(Guide, fading), changed ? 1 : 0);
    W<float>(g + offsetof(Guide, fade_time), changed ? 0.f : Gf(At::Number1_13));
    W<float>(g + offsetof(Guide, fade_length), R<float>(Global(At::Number1_33) + 4ull * (changed ? 1 : 0)));
    W<float>(g + offsetof(Guide, fade_change), changed ? d : 0.f);
    W<float>(g + offsetof(Guide, fade_from), cur);
    W<float>(g + offsetof(Guide, fade_to), target);
    return changed;
}
void GuideFade(u64 g, u32 mode, float speed) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float)>(Global(At::GuideSetFade))(g, mode, speed);
}
void GuideShow(u64 mgr, u64 g, u32 mode, float speed) {
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, float)>(Global(At::GuideShowCall))(mgr + offsetof(GuideManager, player), g, mode, speed);
}
/// The guide removed from an engine pointer list (data + 0, count + 8) by index, with a reference held around it as the engine does.
void GuideUnlist(u64 list, u64 g) {
    AddRef(g);
    for (u32 k = 0; k < R<u32>(list + offsetof(GameArray, count)); ++k) {
        const u64 at = R<u64>(list) + 8ull * k;
        if (R<u64>(at) != g) {
            continue;
        }
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        std::memmove(reinterpret_cast<void*>(at), reinterpret_cast<const void*>(ItemAt<u64>(at, 1)), (R<u32>(list + offsetof(GameArray, count)) - k) * 8u - 8u);
        W<u32>(list + offsetof(GameArray, count), R<u32>(list + offsetof(GameArray, count)) - 1);
        break;
    }
    Release(g);
}
void GuideLua(u64 text, u32 value) {
    struct alignas(8) {
        u32 type, pad, value, pad2;
    } arg{3, 0, value, 0};
    CallA(At::LuaCallNamed, Global(text), u64{1}, reinterpret_cast<u64>(&arg), u64{0});
}
void Sprite(u32 color, float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
    const u64 app = R<u64>(Global(At::App));
    const u64 ctx = R<u64>(app + offsetof(GameApp, overlay_batches) + 8ull * R<u32>(app + offsetof(GameApp, overlay_index)));
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, float, float, float, float, float, float, float, float)>(Global(At::DrawUiQuad))(
        ctx, color, x, y, w, h, u0, v0, u1, v1);
}
void SpriteTexture(u64 texture) {
    const u64 app = R<u64>(Global(At::App));
    const u64 ctx = R<u64>(app + offsetof(GameApp, overlay_batches) + 8ull * R<u32>(app + offsetof(GameApp, overlay_index)));
    u32 zero4 = 0;
    alignas(16) u8 a[16]{}, b[16]{};
    reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, float)>(Global(At::SetUiMaterial))(
        ctx, reinterpret_cast<u64>(&zero4), texture, texture, reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), 0.f);
}
} // namespace

u64 GuideBody(u64 mgr);
u64 PS4_SYSV_ABI GuideSystemTick(u64 mgr, u64, u64, u64, u64, u64, u64, u64) {
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = GuideBody(mgr);
    gd_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 GuideBody(u64 mgr) {
    if (R<u32>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, hud)) + offsetof(Hud, shows_guides)) == 0 || R<u8>(mgr + offsetof(GuideManager, on)) == 0) {
        return 1ull << 63;
    }
    gd_runs.fetch_add(1, std::memory_order_relaxed);
    W<u32>(mgr + offsetof(GuideManager, tick_word), 0);
    const float one = Gf(At::Number1_13), dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, real_step));
    bool active = false;
    // 1. every guide (+ 0x118, from the back): fades, state machine, finished ones leave
    for (s64 idx = R<s32>(mgr + offsetof(GuideManager, guides.count)); idx >= 1; --idx) {
        const u64 g = R<u64>(R<u64>(mgr + offsetof(GuideManager, guides)) + 8ull * static_cast<u64>(idx - 1));
        gd_guides.fetch_add(1, std::memory_order_relaxed);
        const u32 state = R<u32>(g + offsetof(Guide, state));
        bool post = true;
        const auto apply = [&] { reinterpret_cast<void(PS4_SYSV_ABI*)(u64, float)>(Global(At::GuideButtonStep))(g + offsetof(Guide, button_part), dt); };
        if (state == 4) {
            if (GuidePmf(g, offsetof(Guide, ready_function), offsetof(Guide, ready_adjustment)) == 0) {
                GuideFade(g, 0, Gf(At::Number0_6));
            } else if (R<u8>(g + offsetof(Guide, alpha_settled)) == 0) {
                apply();
            } else if (R<u32>(g + offsetof(Guide, state)) != 4) {
                W<u8>(g + offsetof(Guide, alpha_settled), 1);
            } else {
                W<u8>(g + offsetof(Guide, alpha_settled), 0);
                if (GuideFadeSetup(g)) {
                    W<u32>(g + offsetof(Guide, state), 5);
                    post = false;
                }
            }
        } else {
            bool fade_a = R<u8>(g + offsetof(Guide, fading)) != 0;
            if (fade_a) {
                const float t = R<float>(g + offsetof(Guide, fade_time)) + dt;
                W<float>(g + offsetof(Guide, fade_time), t);
                const float dur = R<float>(g + offsetof(Guide, fade_length));
                float v;
                if (t >= dur) {
                    W<u8>(g + offsetof(Guide, fading), 0);
                    fade_a = false;
                    v = R<float>(g + offsetof(Guide, fade_to));
                } else {
                    v = t * R<float>(g + offsetof(Guide, fade_change)) / dur + R<float>(g + offsetof(Guide, fade_from));
                }
                const u8 alpha = static_cast<u8>(static_cast<s32>(v));
                for (const u32 at : {u32{offsetof(Guide, colour[3])}, u32{offsetof(Guide, first_part.colour[3])}, u32{offsetof(Guide, panel.colour[3])}, u32{offsetof(Guide, main_part.colour[3])}, u32{offsetof(Guide, button_part.colour[3])}, u32{offsetof(Guide, second_part.colour[3])}}) {
                    W<u8>(g + at, alpha);
                }
            }
            bool fade_b = R<u8>(g + offsetof(Guide, moving)) != 0;
            if (fade_b) {
                const float t = R<float>(g + offsetof(Guide, move_time)) + dt;
                W<float>(g + offsetof(Guide, move_time), t);
                const float q = t / R<float>(g + offsetof(Guide, move_length));
                const float r = one < q ? one : q;
                const float s = (r * r) * (r * Gf(At::NumberMinus2_2) + Gf(At::Number3_2));
                float x, y;
                if (s >= one) {
                    W<u8>(g + offsetof(Guide, moving), 0);
                    fade_b = false;
                    x = R<float>(g + offsetof(Guide, move_to));
                    y = R<float>(g + offsetof(Guide, move_to[1]));
                } else {
                    const float u = one - s;
                    x = s * R<float>(g + offsetof(Guide, move_to)) + u * R<float>(g + offsetof(Guide, move_from));
                    y = s * R<float>(g + offsetof(Guide, move_to[1])) + u * R<float>(g + offsetof(Guide, move_from[1]));
                }
                const auto at = [&](u32 o, float v) { W<float>(g + o, v); };
                at(offsetof(Guide, position), x), at(offsetof(Guide, position[1]), y), at(offsetof(Guide, first_part.origin), x), at(offsetof(Guide, first_part.origin[1]), y);
                at(offsetof(Guide, first_part.place), x + R<float>(g + offsetof(Guide, first_part.offset))), at(offsetof(Guide, first_part.place[1]), y + R<float>(g + offsetof(Guide, first_part.offset[1])));
                at(offsetof(Guide, second_part.origin), x), at(offsetof(Guide, second_part.origin[1]), y);
                at(offsetof(Guide, second_part.place), x + R<float>(g + offsetof(Guide, second_part.offset))), at(offsetof(Guide, second_part.place[1]), y + R<float>(g + offsetof(Guide, second_part.offset[1])));
                at(offsetof(Guide, main_part.origin), x), at(offsetof(Guide, main_part.origin[1]), y);
                const float x3 = x + R<float>(g + offsetof(Guide, main_part.offset)), y3 = y + R<float>(g + offsetof(Guide, main_part.offset[1]));
                at(offsetof(Guide, main_part.place), x3), at(offsetof(Guide, main_part.place[1]), y3);
                at(offsetof(Guide, panel.origin), x), at(offsetof(Guide, panel.origin[1]), y);
                at(offsetof(Guide, panel.place), x + R<float>(g + offsetof(Guide, panel.offset))), at(offsetof(Guide, panel.place[1]), y + R<float>(g + offsetof(Guide, panel.offset[1])));
                at(offsetof(Guide, button_part.origin), x3), at(offsetof(Guide, button_part.origin[1]), y3);
                at(offsetof(Guide, button_part.place), x3 + R<float>(g + offsetof(Guide, button_part.offset))), at(offsetof(Guide, button_part.place[1]), y3 + R<float>(g + offsetof(Guide, button_part.offset[1])));
            }
            switch (state) {
            case 2:
            case 3:
                if (fade_b) {
                    if (!fade_a) {
                        apply();
                    }
                } else if (!fade_a) {
                    W<u32>(g + offsetof(Guide, state), 4);
                    apply();
                }
                break;
            case 5:
                if (!fade_a) {
                    W<u32>(g + offsetof(Guide, state), 4);
                    apply();
                }
                break;
            case 6:
                if (!fade_b) {
                    W<u32>(g + offsetof(Guide, state), 4);
                }
                if (!fade_a) {
                    apply();
                }
                break;
            case 7:
                if (!fade_a) {
                    W<u32>(g + offsetof(Guide, state), 1);
                    apply();
                }
                break;
            default:
                if (!fade_a) {
                    apply();
                }
                break;
            }
        }
        if (!post) {
            active = true;
            continue;
        }
        const u32 now = R<u32>(g + offsetof(Guide, state));
        if (static_cast<s32>(now) >= 2) {
            if (now != 4 && now != 7) {
                active = true;
            }
            continue;
        }
        // finished (state 0 / 1)
        gd_removed.fetch_add(1, std::memory_order_relaxed);
        if (R<u8>(g + offsetof(Guide, listed)) != 0) {
            bool in_b = false;
            for (u32 k = 0; k < R<u32>(mgr + offsetof(GuideManager, side_guides.count)); ++k) {
                if (R<u64>(R<u64>(mgr + offsetof(GuideManager, side_guides)) + 8ull * k) == g) {
                    in_b = true;
                    break;
                }
            }
            GuideUnlist(in_b ? mgr + offsetof(GuideManager, side_guides) : mgr + offsetof(GuideManager, main_guides), g);
            W<u8>(g + offsetof(Guide, listed), 0);
            if (R<u8>(g + offsetof(Guide, entered)) != 0) {
                W<u8>(g + offsetof(Guide, entered), 0);
                W<u32>(g + offsetof(Guide, exit_word), 0);
                if (R<u64>(g + offsetof(Guide, exit_function)) != 0) {
                    GuidePmf(g, offsetof(Guide, exit_function), offsetof(Guide, exit_adjustment));
                }
                if (R<u8>(g + offsetof(Guide, tells_exit)) != 0) {
                    GuideLua(At::TextGuideSystemCallExit, R<u32>(g + offsetof(Guide, script_id))); // GuideSystem.CallExit
                }
            }
        }
        if (R<u64>(mgr + offsetof(GuideManager, current)) == g) {
            Release(std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + offsetof(GuideManager, current))).exchange(0));
        }
        if (R<u8>(g + offsetof(Guide, visible)) != 0) {
            W<u8>(g + offsetof(Guide, visible), 0);
            W<u32>(g + offsetof(Guide, exit_word), 0);
            if (R<u8>(g + offsetof(Guide, tells_out_of_view)) != 0) {
                GuideLua(At::TextGuideSystemCallOutOfView, R<u32>(g + offsetof(Guide, script_id))); // GuideSystem.CallOutOfView
            }
        }
        GuideUnlist(mgr + offsetof(GuideManager, guides), g);
        W<u8>(mgr + offsetof(GuideManager, refresh_wanted), 1);
    }
    const u64 player = mgr + offsetof(GuideManager, player);
    const auto refresh = [&] {
        if (R<u8>(mgr + offsetof(GuideManager, refresh_wanted)) != 0) {
            CallA(At::GuidePlayerStep, player);
        }
    };
    bool countdown = true;
    if (0.f >= R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, guide_step))) {
        refresh();
        countdown = false;
    } else if (!active) {
        if (R<u32>(mgr + offsetof(GuideManager, choice_held)) == 0) {
            // 2. which guide shows: a higher-priority (+ 0xc) ready one replaces the current one (+ 0xb0)
            W<u8>(mgr + offsetof(GuideManager, choosing), 1);
            u64 shown = 0;
            const auto take = [&](u64 e) {
                const u64 old = std::atomic_ref<u64>(*reinterpret_cast<u64*>(mgr + offsetof(GuideManager, current))).exchange(e);
                if (e != old) {
                    AddRef(e);
                    Release(old);
                }
                gd_switches.fetch_add(1, std::memory_order_relaxed);
            };
            if (const u64 cur = R<u64>(mgr + offsetof(GuideManager, current)); cur != 0) {
                const u32 prio = R<u32>(cur + offsetof(Guide, priority));
                for (u32 k = 0, n = R<u32>(mgr + offsetof(GuideManager, main_guides.count)); k < n; ++k) {
                    const u64 e = R<u64>(R<u64>(mgr + offsetof(GuideManager, main_guides)) + 8ull * k);
                    if (R<u32>(e + offsetof(Guide, priority)) <= prio) {
                        break;
                    }
                    if (GuidePmf(e, offsetof(Guide, ready_function), offsetof(Guide, ready_adjustment)) == 0) {
                        continue;
                    }
                    const u64 c = R<u64>(mgr + offsetof(GuideManager, current));
                    if (R<u32>(e + offsetof(Guide, group)) == R<u32>(c + offsetof(Guide, group))) {
                        GuideFade(c, 0, Gf(At::Number0_3_2));
                        GuideShow(mgr, e, 1, Gf(At::Number0_9_2));
                    } else {
                        GuideFade(c, 0, Gf(At::Number0_6));
                        GuideShow(mgr, e, 0, Gf(At::Number0_6));
                    }
                    take(e);
                    break;
                }
                shown = R<u64>(mgr + offsetof(GuideManager, current));
            } else {
                for (u32 k = 0, n = R<u32>(mgr + offsetof(GuideManager, main_guides.count)); k < n; ++k) {
                    const u64 e = R<u64>(R<u64>(mgr + offsetof(GuideManager, main_guides)) + 8ull * k);
                    if (GuidePmf(e, offsetof(Guide, ready_function), offsetof(Guide, ready_adjustment)) == 0) {
                        continue;
                    }
                    GuideShow(mgr, e, 0, Gf(At::Number0_6));
                    take(e);
                    shown = e;
                    break;
                }
            }
            if (shown != 0 && R<u8>(shown + offsetof(Guide, shows_alone)) != 0) {
                if (R<u32>(mgr + offsetof(GuideManager, guides.count)) >= 2) {
                    for (u32 k = 0; k < R<u32>(mgr + offsetof(GuideManager, guides.count)); ++k) {
                        const u64 g = R<u64>(R<u64>(mgr + offsetof(GuideManager, guides)) + 8ull * k);
                        if (g != R<u64>(mgr + offsetof(GuideManager, current))) {
                            GuideFade(g, 0, Gf(At::Number0_6));
                        }
                    }
                }
            } else {
                // 3. side guides (+ 0x100): a ready one shows unless a visible sibling of its group (+ 0xe4) outranks it
                for (u32 k = 0, n = R<u32>(mgr + offsetof(GuideManager, side_guides.count)); k < n; ++k) {
                    const u64 e = R<u64>(R<u64>(mgr + offsetof(GuideManager, side_guides)) + 8ull * k);
                    if (R<u8>(e + offsetof(Guide, visible)) != 0 || GuidePmf(e, offsetof(Guide, ready_function), offsetof(Guide, ready_adjustment)) == 0 || R<u8>(e + offsetof(Guide, entered)) == 0) {
                        continue;
                    }
                    const u64 group = R<u64>(mgr + offsetof(GuideManager, groups)) + sizeof(GameArray) * static_cast<u64>(static_cast<s64>(R<s32>(e + offsetof(Guide, group)) - 1));
                    u64 sel = 0;
                    s32 visible = 0;
                    for (s32 j = R<s32>(group + offsetof(GameArray, count)) - 1; j >= 0; --j) {
                        const u64 s = R<u64>(R<u64>(group) + 8ull * static_cast<u32>(j));
                        if (R<u8>(s + offsetof(Guide, visible)) == 0) {
                            continue;
                        }
                        if (sel == 0 && (R<u32>(s + offsetof(Guide, state)) == 7 || R<u32>(e + offsetof(Guide, priority)) > R<u32>(s + offsetof(Guide, priority)))) {
                            sel = s;
                        }
                        ++visible;
                    }
                    if (visible > 0 && sel != 0) {
                        GuideFade(sel, 0, Gf(At::Number0_3_2));
                        GuideShow(mgr, e, 1, Gf(At::Number0_9_2));
                    } else if (visible == 0) {
                        GuideShow(mgr, e, 0, Gf(At::Number0_6));
                    }
                }
            }
            W<u8>(mgr + offsetof(GuideManager, choosing), 0);
            if (const u32 n = R<u32>(mgr + offsetof(GuideManager, late_requests.count)); n != 0) {
                for (u32 k = 0; k < n; ++k) {
                    const u64 q = R<u64>(mgr + offsetof(GuideManager, late_requests)) + sizeof(GuideRequest) * k;
                    CallA(At::GuideRequestShow, player, R<u64>(q), u64{R<u8>(q + offsetof(GuideRequest, mode))});
                }
                W<u32>(mgr + offsetof(GuideManager, late_requests.count), 0);
            }
        }
        refresh();
    }
    if (R<u32>(mgr + offsetof(GuideManager, guides.count)) == 0) {
        return 1ull << 63;
    }
    // 4. shown counts run down; at zero the guide's next round starts (+ 0xd8 of + 0xdc)
    if (countdown) {
        for (u32 k = 0; k < R<u32>(mgr + offsetof(GuideManager, guides.count)); ++k) {
            const u64 g = R<u64>(R<u64>(mgr + offsetof(GuideManager, guides)) + 8ull * k);
            if (R<u8>(g + offsetof(Guide, fading)) != 0 || R<u8>(g + offsetof(Guide, moving)) != 0 || R<u8>(g + offsetof(Guide, counts_down)) == 0 || GuidePmf(g, offsetof(Guide, countdown_function), offsetof(Guide, countdown_adjustment)) == 0) {
                continue;
            }
            s32 left = R<s32>(g + offsetof(Guide, shown_left)) - 1;
            left = left < 0 ? 0 : left;
            W<s32>(g + offsetof(Guide, shown_left), left);
            if (left > 0) {
                if (R<u32>(g + offsetof(Guide, state)) == 4) {
                    W<u8>(g + offsetof(Guide, alpha_settled), 0);
                    if (GuideFadeSetup(g)) {
                        W<u32>(g + offsetof(Guide, state), 5);
                    }
                } else {
                    W<u8>(g + offsetof(Guide, alpha_settled), 1);
                }
            } else {
                s32 round = 1;
                if (R<u32>(g + offsetof(Guide, round_count)) != 0) {
                    const s32 cur = R<s32>(g + offsetof(Guide, round)), last = R<s32>(g + offsetof(Guide, round_count));
                    round = cur >= last ? last : cur + 1;
                }
                W<s32>(g + offsetof(Guide, round), round);
                GuideFade(g, 1, Gf(At::Number0_6));
            }
        }
    }
    // 5. the panels: a 9-slice frame around each guide, its parts, the button icons
    const u32 count = R<u32>(mgr + offsetof(GuideManager, guides.count));
    if (count == 0) {
        return 1ull << 63;
    }
    const u64 screen = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, config)) + offsetof(GameConfig, screen));
    const float sw = static_cast<float>(static_cast<s64>(static_cast<u32>(screen)));
    const float sh = static_cast<float>(static_cast<s64>(screen >> 32));
    const float sx = sw * Gf(At::Number0_000520833_2), sy = sh * Gf(At::Number0_000925926_2);
    const float cw = sw * Gf(At::Number0_00833333), ch = sh * Gf(At::Number0_0148148);
    alignas(8) float scale[2] = {sx, sy};
    const float a28 = Gf(At::Number0_25_2), a30 = Gf(At::Number0_5_7), a34 = Gf(At::Number0_75), a2c = Gf(At::Number16), a1c = Gf(At::NumberMinus32);
    for (u32 i = 0; i != count; ++i) {
        const u64 g = R<u64>(R<u64>(mgr + offsetof(GuideManager, guides)) + 8ull * i);
        gd_panels.fetch_add(1, std::memory_order_relaxed);
        SpriteTexture(R<u64>(g + offsetof(Guide, panel.texture)));
        const u32 color = R<u32>(g + offsetof(Guide, panel.colour));
        const float x0 = R<float>(g + offsetof(Guide, panel.place)), y0 = R<float>(g + offsetof(Guide, panel.place[1]));
        const float ew = a1c + R<float>(g + offsetof(Guide, panel_size)), eh = a1c + R<float>(g + offsetof(Guide, panel_size[1]));
        const float w = 0.f > ew ? 0.f : ew, h = 0.f > eh ? 0.f : eh;
        const float X0 = sx * x0, WS = sx * w, HS = sy * h, Y0 = sy * y0;
        const float x1 = a2c + x0, X1 = x1 * sx, X2 = (x1 + w) * sx;
        const float y1 = a2c + y0, Y1 = y1 * sy, Y2 = (y1 + h) * sy;
        Sprite(color, X0, Y0, cw, ch, 0.f, 0.f, a28, a28);
        Sprite(color, X1, Y0, WS, ch, a28, 0.f, a30, a28);
        Sprite(color, X2, Y0, cw, ch, a30, 0.f, a34, a28);
        Sprite(color, X0, Y1, cw, HS, 0.f, a28, a28, a30);
        Sprite(color, X1, Y1, WS, HS, a28, a28, a30, a30);
        Sprite(color, X2, Y1, cw, HS, a30, a28, a34, a30);
        Sprite(color, X0, Y2, cw, ch, 0.f, a30, a28, a34);
        Sprite(color, X1, Y2, WS, ch, a28, a30, a30, a34);
        Sprite(color, X2, Y2, cw, ch, a30, a30, a34, a34);
        if (R<u32>(g + offsetof(Guide, first_part.length)) != 0) {
            CallA(At::GuideFirstPartSet, g + offsetof(Guide, first_part), reinterpret_cast<u64>(scale));
        }
        CallA(At::GuideFirstPartSet, g + offsetof(Guide, main_part), reinterpret_cast<u64>(scale));
        if (R<u8>(g + offsetof(Guide, shows_buttons)) != 0) {
            SpriteTexture(R<u64>(g + offsetof(Guide, button_part.texture)));
            const u8 alpha = R<u8>(g + offsetof(Guide, button_part.colour[3]));
            W<u8>(g + offsetof(Guide, first_tint[3]), alpha);
            W<u8>(g + offsetof(Guide, second_tint[3]), alpha);
            W<u8>(g + offsetof(Guide, third_tint[3]), alpha);
            for (u32 k = 0, n = R<u32>(g + offsetof(Guide, buttons.count)); k < n; ++k) {
                const u64 e = R<u64>(R<u64>(g + offsetof(Guide, buttons)) + 8ull * k);
                u64 tint;
                if (R<u8>(e + offsetof(GuideButton, switches_tint)) != 0) {
                    tint = R<u8>(e + offsetof(GuideButton, switched)) != 0 ? g + offsetof(Guide, second_tint) : g + offsetof(Guide, first_tint);
                } else {
                    tint = R<u8>(e + offsetof(GuideButton, takes_third_tint)) != 0 ? g + offsetof(Guide, third_tint) : g + offsetof(Guide, first_tint);
                }
                Sprite(R<u32>(tint), (R<float>(e + offsetof(GuideButton, place)) + R<float>(g + offsetof(Guide, button_part.place))) * sx, (R<float>(e + offsetof(GuideButton, place[1])) + R<float>(g + offsetof(Guide, button_part.place[1]))) * sy,
                       Gf(At::Number0_0166667) * sw, Gf(At::Number0_0296296) * sh, R<float>(e + offsetof(GuideButton, texture_corners)), R<float>(e + offsetof(GuideButton, texture_corners[1])), R<float>(e + offsetof(GuideButton, texture_corners[2])),
                       R<float>(e + offsetof(GuideButton, texture_corners[3])));
                gd_icons.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (R<u64>(g + offsetof(Guide, second_part.texture)) != 0) {
            CallA(At::GuideFirstPartSet, g + offsetof(Guide, second_part), reinterpret_cast<u64>(scale));
        }
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> fur_ns{0}, fur_runs{0}, fur_parts{0}, fur_setups{0}, fur_records{0};

u32 InternCreate(u64 text, u32 length) {
    const u64 hash = CallA(At::NameHash, text);
    return static_cast<u32>(CallA(At::NameId, text, hash & 0xffffffffu, u64{length}, u64{1}));
}
/// Whether `owner` is `p` or above it on the parent chain (+ 0x38), stopping at an object named "_world".
bool FurUnder(u64 p, u64 owner) {
    if (p == owner) {
        return true;
    }
    for (;;) {
        const u32 world = InternFixed(Global(At::TextWorld), 6); // "_world"
        NameUnref(world);
        if (R<u32>(p + offsetof(SceneNode, name)) == world) {
            return false;
        }
        p = R<u64>(p + offsetof(SceneNode, parent));
        if (p == owner) {
            return true;
        }
    }
}
/// A counted-pointer array resized to exactly `n` bytes of slots (the engine's shrink / grow to a fixed capacity, align 8).
void FurRealloc(u64 a, u32 bytes) {
    const u64 old = R<u64>(a);
    u64 fresh;
    if (old != 0) {
        const u64 owner = AllocatorOf(old);
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, old, bytes, 8, 1);
    } else {
        const u64 owner = AllocatorAt(R<u32>(a + offsetof(GameArray, allocator)));
        fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, bytes, 8, 1);
    }
    W<u64>(a, fresh);
}
/// First frame of a fur control: its six fur slots (+ 0x60: FurWing00..02, FurTail00..02) from the "FurType" list items owned by the body.
void FurSlots(u64 f, u64 body) {
    const u64 types = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, object_manager));
    const u32 type = InternFixed(Global(At::TextFurType), 7); // "FurType"
    u64 list = 0;
    for (u64 n = R<u64>(types + offsetof(ObjectManager, buckets) + 8ull * (type & 0xff)); n != 0; n = R<u64>(n + offsetof(ObjectBucket, next))) {
        if (R<u32>(n) == type && R<u32>(n + offsetof(ObjectBucket, second_name)) == type) {
            list = R<u64>(n + offsetof(ObjectBucket, objects));
            break;
        }
    }
    NameUnref(type);
    if (list == 0) {
        return;
    }
    fur_setups.fetch_add(1, std::memory_order_relaxed);
    const u64 a = f + offsetof(FurControl, slots);
    const u64 cc = R<u64>(a + offsetof(GameArray, count));
    const u32 old = static_cast<u32>(cc), count = old + 6;
    W<u32>(a + offsetof(GameArray, count), count);
    if (count > static_cast<u32>(cc >> 32)) {
        W<u32>(a + offsetof(GameArray, capacity), count);
        FurRealloc(a, count * 8);
    }
    for (u32 k = 0; k < 6; ++k) {
        W<u64>(R<u64>(a) + 8ull * (old + k), 0);
    }
    static constexpr u64 kNames[6] = {At::TextFurWing00, At::TextFurWing01, At::TextFurWing02, At::TextFurTail00, At::TextFurTail01, At::TextFurTail02};
    for (u32 i = 0; i < R<u32>(list + offsetof(GameArray, count)); ++i) {
        const u64 it = R<u64>(R<u64>(list) + 8ull * i);
        if (R<u32>(it + offsetof(FurSlotItem, active)) == 0 || !FurUnder(R<u64>(it + offsetof(FurSlotItem, owner_node)), body)) {
            continue;
        }
        for (u32 k = 0; k < 6; ++k) {
            const u32 id = InternFixed(Global(kNames[k]), 9);
            const u32 name = R<u32>(R<u64>(R<u64>(list) + 8ull * i) + offsetof(FurSlotItem, slot_name));
            NameUnref(id);
            if (name == id) {
                SwapRef(R<u64>(a) + 8ull * k, R<u64>(R<u64>(R<u64>(list) + 8ull * i) + offsetof(FurSlotItem, owner_node)));
            }
        }
    }
    u64 q = R<u64>(a + offsetof(GameArray, count));
    for (u32 j = 0; j < static_cast<u32>(q); ++j) {
        if (R<u64>(R<u64>(a) + 8ull * j) != 0) {
            return;
        }
    }
    for (u32 j = 0; j < static_cast<u32>(q);) {
        const u64 at = R<u64>(a) + 8ull * j;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        q = R<u64>(a + offsetof(GameArray, count));
        ++j;
    }
    W<u32>(a + offsetof(GameArray, count), 0);
    if (static_cast<u32>(q >> 32) != 0) {
        W<u32>(a + offsetof(GameArray, capacity), 0);
        FurRealloc(a, 0);
    }
}
/// The fur parameter objects (+ 0x178, one per fur part in + 0x38): bounds reset, a free "<base>_param_NN" name found and its object
/// made (class [FurParameterClassRecord]), the part's two textures referenced, and the base name's hash.
void FurParams(u64 f) {
    CallA(At::FurPartsAdd, f + offsetof(FurControl, parts), R<u64>(f + offsetof(FurControl, owner_node)));
    const u32 n = R<u32>(f + offsetof(FurControl, parts.count));
    if (n == 0) {
        return;
    }
    const u64 a = f + offsetof(FurControl, params);
    u64 q = R<u64>(a + offsetof(GameArray, count));
    for (u32 j = 0; j < static_cast<u32>(q);) {
        const u64 at = R<u64>(a) + 8ull * j;
        if (const u64 o = R<u64>(at); o != 0) {
            W<u64>(at, 0);
            Release(o);
        }
        q = R<u64>(a + offsetof(GameArray, count));
        ++j;
    }
    W<u32>(a + offsetof(GameArray, count), 0);
    if (static_cast<u32>(q >> 32) != n) {
        W<u32>(a + offsetof(GameArray, capacity), n);
        FurRealloc(a, n * 8);
    }
    W<u32>(a + offsetof(GameArray, count), n);
    for (u32 j = 0; j < R<u32>(a + offsetof(GameArray, count)); ++j) {
        W<u64>(R<u64>(a) + 8ull * j, 0);
    }
    for (u32 i = 0; i < R<u32>(f + offsetof(FurControl, parts.count)); ++i) {
        const u64 c = R<u64>(R<u64>(f + offsetof(FurControl, parts)) + 8ull * i);
        for (const auto& [at, v] : {std::pair{u32{offsetof(FurPart, bounds_low)}, 0xc1f00000u}, {u32{offsetof(FurPart, bounds_low[1])}, 0xc1f00000u}, {u32{offsetof(FurPart, bounds_low[2])}, 0xc1f00000u}, {u32{offsetof(FurPart, bounds_low[3])}, 0x3f800000u},
                                    {u32{offsetof(FurPart, bounds_high)}, 0x41f00000u}, {u32{offsetof(FurPart, bounds_high[1])}, 0x41f00000u}, {u32{offsetof(FurPart, bounds_high[2])}, 0x41f00000u}, {u32{offsetof(FurPart, bounds_high[3])}, 0x3f800000u}}) {
            W<u32>(c + at, v);
        }
        const u64 m = R<u64>(c + offsetof(FurPart, material));
        if (m == 0) {
            continue;
        }
        const char* full = NameTextOf(R<u32>(R<u64>(c + offsetof(FurPart, owner_node)) + offsetof(SceneNode, part_name)));
        const char* base = full;
        if (full != nullptr && std::strchr(full, '/') != nullptr) {
            const char* at = full;
            for (;;) {
                const char* next = std::strchr(at + 1, '/');
                base = at + 1;
                if (next == nullptr) {
                    break;
                }
                at = next;
            }
        }
        char text[0x200];
        for (u32 k = 0;; ++k) {
            reinterpret_cast<int(PS4_SYSV_ABI*)(char*, const char*, ...)>(Global(At::LibFormatText))(
                text, reinterpret_cast<const char*>(Global(At::TextNumberedNameFormat)), base, reinterpret_cast<const char*>(Global(At::TextParam)), k);
            u32 id = 0;
            if (text[0] != 0) {
                id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
            }
            const u64 live = NamedLive(id);
            NameUnref(id);
            if (live == 0) {
                break;
            }
        }
        u32 id = 0;
        if (text[0] != 0) {
            id = InternFixed(reinterpret_cast<u64>(text), static_cast<u32>(std::strlen(text)));
        }
        u32 key = id;
        const u64 param = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::FurParameterClassRecord)), reinterpret_cast<u64>(&key), u64{0});
        SwapRef(R<u64>(f + offsetof(FurControl, params)) + 8ull * i, param);
        NameUnref(id);
        SwapRef(R<u64>(R<u64>(f + offsetof(FurControl, params)) + 8ull * i) + offsetof(FurParam, strands), R<u64>(m + offsetof(FurMaterial, strands)));
        SwapRef(R<u64>(R<u64>(f + offsetof(FurControl, params)) + 8ull * i) + offsetof(FurParam, shape), R<u64>(m + offsetof(FurMaterial, shape)));
        u32 h[3] = {0xdeadbeefu, 0xdeadbeefu, 0xdeadbeefu};
        CallA(At::HashOfText, reinterpret_cast<u64>(h), reinterpret_cast<u64>(base), u64{static_cast<u32>(std::strlen(base))});
        u32 aa = h[0], b = h[1], cc = h[2];
        const auto rol = [](u32 x, u32 r) { return (x << r) | (x >> (32 - r)); };
        cc ^= b;
        cc -= rol(b, 14);
        aa ^= cc;
        aa -= rol(cc, 11);
        b ^= aa;
        b -= rol(aa, 25);
        cc ^= b;
        cc -= rol(b, 16);
        aa ^= cc;
        aa -= rol(cc, 4);
        b ^= aa;
        b -= rol(aa, 14);
        cc ^= b;
        cc -= rol(b, 24);
        W<u32>(R<u64>(R<u64>(f + offsetof(FurControl, params)) + 8ull * i) + offsetof(FurParam, name_hash), cc);
    }
}
/// The fur buffers in the effect world (+ 0x108 of [Game]): kind 0 or 1 records (one per fur part, WriteFurWords writes its words) and,
/// for kind 1, a kind 2 record of the skin bits (+ 0x1a8 skin set: per "_skin_#" entry its name hash SkinNameHash, count and bits).
u64 FurRecords(u64 f, u32 kind, u32 fill, u64 buffer, bool skin) {
    const u32 parts = R<u32>(f + offsetof(FurControl, parts.count));
    W<u32>(buffer, parts + (skin ? 1 : 0));
    u64 cur = buffer + offsetof(FurRecordList, records) + sizeof(FurRecord) * (parts + (skin ? 1 : 0));
    const auto record = [&](u32 i) -> u64 {
        return static_cast<s32>(i) >= 0 && R<s32>(buffer) > static_cast<s32>(i) ? buffer + offsetof(FurRecordList, records) + sizeof(FurRecord) * i : 0;
    };
    u32 i = 0;
    for (; i < R<u32>(f + offsetof(FurControl, parts.count)); ++i) {
        const u32 words = static_cast<u32>(CallA(At::WriteFurWords, R<u64>(R<u64>(R<u64>(f + offsetof(FurControl, parts)) + 8ull * i) + offsetof(FurPart, material)), cur, u64{fill}));
        const u64 r = record(i);
        W<u32>(r, kind);
        W<u32>(r + offsetof(FurRecord, byte_count), words * 4);
        W<u32>(r + offsetof(FurRecord, start), static_cast<u32>(cur) - static_cast<u32>(buffer));
        cur += 4ull * words;
        fur_records.fetch_add(1, std::memory_order_relaxed);
    }
    if (skin) {
        if (const u64 s = R<u64>(f + offsetof(FurControl, skin_set)); s != 0) {
            CallA(At::SkinSetSettle, s + offsetof(SkinSet, entries));
            u32 total = R<u32>(s + offsetof(SkinSet, entries.count));
            for (u32 k = 0, n = R<u32>(s + offsetof(SkinSet, entries.count)); k < n; ++k) {
                total += R<u32>(R<u64>(s + offsetof(SkinSet, entries)) + sizeof(SkinEntry) * k + offsetof(SkinEntry, bit_count)) << 16;
            }
            SpinUnlock(s + offsetof(SkinSet, entries.lock));
            W<u32>(cur, total);
            CallA(At::SkinSetSettle, s + offsetof(SkinSet, entries));
            u32 w = 1;
            for (u32 k = 0, n = R<u32>(s + offsetof(SkinSet, entries.count)); k < n; ++k) {
                const u64 e = R<u64>(s + offsetof(SkinSet, entries)) + sizeof(SkinEntry) * k;
                if (R<u64>(e + offsetof(SkinEntry, bits)) == 0) {
                    continue;
                }
                W<u32>(cur + 4ull * w, static_cast<u32>(CallA(At::SkinNameHash, reinterpret_cast<u64>(NameTextOf(R<u32>(R<u64>(e) + offsetof(SceneNode, name)))))));
                W<u32>(cur + 4ull * (w + 1), R<u32>(e + offsetof(SkinEntry, bit_count)));
                u32 j = 0;
                for (; j < R<u32>(e + offsetof(SkinEntry, bit_count)); ++j) {
                    W<u32>(cur + 4ull * (w + 2 + j), R<u32>(R<u64>(e + offsetof(SkinEntry, bits)) + 4ull * j));
                }
                w += j + 2;
            }
            SpinUnlock(s + offsetof(SkinSet, entries.lock));
            const u64 r = record(i);
            W<u32>(r, 2);
            W<u32>(r + offsetof(FurRecord, byte_count), w * 4);
            W<u32>(r + offsetof(FurRecord, start), static_cast<u32>(cur) - static_cast<u32>(buffer));
            cur += 4ull * w;
        }
    }
    return cur;
}
float FurPow(float x) {
    return reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibPower))(x, Gf(At::Number0_454545));
}
/// A colour from three bytes and a strength, linearised (x^(1/2.2)... as the engine's powf) into a material vector.
void FurColor(u64 dst, u64 f, u32 bytes, u32 strength) {
    const float k = Gf(At::Number0_00392157) * R<float>(f + strength);
    const float c2 = k * static_cast<float>(R<u8>(ItemAt<u8>(f + bytes, 2)));
    const float c1 = static_cast<float>(R<u8>(ItemAt<u8>(f + bytes, 1))) * k;
    const float c0 = static_cast<float>(R<u8>(f + bytes)) * k;
    const float p2 = FurPow(c2);
    const float p1 = FurPow(c1);
    const float p0 = FurPow(c0);
    W<float>(dst, p2);
    W<float>(ItemAt<float>(dst, 1), p1);
    W<float>(ItemAt<float>(dst, 2), p0);
    W<u32>(ItemAt<float>(dst, 3), 0);
}
} // namespace

u64 FurBody();
u64 PS4_SYSV_ABI FurControlTick(u64, u64, u64, u64, u64, u64, u64, u64) {
    const auto t0 = std::chrono::steady_clock::now();
    const u64 r = FurBody();
    fur_ns.fetch_add(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    return r;
}
u64 FurBody() {
    fur_runs.fetch_add(1, std::memory_order_relaxed);
    struct alignas(8) {
        u64 data;
        u32 count, capacity, allocator, lock;
    } furs{0, 0, 0, ThreadAllocatorIndex(), 0};
    CallA(At::LiveObjectsOfClass, R<u64>(Global(At::PaintComponentClass)), reinterpret_cast<u64>(&furs));
    const s32 n = static_cast<s32>(furs.count);
    for (s32 fi = 0; fi < n; ++fi) {
        const u64 f = R<u64>(furs.data + 8ull * fi);
        const u64 body = R<u64>(f + offsetof(FurControl, owner_node));
        if (body == 0 || (R<u8>(body + offsetof(SceneNode, state_flags)) & 1) == 0) {
            continue;
        }
        fur_parts.fetch_add(1, std::memory_order_relaxed);
        const u32 saved = R<u32>(f + offsetof(FurControl, carried_bits));
        W<u32>(f + offsetof(FurControl, carried_bits), 0);
        // 1. whose fur (Trico "Condor" or the bird "Arico"), once
        if ((R<u32>(f + offsetof(FurControl, fur_bits)) & 0x38) == 0) {
            W<u32>(f + offsetof(FurControl, fur_bits), R<u32>(f + offsetof(FurControl, fur_bits)) | 0x20);
            const u32 condor = InternCreate(Global(At::CondorName), 6);
            const u64 c = NamedOfClass(condor, At::NamedClass);
            NameUnref(condor);
            if (c != 0 && FurUnder(body, c)) {
                W<u32>(f + offsetof(FurControl, fur_bits), (R<u32>(f + offsetof(FurControl, fur_bits)) & 0xffff3fd7u) | 0xc008);
            }
            const u32 arico = InternCreate(Global(At::TextArico), 5);
            const u64 b = NamedOfClass(arico, At::NamedClass);
            NameUnref(arico);
            if (b != 0 && FurUnder(body, b)) {
                W<u32>(f + offsetof(FurControl, fur_bits), (R<u32>(f + offsetof(FurControl, fur_bits)) & ~0x30u) | 0x10);
            }
        }
        // 2. the six fur slots and which of them show (+ 0x58 picks a mask)
        if (R<u32>(f + offsetof(FurControl, slots.count)) == 0) {
            FurSlots(f, body);
        }
        if (R<u32>(f + offsetof(FurControl, slots.count)) != 0) {
            const s32 pick = R<s32>(f + offsetof(FurControl, wanted_look));
            W<s32>(f + offsetof(FurControl, shown_look), pick);
            const u64 mask = static_cast<u64>(static_cast<s64>(pick)) <= 5 ? R<u64>(Global(At::FurLookMasks) + 8ull * static_cast<u32>(pick)) : 0;
            for (u32 j = 0; j < 6; ++j) {
                if (const u64 s = R<u64>(R<u64>(f + offsetof(FurControl, slots)) + 8ull * j); s != 0) {
                    W<u32>(s + offsetof(SceneNode, state_flags), ((mask >> j) & 1) != 0 ? R<u32>(s + offsetof(SceneNode, state_flags)) & ~0x200u : R<u32>(s + offsetof(SceneNode, state_flags)) | 0x200);
                }
            }
        }
        // 3. owner parts: wind (+ 0x1b0), the shape component and its two weights, the skin set
        if (R<u64>(f + offsetof(FurControl, wind)) == 0) {
            WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
            CallA(At::FurWindStart, body, f + offsetof(FurControl, wind));
            WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        }
        if (const u64 x = R<u64>(f + offsetof(FurControl, wind)); x != 0) {
            W<u32>(x + offsetof(FurStrands, wind_word), R<u32>(f + offsetof(FurControl, wind_word)));
        }
        if (const u64 g = R<u64>(f + offsetof(FurControl, shape_component)); g != 0) {
            if ((R<u8>(f + offsetof(FurControl, fur_bits)) & 4) == 0) {
                for (u32 k = 0; k < R<u32>(g + offsetof(FurShapeComponent, weights.count)); ++k) {
                    W<float>(f + offsetof(FurControl, weights) + 4ull * k, R<float>(R<u64>(f + offsetof(FurControl, weight_scales)) + 4ull * k) * R<float>(R<u64>(g + offsetof(FurShapeComponent, weights)) + 4ull * k));
                }
                W<u64>(f + offsetof(FurControl, shape_weights), R<u64>(g + offsetof(FurShapeComponent, shape_weights)));
            }
        } else {
            u32 next = 0;
            u64 c = NextComponent(body, At::ShapeComponentClass, next);
            if (c == 0) {
                if (const u64 p = R<u64>(body + offsetof(SceneNode, parent)); p != 0) {
                    next = 0;
                    c = NextComponent(p, At::ShapeComponentClass, next);
                }
            }
            SwapRef(f + offsetof(FurControl, shape_component), c);
            if (R<u64>(f + offsetof(FurControl, first_weight_source)) == 0) {
                const u64 parent = R<u64>(body + offsetof(SceneNode, parent));
                WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                CallA(At::FurWeightBind, parent, Global(At::FurFirstWeightCallback), f + offsetof(FurControl, first_weight_source));
                WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
            }
            if (R<u64>(f + offsetof(FurControl, second_weight_source)) == 0) {
                const u64 parent = R<u64>(body + offsetof(SceneNode, parent));
                WorldReadLock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
                CallA(At::FurWeightBind, parent, Global(At::FurSecondWeightCallback), f + offsetof(FurControl, second_weight_source));
                WorldReadUnlock(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
            }
            if (R<u64>(f + offsetof(FurControl, first_weight_source)) != 0 && R<u64>(f + offsetof(FurControl, second_weight_source)) != 0) {
                W<u32>(f + offsetof(FurControl, shape_weights), R<u32>(R<u64>(f + offsetof(FurControl, first_weight_source)) + offsetof(FurWeightSource, weight)));
                W<u32>(f + offsetof(FurControl, shape_weights[1]), R<u32>(R<u64>(f + offsetof(FurControl, second_weight_source)) + offsetof(FurWeightSource, weight)));
            }
        }
        if (R<u32>(f + offsetof(FurControl, params.count)) != 0) {
            const bool alt = R<u32>(f + offsetof(FurControl, kind_hash)) == 0xe664a436u;
            const u64 s1 = Global(alt ? At::FurSecondWeightParamsOther : At::FurSecondWeightParams), s2 = Global(alt ? At::FurFirstWeightParamsOther : At::FurFirstWeightParams);
            const auto param = [&](u32 j) { return R<u64>(R<u64>(R<u64>(f + offsetof(FurControl, params)) + 8ull * j) + offsetof(FurParam, shape)); };
            for (u32 k = 0; k < R<u32>(f + offsetof(FurControl, params.count)); ++k) {
                W<u32>(param(k) + offsetof(FurShape, scale), R<u32>(f + offsetof(FurControl, shape_scale)));
            }
            for (u32 k = 0; k < 3; ++k) {
                if (const u32 j = R<u32>(s2 + 4 * k); j < R<u32>(f + offsetof(FurControl, params.count))) {
                    W<float>(param(j) + offsetof(FurShape, scale), R<float>(f + offsetof(FurControl, shape_scale)) * R<float>(f + offsetof(FurControl, shape_weights)));
                }
                if (const u32 j = R<u32>(s1 + 4 * k); j < R<u32>(f + offsetof(FurControl, params.count))) {
                    W<float>(param(j) + offsetof(FurShape, scale), R<float>(f + offsetof(FurControl, shape_scale)) * R<float>(f + offsetof(FurControl, shape_weights[1])));
                }
            }
        }
        if (const u64 q = R<u64>(f + offsetof(FurControl, fur_bits)); (static_cast<u32>(q) & 0x10000) != 0) {
            W<u32>(f + offsetof(FurControl, fur_bits), static_cast<u32>(q) & 0xfff9ffffu);
            W<u32>(f + offsetof(FurControl, carried_bits), static_cast<u32>(q >> 32) | 0x10000);
        }
        if ((saved & 0x10000) != 0) {
            u32 flag = 0x40000;
            if (const u64 s = R<u64>(f + offsetof(FurControl, skin_set)); s != 0) {
                CallA(At::SkinSetSettle, s + offsetof(SkinSet, entries));
                float total = 0.f, set = 0.f;
                for (u32 k = 0, cnt = R<u32>(s + offsetof(SkinSet, entries.count)); k < cnt; ++k) {
                    const u64 e = R<u64>(s + offsetof(SkinSet, entries)) + sizeof(SkinEntry) * k;
                    const u64 bits = R<u64>(e + offsetof(SkinEntry, bits));
                    if (bits == 0 || std::strstr(NameTextOf(R<u32>(R<u64>(e) + offsetof(SceneNode, name))), "_skin_#") == nullptr) {
                        continue;
                    }
                    const u32 m = R<u32>(e + offsetof(SkinEntry, bit_count));
                    total = static_cast<float>(static_cast<s64>(m)) + total;
                    for (u32 j = 0; j < m; ++j) {
                        if (R<u32>(bits + 4ull * j) != 0) {
                            set = set + Gf(At::Number1_10);
                        }
                    }
                }
                SpinUnlock(s + offsetof(SkinSet, entries.lock));
                flag = set / total >= Gf(At::Number0_95) ? 0x20000 : 0x40000;
            }
            W<u32>(f + offsetof(FurControl, fur_bits), R<u32>(f + offsetof(FurControl, fur_bits)) | flag);
        }
        if (const u64 s = R<u64>(f + offsetof(FurControl, skin_set)); s != 0) {
            W<u64>(s + offsetof(SkinSet, colour), R<u64>(f + offsetof(FurControl, skin_colour)));
            if ((R<u32>(f + offsetof(FurControl, fur_bits)) & 0x12000) != 0) {
                W<u32>(s + offsetof(SkinSet, skin_bits), R<u32>(s + offsetof(SkinSet, skin_bits)) | 4);
            }
        } else {
            u32 next = 0;
            SwapRef(f + offsetof(FurControl, skin_set), NextComponent(body, At::FurSkinSetClass, next));
        }
        if (R<u32>(f + offsetof(FurControl, shells.count)) == 0) {
            CallA(At::FurShellsAdd, f + offsetof(FurControl, shells), R<u64>(f + offsetof(FurControl, owner_node)));
            if (R<u32>(f + offsetof(FurControl, shells.count)) >= 2) {
                for (u32 k = 1; k < R<u32>(f + offsetof(FurControl, shells.count)); ++k) {
                    const u64 s = R<u64>(R<u64>(f + offsetof(FurControl, shells)) + 8ull * k);
                    W<u32>(s + offsetof(SceneNode, state_flags), R<u32>(s + offsetof(SceneNode, state_flags)) | 0x200);
                }
            }
        }
        if (R<u32>(f + offsetof(FurControl, params.count)) == 0) {
            FurParams(f);
        }
        // 4. Trico's fur buffers to the GPU side (timers + 0x1d0 / + 0x1d4 / + 0x1d8)
        if ((R<u8>(f + offsetof(FurControl, fur_bits)) & 8) != 0) {
            const u64 fx = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data));
            const u64 timers = R<u64>(f + offsetof(FurControl, restore_frames));
            u32 left = 0;
            if (static_cast<u32>(timers) != 0) {
                left = static_cast<u32>(timers) - 1;
                W<u32>(f + offsetof(FurControl, restore_frames), left);
            }
            if (R<u32>(fx + offsetof(SaveData, restores_fur)) != 0) {
                W<u32>(f + offsetof(FurControl, fur_bits), R<u32>(f + offsetof(FurControl, fur_bits)) | 0x4000);
                left = 5;
                W<u32>(f + offsetof(FurControl, restore_frames), 5);
            }
            u32 wait = static_cast<u32>(timers >> 32);
            if (R<u32>(fx + offsetof(SaveData, saves_fur)) != 0) {
                if (left == 0) {
                    W<u32>(f + offsetof(FurControl, fur_bits), R<u32>(f + offsetof(FurControl, fur_bits)) | 0x1000);
                }
                W<u32>(fx + offsetof(SaveData, saves_fur), 0);
                wait = R<u32>(f + offsetof(FurControl, save_frames));
            }
            if (static_cast<s32>(wait) > 0) {
                W<u32>(f + offsetof(FurControl, save_frames), wait - 1);
                if (wait - 1 == 0) {
                    const u64 w = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data));
                    const u64 buffer = R<u64>(w + offsetof(SaveData, fur_buffer));
                    if (static_cast<u32>(FurRecords(f, 0, 1, buffer, false)) != static_cast<u32>(buffer)) {
                        SpinLock(w + offsetof(SaveData, lock));
                        CallA(At::LibCopyMemory, R<u64>(w + offsetof(SaveData, save_memory)) + offsetof(SaveMemory, fur), R<u64>(w + offsetof(SaveData, fur_buffer)), u64{sizeof(SaveMemory::fur)});
                        CallA(At::UserSaveNote, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, user_record)), R<u64>(w + offsetof(SaveData, save_memory)));
                        SpinUnlock(w + offsetof(SaveData, lock));
                    }
                }
            }
            if ((R<u32>(f + offsetof(FurControl, fur_bits)) & 0x1000) != 0) {
                W<u32>(f + offsetof(FurControl, save_frames), 3);
            }
            if (const s32 t = R<s32>(f + offsetof(FurControl, skin_frames)); t > 0) {
                W<s32>(f + offsetof(FurControl, skin_frames), t - 1);
                if (t - 1 == 0) {
                    const u64 w = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data));
                    const u64 buffer = R<u64>(w + offsetof(SaveData, skin_buffer));
                    if (static_cast<u32>(FurRecords(f, 1, 0, buffer, true)) != static_cast<u32>(buffer)) {
                        CallA(At::SaveStep, w);
                    }
                }
            }
            const u32 fl = R<u32>(f + offsetof(FurControl, fur_bits));
            if ((fl & 0x2000) != 0) {
                W<u32>(f + offsetof(FurControl, skin_frames), 3);
            }
            if ((fl & 0x4000) != 0 && static_cast<u32>(CallA(At::FurReady, f, u64{0})) != 0) {
                W<u32>(fx + offsetof(SaveData, restores_fur), 0);
            }
            if (static_cast<s16>(R<u16>(f + offsetof(FurControl, fur_bits))) < 0 && static_cast<u32>(CallA(At::FurReady, f, u64{1})) != 0) {
                W<u8>(f + offsetof(FurControl, fur_bits[1]), R<u8>(f + offsetof(FurControl, fur_bits[1])) & 0x7f);
            }
        }
        if (R<u32>(f + offsetof(FurControl, parts) + offsetof(GameArray, count)) == 0) {
            continue; // no parts yet: the engine leaves this control alone (015afe16), its one-time commands stay set
        }
        // 5. every fur part's material: flags, colours (powf 1/2.2), fur shape, wind, weights (+ 0x78, 24 of them), damping
        for (u32 pi = 0; pi < R<u32>(f + offsetof(FurControl, parts.count)); ++pi) {
            const u64 c = R<u64>(R<u64>(f + offsetof(FurControl, parts)) + 8ull * pi);
            if (const u64 mat = R<u64>(c + offsetof(FurPart, material)); mat != 0) {
                u32 fl = R<u32>(f + offsetof(FurControl, fur_bits));
                u32 mf = R<u32>(mat + offsetof(FurMaterial, material_bits));
                if ((fl & 0x1000) != 0) {
                    mf |= 0x20000000;
                    W<u32>(mat + offsetof(FurMaterial, material_bits), mf);
                    fl = R<u32>(f + offsetof(FurControl, fur_bits));
                }
                if ((fl & 0x2000) != 0) {
                    mf |= 0x2000000;
                    W<u32>(mat + offsetof(FurMaterial, material_bits), mf);
                    fl = R<u32>(f + offsetof(FurControl, fur_bits));
                }
                mf = (fl & 2) != 0 ? (mf | 0x10) : (mf & ~0x10u);
                W<u32>(mat + offsetof(FurMaterial, material_bits), mf);
                fl = R<u32>(f + offsetof(FurControl, fur_bits));
                if ((fl & 0x100) != 0) {
                    mf |= 0x10000000;
                    W<u32>(mat + offsetof(FurMaterial, material_bits), mf);
                    fl = R<u32>(f + offsetof(FurControl, fur_bits));
                }
                const bool still = (fl & 0x800) != 0;
                const float sway = still ? 0.f : R<float>(f + offsetof(FurControl, sway));
                const float wave = still ? 0.f : R<float>(f + offsetof(FurControl, wave));
                FurColor(mat + offsetof(FurMaterial, first_colour), f, offsetof(FurControl, first_colour), offsetof(FurControl, first_strength));
                FurColor(mat + offsetof(FurMaterial, second_colour), f, offsetof(FurControl, second_colour), offsetof(FurControl, second_strength));
                W<float>(mat + offsetof(FurMaterial, wave), wave);
                FurColor(mat + offsetof(FurMaterial, third_colour), f, offsetof(FurControl, third_colour), offsetof(FurControl, third_strength));
                FurColor(mat + offsetof(FurMaterial, fourth_colour), f, offsetof(FurControl, fourth_colour), offsetof(FurControl, fourth_strength));
                W<float>(mat + offsetof(FurMaterial, sway), sway);
                W<float>(mat + offsetof(FurMaterial, falloff_inverse), Gf(At::Number1_10) / R<float>(f + offsetof(FurControl, falloff)));
                W<u32>(mat + offsetof(FurMaterial, pattern_words[0]), R<u32>(f + offsetof(FurControl, pattern_word)));
                W<u32>(mat + offsetof(FurMaterial, pattern_words[1]), 0);
                W<u64>(mat + offsetof(FurMaterial, pattern_words[2]), 0);
                W<float>(mat + offsetof(FurMaterial, shares[0]), Gf(At::Number0_0333333) * R<float>(f + offsetof(FurControl, share_percents[0])));
                W<float>(mat + offsetof(FurMaterial, shares[1]), Gf(At::Number0_0333333) * R<float>(f + offsetof(FurControl, share_percents[1])));
                const float s = Gf(At::Number0_00392157) * R<float>(f + offsetof(FurControl, skin_strength));
                W<float>(mat + offsetof(FurMaterial, skin_colour), s * static_cast<float>(R<u8>(f + offsetof(FurControl, skin_colour[2]))));
                W<float>(mat + offsetof(FurMaterial, skin_colour[1]), s * static_cast<float>(R<u8>(f + offsetof(FurControl, skin_colour[1]))));
                W<float>(mat + offsetof(FurMaterial, skin_colour[2]), s * static_cast<float>(R<u8>(f + offsetof(FurControl, skin_colour))));
                W<float>(mat + offsetof(FurMaterial, skin_colour[3]), Gf(At::Number0_00392157) * static_cast<float>(R<u8>(f + offsetof(FurControl, skin_colour[3]))));
                W<u32>(mat + offsetof(FurMaterial, layer_state), R<u32>(f + offsetof(FurControl, layer_word)));
                W<float>(mat + offsetof(FurMaterial, layer_state[4]), static_cast<float>(R<s32>(f + offsetof(FurControl, layer_count))));
                W<u32>(mat + offsetof(FurMaterial, layer_state[8]), 0);
                W<float>(mat + offsetof(FurMaterial, layer_state[0xc]), 1.f);
                std::memcpy(reinterpret_cast<void*>(mat + offsetof(FurMaterial, layer_state[0x10])), reinterpret_cast<const void*>(f + offsetof(FurControl, state_words[0])), 16);
                W<float>(mat + offsetof(FurMaterial, layer_state[0x20]), NativeFrameRates::FurBristleShare(R<float>(f + offsetof(FurControl, layer_words[1]))));
                W<u32>(mat + offsetof(FurMaterial, layer_state[0x24]), R<u32>(f + offsetof(FurControl, layer_words[2])));
                W<u32>(mat + offsetof(FurMaterial, layer_state[0x28]), R<u32>(f + offsetof(FurControl, layer_words[0])));
                W<u32>(mat + offsetof(FurMaterial, layer_state[0x2c]), 0);
                float energy = 0.f;
                for (u32 k = 0; k < 0x18; k += 4) {
                    const float x0 = R<float>(f + offsetof(FurControl, weights) + 4ull * k);
                    const float x1 = k + 1 <= 0x14 ? R<float>(f + offsetof(FurControl, weights[1]) + 4ull * k) : 0.f;
                    const float x2 = k + 2 <= 0x14 ? R<float>(f + offsetof(FurControl, weights[2]) + 4ull * k) : 0.f;
                    const float x3 = k + 3 <= 0x14 ? R<float>(f + offsetof(FurControl, weights[3]) + 4ull * k) : 0.f;
                    W<float>(mat + offsetof(FurMaterial, weights) + 4ull * k, x0);
                    W<float>(mat + offsetof(FurMaterial, weights[1]) + 4ull * k, x1);
                    W<float>(mat + offsetof(FurMaterial, weights[2]) + 4ull * k, x2);
                    W<float>(mat + offsetof(FurMaterial, weights[3]) + 4ull * k, x3);
                    const float l0 = x3 * x3, l1 = x0 * x0, l2 = x1 * x1, l3 = x2 * x2;
                    energy = ((l0 + l2) + (l1 + l3)) + energy;
                }
                const float damp = energy > 0.f ? Gf(At::Number1_10) : Gf(At::Number0_85) * R<float>(mat + offsetof(FurMaterial, last_damping));
                W<float>(mat + offsetof(FurMaterial, last_damping), damp);
                W<float>(mat + offsetof(FurMaterial, damping), damp);
            }
            W<u32>(c + offsetof(FurPart, part_bits), (R<u32>(c + offsetof(FurPart, part_bits)) & ~1u) | (R<u32>(f + offsetof(FurControl, fur_bits)) & 1));
        }
        // 6. fur strands moving up while still pushed down flip back
        for (u32 pi = 0; pi < R<u32>(f + offsetof(FurControl, params.count)); ++pi) {
            const u64 x = R<u64>(R<u64>(R<u64>(f + offsetof(FurControl, params)) + 8ull * pi) + offsetof(FurParam, strands));
            for (u32 k = 0, cnt = R<u32>(x + offsetof(FurStrands, strands.count)); k != cnt; ++k) {
                const u64 v = R<u64>(R<u64>(x + offsetof(FurStrands, strands)) + 8ull * k);
                const float v60 = R<float>(v + offsetof(FurStrand, lift)), v50 = R<float>(v + offsetof(FurStrand, push));
                if (!(0.f >= v60) && v50 > 0.f) {
                    W<float>(v + offsetof(FurStrand, push), -v60);
                    W<float>(R<u64>(R<u64>(R<u64>(R<u64>(R<u64>(f + offsetof(FurControl, params)) + 8ull * pi) + offsetof(FurParam, strands)) + offsetof(FurStrands, strands)) + 8ull * k) + offsetof(FurStrand, lift), -v50);
                }
            }
        }
        W<u32>(f + offsetof(FurControl, fur_bits), R<u32>(f + offsetof(FurControl, fur_bits)) & 0xfffe8c7fu);
    }
    FreeBlock(furs.data);
    return 1ull << 63;
}

namespace {
std::atomic<u64> sp_runs{0}, sp_idle{0}, sp_skin{0};
std::atomic<u64> sp_messages{0}, sp_active{0}, sp_glyphs{0};
} // namespace

namespace {
std::atomic<u64> ov_runs{0}, ov_engine{0}, ov_fades{0}, ov_spinners{0};
using UiFill = void(PS4_SYSV_ABI*)(u64, u32, u64, u32, float, float, float, float, float, float, float, float);
/// FrameUiFill: a 2D textured quad (x, y, w, h, u0, v0, u1, v1) on the UI list [CurrentFrame] with an ARGB colour (texture 0 = plain colour).
void OvFill(u32 color, u64 texture, float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
    reinterpret_cast<UiFill>(Global(At::FrameUiFill))(R<u64>(Global(At::CurrentFrame)), color, texture, 0, x, y, w, h, u0, v0, u1, v1);
}
u32 TexW(u64 t) {
    const u64 d = R<u64>(t + offsetof(Texture, loaded_level));
    return d != 0 ? R<u32>(d + offsetof(TextureLevel, width)) : R<u32>(t + offsetof(Texture, width));
}
u32 TexH(u64 t) {
    const u64 d = R<u64>(t + offsetof(Texture, loaded_level));
    return d != 0 ? R<u32>(d + offsetof(TextureLevel, height)) : R<u32>(t + offsetof(Texture, height));
}
float FloorF(float x) {
    return std::floor(x); // roundss mode 9
}
/// The loading spinner: frame strip + 0x10 (frames = width / height), frame from the fraction of time t, 64 x 64 at screen centre - 128.
void OvSpinner(u64 o, float t) {
    ov_spinners.fetch_add(1, std::memory_order_relaxed);
    const u64 tex = R<u64>(o + offsetof(LoadingOverlay, spinner));
    const u32 frames = TexW(tex) / TexH(tex);
    const u64 app = R<u64>(Global(At::App));
    const float n = static_cast<float>(static_cast<s64>(frames));
    const float step = Gf(At::Number1_6) / n;
    const float whole = static_cast<float>(static_cast<u32>(static_cast<s64>(t)));
    const float u0 = FloorF((t - whole) * n) * step;
    const u64 screen = R<u64>(app + offsetof(GameApp, display_width));
    const float x = FloorF(static_cast<float>(static_cast<u32>(screen)) + Gf(At::NumberMinus128));
    const float y = FloorF(static_cast<float>(static_cast<u32>(screen >> 32)) + Gf(At::NumberMinus128));
    OvFill(0xffffffffu, tex, x, y, Gf(At::Number64), Gf(At::Number64), u0, 0.f, u0 + step, Gf(At::Number1_6));
}
void OvBlack() {
    OvFill(0xff000000u, 0, 0.f, 0.f, Gf(At::Number1E09_2), Gf(At::Number1E09_2), 0.f, 0.f, Gf(At::Number1_6), Gf(At::Number1_6));
}
/// State 1: the fade list (+ 0x18, 0x28-byte entries: delay, fade in, hold, fade out, wait, texture + 0x18, step + 0x20; index + 0x30,
/// clock + 0xf8). Each entry: black screen, its picture centred at screen height / 1080 scale with the fade alpha; past the last entry the
/// list is freed and the spinner shows.
void OvFadeList(u64 o) {
    const u64 cc = R<u64>(o + offsetof(LoadingOverlay, fades.count));
    const s32 index = R<s32>(o + offsetof(LoadingOverlay, fade_index));
    if (static_cast<u32>(index) >= static_cast<u32>(cc)) {
        u64 q = cc;
        for (u32 i = 0; i < static_cast<u32>(q); ++i) {
            const u64 at = R<u64>(o + offsetof(LoadingOverlay, fades)) + sizeof(FadePicture) * i + offsetof(FadePicture, texture);
            if (const u64 tex = R<u64>(at); tex != 0) {
                W<u64>(at, 0);
                Release(tex);
            }
            q = R<u64>(o + offsetof(LoadingOverlay, fades.count));
        }
        W<u32>(o + offsetof(LoadingOverlay, fades.count), 0);
        if ((q >> 32) != 0) {
            W<u32>(o + offsetof(LoadingOverlay, fades.capacity), 0);
            const u64 data = R<u64>(o + offsetof(LoadingOverlay, fades));
            u64 fresh;
            if (data != 0) {
                const u64 owner = AllocatorAt(AllocatorIndexOf(data));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, resize)))(owner, data, 0, 8, 1);
            } else {
                const u64 owner = AllocatorAt(R<u32>(o + offsetof(LoadingOverlay, fades.allocator)));
                fresh = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(owner, offsetof(AllocatorFunctions, allocate)))(owner, 0, 8, 1);
            }
            W<u64>(o + offsetof(LoadingOverlay, fades), fresh);
        }
        W<u32>(o + offsetof(LoadingOverlay, fade_clock), 0);
        const float t = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, run_time));
        OvBlack();
        OvSpinner(o, t);
        return;
    }
    ov_fades.fetch_add(1, std::memory_order_relaxed);
    const u64 app = R<u64>(Global(At::App));
    const u64 e = R<u64>(o + offsetof(LoadingOverlay, fades)) + sizeof(FadePicture) * static_cast<u64>(static_cast<s64>(index));
    const float dt = R<float>(app + offsetof(GameApp, real_step));
    const float one = Gf(At::Number1_6);
    float alpha = 0.f;
    const auto clock = [&] { return R<float>(o + offsetof(LoadingOverlay, fade_clock)); };
    for (;;) {
        const s32 s = R<s32>(e + offsetof(FadePicture, step));
        if (s == 0) {
            W<u32>(o + offsetof(LoadingOverlay, fade_clock), 0);
            W<s32>(e + offsetof(FadePicture, step), R<s32>(e + offsetof(FadePicture, step)) + 1);
            continue;
        }
        if (s == 1) {
            if (clock() >= R<float>(e)) {
                W<s32>(e + offsetof(FadePicture, step), 100);
                W<float>(o + offsetof(LoadingOverlay, fade_clock), clock() - R<float>(e));
                continue;
            }
            break;
        }
        if (s == 100) {
            W<s32>(e + offsetof(FadePicture, step), 101);
            continue;
        }
        if (s == 101) {
            if (clock() >= R<float>(e + offsetof(FadePicture, fade_in))) {
                W<float>(o + offsetof(LoadingOverlay, fade_clock), clock() - R<float>(e + offsetof(FadePicture, fade_in)));
                W<s32>(e + offsetof(FadePicture, step), 200);
                alpha = one;
                continue;
            }
            alpha = clock() / R<float>(e + offsetof(FadePicture, fade_in));
            break;
        }
        if (s == 200) {
            if (clock() >= R<float>(e + offsetof(FadePicture, hold))) {
                W<float>(o + offsetof(LoadingOverlay, fade_clock), clock() - R<float>(e + offsetof(FadePicture, hold)));
                W<s32>(e + offsetof(FadePicture, step), 300);
                alpha = one;
                continue;
            }
            alpha = one;
            break;
        }
        if (s == 300) {
            if (clock() >= R<float>(e + offsetof(FadePicture, fade_out))) {
                W<s32>(e + offsetof(FadePicture, step), 400);
                alpha = 0.f;
                W<float>(o + offsetof(LoadingOverlay, fade_clock), clock() - R<float>(e + offsetof(FadePicture, fade_out)));
                continue;
            }
            alpha = (R<float>(e + offsetof(FadePicture, fade_out)) - clock()) / R<float>(e + offsetof(FadePicture, fade_out));
            break;
        }
        if (s == 400 && clock() >= R<float>(e + offsetof(FadePicture, wait))) {
            W<s32>(o + offsetof(LoadingOverlay, fade_index), R<s32>(o + offsetof(LoadingOverlay, fade_index)) + 1);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64, u64)>(Vcall(app, offsetof(AppFunctions, start_fade)))(app, 0x65, e + offsetof(FadePicture, fade_out), e + offsetof(FadePicture, step));
        }
        break;
    }
    OvBlack();
    if (const u64 tex = R<u64>(e + offsetof(FadePicture, texture)); tex != 0) {
        const u64 g = R<u64>(Global(At::App));
        const float sw = static_cast<float>(R<u32>(g + offsetof(GameApp, display_width)));
        const float sh = static_cast<float>(R<u32>(g + offsetof(GameApp, display_height)));
        const float scale = sh * Gf(At::Number0_000925926);
        const float w = static_cast<float>(TexW(tex)) * scale;
        const float x = FloorF((sw - w) * Gf(At::Number0_5_3));
        const float h = static_cast<float>(TexH(tex)) * scale;
        const float y = FloorF((sh - h) * Gf(At::Number0_5_3));
        const u32 color = (static_cast<u32>(static_cast<s32>(alpha * Gf(At::Number255))) << 24) | 0xffffffu;
        OvFill(color, tex, x, y, w, h, 0.f, 0.f, one, one);
    }
    W<float>(o + offsetof(LoadingOverlay, fade_clock), dt + R<float>(o + offsetof(LoadingOverlay, fade_clock)));
}
} // namespace

namespace {
std::atomic<u64> ov_loads{0}, ov_pictures{0};
u64 UiList() {
    const u64 a = R<u64>(Global(At::App));
    return R<u64>(a + offsetof(GameApp, overlay_batches) + 8ull * R<u32>(a + offsetof(GameApp, overlay_index)));
}
/// SetUiMaterial: the UI list's material for the next quads (one texture twice, no parameters).
void UiMaterial(u64 tex) {
    alignas(16) u32 zero[4] = {};
    alignas(16) float a[4] = {}, b[4] = {};
    CallA(At::SetUiMaterial, UiList(), reinterpret_cast<u64>(zero), tex, tex, reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), 0.f);
}
/// DrawUiQuad: an axis-aligned quad (x, y, w, h, u0, v0, u1, v1) with an ARGB colour.
void UiQuad(u32 color, float x, float y, float w, float h, float u0, float v0, float u1, float v1) {
    CallA(At::DrawUiQuad, x, y, w, h, u0, v0, u1, v1, UiList(), u64{color});
}
/// DrawUiCorners: a quad from four corners (8 floats) with two parameters and an ARGB colour.
void UiCorners(float p, float q, const float* corners, u32 color) {
    CallA(At::DrawUiCorners, p, q, UiList(), reinterpret_cast<u64>(corners), u64{color});
}
u32 Alpha(float a) {
    return (static_cast<u32>(static_cast<s32>(a * Gf(At::Number255))) << 24) | 0xffffffu;
}
/// Five random picture parameters (+ 0xdc..+ 0xec = 1 - rand / 2^30) and the picture's time (+ 0xc4 = 1.5 - rand / 2^29.4...).
void OvRands(u64 o) {
    for (const u32 at : {u32{offsetof(LoadingOverlay, new_motion)}, u32{offsetof(LoadingOverlay, new_motion[1])}, u32{offsetof(LoadingOverlay, new_motion[2])}, u32{offsetof(LoadingOverlay, new_motion[3])}, u32{offsetof(LoadingOverlay, new_motion[4])}}) {
        const float r = static_cast<float>(static_cast<s32>(CallA(At::LibRandom)));
        W<float>(o + at, Gf(At::Number1_6) - r * Gf(At::Number9_31323EMinus10));
    }
    const float r = static_cast<float>(static_cast<s32>(CallA(At::LibRandom)));
    W<float>(o + offsetof(LoadingOverlay, new_start), r * Gf(At::NumberMinus1_39698EMinus09) + Gf(At::Number1_5_2));
}
u64 OvLoad(u64 name_at) {
    u64 out = 0;
    CallA(At::RequestResource, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager)), reinterpret_cast<u64>(&out), name_at, u64{0});
    return out;
}
/// The next picture (+ 0x80 name list [index]) is requested from the resource loader (its + 0xf8 queue, callback OverlayPictureLoaded).
void OvRequest(u64 o, s32 index) {
    const u64 rm = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
    const u64 at = R<u64>(o + offsetof(LoadingOverlay, picture_names)) + 4ull * static_cast<u64>(static_cast<s64>(index));
    W<u32>(rm + offsetof(ResourceManager, still_loading), 1);
    CallA(At::QueueResourceLoad, R<u64>(rm + offsetof(ResourceManager, loader)), at, Global(At::OverlayPictureLoaded), o + offsetof(LoadingOverlay, picture_names), u64{1}, u64{0});
}
/// The picture now shown (+ 0xb8) becomes the one fading out (+ 0xb0), with its parameters (+ 0xdc.. -> + 0xc8.., + 0xc4 -> + 0xc0).
void OvShift(u64 o) {
    SwapRef(o + offsetof(LoadingOverlay, old_picture), R<u64>(o + offsetof(LoadingOverlay, new_picture)));
    SwapRef(o + offsetof(LoadingOverlay, new_picture), 0);
    std::memcpy(reinterpret_cast<void*>(o + offsetof(LoadingOverlay, old_motion)), reinterpret_cast<const void*>(o + offsetof(LoadingOverlay, new_motion)), sizeof(LoadingOverlay::old_motion));
    W<u32>(o + offsetof(LoadingOverlay, old_start), R<u32>(o + offsetof(LoadingOverlay, new_start)));
}
/// The picture's quad from LoadingQuad (origin, two edges for time t and its parameters), scaled from 1920 x 1080 to the screen:
/// corners origin, + edge a, + a + b, + b.
void OvQuad(u64 tex, float t, u64 params, float sx, float sy, float* p, float* a, float* b, float* corners) {
    p[0] = 0.f;
    p[1] = 0.f;
    a[0] = static_cast<float>(TexW(tex));
    a[1] = 0.f;
    b[0] = 0.f;
    b[1] = static_cast<float>(TexH(tex));
    CallA(At::LoadingQuad, t, reinterpret_cast<u64>(p), reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), params);
    const float ax = a[0] + p[0], ay = a[1] + p[1];
    corners[0] = p[0] * sx;
    corners[1] = p[1] * sy;
    corners[2] = ax * sx;
    corners[3] = ay * sy;
    corners[4] = (ax + b[0]) * sx;
    corners[5] = (ay + b[1]) * sy;
    corners[6] = (b[0] + p[0]) * sx;
    corners[7] = (b[1] + p[1]) * sy;
}
/// State 2: the loading screen. Pictures game/textures/ui/loading/loading_01..65 in a shuffled list (+ 0x80), shown one after another:
/// sub-state + 0x9c 0 start, 100 first fade, 200 show (+ 0xf0 clock), 201 cross-fade to the next, 300-303 the end fades (+ 0x101 set);
/// the old picture (+ 0xb0) and the new one (+ 0xb8) are drawn as moving quads with mirrored edge strips, under the hole mask (+ 0xa0).
/// The engine shows a picture for 2.5 to 5.5 s and looks at the end flag (+ 0x101, set by the script once everything is loaded) only after that; the end fades take 5.5 s more. On the PS4
/// the disk was slower than the show, here a Continue waits about 8 s with everything loaded. TLG_FAST_LOADING=1 (default off, the engine's times): from the end flag on the picture stops
/// waiting and the screen's clock runs EndSpeed times as fast, which one can see.
bool FastLoadingOn() {
    static const bool on = Core::Diag::On("TLG_FAST_LOADING", false);
    return on;
}
void OvLoading(u64 o) {
    constexpr float EndSpeed = 4.0f;
    ov_loads.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(o + offsetof(LoadingOverlay, reset_wanted)) != 0) {
        CallA(At::OverlayPictureNamesClear, o + offsetof(LoadingOverlay, picture_names));
        W<u8>(o + offsetof(LoadingOverlay, reset_wanted), 0);
    }
    u32 names[65];
    for (u32 k = 0; k < 65; ++k) {
        names[k] = InternCreate(Global(At::TextGameTexturesUiLoadingLoading01 + u64{LoadingPictureNameBytes} * k), 0x23);
    }
    const u64 app = R<u64>(Global(At::App));
    const bool end_asked = R<u8>(o + offsetof(LoadingOverlay, end_wanted)) != 0 && FastLoadingOn();
    const float dt = end_asked ? R<float>(app + offsetof(GameApp, real_step)) * EndSpeed : R<float>(app + offsetof(GameApp, real_step));
    const float back2 = Gf(At::NumberMinus2) - dt;
    const float back4 = Gf(At::NumberMinus4) - dt;
    const float one = Gf(At::Number1_6);
    u32 top_color = 0xffffffffu;
    float new_t = 0.f, black = 0.f, full = one, old_t = 0.f, edge = 0.f;
    u64 list_at = o + offsetof(LoadingOverlay, picture_names);
    s32 s = R<s32>(o + offsetof(LoadingOverlay, picture_step));
    bool draw = true;
    for (;;) {
        if (s <= 200) {
            if (s == 0) {
                for (u32 k = 0; k < 65; ++k) {
                    CallA(At::NamesPushBack, o + offsetof(LoadingOverlay, picture_names), reinterpret_cast<u64>(&names[k]));
                }
                CallA(At::LoadingListEnd, reinterpret_cast<u64>(&list_at), u64{1});
                const u64 rm = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
                u32 mask = InternCreate(Global(At::TextGameTexturesEffectsHoleMaskOpCl), 0x24);
                u64 out = 0;
                CallA(At::RequestResource, rm, reinterpret_cast<u64>(&out), reinterpret_cast<u64>(&mask), u64{0});
                NameUnref(mask);
                SwapRef(o + offsetof(LoadingOverlay, mask), out);
                SwapRef(o + offsetof(LoadingOverlay, old_picture), 0);
                SwapRef(o + offsetof(LoadingOverlay, new_picture), OvLoad(R<u64>(o + offsetof(LoadingOverlay, picture_names))));
                OvRands(o);
                W<u32>(o + offsetof(LoadingOverlay, picture_clock), 0);
                W<u64>(o + offsetof(LoadingOverlay, picture_index), 0x6400000001ull);
                s = 100;
                continue;
            }
            if (s == 100) {
                const float x = dt + R<float>(o + offsetof(LoadingOverlay, picture_clock));
                W<float>(o + offsetof(LoadingOverlay, picture_clock), x);
                if (x >= Gf(At::Number2_2)) {
                    OvShift(o);
                    OvRequest(o, R<s32>(o + offsetof(LoadingOverlay, picture_index)));
                    W<float>(o + offsetof(LoadingOverlay, picture_clock), back2 + R<float>(o + offsetof(LoadingOverlay, picture_clock)));
                    s = 200;
                    W<s32>(o + offsetof(LoadingOverlay, picture_step), 200);
                    continue;
                }
                new_t = x * Gf(At::Number0_125);
                old_t = 0.f;
                edge = one;
                full = one;
                break;
            }
            if (s == 200) {
                const float x = dt + R<float>(o + offsetof(LoadingOverlay, picture_clock));
                W<float>(o + offsetof(LoadingOverlay, picture_clock), x);
                if (end_asked && x < Gf(At::Number4) - R<float>(o + offsetof(LoadingOverlay, old_start))) {
                    W<float>(o + offsetof(LoadingOverlay, old_start), Gf(At::Number4) - x); // the picture's time is up now: state 301 moves it on from where it is
                }
                if (!end_asked && !(x >= Gf(At::Number4) - R<float>(o + offsetof(LoadingOverlay, old_start)))) {
                    old_t = (x + Gf(At::Number2_2)) * Gf(At::Number0_125);
                    edge = 0.f;
                    break;
                }
                if (R<u8>(o + offsetof(LoadingOverlay, end_wanted)) != 0) {
                    s = 300;
                    W<s32>(o + offsetof(LoadingOverlay, picture_step), 300);
                    continue;
                }
                SwapRef(o + offsetof(LoadingOverlay, new_picture), OvLoad(R<u64>(o + offsetof(LoadingOverlay, picture_names)) + 4ull * static_cast<u64>(static_cast<s64>(R<s32>(o + offsetof(LoadingOverlay, picture_index))))));
                OvRands(o);
                const u64 q = R<u64>(o + offsetof(LoadingOverlay, picture_index));
                W<u32>(o + offsetof(LoadingOverlay, picture_index), static_cast<u32>(q) + 1);
                W<float>(o + offsetof(LoadingOverlay, picture_clock), (back4 + R<float>(o + offsetof(LoadingOverlay, old_start))) + R<float>(o + offsetof(LoadingOverlay, picture_clock)));
                s = static_cast<s32>(q >> 32) + 1;
                W<s32>(o + offsetof(LoadingOverlay, picture_step), s);
                continue;
            }
            old_t = 0.f;
            edge = 0.f;
            break;
        }
        if (static_cast<u32>(s - 300) <= 3) {
            if (s == 300) {
                SwapRef(o + offsetof(LoadingOverlay, new_picture), R<u64>(o + offsetof(LoadingOverlay, old_picture)));
                SwapRef(o + offsetof(LoadingOverlay, old_picture), 0);
                std::memcpy(reinterpret_cast<void*>(o + offsetof(LoadingOverlay, new_motion)), reinterpret_cast<const void*>(o + offsetof(LoadingOverlay, old_motion)), sizeof(LoadingOverlay::new_motion));
                W<u32>(o + offsetof(LoadingOverlay, new_start), R<u32>(o + offsetof(LoadingOverlay, old_start)));
                W<u32>(o + offsetof(LoadingOverlay, picture_clock), 0);
                s = R<s32>(o + offsetof(LoadingOverlay, picture_step)) + 1;
                W<s32>(o + offsetof(LoadingOverlay, picture_step), s);
                continue;
            }
            if (s == 301) {
                const float was = R<float>(o + offsetof(LoadingOverlay, picture_clock));
                const float x = was + dt;
                W<float>(o + offsetof(LoadingOverlay, picture_clock), x);
                if (x >= Gf(At::Number2_2)) {
                    W<float>(o + offsetof(LoadingOverlay, picture_clock), was + Gf(At::NumberMinus2));
                    SwapRef(o + offsetof(LoadingOverlay, new_picture), 0);
                    full = 0.f;
                    black = one;
                    s = R<s32>(o + offsetof(LoadingOverlay, picture_step)) + 1;
                    W<s32>(o + offsetof(LoadingOverlay, picture_step), s);
                    continue;
                }
                const float left = Gf(At::Number2_2) - x;
                edge = left * Gf(At::Number0_5_3);
                new_t = ((x + Gf(At::Number6)) - R<float>(o + offsetof(LoadingOverlay, new_start))) * Gf(At::Number0_125);
                top_color = (static_cast<u32>(static_cast<s32>(left * Gf(At::Number127_5))) << 24) | 0xffffffu;
                old_t = 0.f;
                full = 0.f;
                black = one;
                break;
            }
            if (s == 302) {
                const float was = R<float>(o + offsetof(LoadingOverlay, picture_clock));
                const float x = was + dt;
                W<float>(o + offsetof(LoadingOverlay, picture_clock), x);
                if (x >= Gf(At::Number1_5_2)) {
                    W<float>(o + offsetof(LoadingOverlay, picture_clock), was + Gf(At::NumberMinus1_5));
                    s = 0x12f;
                    W<s32>(o + offsetof(LoadingOverlay, picture_step), 0x12f);
                    continue;
                }
                top_color = 0xffffffu;
                new_t = 0.f;
                old_t = 0.f;
                edge = 0.f;
                full = 0.f;
                black = one;
                break;
            }
            const float x = dt + R<float>(o + offsetof(LoadingOverlay, picture_clock));
            W<float>(o + offsetof(LoadingOverlay, picture_clock), x);
            if (x >= Gf(At::Number2_2)) {
                CallA(At::OverlayPictureNamesClear, o + offsetof(LoadingOverlay, picture_names));
                W<u32>(o + offsetof(LoadingOverlay, state), 0);
                W<u32>(o + offsetof(LoadingOverlay, fade_clock), 0);
                W<u16>(o + offsetof(LoadingOverlay, reset_wanted), 1);
                draw = false;
                break;
            }
            top_color = 0xffffffu;
            black = (Gf(At::Number2_2) - x) * Gf(At::Number0_5_3);
            new_t = 0.f;
            old_t = 0.f;
            edge = 0.f;
            full = 0.f;
            break;
        }
        if (s == 0xc9) {
            const float x = dt + R<float>(o + offsetof(LoadingOverlay, picture_clock));
            W<float>(o + offsetof(LoadingOverlay, picture_clock), x);
            if (x >= Gf(At::Number2_2)) {
                OvShift(o);
                u32 index = R<u32>(o + offsetof(LoadingOverlay, picture_index));
                if (index >= R<u32>(o + offsetof(LoadingOverlay, picture_names.count)) - 1) {
                    CallA(At::LoadingListEnd, reinterpret_cast<u64>(&list_at), u64{0});
                    index = 0;
                    W<u32>(o + offsetof(LoadingOverlay, picture_index), 0);
                }
                ++index;
                W<u32>(o + offsetof(LoadingOverlay, picture_index), index);
                OvRequest(o, static_cast<s32>(index));
                W<float>(o + offsetof(LoadingOverlay, picture_clock), back2 + R<float>(o + offsetof(LoadingOverlay, picture_clock)));
                s = 200;
                W<s32>(o + offsetof(LoadingOverlay, picture_step), 200);
                continue;
            }
            edge = x * Gf(At::Number0_5_3);
            new_t = x * Gf(At::Number0_125);
            old_t = ((x + Gf(At::Number6)) - R<float>(o + offsetof(LoadingOverlay, old_start))) * Gf(At::Number0_125);
            break;
        }
        old_t = 0.f;
        edge = 0.f;
        break;
    }
    if (draw) {
        ov_pictures.fetch_add(1, std::memory_order_relaxed);
        const u64 dim = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, config)) + offsetof(DisplayRecord, width));
        const float sw = static_cast<float>(static_cast<u32>(dim));
        const float sh = static_cast<float>(static_cast<u32>(dim >> 32));
        if (black > 0.f) {
            const u32 id = InternCreate(Global(At::TextBlackTexture), 0xe); // "_black_texture"
            const u64 tex = NamedOfClass(id, At::ResourceClass);
            NameUnref(id);
            if (tex != 0) {
                UiMaterial(tex);
                UiQuad(Alpha(black), 0.f, 0.f, sw, sh, 0.f, 0.f, 0.f, 0.f);
            }
        }
        const float sx = sw * Gf(At::Number0_000520833);
        const float sy = sh * Gf(At::Number0_000925926);
        if (R<u64>(o + offsetof(LoadingOverlay, old_picture)) != 0 || R<u64>(o + offsetof(LoadingOverlay, new_picture)) != 0) {
            const u64 t = R<u64>(o + offsetof(LoadingOverlay, old_picture)) != 0 ? R<u64>(o + offsetof(LoadingOverlay, old_picture)) : R<u64>(o + offsetof(LoadingOverlay, new_picture));
            UiMaterial(t);
            UiQuad(Alpha(full), 0.f, 0.f, sw, sh, 0.f, 0.f, 0.f, 0.f);
            if (const u64 old = R<u64>(o + offsetof(LoadingOverlay, old_picture)); old != 0) {
                float p[2], a[2], b[2];
                alignas(32) float c[8];
                OvQuad(old, old_t, o + offsetof(LoadingOverlay, old_motion), sx, sy, p, a, b, c);
                UiMaterial(old);
                UiQuad(0xffffffffu, 0.f, 0.f, Gf(At::Number1920), Gf(At::Number1080), 0.f, 0.f, 0.f, 0.f);
                UiCorners(one, one, c, 0xffffffffu);
            }
        }
        if (const u64 fresh = R<u64>(o + offsetof(LoadingOverlay, new_picture)); fresh != 0) {
            float p[2], a[2], b[2];
            alignas(32) float c[8];
            OvQuad(fresh, new_t, o + offsetof(LoadingOverlay, new_motion), sx, sy, p, a, b, c);
            const float a0 = a[0], a1 = a[1], b0 = b[0], b1 = b[1], p0 = p[0], p1 = p[1];
            const float sa0 = a0 * sx, sa1 = a1 * sy, sb0 = b0 * sx, sb1 = b1 * sy;
            const float sa0x2 = sa0 + sa0, sa1x2 = sa1 + sa1;
            const float c0x = c[0], c0y = c[1];
            alignas(32) float e1[8], e2[8], e3[8], e4[8];
            e1[0] = (-sa0 - sb0) + c0x;
            e1[1] = (-sa1 - sb1) + c0y;
            e1[2] = (sa0x2 - sb0) + c0x;
            e1[3] = (sa1x2 - sb1) + c0y;
            e1[4] = c0x + sa0x2;
            e1[5] = c0y + sa1x2;
            e1[6] = sx * (p0 - a0);
            e1[7] = sy * (p1 - a1);
            e2[0] = sx * ((b0 - a0) + p0);
            e2[1] = sy * ((b1 - a1) + p1);
            const float wide0 = sx * (b0 + a0), wide1 = sy * (b1 + a1);
            e2[2] = (sb0 + sa0x2) + c0x;
            e2[3] = (sb1 + sa1x2) + c0y;
            e2[4] = (wide0 + wide0) + c0x;
            e2[5] = (wide1 + wide1) + c0y;
            e2[6] = ((sb0 + sb0) - sa0) + c0x;
            e2[7] = ((sb1 + sb1) - sa1) + c0y;
            e3[0] = c0x - sa0;
            e3[1] = c0y - sa1;
            e3[2] = c0x;
            e3[3] = c0y;
            e3[4] = sb0 + c0x;
            e3[5] = sb1 + c0y;
            e3[6] = sx * (b0 - a0) + c0x;
            e3[7] = sy * (b1 - a1) + c0y;
            e4[0] = sa0 + c0x;
            e4[1] = sa1 + c0y;
            e4[2] = c0x + sa0x2;
            e4[3] = c0y + sa1x2;
            e4[4] = c0x + (sb0 + sa0x2);
            e4[5] = c0y + (sb1 + sa1x2);
            e4[6] = c0x + wide0;
            e4[7] = c0y + wide1;
            UiMaterial(fresh);
            const u32 color = Alpha(edge);
            UiCorners(one, one, c, color);
            UiCorners(0.f, 0.f, e1, color);
            UiCorners(0.f, 0.f, e2, color);
            UiCorners(0.f, 0.f, e3, color);
            UiCorners(0.f, 0.f, e4, color);
        }
        if (const u64 mask = R<u64>(o + offsetof(LoadingOverlay, mask)); mask != 0) {
            UiMaterial(mask);
            UiQuad(top_color, 0.f, 0.f, sw, sh, 0.f, 0.f, one, one);
        }
    }
    for (u32 k = 65; k-- > 0;) {
        NameUnref(names[k]);
    }
}

std::atomic<u64> ov_titles{0}, ov_rolls{0};
/// A picture by name (interned, created) requested from the resource loader and held in `slot` (as the engine does: the request's object swapped in).
void OvPicture(u64 slot, u64 text, u32 length) {
    u32 name = InternCreate(Global(text), length);
    const u64 out = OvLoad(reinterpret_cast<u64>(&name));
    NameUnref(name);
    SwapRef(slot, out);
}
/// The state's end: the picture (+ 0x38) dropped, state 0, clock 0, start flag set (+ 0x100 = 1, + 0x101 = 0).
void OvEndPicture(u64 o) {
    SwapRef(o + offsetof(LoadingOverlay, single_picture), 0);
    W<u32>(o + offsetof(LoadingOverlay, state), 0);
    W<u32>(o + offsetof(LoadingOverlay, fade_clock), 0);
    W<u16>(o + offsetof(LoadingOverlay, reset_wanted), 1);
}
/// States 3 (title logo game/textures/ui/title_logo/title, full screen) and 4 (ending call SYS_ENDING_ENDCALL_1, centred): one picture faded
/// in, held and faded out on the clock + 0xf8, then the state ends. Times: state 3 from the game parameters ([Game] + 0xd0 -> + 0x238:
/// + 0x78 in, + 0x7c hold, + 0x80 out, step app + 0x19c); state 4 fixed 1.5 / 9.5 / 11 s (fade 2/3 per second, step app + 0x194).
/// + 0x101 set (skip) ends it at once.
void OvTimedPicture(u64 o, u32 state) {
    ov_titles.fetch_add(1, std::memory_order_relaxed);
    if (R<u8>(o + offsetof(LoadingOverlay, reset_wanted)) != 0) {
        W<u8>(o + offsetof(LoadingOverlay, reset_wanted), 0);
        state == 3 ? OvPicture(o + offsetof(LoadingOverlay, single_picture), At::TextGameTexturesUiTitleLogoTitle, 0x21) : OvPicture(o + offsetof(LoadingOverlay, single_picture), At::TextGameTexturesUiGamemenuSYSENDINGENDCALL1, 0x2e);
        W<u32>(o + offsetof(LoadingOverlay, fade_clock), 0);
    }
    if (R<u8>(o + offsetof(LoadingOverlay, end_wanted)) != 0) {
        OvEndPicture(o);
        return;
    }
    const float one = Gf(At::Number1_6);
    const u64 app = R<u64>(Global(At::App));
    const u32 step_at = state == 3 ? offsetof(GameApp, scaled_step) : offsetof(GameApp, real_step);
    const float t = R<float>(o + offsetof(LoadingOverlay, fade_clock));
    float in = 0.f, hold = 0.f, out = 0.f, alpha = one;
    bool linear_in = false;
    if (state == 3) {
        const u64 p = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, parameter_holder)) + offsetof(ParameterHolder, parameters));
        in = R<float>(p + offsetof(TitleParameters, title_fade_in));
        hold = in + R<float>(p + offsetof(TitleParameters, title_hold));
        out = R<float>(p + offsetof(TitleParameters, title_fade_out));
    } else {
        in = Gf(At::Number1_5_2);
        hold = Gf(At::Number9_5);
        out = Gf(At::Number11);
    }
    if (in <= t) {
        if (hold <= t) {
            const bool past_out = state == 3 ? hold + out <= t : out <= t;
            if (past_out) {
                OvEndPicture(o);
                W<u32>(o + offsetof(LoadingOverlay, fade_clock), R<u32>(app + step_at));
                return;
            }
            alpha = state == 3 ? (hold - t) / out + one : (hold - t) * Gf(At::Number0_666667) + one;
            linear_in = true;
        } else {
            W<float>(o + offsetof(LoadingOverlay, fade_clock), t + R<float>(app + step_at));
        }
    } else {
        alpha = state == 3 ? t / in : t * Gf(At::Number0_666667);
        linear_in = true;
    }
    if (linear_in) {
        W<float>(o + offsetof(LoadingOverlay, fade_clock), t + R<float>(app + step_at));
        if (alpha == 0.f) {
            return;
        }
    }
    const u64 screen = R<u64>(R<u64>(app + offsetof(GameApp, config)) + offsetof(DisplayRecord, width));
    const float sx = static_cast<float>(static_cast<u32>(screen)) * Gf(At::Number0_000520833);
    const float sy = static_cast<float>(static_cast<u32>(screen >> 32)) * Gf(At::Number0_000925926);
    UiMaterial(R<u64>(o + offsetof(LoadingOverlay, single_picture)));
    const u64 tex = R<u64>(o + offsetof(LoadingOverlay, single_picture));
    const u32 w = TexW(tex), h = TexH(tex);
    float x = 0.f, y = 0.f;
    if (state == 4) {
        x = (Gf(At::Number960) - static_cast<float>(w >> 1)) * sx;
        y = (Gf(At::Number540) - static_cast<float>(h >> 1)) * sy;
    }
    UiQuad(Alpha(alpha), x, y, static_cast<float>(w) * sx, static_cast<float>(h) * sy, 0.f, 0.f, one, one);
}
/// A name looked up (not created) and its reference dropped again: the id, to compare with a held name.
u32 OvNameId(u64 text, u32 length) {
    const u32 id = InternFixed(Global(text), length);
    NameUnref(id);
    return id;
}
/// The staff roll's end: its slots dropped (RollSlotsDrop on + 0x40), state 0, clock 0, start flag set.
void OvEndRoll(u64 o) {
    CallA(At::RollSlotsDrop, o + offsetof(LoadingOverlay, roll_frame));
    W<u32>(o + offsetof(LoadingOverlay, state), 0);
    W<u32>(o + offsetof(LoadingOverlay, fade_clock), 0);
    W<u16>(o + offsetof(LoadingOverlay, reset_wanted), 1);
}
/// States 5 / 6: the staff roll (game/objects/ui/credit_ed/StaffrollParam, _FLY for 6, held at the game parameters + 0x70: page names + 0x28,
/// count + 0x30, height + 0x40, duration + 0x44). Pages of 4096 lines scroll up at height / (duration - 4) over the movie frame (+ 0x40):
/// page + 0x48 at + 0x64, the next (+ 0x50) loaded below it when the page's bottom is on screen and the one after queued (RollPageLoaded); a 4 s
/// start wait (+ 0x6c); the scrolled distance + 0x68 against the end + 0x70; the script's events (+ 0x74: bgFadeOut starts the black fade
/// over 1.5 s, bgClear drops the frame, + 0x7c); the spinner when loading; done at full black past the height, or on skip (+ 0x101).
void OvStaffRoll(u64 o, u32 state) {
    ov_rolls.fetch_add(1, std::memory_order_relaxed);
    const float one = Gf(At::Number1_6);
    const u64 param_slot = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, parameter_holder)) + offsetof(ParameterHolder, parameters)) + offsetof(TitleParameters, staff_roll);
    if (R<u8>(o + offsetof(LoadingOverlay, reset_wanted)) != 0) {
        u32 name = InternFixed(Global(state == 6 ? At::TextGameObjectsUiCreditEdStaffrollParamFLY : At::TextGameObjectsUiCreditEdStaffrollParam), state == 6 ? 0x2c : 0x28);
        const u64 out = OvLoad(reinterpret_cast<u64>(&name));
        NameUnref(name);
        SwapRef(param_slot, out);
    }
    const u64 param = R<u64>(R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, parameter_holder)) + offsetof(ParameterHolder, parameters)) + offsetof(TitleParameters, staff_roll));
    const u32 count = R<u32>(param + offsetof(StaffRoll, pages.count));
    const float duration = R<float>(param + offsetof(StaffRoll, duration));
    float dt = 0.f;
    if (R<s32>(R<u64>(Global(At::App)) + offsetof(GameApp, paused)) == 0) {
        dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    }
    const float height = static_cast<float>(R<s32>(param + offsetof(StaffRoll, height)) + 0x438);
    if (R<u8>(o + offsetof(LoadingOverlay, reset_wanted)) != 0) {
        W<u8>(o + offsetof(LoadingOverlay, reset_wanted), 0);
        CallA(At::RollSlotsDrop, o + offsetof(LoadingOverlay, roll_frame));
        SwapRef(o + offsetof(LoadingOverlay, roll_page), OvLoad(R<u64>(param + offsetof(StaffRoll, pages))));
        OvPicture(o + offsetof(LoadingOverlay, roll_frame), At::TextGameTexturesUiCreditEdCREDITEDMovieFrame, 0x2f);
        W<u32>(o + offsetof(LoadingOverlay, roll_page_y), 0x44870000u); // 1080
        W<u32>(o + offsetof(LoadingOverlay, roll_wait), 0x40800000u); // 4 s
        W<float>(o + offsetof(LoadingOverlay, roll_end), height);
        if (1 < R<s32>(param + offsetof(StaffRoll, pages.count))) {
            const u64 rm = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
            W<u32>(rm + offsetof(ResourceManager, still_loading), 1);
            CallA(At::QueueResourceLoad, R<u64>(rm + offsetof(ResourceManager, loader)), ItemAt<u32>(R<u64>(param + offsetof(StaffRoll, pages)), 1), Global(At::RollPageLoaded), o + offsetof(LoadingOverlay, roll_frame), u64{1}, u64{0});
        }
    }
    if (R<u32>(o + offsetof(LoadingOverlay, fades_roll)) == 0) {
        const u32 fade_out = OvNameId(At::TextBgFadeOut, 9);
        if (R<u32>(o + offsetof(LoadingOverlay, roll_event)) == fade_out) {
            W<u32>(o + offsetof(LoadingOverlay, roll_end), R<u32>(o + offsetof(LoadingOverlay, roll_distance)));
            W<u32>(o + offsetof(LoadingOverlay, fades_roll), 1);
        }
        const u32 clear = OvNameId(At::TextBgClear, 7);
        if (R<u32>(o + offsetof(LoadingOverlay, roll_event)) == clear) {
            W<u32>(o + offsetof(LoadingOverlay, hides_roll_frame), 1);
            NameDrop(o + offsetof(LoadingOverlay, roll_event));
            W<u32>(o + offsetof(LoadingOverlay, fades_roll), 0);
        }
    }
    const float span = duration + Gf(At::NumberMinus4);
    float fade = 0.f;
    bool waiting = false;
    if (!(0.f >= R<float>(o + offsetof(LoadingOverlay, roll_wait)))) {
        const float left = R<float>(o + offsetof(LoadingOverlay, roll_wait)) - dt;
        W<float>(o + offsetof(LoadingOverlay, roll_wait), left);
        if (left > 0.f) {
            waiting = true;
        } else if (left >= 0.f) {
            dt = 0.f;
        } else {
            W<u32>(o + offsetof(LoadingOverlay, roll_wait), 0);
            dt = Gf(At::NumberMinus0);
        }
    }
    const float rate = height / span;
    if (R<float>(o + offsetof(LoadingOverlay, roll_distance)) > R<float>(o + offsetof(LoadingOverlay, roll_end))) {
        fade = ((R<float>(o + offsetof(LoadingOverlay, roll_distance)) - R<float>(o + offsetof(LoadingOverlay, roll_end))) / rate) * Gf(At::Number0_666667);
        if (fade > one) {
            const u32 fade_out = OvNameId(At::TextBgFadeOut, 9);
            fade = one;
            if (R<u32>(o + offsetof(LoadingOverlay, roll_event)) == fade_out) {
                NameDrop(o + offsetof(LoadingOverlay, roll_event));
                W<u32>(o + offsetof(LoadingOverlay, fades_roll), 0);
            }
        }
    }
    const float page_y = R<float>(o + offsetof(LoadingOverlay, roll_page_y)) + Gf(At::Number4096);
    if (0.f >= page_y) {
        SwapRef(o + offsetof(LoadingOverlay, roll_page), R<u64>(o + offsetof(LoadingOverlay, next_roll_page)));
        SwapRef(o + offsetof(LoadingOverlay, next_roll_page), 0);
        W<s32>(o + offsetof(LoadingOverlay, roll_page_index), R<s32>(o + offsetof(LoadingOverlay, roll_page_index)) + 1);
        W<float>(o + offsetof(LoadingOverlay, roll_page_y), R<float>(o + offsetof(LoadingOverlay, roll_page_y)) + Gf(At::Number4096));
        if (R<u64>(o + offsetof(LoadingOverlay, roll_page)) == 0) {
            OvEndRoll(o);
        }
    } else if (page_y <= Gf(At::Number1080) && R<u64>(o + offsetof(LoadingOverlay, next_roll_page)) == 0 && static_cast<u32>(R<s32>(o + offsetof(LoadingOverlay, roll_page_index)) + 1) < count) {
        const u32 next = static_cast<u32>(R<s32>(o + offsetof(LoadingOverlay, roll_page_index)) + 1);
        SwapRef(o + offsetof(LoadingOverlay, next_roll_page), OvLoad(R<u64>(param + offsetof(StaffRoll, pages)) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(next)))));
        const s64 after = static_cast<s64>(R<s32>(o + offsetof(LoadingOverlay, roll_page_index))) + 2;
        if (static_cast<s32>(after) < R<s32>(param + offsetof(StaffRoll, pages.count))) {
            const u64 rm = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, resource_manager));
            W<u32>(rm + offsetof(ResourceManager, still_loading), 1);
            CallA(At::QueueResourceLoad, R<u64>(rm + offsetof(ResourceManager, loader)), R<u64>(param + offsetof(StaffRoll, pages)) + 4ull * static_cast<u64>(after), Global(At::RollPageLoaded), o + offsetof(LoadingOverlay, roll_frame), u64{1}, u64{0});
        }
    }
    const u64 screen = R<u64>(R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, config)) + offsetof(DisplayRecord, width));
    const float sw = static_cast<float>(static_cast<u32>(screen)), sh = static_cast<float>(static_cast<u32>(screen >> 32));
    const float sx = sw * Gf(At::Number0_000520833), sy = sh * Gf(At::Number0_000925926);
    if (R<u32>(o + offsetof(LoadingOverlay, hides_roll_frame)) == 0) {
        if (const u64 frame = R<u64>(o + offsetof(LoadingOverlay, roll_frame)); frame != 0) {
            UiMaterial(frame);
            const u64 t = R<u64>(o + offsetof(LoadingOverlay, roll_frame));
            const u32 w = TexW(t), h = TexH(t);
            UiQuad(0xffffffffu, (Gf(At::Number960) - static_cast<float>(w >> 1)) * sx, (Gf(At::Number540) - static_cast<float>(h >> 1)) * sy,
                   static_cast<float>(w) * sx, static_cast<float>(h) * sy, 0.f, 0.f, one, one);
        }
        if (0.f < fade) {
            const u32 black = InternCreate(Global(At::TextBlackTexture), 0xe);
            const u64 tex = NamedOfClass(black, At::ResourceClass);
            NameUnref(black);
            if (tex != 0) {
                UiMaterial(tex);
                UiQuad(Alpha(fade), 0.f, 0.f, sw, sh, 0.f, 0.f, 0.f, 0.f);
            }
        }
    }
    if (const u64 page = R<u64>(o + offsetof(LoadingOverlay, roll_page)); page != 0) {
        UiMaterial(page);
        const u64 t = R<u64>(o + offsetof(LoadingOverlay, roll_page));
        const u32 w = TexW(t), h = TexH(t);
        const float e = one / static_cast<float>(h * 2);
        UiQuad(0xffffffffu, (Gf(At::Number960) - static_cast<float>(w >> 1)) * sx, sy * R<float>(o + offsetof(LoadingOverlay, roll_page_y)), static_cast<float>(w) * sx,
               static_cast<float>(h) * sy, 0.f, e, one, one - e);
    }
    if (const u64 next = R<u64>(o + offsetof(LoadingOverlay, next_roll_page)); next != 0) {
        UiMaterial(next);
        const u64 t = R<u64>(o + offsetof(LoadingOverlay, next_roll_page));
        const u32 w = TexW(t), h = TexH(t);
        const u32 page_h = TexH(R<u64>(o + offsetof(LoadingOverlay, roll_page)));
        UiQuad(0xffffffffu, (Gf(At::Number960) - static_cast<float>(w >> 1)) * sx, (R<float>(o + offsetof(LoadingOverlay, roll_page_y)) + Gf(At::Number4096)) * sy,
               static_cast<float>(w) * sx, static_cast<float>(h) * sy, 0.f, one / static_cast<float>(h * 2), one,
               one - one / static_cast<float>(page_h * 2));
    }
    if (!waiting) {
        const float d = rate * dt;
        W<float>(o + offsetof(LoadingOverlay, roll_page_y), R<float>(o + offsetof(LoadingOverlay, roll_page_y)) - d);
        W<float>(o + offsetof(LoadingOverlay, roll_distance), d + R<float>(o + offsetof(LoadingOverlay, roll_distance)));
    }
    const u64 app = R<u64>(Global(At::App));
    if (R<s32>(app + offsetof(GameApp, callbacks_waiting)) != 0) {
        OvSpinner(o, R<float>(app + offsetof(GameApp, run_time)));
    }
    if ((fade == one && height < R<float>(o + offsetof(LoadingOverlay, roll_distance))) || R<u8>(o + offsetof(LoadingOverlay, end_wanted)) != 0) {
        OvEndRoll(o);
    }
}
} // namespace

// ---- A17 rest part 2: the spell system's tick (converted from its asm) ----
namespace {
/// The engine's console command (0x418 bytes, vtable ConsoleCommandFunctions over the event ConditionEventFunctions: names + 0xc kind [MsgLoad], + 0x10 / + 0x14 name 0,
/// text + 0x18, 0x400 bytes) posted to the event system (app + 0xd0, SendEvent), made with the first allocator as the thread's; the stack copy
/// the engine builds first takes and drops its own name references (name 0's count only grows, as in the engine).
void SpPostCommand(const char* text) {
    const u32 kind = R<u32>(Global(At::MsgLoad));
    NameRefRaw(kind); // the stack event's names: kind, 0, 0
    NameRefRaw(0);
    NameRefRaw(0);
    char buffer[0x400] = {};
    std::strncpy(buffer, text, 0x3ff);
    buffer[0x3ff] = 0;
    const u64 app = R<u64>(Global(At::App));
    const u64 queue = R<u64>(app + offsetof(GameApp, event_manager));
    const u64 tcb = GuestTcb();
    const u64 first = R<u64>(Global(At::Allocators));
    u64 saved = R<u64>(ThreadAllocatorPlace(tcb));
    if (saved == 0) {
        W<u64>(ThreadAllocatorPlace(tcb), first);
        saved = first;
    }
    W<u64>(ThreadAllocatorPlace(tcb), first);
    const u64 command = CallA(At::OperatorNew, u64{sizeof(ConsoleMessage)});
    W<u32>(command + offsetof(ScriptMessage, references), 0);
    NameRefRaw(kind);
    W<u32>(command + offsetof(ScriptMessage, name), kind);
    NameRefRaw(0);
    W<u32>(command + offsetof(ScriptMessage, object_name), 0);
    NameRefRaw(0);
    W<u32>(command + offsetof(ScriptMessage, argument_name), 0);
    W<u64>(command, Global(At::ConsoleCommandFunctions));
    std::memcpy(reinterpret_cast<void*>(command + offsetof(ConsoleMessage, text)), buffer, sizeof(ConsoleMessage::text));
    CallA(At::SendEvent, queue, command);
    if (const u32 refs = R<u32>(command + offsetof(ScriptMessage, references)); refs == 0 || refs == 0xdeadc0deu) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64)>(Vcall(command, offsetof(ObjectFunctions, destroy_and_free)))(command);
    }
    W<u64>(ThreadAllocatorPlace(tcb), saved);
    NameUnref(0); // (skips 0, as the engine does)
    NameUnref(0);
    NameUnref(kind);
}
/// A name looked up from C text (create 0), 0 for an empty text: a counted reference the caller drops.
u32 SpLookup(const char* text) {
    if (text[0] == 0) {
        return 0;
    }
    const u64 hash = CallA(At::NameHash, reinterpret_cast<u64>(text));
    return static_cast<u32>(CallA(At::NameId, reinterpret_cast<u64>(text), hash & 0xffffffffu, u64{std::strlen(text)}, u64{0}));
}
/// A function static name interned with create 1 (guard byte, slot), as the spell system tick's SpellChant / BoyCarry.
u32 SpStaticCreate(u64 guard, u64 slot, u64 text, u32 length) {
    if (R<u8>(Global(guard)) == 0 && static_cast<u32>(CallA(At::GuardAcquire, Global(guard))) != 0) {
        const u64 hash = CallA(At::NameHash, Global(text));
        W<u32>(Global(slot), static_cast<u32>(CallA(At::NameId, Global(text), hash & 0xffffffffu, u64{length}, u64{1})));
        CallA(At::RegisterAtExit, Global(At::DestroyNameText), Global(slot), Global(At::ProgramHandle));
        CallA(At::GuardRelease, Global(guard));
    }
    return R<u32>(Global(slot));
}
/// One pointer taken out of an engine array (data + 0, count + 8): the first match swapped with the last (none found: only the count drops).
void SpArrayRemove(u64 array_at, u64 value) {
    u32 count = R<u32>(array_at + offsetof(GameArray, count));
    u32 found = 0xffffffffu;
    for (u32 k = 0; k < count; ++k) {
        if (R<u64>(R<u64>(array_at) + 8ull * k) == value) {
            found = k;
            break;
        }
    }
    if (count - 1 > found) {
        W<u64>(R<u64>(array_at) + 8ull * found, R<u64>(R<u64>(array_at) + 8ull * (count - 1)));
        count = R<u32>(array_at + offsetof(GameArray, count));
    }
    W<u32>(array_at + offsetof(GameArray, count), count - 1);
}
/// A glyph's frame in the glyph sheet: table GlyphFrames [glyph + 0x130] (6 bytes per glyph) at `column`: 4 bits u, 4 bits v, cell
/// [GlyphFrameU] x [GlyphFrameV]; + 0x204 the frame, + 0x1e0..+ 0x1ec its rectangle, + 0x1f1 `flag`.
void SpGlyphFrame(u64 g, u64 column, u8 flag) {
    const u16 frame = R<u16>(Global(At::GlyphFrames) + 6ll * static_cast<s64>(R<s32>(g + offsetof(Glyph, kind))) + column);
    W<u16>(g + offsetof(Glyph, sheet_frame), frame);
    const float cu = R<float>(Global(At::GlyphFrameU)), cv = R<float>(Global(At::GlyphFrameV));
    const float u = static_cast<float>(static_cast<s32>(frame & 0xf)) * cu;
    W<float>(g + offsetof(Glyph, sheet_box), u);
    W<float>(g + offsetof(Glyph, sheet_box[2]), u + R<float>(Global(At::GlyphFrameU)));
    const float v = static_cast<float>(static_cast<s32>(static_cast<u8>(frame) >> 4)) * cv;
    W<float>(g + offsetof(Glyph, sheet_box[1]), v);
    W<float>(g + offsetof(Glyph, sheet_box[3]), v + R<float>(Global(At::GlyphFrameV)));
    W<u8>(g + offsetof(Glyph, sheet_flag), flag);
}
/// The glyph's animation (+ 0x1f0 on, + 0x1f4 kind, + 0x1f8 rate, + 0x1fc step 1/15, + 0x200 clock).
void SpGlyphAnim(u64 g, u32 kind, u32 rate_bits) {
    W<u8>(g + offsetof(Glyph, animates), 1);
    W<u32>(g + offsetof(Glyph, animation_kind), kind);
    W<u32>(g + offsetof(Glyph, animation_rate), rate_bits);
    W<u32>(g + offsetof(Glyph, animation_step), 0x3d888889u);
    W<u32>(g + offsetof(Glyph, animation_clock), 0);
}
/// A glyph's 8 linked effects released (+ 0x220 + 0x48 k kind 2: GlyphPartnerUnlink on + 0x230 / + 0x238, then on + 0x128 / k, counter [GlyphUnlinkCount]
/// up, GlyphLinkSet on + 0x128 with it).
void SpGlyphUnlink(u64 g) {
    for (u32 k = 0; k < 8; ++k) {
        const u64 e = g + offsetof(Glyph, links[0]) + sizeof(GlyphLink) * k;
        if (R<u32>(e) != 2) {
            continue;
        }
        CallA(At::GlyphPartnerUnlink, R<u64>(e + offsetof(GlyphLink, partner)), u64{R<u32>(e + offsetof(GlyphLink, partner_slot))});
        CallA(At::GlyphPartnerUnlink, g + offsetof(Glyph, link_end), u64{k});
        const u32 n = R<u32>(Global(At::GlyphUnlinkCount)) + 1;
        W<u32>(Global(At::GlyphUnlinkCount), n);
        CallA(At::GlyphLinkSet, g + offsetof(Glyph, link_end), u64{n});
    }
}
/// The screen cell of a glyph (+ 0x10 x, + 0x14 y): 4 columns of 480, 4 rows of 270 (row 3 below 1080, row 0 above -270), row * 4 + column.
s32 SpCell(u64 g) {
    const s32 y = static_cast<s32>(R<float>(g + offsetof(Glyph, position[1])));
    const s32 x = static_cast<s32>(R<float>(g + offsetof(Glyph, position)));
    s32 column = 0;
    if (x >= -0x1df) {
        column = x > 0x77f ? 3 : x / 480;
    }
    s32 row = (y / 270) * 4;
    if (y > 0x437) {
        row = 0xc;
    }
    if (y < -0x10d) {
        row = 0;
    }
    return row + column;
}
} // namespace

namespace {
/// Message SpellChantMessage (a chant): the boy's voice emitter ([SpellLibraryObject] + 0x30 -> + 0x58, of the class [ChantVoiceWanted]) gets a fresh play record
/// (0xb0 bytes, + 0x58 = -1, + 0x98 the thread allocator's index): its parts (+ 0x28 / count + 0x30) play first (vtable + 0x28 with the
/// app's frame number + 0x1a8 and the record's first word), then the emitter itself unless flags + 0x24 bit 0 (or bit 1 when some part
/// is idle, + 0x48 == 0, and some is not); EndRecord ends the record.
void SpChantVoice() {
    const u64 owner = R<u64>(R<u64>(Global(At::SpellLibraryObject)) + offsetof(SpellLibrary, settings));
    const u64 e = R<u64>(owner + offsetof(SpellSettings, voice));
    if (e == 0) {
        return;
    }
    const u64 wanted = R<u64>(Global(At::ChantVoiceWanted));
    bool hit = false;
    for (u64 cls = R<u64>(e + offsetof(VoiceEmitter, class_record)); cls != 0; cls = R<u64>(cls)) {
        if (cls == wanted) {
            hit = true;
            break;
        }
    }
    if (!hit) {
        return;
    }
    alignas(16) u8 record[sizeof(EffectStart)] = {};
    const u64 rec = reinterpret_cast<u64>(record);
    W<u32>(rec + offsetof(EffectStart, effect_number), 0xffffffffu);
    const u64 alloc = R<u64>(ThreadAllocatorPlace());
    W<u32>(rec + offsetof(EffectStart, allocator_index), alloc != 0 ? R<u32>(alloc + offsetof(HeapAllocator, table_index)) : 0u);
    const u32 parts = R<u32>(e + offsetof(VoiceEmitter, parts.count));
    bool call_self = true;
    if (parts != 0) {
        bool any_idle = false, any_busy = false;
        for (u32 k = 0; k < parts; ++k) {
            const u64 part = R<u64>(R<u64>(e + offsetof(VoiceEmitter, parts)) + 8ull * k);
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64, u64)>(Vcall(part, offsetof(VoiceFunctions, told)))(part, u64{R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number))}, R<u64>(rec));
            if (R<u32>(R<u64>(R<u64>(e + offsetof(VoiceEmitter, parts)) + 8ull * k) + offsetof(VoicePart, busy)) != 0) {
                any_busy = true;
            } else {
                any_idle = true;
            }
        }
        call_self = any_busy && !(any_idle && (R<u32>(e + offsetof(VoiceEmitter, voice_bits)) & 2) != 0);
    }
    if (call_self && (R<u32>(e + offsetof(VoiceEmitter, voice_bits)) & 1) == 0) {
        reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(e, offsetof(VoiceFunctions, told)))(e, rec);
    }
    CallA(At::EndRecord, rec);
}
/// The spell's parameter set by name (the list [SpellLibraryObject] + 0x38, count + 0x40; none = 0) becomes the current one (+ 0x48ea8): its
/// values copied into the spell (+ 0xbc, + 0xb4, + 0xe0 count clamped 0..200, + 0xc0 = 0, + 0xec / + 0xf0 / + 0xf8 range, + 0xb8 = 0,
/// + 0xc4, + 0xc8, + 0xcc) and the Lua side told (SpellSystem.ChangeParam with the set).
void SpChangeParam(u64 s, u32 id) {
    const u64 list = R<u64>(Global(At::SpellLibraryObject));
    u64 found = 0;
    for (u32 k = 0, n = R<u32>(list + offsetof(SpellLibrary, parameter_sets.count)); k < n; ++k) {
        const u64 p = R<u64>(R<u64>(list + offsetof(SpellLibrary, parameter_sets)) + 8ull * k);
        if (R<u32>(p + offsetof(SpellParameters, name)) == id) {
            found = p;
            break;
        }
    }
    SwapRef(s + offsetof(SpellSystem, parameters), found);
    const u64 p = R<u64>(s + offsetof(SpellSystem, parameters));
    W<u32>(s + offsetof(SpellSystem, speed), R<u32>(p + offsetof(SpellParameters, start_speed)));
    W<u32>(s + offsetof(SpellSystem, kind_word), R<u32>(p + offsetof(SpellParameters, kind_word)));
    s32 count = R<s32>(p + offsetof(SpellParameters, glyph_count));
    count = count >= 0xc9 ? 0xc8 : count;
    count = count < 0 ? 0 : count;
    W<s32>(s + offsetof(SpellSystem, glyph_limit), count);
    W<u32>(s + offsetof(SpellSystem, phase_clock), 0);
    const float lo = R<float>(p + offsetof(SpellParameters, low_brightness)), hi = R<float>(p + offsetof(SpellParameters, high_brightness));
    W<float>(s + offsetof(SpellSystem, low_brightness), lo);
    W<float>(s + offsetof(SpellSystem, high_brightness), hi);
    W<float>(s + offsetof(SpellSystem, brightness_range), hi - lo);
    W<u32>(s + offsetof(SpellSystem, speed_phase), 0);
    W<u32>(s + offsetof(SpellSystem, phase_time), R<u32>(p + offsetof(SpellParameters, phase_times)));
    W<u32>(s + offsetof(SpellSystem, first_rate), R<u32>(p + offsetof(SpellParameters, slow_rate)));
    W<u32>(s + offsetof(SpellSystem, last_rate), R<u32>(p + offsetof(SpellParameters, fast_rate)));
    struct Arg {
        u32 type, pad;
        u64 value;
    } arg{1, 0, found};
    CallA(At::LuaCallNamed, Global(At::TextSpellSystemChangeParam), u64{1}, reinterpret_cast<u64>(&arg), u64{0});
}
/// SpellSystem.SetNextName (Lua) with the text; on success the next spell's name (+ 0x48ea0) becomes it.
void SpSetNextName(u64 s, const char* text) {
    struct Arg {
        u32 type, pad;
        u64 value;
    } arg{2, 0, reinterpret_cast<u64>(text)};
    if (static_cast<u32>(CallA(At::LuaCallNamed, Global(At::TextSpellSystemSetNextName), u64{1}, reinterpret_cast<u64>(&arg), u64{0})) == 0) {
        return;
    }
    const u32 id = SpLookup(text);
    if (R<u32>(s + offsetof(SpellSystem, next_name)) != id) {
        NameRefRaw(id);
        NameDrop(s + offsetof(SpellSystem, next_name));
        W<u32>(s + offsetof(SpellSystem, next_name), id);
    }
    NameUnref(id);
}
u32 SpIndexArg(u64 msg) {
    return static_cast<u32>(CallA(At::Strtoul, R<u64>(Global(At::NameTable) + sizeof(NameEntry) * R<u32>(msg + offsetof(ScriptMessage, argument_name))), u64{0}, u64{10})) & 0x1f;
}
/// The spell task's messages (+ 0x250 queue, PopEvent): chant, carry, ready, and the boy-skin value commands.
void SpMessages(u64 s, u32 chant, u32 carry) {
    u64 msg = 0;
    if (static_cast<u32>(CallA(At::PopEvent, R<u64>(s + offsetof(SpellSystem, message_queue)), reinterpret_cast<u64>(&msg))) != 0) {
        do {
            sp_messages.fetch_add(1, std::memory_order_relaxed);
            const u32 kind = R<u32>(msg + offsetof(ScriptMessage, name));
            TLG_C_PATH_EXPECTED("a17_spell_message", "spell {:#x} message kind {:#x}", s, kind);
            if (kind == R<u32>(Global(At::SpellChantMessage))) { // a chant
                SpChantVoice();
                const float wait = R<float>(s + offsetof(SpellSystem, pause));
                if (wait == 0.f || std::isnan(wait)) {
                    if (R<u32>(s + offsetof(SpellSystem, state)) == 0) {
                        char text[0x1000];
                        std::snprintf(text, sizeof(text), "SpellSystem:Start('%s')\n", NameTextOf(chant));
                        SpPostCommand(text);
                    } else {
                        u64 at = R<u64>(R<u64>(Global(At::SpellLibraryObject)) + offsetof(SpellLibrary, parameter_sets));
                        while (R<u32>(R<u64>(at) + offsetof(SpellParameters, name)) != chant) {
                            at += 8;
                        }
                        W<float>(s + offsetof(SpellSystem, speed), R<float>(s + offsetof(SpellSystem, speed)) + R<float>(R<u64>(at) + offsetof(SpellParameters, start_speed)));
                    }
                }
            } else if (kind == R<u32>(Global(At::SpellCarryMessage))) { // carry: "BoyCarry" + the message's name
                if (const u64 p = R<u64>(s + offsetof(SpellSystem, parameters)); p != 0 && R<s32>(p + offsetof(SpellParameters, end_rule)) < 0) {
                    break;
                }
                char text[0x1000];
                std::snprintf(text, sizeof(text), "%s%s", NameTextOf(carry), NameTextOf(R<u32>(msg + offsetof(ScriptMessage, argument_name))));
                const u32 state = R<u32>(s + offsetof(SpellSystem, state));
                if (state - 1 < 2) {
                    // playing: nothing
                } else if (state == 3) {
                    const u32 id = SpLookup(text);
                    if (R<u32>(R<u64>(s + offsetof(SpellSystem, parameters)) + offsetof(SpellParameters, name)) != id) {
                        SpChangeParam(s, id);
                    }
                    NameUnref(id);
                } else if (state == 0) {
                    char start[0x1000];
                    std::snprintf(start, sizeof(start), "SpellSystem:Start('%s')\n", text);
                    SpPostCommand(start);
                } else if (text[0] != 0) {
                    const u32 id = SpLookup(text);
                    const u32 next = R<u32>(s + offsetof(SpellSystem, next_name));
                    NameUnref(id);
                    if (next != id) {
                        SpSetNextName(s, text);
                    }
                } else if (R<u32>(s + offsetof(SpellSystem, next_name)) != 0) {
                    SpSetNextName(s, text);
                }
            } else if (kind == R<u32>(Global(At::SpellReadyMessage))) { // ready: a playing spell ends
                if (R<u32>(s + offsetof(SpellSystem, kind)) == 1 && (R<u32>(s + offsetof(SpellSystem, state)) | 2) == 3) {
                    W<u64>(s + offsetof(SpellSystem, state), 4);
                }
            } else if (kind == R<u32>(Global(At::AddSkinValueMessage))) {
                const u64 skin = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data)) + offsetof(SaveData, counters));
                W<float>(skin + offsetof(PlayCounters, skin_value), Gf(At::Number1_21) + R<float>(skin + offsetof(PlayCounters, skin_value)));
            } else if (kind == R<u32>(Global(At::KeepSkinValueMessage))) {
                const u32 k = SpIndexArg(msg);
                const u64 skin = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data)) + offsetof(SaveData, counters));
                W<u32>(R<u64>(skin + offsetof(PlayCounters, skin_values)) + 4ull * k, R<u32>(skin + offsetof(PlayCounters, skin_value)));
            } else if (kind == R<u32>(Global(At::TakeSkinValueMessage))) {
                const u32 k = SpIndexArg(msg);
                const u64 skin = R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data)) + offsetof(SaveData, counters));
                W<u32>(s + offsetof(SpellSystem, skin_value), R<u32>(R<u64>(skin + offsetof(PlayCounters, skin_values)) + 4ull * k));
            } else if (kind == R<u32>(Global(At::ClearSkinValueMessage))) {
                W<u32>(s + offsetof(SpellSystem, skin_value), 0xbf800000u);
            }
        } while (static_cast<u32>(CallA(At::PopEvent, R<u64>(s + offsetof(SpellSystem, message_queue)), reinterpret_cast<u64>(&msg))) != 0);
    }
    if (const u64 m = msg; m != 0) {
        msg = 0;
        Release(m);
    }
}
} // namespace

namespace {
/// One glyph removed from its screen cell at `index`: the cell's array closes the gap (memmove), the glyph goes back to the free list
/// (+ 0x118) after its effects are released.
void SpGlyphFree(u64 s, u64 cell, u32 index, u64 g) {
    const u64 data = R<u64>(cell);
    CallA(At::Memmove, data + 8ull * index, data + 8ull * index + 8, u64{(R<u32>(cell + offsetof(GameArray, count)) - index) * 8u - 8u});
    W<u32>(cell + offsetof(GameArray, count), R<u32>(cell + offsetof(GameArray, count)) - 1);
    W<u32>(g, 0);
    if (R<u8>(g + offsetof(Glyph, has_links)) != 0) {
        SpGlyphUnlink(g);
    }
    W<u32>(g + offsetof(Glyph, link_kind), 0);
    W<u8>(g + offsetof(Glyph, has_links), 0);
    W<s32>(g + offsetof(Glyph, kind), -1);
    ArrayPush8(s + offsetof(SpellSystem, free_glyphs), g);
}
/// The glyphs of every screen cell step (states 1 wait, 2 shown, 3 fading, 4 dying) and are re-filed by position.
void SpGlyphsStep(u64 s, float dt) {
    for (u64 cell = s + offsetof(SpellSystem, cells[0]); cell != s + offsetof(SpellSystem, message_queue); cell += sizeof(GameArray)) {
        s32 n = R<s32>(cell + offsetof(GameArray, count));
        if (n <= 0) {
            continue;
        }
        for (s32 i = 0; i < n;) {
            const u64 g = R<u64>(R<u64>(cell) + 8ull * static_cast<u32>(i));
            sp_glyphs.fetch_add(1, std::memory_order_relaxed);
            bool step_anim = false; // StepGlyphAnimation (the glyph's animation) before the re-filing
            bool freed = false;
            switch (R<u32>(g)) {
            case 1: {
                const float t = R<float>(g + offsetof(Glyph, wait_time)) - dt;
                W<float>(g + offsetof(Glyph, wait_time), t);
                if (t > 0.f) {
                    if (R<u8>(g + offsetof(Glyph, animates)) == 0) {
                        SpGlyphAnim(g, 1, 0x3f800000u);
                        SpGlyphFrame(g, 2, 1);
                    }
                } else {
                    W<u32>(g + offsetof(Glyph, link_kind), (R<s32>(g + offsetof(Glyph, kind)) != 1 ? 1u : 0u) + 3u);
                    W<u8>(g + offsetof(Glyph, has_links), 1);
                    W<u32>(g, 2);
                    if (R<u32>(g + offsetof(Glyph, animation_kind)) != 1) {
                        SpGlyphAnim(g, 1, 0x3f800000u);
                        SpGlyphFrame(g, 2, 1);
                    }
                }
                step_anim = true;
                break;
            }
            case 2: {
                CallA(At::StepGlyphAnimation, dt, g);
                const float t = R<float>(g + offsetof(Glyph, show_time)) - dt;
                W<float>(g + offsetof(Glyph, show_time), t);
                if (t > Gf(At::Number0_14)) {
                    break;
                }
                const u64 fx = R<u64>(Global(At::SpellBodyObject));
                W<s32>(fx + offsetof(SpellBody, glyph_count), R<s32>(fx + offsetof(SpellBody, glyph_count)) - 1);
                if (const s32 c = R<s32>(g + offsetof(Glyph, place)); c >= 0) {
                    SpArrayRemove(fx + offsetof(SpellBody, places[0]) + sizeof(GameArray) * static_cast<u64>(c), g);
                    W<s32>(g + offsetof(Glyph, place), -1);
                }
                W<u32>(g, 4);
                if (R<u8>(g + offsetof(Glyph, has_links)) != 0) {
                    SpGlyphUnlink(g);
                }
                W<u32>(g + offsetof(Glyph, link_kind), 0);
                W<u8>(g + offsetof(Glyph, has_links), 0);
                SpGlyphAnim(g, 2, 0x40000000u);
                SpGlyphFrame(g, 4, 0);
                break;
            }
            case 3:
                if (R<u8>(g + offsetof(Glyph, animates)) != 0) {
                    step_anim = true;
                } else {
                    SpGlyphFree(s, cell, static_cast<u32>(i), g);
                    freed = true;
                }
                break;
            case 4: {
                const float a = Gf(At::NumberMinus0_05) + R<float>(g + offsetof(Glyph, strength));
                W<float>(g + offsetof(Glyph, strength), a);
                if (a > 0.f) {
                    step_anim = true;
                } else {
                    SpGlyphFree(s, cell, static_cast<u32>(i), g);
                    freed = true;
                }
                break;
            }
            default:
                break;
            }
            if (freed) {
                --n; // the same index holds the next glyph now
                if (i < n) {
                    continue;
                }
                break;
            }
            if (step_anim) {
                CallA(At::StepGlyphAnimation, dt, g);
            }
            if (const s32 c = R<s32>(g + offsetof(Glyph, place)); c >= 0) {
                const s32 to = SpCell(g);
                if (to != c) {
                    SpArrayRemove(s + offsetof(SpellSystem, places[0]) + sizeof(GameArray) * static_cast<u64>(c), g);
                    ArrayPush8(s + offsetof(SpellSystem, places[0]) + sizeof(GameArray) * static_cast<u64>(to), g);
                    W<s32>(g + offsetof(Glyph, place), to);
                }
            }
            ++i;
        }
    }
}
} // namespace

namespace {
/// The spell's speed kind steps (+ 0xb8 through the table SpellKindTable) until one with a duration (+ 0xc4) other than 0: kind 0 duration
/// + 0x40 rates + 0x38 -> + 0x3c, kind 1 + 0x44 + 0x3c -> + 0x3c, kind 2 + 0x48 + 0x3c -> + 0x38, kind 3 + 0x4c + 0x38 -> + 0x38 (rates into
/// + 0xc8 / + 0xcc).
void SpNextSpeed(u64 s, float duration) {
    u32 kind = R<u32>(s + offsetof(SpellSystem, speed_phase));
    do {
        kind = R<u32>(Global(At::SpellKindTable) + 4ull * kind);
        W<u32>(s + offsetof(SpellSystem, speed_phase), kind);
        if (kind <= 3) {
            const u64 p = R<u64>(s + offsetof(SpellSystem, parameters));
            static constexpr u32 dur[4] = {offsetof(SpellParameters, phase_times), offsetof(SpellParameters, phase_times[1]), offsetof(SpellParameters, phase_times[2]), offsetof(SpellParameters, phase_times[3])}, from[4] = {offsetof(SpellParameters, slow_rate), offsetof(SpellParameters, fast_rate), offsetof(SpellParameters, fast_rate), offsetof(SpellParameters, slow_rate)}, to[4] = {offsetof(SpellParameters, fast_rate), offsetof(SpellParameters, fast_rate), offsetof(SpellParameters, slow_rate), offsetof(SpellParameters, slow_rate)};
            duration = R<float>(p + dur[kind]);
            W<float>(s + offsetof(SpellSystem, phase_time), duration);
            W<u32>(s + offsetof(SpellSystem, first_rate), R<u32>(p + from[kind]));
            W<u32>(s + offsetof(SpellSystem, last_rate), R<u32>(p + to[kind]));
        }
    } while (duration == 0.f || std::isnan(duration));
}
u8 SpByte255(float x) {
    return static_cast<u8>(static_cast<s32>(x * Gf(At::Number255_4)));
}
/// The first glyph of a screen cell that StartGlyphFade takes (it starts its fade): the spell's glyph count (+ 0xdc) drops and it leaves its
/// position cell.
bool SpTakeGlyph(u64 s, u64 g) {
    if (static_cast<u8>(CallA(At::StartGlyphFade, g)) == 0) {
        return false;
    }
    W<s32>(s + offsetof(SpellSystem, glyph_count), R<s32>(s + offsetof(SpellSystem, glyph_count)) - 1);
    if (const s32 c = R<s32>(g + offsetof(Glyph, place)); c >= 0) {
        SpArrayRemove(s + offsetof(SpellSystem, places[0]) + sizeof(GameArray) * static_cast<u64>(c), g);
        W<s32>(g + offsetof(Glyph, place), -1);
    }
    return true;
}
/// Up to `limit` glyphs of cell k taken (limit counts down from the parameter's + 0x34 - 1, at least one left).
s32 SpTakeFromCell(u64 s, u32 k, s32 limit) {
    s32 taken = 0;
    const u64 cell = s + offsetof(SpellSystem, cells[0]) + sizeof(GameArray) * k;
    const u32 n = R<u32>(cell + offsetof(GameArray, count));
    if (limit < 2 || n == 0) {
        return 0;
    }
    --limit;
    for (u32 i = 0; i < n; ++i) {
        if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
            ++taken;
            if (limit < 2) {
                break;
            }
            --limit;
        }
    }
    return taken;
}
/// The state machine step (+ 0xa4: 1 opening, 2 opening fade, 3 playing, 4 ending, 5 closing, 6 / 7 the dark dome, 8 its fade).
void SpStates(u64 s, float dt, s32 dc0) {
    const u64 fx = s + offsetof(SpellSystem, effect_owner);
    const u64 p = R<u64>(s + offsetof(SpellSystem, parameters));
    s32 removed = 0; // edx / [rsp + 0x140] for FinishSpellStep
    switch (R<u32>(s + offsetof(SpellSystem, state))) {
    case 1: { // opening: the brightness (+ 0xf4) from + 0xf0 to 1 over the parameter's + 0x70
        const float t = R<float>(s + offsetof(SpellSystem, state_clock)) - dt;
        W<float>(s + offsetof(SpellSystem, state_clock), t);
        float b = R<float>(s + offsetof(SpellSystem, high_brightness));
        if (t > 0.f) {
            b = ((Gf(At::Number1_21) - b) * t) / R<float>(p + offsetof(SpellParameters, opening_time)) + b;
            W<float>(s + offsetof(SpellSystem, brightness), b);
        } else {
            W<float>(s + offsetof(SpellSystem, brightness), b);
            W<u64>(s + offsetof(SpellSystem, state), 3);
            if (!(0.f < R<float>(s + offsetof(SpellSystem, start_delay)))) {
                CallA(At::StartSpell, fx);
                b = R<float>(s + offsetof(SpellSystem, brightness));
            }
            W<u32>(s + offsetof(SpellSystem, speed), 0x3f800000u);
        }
        W<float>(R<u64>(s + offsetof(SpellSystem, lamp)) + offsetof(SpellLamp, brightness), b);
        CallA(At::FinishSpellStep, dt, fx, u64{static_cast<u32>(dc0)}, u64{0});
        return;
    }
    case 2: { // opening (fade): + 0x48e93 alpha from + 0xa8 / + 0x70
        TLG_C_PATH_EXPECTED("a17_spell_state2", "spell {:#x} state 2", s);
        const float t = R<float>(s + offsetof(SpellSystem, state_clock)) - dt;
        W<float>(s + offsetof(SpellSystem, state_clock), t);
        if (t > 0.f) {
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), SpByte255(t / R<float>(p + offsetof(SpellParameters, opening_time))));
        } else {
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), 0);
            W<u64>(s + offsetof(SpellSystem, state), 3);
            if (!(0.f < R<float>(s + offsetof(SpellSystem, start_delay)))) {
                CallA(At::StartSpell, fx);
            }
            W<u32>(s + offsetof(SpellSystem, speed), 0x3f800000u);
        }
        CallA(At::FinishSpellStep, dt, fx, u64{static_cast<u32>(dc0)}, u64{0});
        return;
    }
    case 3: { // playing: glyphs taken by the active cells (app + 0xe7c mask over the table SpellStateMasks), the speed (+ 0xbc) runs
        W<float>(s + offsetof(SpellSystem, state_clock), dt + R<float>(s + offsetof(SpellSystem, state_clock)));
        if (const float w = R<float>(s + offsetof(SpellSystem, start_delay)); !(0.f >= w)) {
            const float left = w - dt;
            W<float>(s + offsetof(SpellSystem, start_delay), left);
            if (!(left > 0.f)) {
                CallA(At::StartSpell, fx);
            }
        }
        const u32 mask = R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, pad_buttons));
        s32 cells = 0;
        for (u32 k = 0; k < 12; ++k) {
            if ((R<u32>(Global(At::SpellStateMasks) + 4ull * k) & mask) == 0) {
                continue;
            }
            removed += SpTakeFromCell(s, k, R<s32>(R<u64>(s + offsetof(SpellSystem, parameters)) + offsetof(SpellParameters, take_limit)));
            ++cells;
        }
        if (cells > 0) {
            if (cells < R<s32>(s + offsetof(SpellSystem, glyph_count))) {
                // one glyph per active cell, from cells drawn at random by their glyph counts (prefix sums, rand() % total)
                u32 sums[12];
                u32 run = 0;
                for (u32 k = 0; k < 12; ++k) {
                    run += R<u32>(s + offsetof(SpellSystem, cells[0].count) + sizeof(GameArray) * k);
                    sums[k] = run;
                }
                u32 total = run;
                for (s32 j = 0; j < cells; ++j) {
                    const u32 r = static_cast<u32>(CallA(At::LibRandom)) % total;
                    u32 k = 0;
                    while (k < 12 && !(r < sums[k])) {
                        ++k;
                    }
                    if (k == 12) {
                        continue;
                    }
                    const u64 cell = s + offsetof(SpellSystem, cells[0]) + sizeof(GameArray) * k;
                    s32 got = 0;
                    for (u32 i = 0, n = R<u32>(cell + offsetof(GameArray, count)); i < n; ++i) {
                        if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
                            got = 1;
                            if (j < cells - 1) {
                                --total;
                                for (u32 m = k; m < 12; ++m) {
                                    --sums[m];
                                }
                            }
                            break;
                        }
                    }
                    removed += got;
                }
            } else {
                // every cell: its glyphs taken (all but... the count's own limit), until the spell has none left
                for (u32 k = 0; k < 12; ++k) {
                    const u64 cell = s + offsetof(SpellSystem, cells[0]) + sizeof(GameArray) * k;
                    s32 n = R<s32>(cell + offsetof(GameArray, count));
                    if (n <= 0) {
                        continue;
                    }
                    s32 got = 0;
                    const u32 count = static_cast<u32>(n);
                    for (u32 i = 0; i < count; ++i) {
                        if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
                            ++got;
                            if (n < 2) {
                                break;
                            }
                            --n;
                        }
                    }
                    removed += got;
                    if (R<s32>(s + offsetof(SpellSystem, glyph_count)) <= 0) {
                        break;
                    }
                }
            }
        }
        if (R<s32>(s + offsetof(SpellSystem, glyph_count)) == 0 && !(R<s32>(R<u64>(s + offsetof(SpellSystem, parameters)) + offsetof(SpellParameters, end_rule)) < 0)) {
            CallA(At::FinishSpellStep, dt, fx, u64{static_cast<u32>(dc0)}, u64{static_cast<u32>(removed)});
            CallA(At::EndSpell, fx);
            W<u64>(s + offsetof(SpellSystem, state), 4);
            return;
        }
        const float t = dt + R<float>(s + offsetof(SpellSystem, phase_clock));
        W<float>(s + offsetof(SpellSystem, phase_clock), t);
        const float duration = R<float>(s + offsetof(SpellSystem, phase_time));
        const float bc = R<float>(s + offsetof(SpellSystem, speed));
        const float f = t / duration;
        if ((R<u32>(s + offsetof(SpellSystem, speed_phase)) | 2) == 2) {
            if (!(f > Gf(At::Number1_21))) {
                const float c8 = R<float>(s + offsetof(SpellSystem, first_rate));
                W<float>(s + offsetof(SpellSystem, speed), ((R<float>(s + offsetof(SpellSystem, last_rate)) - c8) * f + c8) * dt + bc);
            } else {
                W<float>(s + offsetof(SpellSystem, speed), bc + dt * R<float>(s + offsetof(SpellSystem, last_rate)));
                W<float>(s + offsetof(SpellSystem, phase_clock), t - duration);
                SpNextSpeed(s, duration);
            }
        } else {
            W<float>(s + offsetof(SpellSystem, speed), bc + dt * R<float>(s + offsetof(SpellSystem, last_rate)));
            if (f > Gf(At::Number1_21)) {
                W<float>(s + offsetof(SpellSystem, phase_clock), t - duration);
                SpNextSpeed(s, duration);
            }
        }
        CallA(At::FinishSpellStep, dt, fx, u64{static_cast<u32>(dc0)}, u64{static_cast<u32>(removed)});
        return;
    }
    case 4: { // ending: one glyph per cell taken until all 200 are back in the free list, then 5 (or 6 / 7 for the dome kinds)
        TLG_C_PATH("a17_spell_state4", "spell {:#x} state 4", s);
        for (u64 cell = s + offsetof(SpellSystem, cells[0]); cell != s + offsetof(SpellSystem, message_queue); cell += sizeof(GameArray)) {
            for (u32 i = 0, n = R<u32>(cell + offsetof(GameArray, count)); i < n; ++i) {
                if (SpTakeGlyph(s, R<u64>(R<u64>(cell) + 8ull * i))) {
                    break;
                }
            }
        }
        W<u32>(s + offsetof(SpellSystem, speed), 0);
        CallA(At::FinishSpellStep, dt, fx, u64{static_cast<u32>(dc0)}, u64{0});
        // the world's tint back to 1 ([Game] + 0x144) and the app's (+ 0x1b8) from the first of + 0x140 / + 0x148 / + 0x14c that is not 1
        const u64 g = R<u64>(Global(At::Game));
        W<u32>(g + offsetof(GameState, time_scales[1]), 0x3f800000u);
        const float one = Gf(At::Number1_21);
        const auto same = [one](float v) { return v == one || std::isnan(v); }; // ucomiss + jne: unordered counts as equal
        float v = R<float>(g + offsetof(GameState, time_scales));
        if (same(v)) {
            v = R<float>(g + offsetof(GameState, time_scales[2]));
            if (same(v)) {
                v = R<float>(g + offsetof(GameState, time_scales[3]));
                if (same(v)) {
                    v = one;
                }
            }
        }
        W<float>(R<u64>(Global(At::App)) + offsetof(GameApp, second_time_scale), v);
        if (R<u32>(s + offsetof(SpellSystem, free_glyphs.count)) != 200) { // glyphs still out (the free list holds all 200 when done)
            return;
        }
        const u32 b0 = R<u32>(s + offsetof(SpellSystem, kind));
        if ((b0 & ~1u) == 2) {
            W<u32>(s + offsetof(SpellSystem, state), (b0 != 2 ? 1u : 0u) | 6u);
            W<u32>(s + offsetof(SpellSystem, state_clock), R<u32>(R<u64>(s + offsetof(SpellSystem, parameters)) + offsetof(SpellParameters, closing_time)));
            W<u32>(s + offsetof(SpellSystem, veil_colour), 0xffffffffu);
            W<u32>(s + offsetof(SpellSystem, veil_scale), 0x3f800000u);
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), 0);
        } else {
            W<u32>(s + offsetof(SpellSystem, state), 5);
            W<u32>(s + offsetof(SpellSystem, state_clock), R<u32>(R<u64>(s + offsetof(SpellSystem, parameters)) + offsetof(SpellParameters, closing_time)));
        }
        CallA(At::LuaCallNamed, Global(At::TextSpellSystemCBLastFade), u64{0}, u64{0}, u64{0}); // the Lua side told the spell ends
        return;
    }
    case 5: { // closing: brightness back from + 0xf0 to 1 over + 0x74
        TLG_C_PATH("a17_spell_state5", "spell {:#x} state 5", s);
        const float t = R<float>(s + offsetof(SpellSystem, state_clock)) - dt;
        W<float>(s + offsetof(SpellSystem, state_clock), t);
        if (t > 0.f) {
            const float one = Gf(At::Number1_21);
            const float b = ((R<float>(s + offsetof(SpellSystem, high_brightness)) - one) * t) / R<float>(p + offsetof(SpellParameters, closing_time)) + one;
            W<float>(s + offsetof(SpellSystem, brightness), b);
            W<float>(R<u64>(s + offsetof(SpellSystem, lamp)) + offsetof(SpellLamp, brightness), b);
        } else {
            W<u32>(s + offsetof(SpellSystem, state), 9);
            W<u32>(s + offsetof(SpellSystem, state_clock), 0);
            W<u16>(s + offsetof(SpellSystem, waiting), 0x100);
            W<u32>(s + offsetof(SpellSystem, pause), R<u32>(p + offsetof(SpellParameters, pause_after)));
            W<u32>(R<u64>(s + offsetof(SpellSystem, lamp)) + offsetof(SpellLamp, brightness), 0x3f800000u);
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), 0);
        }
        return;
    }
    case 6:
    case 7: {
        TLG_C_PATH("a17_spell_state6_7", "spell {:#x} state {}", s, R<u32>(s + offsetof(SpellSystem, state)));
        const float t = R<float>(s + offsetof(SpellSystem, state_clock)) - dt;
        W<float>(s + offsetof(SpellSystem, state_clock), t);
        if (t > 0.f) {
            float x = t / R<float>(p + offsetof(SpellParameters, closing_time));
            if (R<u32>(s + offsetof(SpellSystem, state)) != 6) {
                W<u8>(s + offsetof(SpellSystem, veil_colour[3]), SpByte255(Gf(At::Number1_21) - x));
            } else {
                const float y = Gf(At::Number10) - R<float>(s + offsetof(SpellSystem, dim_level));
                const float r = y + y * (x * Gf(At::Number1_2_2) + Gf(At::NumberMinus1_9));
                W<float>(s + offsetof(SpellSystem, background_level), 0.f > r ? 0.f : r);
            }
        } else {
            const u32 hold = R<u32>(p + offsetof(SpellParameters, veil_time));
            W<u32>(s + offsetof(SpellSystem, pause), R<u32>(p + offsetof(SpellParameters, pause_after)));
            CallA(At::ShowSpellVeil, fx);
            W<u32>(s + offsetof(SpellSystem, state), 8);
            W<u8>(s + offsetof(SpellSystem, active), 1);
            W<u32>(s + offsetof(SpellSystem, veil_time), hold);
            W<u32>(s + offsetof(SpellSystem, state_clock), hold);
            W<u8>(s + offsetof(SpellSystem, waiting), 0);
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), 0xff);
        }
        return;
    }
    case 8: {
        TLG_C_PATH("a17_spell_state8", "spell {:#x} state 8", s);
        const float t = R<float>(s + offsetof(SpellSystem, state_clock)) - dt;
        W<float>(s + offsetof(SpellSystem, state_clock), t);
        if (t > 0.f) {
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), SpByte255(t / R<float>(s + offsetof(SpellSystem, veil_time))));
        } else {
            W<u32>(s + offsetof(SpellSystem, state), 9);
            W<u32>(s + offsetof(SpellSystem, state_clock), 0);
            W<u8>(s + offsetof(SpellSystem, finished), 1);
            W<u8>(s + offsetof(SpellSystem, veil_colour[3]), 0);
        }
        return;
    }
    default:
        return;
    }
}
} // namespace

namespace {
/// A glyph's 9 corner points (x, y pairs): point i = (X1 b_i + X0 a_i + X2, Y1 b_i + Y0 a_i + Y2) over the glyph's screen frame
/// (X0, Y0 + 0x1b4 / + 0x1b8, X1, Y1 + 0x1c0 / + 0x1c4, X2, Y2 + 0x1cc / + 0x1d0) and the shape table a_i, b_i ([GlyphCornerWeights] + 8 i); points
/// 1..8 move by their effect offset (ox, oy) times the glyph style's scale ([GlyphStyles] + 0x40 style + 8 (i - 1)) times the screen scale.
/// Clamped (a glyph whose centre + 0x134 / + 0x138 is off the inner screen box): points 1..8 kept in [GlyphOffsetLowX] .. [GlyphOffsetHighY].
void SpPoints(u64 g, float sx, float sy, const float* ox, const float* oy, bool clamp, float* out) {
    const float x0 = R<float>(g + offsetof(Glyph, screen_frame)), y0 = R<float>(g + offsetof(Glyph, screen_frame[1])), x1 = R<float>(g + offsetof(Glyph, screen_frame[3])), y1 = R<float>(g + offsetof(Glyph, screen_frame[4]));
    const float x2 = R<float>(g + offsetof(Glyph, screen_frame[6])), y2 = R<float>(g + offsetof(Glyph, screen_frame[7]));
    const u64 style = Global(At::GlyphStyles) + sizeof(GlyphStyle) * R<u32>(g + offsetof(Glyph, style));
    const float lo_x = R<float>(Global(At::GlyphOffsetLowX)), lo_y = R<float>(Global(At::GlyphOffsetLowY));
    const float hi_x = R<float>(Global(At::GlyphOffsetHighX)), hi_y = R<float>(Global(At::GlyphOffsetHighY));
    for (u32 i = 0; i < 9; ++i) {
        const float a = R<float>(Global(At::GlyphCornerWeights) + 8ull * i), b = R<float>(Global(At::GlyphCornerSecondWeights) + 8ull * i);
        float x = x1 * b + x0 * a + x2;
        float y = y1 * b + y0 * a + y2;
        if (i != 0) {
            x = x + R<float>(style + 8ull * (i - 1)) * ox[i - 1] * sx;
            y = y + R<float>(ItemAt<float>(style + 8ull * (i - 1), 1)) * oy[i - 1] * sy;
            if (clamp) {
                x = lo_x <= x ? (x < hi_x ? x : hi_x) : lo_x;
                y = lo_y <= y ? (y < hi_y ? y : hi_y) : lo_y;
            }
        }
        out[2 * i] = x;
        out[2 * i + 1] = y;
    }
}
/// Whether the glyph's centre (+ 0x134, + 0x138) is off the box [GlyphAreaLeft] .. [GlyphAreaBottom] (unordered counts as off, as the engine's jb).
bool SpOffBox(u64 g) {
    const float x = R<float>(g + offsetof(Glyph, centre)), y = R<float>(g + offsetof(Glyph, centre[1]));
    return !(x >= R<float>(Global(At::GlyphAreaLeft))) || x > R<float>(Global(At::GlyphAreaRight)) || R<float>(Global(At::GlyphAreaTop)) > y ||
           y > R<float>(Global(At::GlyphAreaBottom));
}
/// The spell's picture: the background (SpellBackground material on + 0x48e80, the frame's time + 0x108, brightness + 0x104, dark or
/// tinted), every glyph (9-point quads, DrawGlyphQuads, or with effect weights DrawWeightedGlyphQuads), and in states 2 / 7 / 8 a full-screen colour.
void SpDraw(u64 s) {
    const u64 app = R<u64>(Global(At::App));
    const u64 screen = R<u64>(R<u64>(app + offsetof(GameApp, config)) + offsetof(DisplayRecord, width));
    const float scr_w = static_cast<float>(static_cast<u32>(screen)), scr_h = static_cast<float>(static_cast<u32>(screen >> 32));
    const float sx = scr_w * Gf(At::Number0_000520833_3), sy = scr_h * Gf(At::Number0_000925926_3);
    W<float>(Global(At::GlyphOffsetLowX), sx * R<float>(Global(At::GlyphOffsetBaseLowX)));
    W<float>(Global(At::GlyphOffsetLowY), sy * R<float>(Global(At::GlyphOffsetBaseLowY)));
    W<float>(Global(At::GlyphOffsetHighX), sx * R<float>(Global(At::GlyphOffsetBaseHighX)));
    W<float>(Global(At::GlyphOffsetHighY), sy * R<float>(Global(At::GlyphOffsetBaseHighY)));
    const u64 param = R<u64>(R<u64>(Global(At::SpellLibraryObject)) + offsetof(SpellLibrary, settings));
    const u64 list = UiList();
    const u8 tinted = R<u8>(s + offsetof(SpellSystem, tinted));
    u32 name = InternCreate(Global(At::TextSpellBackground), 0xf); // "SpellBackground"
    const float aspect = (scr_w / scr_h) * Gf(At::Number0_5_9);
    const float time = R<float>(s + offsetof(SpellSystem, background_time)) * Gf(At::Number0_1_4);
    alignas(16) float a[4] = {R<float>(s + offsetof(SpellSystem, background_level)), time, -0.3f, 0.5f};
    W<u32>(ItemAt<float>(reinterpret_cast<u64>(a), 2), 0xbe99999au);
    W<u32>(ItemAt<float>(reinterpret_cast<u64>(a), 3), 0x3f000000u);
    alignas(16) u32 b[4] = {};
    if (tinted != 0) {
        b[0] = 0x3f800000u;
        b[1] = R<u32>(param + offsetof(SpellSettings, glyph_fade));
    } else {
        b[0] = R<u32>(param + offsetof(SpellSettings, glyph_fade));
        b[1] = 0x3f800000u;
    }
    alignas(16) u32 name_slot[4] = {name, 0, 0, 0};
    CallA(At::SetUiMaterial, list, reinterpret_cast<u64>(name_slot), R<u64>(s + offsetof(SpellSystem, background)), u64{0}, reinterpret_cast<u64>(a), reinterpret_cast<u64>(b), time);
    NameUnref(name);
    const float half = Gf(At::Number0_5_9);
    UiQuad(tinted != 0 ? 0xff636961u : 0xff000000u, 0.f, 0.f, scr_w, scr_h, half - aspect, 0.f, aspect + half, Gf(At::Number1_21));
    UiMaterial(R<u64>(Global(At::SpellBackgroundMaterial)));
    if (const u64 d = R<u64>(UiList() + offsetof(UiDrawList, state)); d != 0) {
        W<u32>(d + offsetof(UiState, changed), 1);
    }
    const float fade = Gf(At::Number1_21) - R<float>(param + offsetof(SpellSettings, glyph_fade));
    for (u64 cell = s + offsetof(SpellSystem, cells[0]); cell != s + offsetof(SpellSystem, message_queue); cell += sizeof(GameArray)) {
        for (u32 i = 0, n = R<u32>(cell + offsetof(GameArray, count)); i < n; ++i) {
            const u64 g = R<u64>(R<u64>(cell) + 8ull * i);
            W<float>(g + offsetof(Glyph, screen_frame), sx * R<float>(g + offsetof(Glyph, frame)));
            W<float>(g + offsetof(Glyph, screen_frame[1]), sy * R<float>(g + offsetof(Glyph, frame[1])));
            W<u32>(g + offsetof(Glyph, screen_frame[2]), 0);
            W<float>(g + offsetof(Glyph, screen_frame[3]), sx * R<float>(g + offsetof(Glyph, frame[3])));
            W<float>(g + offsetof(Glyph, screen_frame[4]), sy * R<float>(g + offsetof(Glyph, frame[4])));
            W<u32>(g + offsetof(Glyph, screen_frame[5]), 0);
            W<float>(g + offsetof(Glyph, screen_frame[6]), sx * R<float>(g + offsetof(Glyph, frame[6])));
            W<float>(g + offsetof(Glyph, screen_frame[7]), sy * R<float>(g + offsetof(Glyph, frame[7])));
            W<u32>(g + offsetof(Glyph, screen_frame[8]), 0x3f800000u);
            float ox[8], oy[8];
            for (u32 k = 0; k < 8; ++k) {
                ox[k] = R<float>(g + offsetof(Glyph, links[0].offset) + sizeof(GlyphLink) * k);
                oy[k] = R<float>(g + offsetof(Glyph, links[0].offset[1]) + sizeof(GlyphLink) * k);
            }
            const u32 color = R<u32>(g + offsetof(Glyph, colour));
            const float u0 = R<float>(g + offsetof(Glyph, sheet_box)), v0 = R<float>(g + offsetof(Glyph, sheet_box[1])), u1 = R<float>(g + offsetof(Glyph, sheet_box[2])), v1 = R<float>(g + offsetof(Glyph, sheet_box[3]));
            alignas(16) float pts[18];
            const s32 effects = R<s32>(g + offsetof(Glyph, pull_count));
            if (effects > 0 && R<u32>(g + offsetof(Glyph, kind)) != 0) {
                alignas(16) float weights[9] = {};
                for (s32 j = 0; j < effects; ++j) {
                    const s32 idx = R<s32>(R<u64>(g + offsetof(Glyph, pulls) + 8ull * static_cast<u32>(j)) + offsetof(GlyphPull, corner));
                    weights[idx + 1] = 30.f;
                    weights[R<s32>(Global(At::GlyphWeightFirst) + 8ll * idx)] = 30.f;
                    weights[R<s32>(Global(At::GlyphWeightSecond) + 8ll * idx)] = 30.f;
                }
                SpPoints(g, sx, sy, ox, oy, SpOffBox(g), pts);
                CallA(At::DrawWeightedGlyphQuads, u0, v0, u1, v1, UiList(), reinterpret_cast<u64>(pts), u64{color}, reinterpret_cast<u64>(weights));
                continue;
            }
            if (effects > 0) {
                // kind 0 with effects: an active even slot (kind + 0x220 + 0x90 k == 2) pulls its two neighbours' offsets by 0.3 of its own
                const float c = R<float>(Global(At::Number0_3_5)); // 0.3 (both lanes)
                if (R<u32>(g + offsetof(Glyph, links[0])) == 2) {
                    ox[1] = ox[1] + ox[0] * c, oy[1] = oy[1] + oy[0] * R<float>(Global(At::Number0_3_6));
                    ox[7] = ox[7] + ox[0] * c, oy[7] = oy[7] + oy[0] * R<float>(Global(At::Number0_3_6));
                }
                if (R<u32>(g + offsetof(Glyph, links[2])) == 2) {
                    ox[1] = ox[1] + ox[2] * c, oy[1] = oy[1] + oy[2] * R<float>(Global(At::Number0_3_6));
                    ox[3] = ox[3] + ox[2] * c, oy[3] = oy[3] + oy[2] * R<float>(Global(At::Number0_3_6));
                }
                if (R<u32>(g + offsetof(Glyph, links[4])) == 2) {
                    const float k = Gf(At::Number0_3_3);
                    ox[3] = ox[3] + k * ox[4], oy[3] = oy[3] + k * oy[4];
                    ox[5] = ox[5] + k * ox[4], oy[5] = oy[5] + k * oy[4];
                }
                if (R<u32>(g + offsetof(Glyph, links[6])) == 2) {
                    ox[5] = ox[5] + ox[6] * c, oy[5] = oy[5] + oy[6] * R<float>(Global(At::Number0_3_6));
                    ox[7] = ox[7] + ox[6] * c, oy[7] = oy[7] + oy[6] * R<float>(Global(At::Number0_3_6));
                }
            }
            SpPoints(g, sx, sy, ox, oy, SpOffBox(g), pts);
            const u32 alpha = static_cast<u32>(static_cast<s32>(static_cast<float>(static_cast<s32>(color >> 24)) * fade));
            CallA(At::DrawGlyphQuads, u0, v0, u1, v1, UiList(), reinterpret_cast<u64>(pts), u64{(color & 0xffffffu) | (alpha << 24)});
        }
    }
    if (const u32 st = R<u32>(s + offsetof(SpellSystem, state)); st < 9 && ((0x184u >> st) & 1) != 0) {
        const u64 tex = R<u64>(R<u64>(app + offsetof(GameApp, resource_manager)) + offsetof(ResourceManager, fallback_texture));
        UiMaterial(tex);
        UiQuad(R<u32>(s + offsetof(SpellSystem, veil_colour)), 0.f, 0.f, scr_w, scr_h, 0.f, 0.f, Gf(At::Number1_21), Gf(At::Number1_21));
    }
}
} // namespace

/// The spell system's tick, whole body ours (A17 rest part 2): the wait (+ 0x110), the messages (chant, carry, ready, skin values),
/// and while a spell is on (+ 0xa0): the glyphs' step, the state machine and the picture; then the boy's skin material.
u64 PS4_SYSV_ABI SpellTick(u64 s, u64, u64, u64, u64, u64, u64, u64) {
    sp_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, hud)) + offsetof(Hud, runs_spell)) == 0) {
        return 1ull << 63;
    }
    const float left = R<float>(s + offsetof(SpellSystem, pause)) - R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step));
    W<float>(s + offsetof(SpellSystem, pause), left > 0.f ? left : 0.f);
    const u32 chant = SpStaticCreate(At::SpellChantName, At::SpellChantNameReady, At::TextSpellChant, 10); // "SpellChant"
    const u32 carry = SpStaticCreate(At::BoyCarryName, At::BoyCarryNameReady, At::TextBoyCarry, 8);  // "BoyCarry"
    SpMessages(s, chant, carry);
    if (R<u8>(s + offsetof(SpellSystem, active)) != 0) {
        sp_active.fetch_add(1, std::memory_order_relaxed);
        const float dt = R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, guide_step));
        if (!(dt == 0.f || std::isnan(dt))) { // (ucomiss + je: unordered skips too)
            const s32 dc0 = R<s32>(s + offsetof(SpellSystem, glyph_count));
            W<float>(s + offsetof(SpellSystem, background_time), dt + R<float>(s + offsetof(SpellSystem, background_time)));
            W<u32>(s + offsetof(SpellSystem, second_step_word), 0);
            W<u32>(s + offsetof(SpellSystem, step_word), 0);
            SpGlyphsStep(s, dt);
            SpStates(s, dt, dc0);
        }
        SpDraw(s);
    } else {
        sp_idle.fetch_add(1, std::memory_order_relaxed);
    }
    // the boy's skin material (game/materials/SM_boya_skin_04): its + 0xb4 from + 0x48ea4, or from the effect world when negative
    if (const u64 mat = NamedOfClass(StaticName(At::BoySkinMaterialName, At::BoySkinMaterialNameReady, At::TextGameMaterialsSMBoyaSkin04, 0x1e), At::Materials); mat != 0) {
        sp_skin.fetch_add(1, std::memory_order_relaxed);
        float x = R<float>(s + offsetof(SpellSystem, skin_value));
        if (0.f > x) {
            x = R<float>(R<u64>(R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, save_data)) + offsetof(SaveData, counters)) + offsetof(PlayCounters, skin_value));
        }
        W<float>(mat + offsetof(SkinMaterial, skin_value), x);
    }
    return 1ull << 63;
}

/// OverlayScreenTick, every state ours: 0 (nothing), 1 (fade list), 2 (loading screen), 3 (title logo), 4 (ending call), 5 / 6
/// (staff roll), 7 (spinner). State 4 runs in s18_Ending _070_Ending_Owari; 3, 5 and 6 are converted from the engine's code and not yet seen running.
u64 PS4_SYSV_ABI OverlayTick(u64 o, u64, u64, u64, u64, u64, u64, u64) {
    const u32 state = R<u32>(o + offsetof(LoadingOverlay, state));
    ov_runs.fetch_add(1, std::memory_order_relaxed);
    if (state == 4) {
        TLG_C_PATH_EXPECTED("a17_overlay_state4", "overlay {:#x} state 4", o);
    }
    if (state == 3 || state == 4) {
        OvTimedPicture(o, state);
    } else if (state == 5 || state == 6) {
        OvStaffRoll(o, state);
    } else if (state == 1) {
        OvFadeList(o);
    } else if (state == 2) {
        OvLoading(o);
    } else if (state == 7) {
        OvSpinner(o, R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, run_time)));
    }
    return 1ull << 63;
}

namespace {
std::atomic<u64> fdc_runs{0}, fdc_steps{0};
/// The body's first component whose class chain reaches [ShapeComponentClass] (read lock + 0x30 taken with rsi = 0), as ColorPrepareStep / ColorStep do.
u64 ShapeOf(u64 body) {
    const u64 wanted = R<u64>(Global(At::ShapeComponentClass));
    CallA(At::ReaderLock, body + offsetof(SceneNode, component_lock), u64{0});
    u64 shape = 0;
    for (u32 k = 0, n = R<u32>(body + offsetof(SceneNode, components.count)); k < n; ++k) {
        const u64 c = R<u64>(R<u64>(body + offsetof(SceneNode, components)) + 8ull * k);
        if (c == 0) {
            continue;
        }
        u64 cls = R<u64>(c + offsetof(SceneNode, class_record));
        bool hit = cls == wanted;
        while (!hit && cls != 0) {
            cls = R<u64>(cls);
            hit = cls == wanted;
        }
        if (hit) {
            shape = c;
            break;
        }
    }
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(body + offsetof(SceneNode, component_lock))).fetch_sub(1);
    return shape;
}
/// One colour channel: (a + 0.5) + (b - a) * k, 0 when negative, else min(255) truncated.
u64 FadeChannel(u8 a, u8 b, float k) {
    const float fa = static_cast<float>(a);
    const float v = (fa + Gf(At::Number0_5_4)) + (static_cast<float>(b) - fa) * k;
    if (!(v >= 0.f)) {
        return 0;
    }
    const float m = v < Gf(At::Number255_2) ? v : Gf(At::Number255_2);
    return static_cast<u8>(static_cast<s32>(m));
}
/// ARGB from + c0 / + c1 and a float from + f0 / + f1, both blended by k: the 8 bytes written at the target's + 0x98.
u64 FadePack(u64 o, u32 c0, u32 c1, u32 f0, u32 f1, float k) {
    const float lo = R<float>(o + f0);
    const float v = (R<float>(o + f1) - lo) * k + lo;
    return FadeChannel(R<u8>(o + c0), R<u8>(o + c1), k) | FadeChannel(R<u8>(ItemAt<u8>(o + c0, 1)), R<u8>(ItemAt<u8>(o + c1, 1)), k) << 8 |
           FadeChannel(R<u8>(ItemAt<u8>(o + c0, 2)), R<u8>(ItemAt<u8>(o + c1, 2)), k) << 16 | FadeChannel(R<u8>(ItemAt<u8>(o + c0, 3)), R<u8>(ItemAt<u8>(o + c1, 3)), k) << 24 |
           u64{std::bit_cast<u32>(v)} << 32;
}
} // namespace
u64 PS4_SYSV_ABI FadeCallback(u64 o, u64 arg, u64, u64, u64, u64, u64, u64) {
    fdc_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(o + offsetof(NodeObject, active)) == 0) {
        return (1ull << 63) | 1;
    }
    const float dt = R<float>(arg);
    if (static_cast<u32>(CallA(At::BodyIsReady, o)) == 0) {
        return (1ull << 63) | 1;
    }
    fdc_steps.fetch_add(1, std::memory_order_relaxed);
    if (R<u64>(o + offsetof(BodyFade, shape_user)) != 0) {
        const u64 body = R<u64>(o + offsetof(NodeObject, owner_node));
        const u64 shape = body != 0 ? ShapeOf(body) : 0;
        CallA(At::StepBodyFadeShape, dt, R<u64>(o + offsetof(BodyFade, shape_user)), shape);
    }
    if (const u64 x = R<u64>(o + offsetof(BodyFade, stepped_part)); x != 0) {
        CallA(At::StepBodyFadePart, dt, x);
    }
    const float f50 = R<float>(o + offsetof(BodyFade, duration));
    const float time = f50 > Gf(At::Number0_01_2) ? f50 : Gf(At::Number0_01_2);
    W<float>(o + offsetof(BodyFade, duration), time);
    float k = R<float>(o + offsetof(BodyFade, amount));
    const u32 mode = R<u32>(o + offsetof(BodyFade, direction));
    bool step = false;
    if (mode == 0 && k > 0.f) {
        k = k - dt / time;
        step = true;
    } else if (mode == 1 && !(k >= Gf(At::Number1_8))) {
        k = k + dt / time;
        step = true;
    }
    if (step) {
        W<float>(o + offsetof(BodyFade, amount), k);
        const float upper = k < Gf(At::Number1_8) || k != k ? k : 1.f;
        k = k >= 0.f ? upper : 0.f;
        W<float>(o + offsetof(BodyFade, amount), k);
    }
    const u64 second = FadePack(o, offsetof(BodyFade, second_start_color), offsetof(BodyFade, second_end_color), offsetof(BodyFade, second_start_value), offsetof(BodyFade, second_end_value), k);
    if (const u64 t = R<u64>(o + offsetof(BodyFade, first_target)); t != 0) {
        W<u64>(t + offsetof(FadeTarget, color), FadePack(o, offsetof(BodyFade, first_start_color), offsetof(BodyFade, first_end_color), offsetof(BodyFade, first_start_value), offsetof(BodyFade, first_end_value), k));
    }
    if (const u64 t = R<u64>(o + offsetof(BodyFade, second_target)); t != 0) {
        W<u64>(t + offsetof(FadeTarget, color), second);
    }
    return (1ull << 63) | 1;
}

namespace {
std::atomic<u64> shc_runs{0}, shc_calls{0};
} // namespace
u64 PS4_SYSV_ABI ShapeCallback(u64 o, u64 arg, u64, u64, u64, u64, u64, u64) {
    shc_runs.fetch_add(1, std::memory_order_relaxed);
    if (R<u32>(o + offsetof(NodeObject, active)) != 0) {
        const float v = R<float>(arg);
        if (static_cast<u32>(CallA(At::BodyIsReady, o)) != 0 && R<u64>(o + offsetof(BodyShape, shape_user)) != 0) {
            const u64 body = R<u64>(o + offsetof(NodeObject, owner_node));
            const u64 shape = body != 0 ? ShapeOf(body) : 0;
            shc_calls.fetch_add(1, std::memory_order_relaxed);
            CallA(At::StepBodyShape, v, R<u64>(o + offsetof(BodyShape, shape_user)), shape);
        }
    }
    return (1ull << 63) | 1;
}

namespace {
std::atomic<u64> afx_runs{0}, afx_emitters{0}, afx_bursts{0}, afx_spawns{0};
/// The class chain of `o` (+ 0x18, parent at + 0) reaches the class in `class_global` (read now).
bool ChainHas(u64 o, u64 class_global) {
    const u64 wanted = R<u64>(Global(class_global));
    for (u64 c = R<u64>(o + offsetof(SceneNode, class_record));;) {
        if (c == wanted) {
            return true;
        }
        c = R<u64>(c);
        if (c == wanted) {
            return true;
        }
        if (c == 0) {
            return false;
        }
    }
}
/// Posts the Lua call object (vtable ConditionEventFunctions, 0x18 bytes: refs + 8, names + 0xc / + 0x10 / + 0x14) to the script queue [App + 0xd0], with
/// the thread allocator set to allocator 0 around the allocation, as the engine does.
/// `a_held`: the caller holds one more reference of `a` (an interned name), dropped here.
void PostLuaCall(u32 a, u32 b, u32 c, bool a_held = true) {
    const u64 queue = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, event_manager));
    const u64 names = Global(At::NameTable);
    const auto ref = [&](u32 id) { std::atomic_ref<s32>(*reinterpret_cast<s32*>(names + sizeof(NameEntry) * id + offsetof(NameEntry, references))).fetch_add(1); };
    ref(a);
    ref(b);
    ref(c);
    const u64 tls = ThreadAllocatorPlace();
    const u64 zero = R<u64>(Global(At::Allocators));
    u64 saved = R<u64>(tls);
    if (saved == 0) {
        W<u64>(tls, zero);
        saved = zero;
    }
    W<u64>(tls, zero);
    const u64 call = CallA(At::OperatorNew, u64{sizeof(ConditionEvent)});
    W<u32>(call + offsetof(ScriptMessage, references), 0);
    W<u64>(call, Global(At::ConditionEventFunctions));
    ref(a);
    W<u32>(call + offsetof(ScriptMessage, name), a);
    ref(b);
    W<u32>(call + offsetof(ScriptMessage, object_name), b);
    ref(c);
    W<u32>(call + offsetof(ScriptMessage, argument_name), c);
    CallA(At::SendEvent, queue, call);
    if (const u32 refs = R<u32>(call + offsetof(ScriptMessage, references)); refs == 0 || refs == 0xdeadc0deu) {
        VcallVoid(call, offsetof(ObjectFunctions, destroy_and_free));
    }
    W<u64>(tls, saved);
    NameUnref(c);
    NameUnref(b);
    NameUnref(a);
    if (a_held) {
        NameUnref(a);
    }
}
} // namespace
/// Callback AreaEffectStep (rdi = area effect owner, rsi = &dt): one message from + 0x240 picks a source (class [MessageTargetClass]) and a scale object
/// (class [AreaMessageObjectClass]); every emitter (+ 0x40, class [AreaEmitterClass]) runs its cooldown, its spawn rate and, when a source is set, a new burst
/// (count and gap from the source's band); each spawn takes a random point on the emitter's quadric patch, makes a world object facing the
/// patch normal and hands it to the emitter's target (+ 0x268) and Lua AreaFx.fire. Returns 1.
u64 PS4_SYSV_ABI AreaFxEmitters(u64 o, u64 arg, u64, u64, u64, u64, u64, u64) {
    afx_runs.fetch_add(1, std::memory_order_relaxed);
    if ((R<u8>(o + offsetof(SceneNode, state_flags)) & 1) == 0) {
        return (1ull << 63) | 1;
    }
    const float dt = R<float>(arg);
    u64 msg = 0, source = 0, scale = 0;
    if (const u64 q = R<u64>(o + offsetof(AreaEffect, messages)); q != 0 && static_cast<u32>(CallA(At::PopEvent, q, reinterpret_cast<u64>(&msg))) != 0) {
        source = NamedOfClass(R<u32>(msg + offsetof(ScriptMessage, argument_name)), At::MessageTargetClass);
        scale = NamedOfClass(R<u32>(msg + offsetof(ScriptMessage, object_name)), At::AreaMessageObjectClass);
    }
    const u32 n = R<u32>(o + offsetof(SceneNode, children.count));
    const auto rnd = [] { return static_cast<float>(static_cast<s32>(CallA(At::LibRandom))); };
    for (u32 i = 0; i != n; ++i) {
        const u64 e = R<u64>(R<u64>(o + offsetof(SceneNode, children)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
        if (e == 0 || !ChainHas(e, At::AreaEmitterClass) || (R<u8>(e + offsetof(AreaEmitter, emitter_bits)) & 2) != 0 || R<u64>(e + offsetof(AreaEmitter, target)) == 0) {
            continue;
        }
        afx_emitters.fetch_add(1, std::memory_order_relaxed);
        if (const u32 f = R<u32>(e + offsetof(SceneNode, dirty_bits)); (f & 0x20) != 0) {
            W<u32>(e + offsetof(AreaEmitter, rate), R<u32>(e + offsetof(AreaEmitter, start_rate)));
            W<u32>(e + offsetof(SceneNode, dirty_bits), f & ~0x20u);
        }
        const u32 count = R<u32>(e + offsetof(SceneNode, children.count));
        const u64 limit = R<u64>(e + offsetof(AreaEmitter, most_children));
        float cool;
        if (count < static_cast<u32>(limit)) {
            cool = R<float>(e + offsetof(AreaEmitter, cooldown));
        } else {
            W<u32>(e + offsetof(AreaEmitter, cooldown), static_cast<u32>(limit >> 32));
            cool = R<float>(e + offsetof(AreaEmitter, cooldown));
        }
        if (cool > 0.f) {
            const float left = cool - dt;
            W<float>(e + offsetof(AreaEmitter, cooldown), 0.f > left ? 0.f : left);
            continue;
        }
        if (const float rate = R<float>(e + offsetof(AreaEmitter, rate)); !(0.f >= rate)) {
            const float v = rate * dt + R<float>(e + offsetof(AreaEmitter, rate_remainder));
            const s64 whole = static_cast<s64>(v);
            W<u32>(e + offsetof(AreaEmitter, throws_left), R<u32>(e + offsetof(AreaEmitter, throws_left)) + static_cast<u32>(whole));
            W<float>(e + offsetof(AreaEmitter, rate_remainder), v - static_cast<float>(static_cast<u32>(whole)));
            const float drop = R<float>(e + offsetof(AreaEmitter, rate_drop));
            W<float>(e + offsetof(AreaEmitter, rate), rate - (0.f > drop ? 0.f : drop) * dt);
        }
        bool burst = source != 0;
        if (burst && R<u32>(e + offsetof(AreaEmitter, source_name)) != 0) {
            const u64 id = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(source, offsetof(EffectSourceFunctions, name)))(source);
            burst = R<u32>(id) == R<u32>(e + offsetof(AreaEmitter, source_name));
        }
        if (burst) {
            afx_bursts.fetch_add(1, std::memory_order_relaxed);
            const u64 level = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64)>(Vcall(source, offsetof(EffectSourceFunctions, level)))(source);
            const float s = R<float>(scale + offsetof(EffectScale, factor)) * R<float>(level);
            u32 band = static_cast<u32>(static_cast<s64>(s * Gf(At::Number4_2)));
            if (band >= 3) {
                band = 3;
            }
            const float lo = R<float>(e + offsetof(AreaEmitter, fewest_throws) + 4ull * band);
            const float span = R<float>(e + offsetof(AreaEmitter, most_throws) + 4ull * band) - lo;
            const float r1 = rnd();
            W<u32>(e + offsetof(AreaEmitter, throws_left), static_cast<u32>(static_cast<s64>((lo + Gf(At::Number0_5_6)) + (Gf(At::Number9_31323EMinus10_2) * r1) * span)));
            const float glo = R<float>(e + offsetof(AreaEmitter, shortest_first_gap) + 4ull * band);
            const float gspan = R<float>(e + offsetof(AreaEmitter, longest_first_gap) + 4ull * band) - glo;
            const float r2 = rnd();
            W<float>(e + offsetof(AreaEmitter, gap_left), (r2 * Gf(At::Number9_31323EMinus10_2)) * gspan + glo);
            W<u32>(e + offsetof(AreaEmitter, strength_band), band);
            W<float>(e + offsetof(AreaEmitter, strength), s);
        }
        if (R<u32>(e + offsetof(AreaEmitter, throws_left)) == 0) {
            continue;
        }
        if (const float gap = R<float>(e + offsetof(AreaEmitter, gap_left)); !(0.f >= gap)) {
            W<float>(e + offsetof(AreaEmitter, gap_left), gap - dt);
            continue;
        }
        W<u32>(e + offsetof(AreaEmitter, throws_left), R<u32>(e + offsetof(AreaEmitter, throws_left)) - 1);
        {
            const u32 b = R<u32>(e + offsetof(AreaEmitter, strength_band));
            const float hi = R<float>(e + offsetof(AreaEmitter, longest_gap) + 4ull * b), lo = R<float>(e + offsetof(AreaEmitter, shortest_gap) + 4ull * b);
            const float r = rnd();
            W<float>(e + offsetof(AreaEmitter, gap_left), ((hi - lo) * Gf(At::Number9_31323EMinus10_2)) * r + lo);
        }
        if (count >= static_cast<u32>(limit)) {
            continue;
        }
        if ((rnd() * Gf(At::NumberMinus9_31304EMinus10) + Gf(At::Number0_99999)) > R<float>(e + offsetof(AreaEmitter, chance))) {
            continue;
        }
        afx_spawns.fetch_add(1, std::memory_order_relaxed);
        // a random point on the patch: x, z in [-0.5, 0.5] scaled + offset, y from the quadric, then the emitter's matrix (+ 0x70..)
        const float u = Gf(At::Number0_5_6) - rnd() * Gf(At::Number9_31323EMinus10_2);
        const float w = Gf(At::Number0_5_6) - rnd() * Gf(At::Number9_31323EMinus10_2);
        const float z = w * R<float>(e + offsetof(AreaEmitter, width_z)) + R<float>(e + offsetof(AreaEmitter, offset_z));
        const float x = u * R<float>(e + offsetof(AreaEmitter, width_x)) + R<float>(e + offsetof(AreaEmitter, offset_x));
        const float z2 = z * z, x2 = x * x;
        const float y = ((x2 * R<float>(e + offsetof(AreaEmitter, height_x_cubed)) + R<float>(e + offsetof(AreaEmitter, height_x))) * x) +
                        ((x2 * R<float>(e + offsetof(AreaEmitter, height_x_squared)) + z2 * R<float>(e + offsetof(AreaEmitter, height_z_squared))) + ((z2 * R<float>(e + offsetof(AreaEmitter, height_z_cubed)) + R<float>(e + offsetof(AreaEmitter, height_z))) * z));
        alignas(16) float pos[4];
        pos[0] = (y * R<float>(e + offsetof(SceneNode, local_to_world[4])) + (x * R<float>(e + offsetof(SceneNode, local_to_world)) + z * R<float>(e + offsetof(SceneNode, local_to_world[8])))) + R<float>(e + offsetof(SceneNode, local_to_world[0xc]));
        pos[1] = (y * R<float>(e + offsetof(SceneNode, local_to_world[5])) + (x * R<float>(e + offsetof(SceneNode, local_to_world[1])) + z * R<float>(e + offsetof(SceneNode, local_to_world[9])))) + R<float>(e + offsetof(SceneNode, local_to_world[0xd]));
        pos[2] = (y * R<float>(e + offsetof(SceneNode, local_to_world[6])) + (x * R<float>(e + offsetof(SceneNode, local_to_world[2])) + z * R<float>(e + offsetof(SceneNode, local_to_world[0xa])))) + R<float>(e + offsetof(SceneNode, local_to_world[0xe]));
        pos[3] = 1.f;
        const float t = R<float>(e + offsetof(AreaEmitter, aim_amount));
        const float nx = (R<float>(e + offsetof(AreaEmitter, aim)) - R<float>(e + offsetof(SceneNode, local_to_world[4]))) * t + R<float>(e + offsetof(SceneNode, local_to_world[4]));
        const float ny = (R<float>(e + offsetof(AreaEmitter, aim[1])) - R<float>(e + offsetof(SceneNode, local_to_world[5]))) * t + R<float>(e + offsetof(SceneNode, local_to_world[5]));
        const float nz = (R<float>(e + offsetof(AreaEmitter, aim[2])) - R<float>(e + offsetof(SceneNode, local_to_world[6]))) * t + R<float>(e + offsetof(SceneNode, local_to_world[6]));
        const u32 w8c = R<u32>(e + offsetof(SceneNode, local_to_world[7]));
        const float sq = (nx * nx + nz * nz) + ny * ny;
        float inv = 0.f;
        if (sq + Gf(At::NumberMinus1EMinus10_5) > 0.f) {
            const float y0 = _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(sq)));
            inv = ((y0 * y0) * sq + Gf(At::NumberMinus3_11)) * (y0 * Gf(At::NumberMinus0_5_11));
        }
        const float dx = inv * nx, dy = inv * ny, dz = inv * nz;
        u32 key = 0;
        const u64 obj = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(At::NamedClass)), reinterpret_cast<u64>(&key), u64{0});
        W<u8>(obj + offsetof(SceneNode, state_bits), R<u8>(obj + offsetof(SceneNode, state_bits)) | 1);
        CallA(At::CameraSetUp, obj, e, u64{0});
        alignas(16) float facing[8] = {};
        CallA(At::RotationBetween, R<float>(Global(At::AreaForwardX)), R<float>(Global(At::AreaForwardY)), R<float>(Global(At::AreaForwardZ)), dx, dy, dz,
              reinterpret_cast<u64>(facing));
        CallA(At::PlaceObject, obj, reinterpret_cast<u64>(facing), reinterpret_cast<u64>(pos));
        VcallVoid(obj, offsetof(SceneNodeFunctions, placement_changed));
        W<u8>(obj + offsetof(SceneNode, state_flags), R<u8>(obj + offsetof(SceneNode, state_flags)) | 0x40);
        // the spawn message (0xb0 bytes, as the engine's listeners read it)
        alignas(32) u8 m[sizeof(EffectStart)] = {};
        const u64 mm = reinterpret_cast<u64>(m);
        W<u32>(mm + offsetof(EffectStart, effect_number), 0xffffffffu);
        W<u32>(mm + offsetof(EffectStart, allocator_index), ThreadAllocatorIndex());
        SwapRef(mm, obj);
        SwapRef(mm + offsetof(EffectStart, second_owner), 0);
        std::memcpy(m + offsetof(EffectStart, position), pos, sizeof(EffectStart::position));
        W<float>(mm + offsetof(EffectStart, direction[0]), dx);
        W<float>(mm + offsetof(EffectStart, direction[1]), dy);
        W<float>(mm + offsetof(EffectStart, direction[2]), dz);
        W<u32>(mm + offsetof(EffectStart, aim_word), w8c);
        W<u32>(mm + offsetof(EffectStart, strength), R<u32>(e + offsetof(AreaEmitter, strength)));
        SwapRef(mm + offsetof(EffectStart, first_object), obj);
        SwapRef(mm + offsetof(EffectStart, second_object), obj);
        W<u64>(mm + offsetof(EffectStart, emitter_words[0]), R<u64>(e + offsetof(AreaEmitter, start_words[0])));
        W<u64>(mm + offsetof(EffectStart, emitter_words[1]), R<u64>(e + offsetof(AreaEmitter, start_words[1])));
        W<u32>(mm + offsetof(EffectStart, emitter_last_word), R<u32>(e + offsetof(AreaEmitter, start_last_word)));
        const u64 target = R<u64>(e + offsetof(AreaEmitter, target));
        const u32 listeners = R<u32>(target + offsetof(EffectTarget, listeners.count));
        bool deliver = true;
        if (listeners != 0) {
            bool any_set = false, any_clear = false;
            for (u32 k = 0; k != listeners; ++k) {
                const u64 l = R<u64>(R<u64>(target + offsetof(EffectTarget, listeners)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k))));
                reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u32, u64)>(Vcall(l, offsetof(EffectTargetFunctions, told)))(l, R<u32>(R<u64>(Global(At::App)) + offsetof(GameApp, frame_number)), R<u64>(mm));
                if (R<u32>(R<u64>(R<u64>(target + offsetof(EffectTarget, listeners)) + 8ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(k)))) + offsetof(EffectListener, agrees)) != 0) {
                    any_set = true;
                } else {
                    any_clear = true;
                }
            }
            deliver = any_set && !(any_clear && (R<u32>(target + offsetof(EffectTarget, target_bits)) & 2) != 0);
        }
        if (deliver && (R<u32>(target + offsetof(EffectTarget, target_bits)) & 1) == 0) {
            reinterpret_cast<void(PS4_SYSV_ABI*)(u64, u64)>(Vcall(target, offsetof(EffectTargetFunctions, told)))(target, mm);
        }
        if (const u64 owner = R<u64>(e + offsetof(SceneNode, parent)); owner != 0) {
            const u32 fire = InternFixed(Global(At::TextAreaFxFire), 0xb); // "AreaFx.fire"
            PostLuaCall(fire, R<u32>(e + offsetof(SceneNode, name)), R<u32>(R<u64>(e + offsetof(SceneNode, parent)) + offsetof(SceneNode, part_name)));
        }
        CallA(At::EndRecord, mm);
    }
    if (const u32 mode = R<u32>(o + offsetof(AreaEffect, wanted_child)); mode == 1 || mode == 2) {
        u32 key = 0;
        const u64 x = CallA(At::FindObjectByClassAndName, R<u64>(Global(At::ObjectManager)), R<u64>(Global(mode == 1 ? At::AreaEmitterClass : At::AreaMessageObjectClass)), reinterpret_cast<u64>(&key),
                            u64{0});
        CallA(At::CameraSetUp, x, o, u64{0});
        W<u32>(o + offsetof(AreaEffect, wanted_child), 0);
    }
    if (n != R<u32>(o + offsetof(AreaEffect, known_children))) {
        CallA(At::RefreshAreaChildren, o);
    }
    if (msg != 0) {
        const u64 m = msg;
        msg = 0;
        Release(m);
    }
    return (1ull << 63) | 1;
}

namespace {
std::atomic<u64> pr_hits[4]{};
template <int I>
u64 PS4_SYSV_ABI CountProbe(u64, u64, u64, u64, u64, u64, u64, u64) {
    pr_hits[I].fetch_add(1, std::memory_order_relaxed);
    return 0;
}
} // namespace
namespace {
std::atomic<u64> sw_runs{0}, sw_steps{0}, sw_syncs{0}, sw_hits{0}, sw_inverses{0};
float Rsqrt(float x) {
    return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x)));
}
/// sqrt as the engine writes it: 0 when sq == 0, else ((y*y)*sq - 3) * ((y*-0.5)*sq) with y = rsqrtss(sq)
float SwLen(float sq) {
    const float y = Rsqrt(sq);
    const float a = (y * y) * sq + Gf(At::NumberMinus3_22);
    const float b = (y * Gf(At::NumberMinus0_5_23)) * sq;
    return sq == 0.f ? 0.f : a * b;
}
/// 1/sqrt by one Newton step: ((y*y)*sq - 3) * (y*-0.5)
float SwInv(float sq) {
    const float y = Rsqrt(sq);
    return ((y * y) * sq + Gf(At::NumberMinus3_22)) * (y * Gf(At::NumberMinus0_5_23));
}
/// ucomiss + jne / je: "differs" only when ordered and not equal
bool Differs(float a, float b) {
    return a < b || a > b;
}
float Neg(float x) {
    return std::bit_cast<float>(std::bit_cast<u32>(x) ^ 0x80000000u);
}
/// A function-local static name of the engine (__cxa_guard): made with the engine's guard calls when still unset.
u32 StaticName(u64 guard, u64 var, u64 text, u32 length) {
    if (R<u8>(Global(guard)) == 0 && static_cast<u32>(CallA(At::GuardAcquire, Global(guard))) != 0) {
        const u32 id = InternFixed(Global(text), length);
        W<u32>(Global(var), id);
        CallA(At::RegisterAtExit, Global(At::DestroyNameText), Global(var), Global(At::ProgramHandle));
        CallA(At::GuardRelease, Global(guard));
    }
    return R<u32>(Global(var));
}
/// The world's object lock (App + 0x108): + 0x23c read count unless this thread owns it (+ 0x248).
void WorldObjectEnter(bool enter) {
    const u64 w = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
    if (CallA(At::ThreadSelf) != R<u64>(w + offsetof(World, writer_thread))) {
        if (enter) {
            CallA(At::ReaderLock, w + offsetof(World, readers));
        } else {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(w + offsetof(World, readers))).fetch_sub(1);
        }
    }
}
} // namespace

static u64 SwingBody(u64 o, float dt);
/// Callback StepHangingObject (rdi = swing, xmm0 = dt): a hanging object (chain, rope, bell) swung by its holder's motion, wind and gravity.
u64 PS4_SYSV_ABI SwingTick(u64 o, u64, u64, u64, u64, u64, u64, u64 caller_rsp) {
    // the swing hit Lua names are function statics: the first use is left to the engine
    sw_runs.fetch_add(1, std::memory_order_relaxed);
    return SwingBody(o, R<float>(caller_rsp - Core::GuestHooks::SavedXmm0Below)); // xmm0 saved by the call stub
}
static u64 SwingBody(u64 o, float dt) {
    const u64 L = R<u64>(o + offsetof(Swing, settings));
    if (L == 0) {
        return 1ull << 63;
    }
    const u64 body = R<u64>(o + offsetof(NodeObject, owner_node));
    float w300;
    // 1. first frame (+ 0xfc == -1, NaN counts as equal): the body's pose is taken as the rest pose
    if (!Differs(Gf(At::NumberMinus1_11), R<float>(o + offsetof(Swing, segment_duration)))) {
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, stored_position)), reinterpret_cast<const void*>(body + offsetof(SceneNode, local_position)), 16);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, stored_rotation)), reinterpret_cast<const void*>(body + offsetof(SceneNode, local_rotation)), 16);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, turned_rotation)), reinterpret_cast<const void*>(body + offsetof(TurnedNode, turned_rotation)), 16);
        W<u32>(o + offsetof(Swing, third_row_speed), 0);
        W<u32>(o + offsetof(Swing, third_row_speed[1]), 0);
        std::memset(reinterpret_cast<void*>(o + offsetof(Swing, segment)), 0, 16);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, second_row_speed)), reinterpret_cast<const void*>(Global(At::SwingSettingsDefault)), 16);
        W<float>(o + offsetof(Swing, third_row_speed[2]), 1.f);
        W<float>(o + offsetof(Swing, third_row_speed[3]), 1.f);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, last_position)), reinterpret_cast<const void*>(o + offsetof(Swing, stored_position)), 16);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, rows)), reinterpret_cast<const void*>(body + offsetof(SceneNode, local_to_world)), 0x40);
        w300 = 0.f;
        if ((R<u32>(o + offsetof(Swing, swing_bits)) & 4) != 0) {
            W<u8>(o + offsetof(Swing, step_bits), R<u8>(o + offsetof(Swing, step_bits)) | 1);
            W<u32>(o + offsetof(Swing, holder_weight), 0);
            W<u32>(o + offsetof(Swing, turn_blend), 0x3dcccccdu);
            W<u32>(o + offsetof(Swing, half_weight), 0x3f000000u);
        }
    } else {
        w300 = R<float>(o + offsetof(Swing, segment_duration));
    }
    const u32 flags = R<u32>(o + offsetof(Swing, swing_bits));
    u64 M = body;
    if ((flags & 2) != 0) {
        M = R<u64>(body + offsetof(SceneNode, parent));
        if (M == 0) {
            M = body;
        }
    }
    if (!(dt > 0.f) || (flags & 1) != 0) {
        // 2. paused: the body is put back on the stored pose
        sw_syncs.fetch_add(1, std::memory_order_relaxed);
        if (Differs(R<float>(body + offsetof(SceneNode, local_position)), R<float>(o + offsetof(Swing, stored_position))) || Differs(R<float>(body + offsetof(SceneNode, local_position[1])), R<float>(o + offsetof(Swing, stored_position[1]))) ||
            Differs(R<float>(body + offsetof(SceneNode, local_position[2])), R<float>(o + offsetof(Swing, stored_position[2])))) {
            std::memcpy(reinterpret_cast<void*>(body + offsetof(SceneNode, local_position)), reinterpret_cast<const void*>(o + offsetof(Swing, stored_position)), 16);
            W<u8>(body + offsetof(SceneNode, dirty_bits), R<u8>(body + offsetof(SceneNode, dirty_bits)) | 1);
        }
        if (Differs(R<float>(body + offsetof(SceneNode, local_rotation)), R<float>(o + offsetof(Swing, stored_rotation))) || Differs(R<float>(body + offsetof(SceneNode, local_rotation[1])), R<float>(o + offsetof(Swing, stored_rotation[1]))) ||
            Differs(R<float>(body + offsetof(SceneNode, local_rotation[2])), R<float>(o + offsetof(Swing, stored_rotation[2]))) || Differs(R<float>(body + offsetof(SceneNode, local_rotation[3])), R<float>(o + offsetof(Swing, stored_rotation[3])))) {
            std::memcpy(reinterpret_cast<void*>(body + offsetof(SceneNode, local_rotation)), reinterpret_cast<const void*>(o + offsetof(Swing, stored_rotation)), 16);
            W<u8>(body + offsetof(SceneNode, dirty_bits), R<u8>(body + offsetof(SceneNode, dirty_bits)) | 1);
        }
    } else {
        sw_steps.fetch_add(1, std::memory_order_relaxed);
        // 3. state in
        float s2f0 = R<float>(o + offsetof(Swing, segment_time));
        const float wind = R<u64>(o + offsetof(Swing, wind)) != 0 ? R<float>(R<u64>(o + offsetof(Swing, wind))) : 0.f;
        const float L40 = R<float>(L + offsetof(SwingSettings, arm_length));
        const u32 keep10c = R<u32>(o + offsetof(Swing, second_row_speed[3])), keep11c = R<u32>(o + offsetof(Swing, third_row_speed[3]));
        const float o110 = R<float>(o + offsetof(Swing, third_row_speed)), o114 = R<float>(o + offsetof(Swing, third_row_speed[1])), o118 = R<float>(o + offsetof(Swing, third_row_speed[2]));
        const float o100 = R<float>(o + offsetof(Swing, second_row_speed)), o104 = R<float>(o + offsetof(Swing, second_row_speed[1])), o108 = R<float>(o + offsetof(Swing, second_row_speed[2]));
        const float prev0 = R<float>(o + offsetof(Swing, last_position)), prev1 = R<float>(o + offsetof(Swing, last_position[1])), prev2 = R<float>(o + offsetof(Swing, last_position[2]));
        s32 seg = static_cast<s32>(R<float>(o + offsetof(Swing, segment)));
        const float pos40 = R<float>(o + offsetof(Swing, segment_position));
        CallA(At::WorldWriteLock, R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world)));
        WorldObjectEnter(true);
        CallA(At::SyncNodeTransform, body);
        WorldObjectEnter(false);
        {
            const u64 w = R<u64>(R<u64>(Global(At::App)) + offsetof(GameApp, world));
            if (std::atomic_ref<s32>(*reinterpret_cast<s32*>(w + offsetof(World, write_depth))).fetch_sub(1) == 1) {
                W<u64>(w + offsetof(World, writer_thread), 0);
                std::atomic_ref<u32>(*reinterpret_cast<u32*>(w + offsetof(World, readers))).exchange(0);
            }
        }
        const float gust = wind * Gf(At::Number10_4);
        {
            const u64 ct = R<u64>(Global(At::ObjectManager));
            W<s32>(ct + offsetof(ClassRegistry, lock.depth), R<s32>(ct + offsetof(ClassRegistry, lock.depth)) - 1);
            if (R<s32>(ct + offsetof(ClassRegistry, lock.depth)) == 0) {
                W<u64>(ct + offsetof(ClassRegistry, lock.holder), 0);
                CallA(At::MutexUnlock, ct + offsetof(ClassRegistry, lock));
            }
        }
        // 4. the holder's matrix (rows a, b, c, t; a / c swapped by flag 2) and its inverse by cofactors
        const auto row = [&](u32 at, float* r) { std::memcpy(r, reinterpret_cast<const void*>(M + at), 16); };
        float a[4], b[4], c[4], t[4];
        const bool f2 = (R<u8>(o + offsetof(Swing, swing_bits)) & 2) != 0;
        row(f2 ? offsetof(SceneNode, local_to_world) : offsetof(SceneNode, local_to_world[8]), a);
        row(offsetof(SceneNode, local_to_world[4]), b);
        row(f2 ? offsetof(SceneNode, local_to_world[8]) : offsetof(SceneNode, local_to_world), c);
        row(offsetof(SceneNode, local_to_world[0xc]), t);
        const float k0 = c[3] * a[2] - c[2] * a[3], k1 = c[3] * b[2] - c[2] * b[3];
        const float p0 = a[2] * t[3] - a[3] * t[2], p1 = b[2] * t[3] - b[3] * t[2];
        const float q0 = a[2] * b[3] - a[3] * b[2], q1 = c[2] * t[3] - c[3] * t[2];
        const float r0 = (q0 * t[1] - p0 * b[1]) + a[1] * p1;
        const float r1 = (q1 * b[1] - p1 * c[1]) + t[1] * k1;
        const float r2 = (k0 * t[1] - p0 * c[1]) + q1 * a[1];
        const float r3 = (k1 * a[1] + q0 * c[1]) - k0 * b[1];
        const float e0 = r0 * c[0] + r1 * a[0], e1 = r2 * b[0] + r3 * t[0];
        const float det = e0 - e1;
        const float absdet = 0.f < det ? det : e1 - e0;
        const float mn = gust < Gf(At::Number1_29) ? gust : Gf(At::Number1_29);
        const float W8 = gust < Gf(At::Number0_17) ? 0.f : mn;
        float P0, P1, A, B0, B1, C, D, E0, E1;
        if (!(absdet <= Gf(At::Number1EMinus05_26))) {
            sw_inverses.fetch_add(1, std::memory_order_relaxed);
            const float inv = Gf(At::Number1_29) / det, ninv = Gf(At::NumberMinus0_2) - inv;
            const float u0 = a[0] * t[1] - a[1] * t[0], u1 = c[1] * b[0] - c[0] * b[1];
            const float v0 = c[1] * a[0] - c[0] * a[1], v1 = t[1] * b[0] - t[0] * b[1];
            const float w0 = c[0] * t[1] - c[1] * t[0], w1 = a[0] * b[1] - a[1] * b[0];
            P0 = inv * r0;
            P1 = inv * r1;
            A = ninv * r2;
            C = ((q1 * b[0] - c[0] * p1) + t[0] * k1) * ninv;
            B0 = inv * ((t[0] * k0 + q1 * a[0]) - p0 * c[0]);
            B1 = ((q0 * t[0] + a[0] * p1) - p0 * b[0]) * ninv;
            D = inv * ((t[3] * u1 - v1 * c[3]) + w0 * b[3]);
            E0 = ((w0 * a[3] + v0 * t[3]) - u0 * c[3]) * ninv;
            E1 = ((w1 * t[3] + v1 * a[3]) - u0 * b[3]) * inv;
        } else {
            P0 = Gf(At::SwingBasisDefaultP0);
            P1 = Gf(At::SwingBasisDefaultP1);
            A = Gf(At::SwingBasisDefaultA);
            C = Gf(At::SwingBasisDefaultC);
            B0 = Gf(At::SwingBasisDefaultB0);
            B1 = Gf(At::SwingBasisDefaultB1);
            D = Gf(At::SwingBasisDefaultD);
            E0 = Gf(At::SwingBasisDefaultE0);
            E1 = Gf(At::SwingBasisDefaultE1);
        }
        // 5. Lua Swing.Hit.enter / leave when the hit bit (+ 0x9c bit 3) changed
        if ((R<u8>(o + offsetof(Swing, step_bits)) & 2) != 0) {
            if (((R<u32>(o + offsetof(Swing, told_contact_bits)) ^ R<u32>(o + offsetof(Swing, contact_bits))) & 8) != 0) {
                sw_hits.fetch_add(1, std::memory_order_relaxed);
                const u32 name = (R<u32>(o + offsetof(Swing, contact_bits)) & 8) != 0 ? StaticName(At::SwingHitEnterName, At::SwingHitEnterNameReady, At::TextSwingHitEnter, 0xf)
                                                              : StaticName(At::SwingHitLeaveName, At::SwingHitLeaveNameReady, At::TextSwingHitLeave, 0xf);
                PostLuaCall(name, R<u32>(o + offsetof(SceneNode, name)), 0, false);
            }
            W<u32>(o + offsetof(Swing, told_contact_bits), R<u32>(o + offsetof(Swing, contact_bits)));
        }
        // 6. the stored rows g, h, j (+ 0x130..) in the holder's frame
        float g[4], h[4], j[4];
        std::memcpy(g, reinterpret_cast<const void*>(o + offsetof(Swing, rows)), 16);
        std::memcpy(h, reinterpret_cast<const void*>(o + offsetof(Swing, rows[4])), 16);
        std::memcpy(j, reinterpret_cast<const void*>(o + offsetof(Swing, rows[8])), 16);
        const float s_h = h[1] * B0 + (h[0] * A + h[2] * E0);
        const float hv0 = h[0] * P0 + (h[1] * B1 + h[2] * E1);
        const float hv1 = h[0] * P1 + (h[1] * C + h[2] * D);
        const float s_j = j[0] * P1 + (j[1] * C + j[2] * D);
        const float jv0 = j[0] * A + (j[1] * B0 + j[2] * E0);
        const float jv1 = j[0] * P0 + (j[1] * B1 + j[2] * E1);
        W<u8>(o + offsetof(Swing, step_bits), R<u8>(o + offsetof(Swing, step_bits)) | 4);
        const float om = Gf(At::Number1_29) - W8;
        const float o80 = R<float>(o + offsetof(Swing, force_amount));
        const float x2 = (o80 * R<float>(o + offsetof(Swing, force))) * om, x4 = (o80 * R<float>(o + offsetof(Swing, force[1]))) * om, x1 = (o80 * R<float>(o + offsetof(Swing, force[2]))) * om;
        const float gx = (x4 * B0 + x2 * A) + x1 * E0;
        const float gy = (x4 * B1 + x2 * P0) + x1 * E1;
        const float gz = (x4 * C + x2 * P1) + x1 * D;
        const float d0 = t[0] - prev0, d1 = t[1] - prev1, d2 = t[2] - prev2;
        const float dz = P1 * d0 + (C * d1 + D * d2);
        const float dx = A * d0 + (B0 * d1 + E0 * d2);
        const float dy = P0 * d0 + (B1 * d1 + E1 * d2);
        const float f1a0 = (0.f < W8 ? W8 : Gf(At::Number1_29)) * R<float>(o + offsetof(Swing, holder_weight));
        const float ddx = dx * f1a0, ddy = dy * f1a0, ddz = f1a0 * dz;
        // 7. the push along the holder's limits (L + 0x5c..0x70)
        float fx = 0.f, fy = 0.f, fz = 0.f;
        const float leng = SwLen(gz * gz + (gx * gx + gy * gy));
        if (leng > 0.f) {
            const float inv = Gf(At::Number1_29) / leng;
            const float mg0 = Neg(g[0]), mg1 = Neg(g[1]), mg2 = Neg(g[2]);
            const float gyy = (mg0 * P0) + ((mg1 * B1) + (mg2 * E1));
            const float gxx = (B0 * mg1) + ((mg0 * A) + (E0 * mg2));
            const float gzz = (mg0 * P1) + ((C * mg1) + (mg2 * D));
            const float nz = inv * gz, nx = inv * gx, ny = inv * gy;
            const float dotg = (nx * gxx + nz * gzz) + ny * gyy;
            const float kg = 0.f < dotg ? R<float>(L + offsetof(SwingSettings, push_along)) : Neg(R<float>(L + offsetof(SwingSettings, push_against)));
            const float doth = (nx * s_h + nz * hv1) + ny * hv0;
            const float kh = 0.f < doth ? R<float>(L + offsetof(SwingSettings, push_along[1])) : Neg(R<float>(L + offsetof(SwingSettings, push_against[1])));
            const float dotj = (nx * jv0 + nz * s_j) + ny * jv1;
            const float kj = 0.f < dotj ? R<float>(L + offsetof(SwingSettings, push_along[2])) : Neg(R<float>(L + offsetof(SwingSettings, push_against[2])));
            const float F = (kh * doth + kg * dotg) + kj * dotj;
            fx = F * gx;
            fy = F * gy;
            fz = F * gz;
        }
        const float lenF = SwLen(fz * fz + (fy * fy + fx * fx));
        // 8. the swing segment (L + 0x28 table: + 0x7c threshold, + 0x80 time) and its position
        const u64 arr = R<u64>(L + offsetof(SwingSettings, segments));
        const auto entry = [&](s32 k) { return R<u64>(arr + 8ull * static_cast<u64>(static_cast<s64>(k))); };
        bool check_down = seg > 0;
        if (!check_down) {
            const u64 e = entry(seg + 1);
            if (lenF >= R<float>(e + offsetof(SwingSegment, force_limit))) {
                w300 = R<float>(e + offsetof(SwingSegment, change_time));
                s2f0 = 0.f;
                if (seg >= 0) {
                    seg = 1;
                    check_down = true;
                } else {
                    ++seg;
                }
            }
        }
        if (check_down) {
            const u64 e = entry(seg - 1);
            if (!(lenF > R<float>(e + offsetof(SwingSegment, force_limit)))) {
                w300 = R<float>(e + offsetof(SwingSegment, change_time));
                --seg;
                s2f0 = 0.f;
            }
        }
        const float fi = static_cast<float>(seg);
        float pos;
        if (w300 > 0.f && !(s2f0 > w300)) {
            const float r = s2f0 / w300;
            s2f0 = s2f0 + dt;
            pos = ((r * dt) * (fi - pos40)) + pos40;
        } else {
            pos = fi;
        }
        const float B98_0 = B0 * Gf(At::Number9_8_2), B98_1 = B1 * Gf(At::Number9_8_3), C98 = C * Gf(At::Number9_8);
        const s32 n = static_cast<s32>(pos);
        const float frac = n <= 1 ? pos - static_cast<float>(n) : 0.f;
        const float om2 = Gf(At::Number1_29) - frac;
        const u64 ea = entry(n % 2), eb = entry((n + 1) % 2);
        const auto part_a = [&](u32 at) { return om2 * R<float>(ea + at); };
        const auto part_b = [&](u32 at) { return frac * R<float>(eb + at); };
        const auto lerp = [&](u32 at) { return part_b(at) + part_a(at); };
        const float l38 = lerp(offsetof(SwingSegment, pull)), l40 = lerp(offsetof(SwingSegment, second_row_pull)), l44 = lerp(offsetof(SwingSegment, speed_kept)), l48 = lerp(offsetof(SwingSegment, wind_pull)), l50 = lerp(offsetof(SwingSegment, lowest_angles[0]));
        const float c38 = (l38 * om) + W8 * Gf(At::Number0_15_2);
        const float c40 = (l40 * om) + W8 * Gf(At::Number0_15_2);
        const float l48W = l48 * W8;
        // 9. velocities: vx / va (o + 0x104 / 0x108 / 0x100) about h, wx / wy / wz (o + 0x114 / 0x118 / 0x110) about j
        const float vx = ((o104 - ddx) + ((c40 * c38) + fx) * dt) * l44;
        const float va0 = l44 * ((o108 - ddy) + dt * fy);
        const float va1 = l44 * ((o100 - ddz) + dt * fz);
        const float dot = (va0 * hv0 + va1 * hv1) + vx * s_h;
        float vx2 = vx - dot * s_h, va0b = va0 - dot * hv0, va1b = va1 - dot * hv1;
        const float px = vx2 * dt + s_h * L40;
        const float pa0 = dt * va0b + hv0 * L40, pa1 = dt * va1b + hv1 * L40;
        const float wx = ((o114 - ddx) + dt * (l48W * B98_0 + fx)) * l44;
        const float wy = ((o118 - ddy) + dt * (l48W * B98_1 + (c38 + fy))) * l44;
        const float wz = ((o110 - ddz) + (l48W * C98 + fz) * dt) * l44;
        const float dotw = (wx * jv0 + wz * s_j) + wy * jv1;
        float wz2 = wz - dotw * s_j;
        float wx2 = wx - dotw * jv0;
        const float wy2 = wy - dotw * jv1;
        const float qz = wz2 * dt + s_j * L40, qx = dt * wx2 + jv0 * L40, qy = dt * wy2 + jv1 * L40;
        const float iq = SwInv((qx * qx + qz * qz) + qy * qy);
        const float nqz = iq * qz, nqx = iq * qx, nqy = iq * qy;
        const float ec0 = nqx * pa0 - nqy * px, ec1 = nqy * pa1 - nqz * pa0, ec2 = nqz * px - nqx * pa1;
        const float ie = SwInv(ec1 * ec1 + (ec0 * ec0 + ec2 * ec2));
        const float ne2 = ie * ec2, ne0 = ie * ec0, ne1 = ie * ec1;
        const float m170 = ne1 * nqy - ne2 * nqx;
        const float m160 = ne2 * nqz - ne0 * nqy;
        const float m358 = ne0 * nqx - ne1 * nqz;
        // 10. angles, the segment limits (+ 0x50..0x68) and the bounce (+ 0x70)
        float pitch;
        float yawr, rollr;
        if (m358 > Gf(At::NumberMinus0_99999)) {
            if (!(m358 >= Gf(At::Number0_99999_2))) {
                const float as = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(At::LibArcSine))(ne1 * nqz - ne0 * nqx);
                yawr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibArcTangentOfTwo))(Neg(ne2), nqy);
                rollr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibArcTangentOfTwo))(m170, m160);
                pitch = as * Gf(At::Number57_2958);
            } else {
                yawr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibArcTangentOfTwo))(Neg(ne2), nqy);
                rollr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibArcTangentOfTwo))(m170, m160);
                pitch = Gf(At::NumberMinus90);
            }
        } else {
            yawr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibArcTangentOfTwo))(Neg(ne2), nqy);
            rollr = reinterpret_cast<float(PS4_SYSV_ABI*)(float, float)>(Global(At::LibArcTangentOfTwo))(m170, m160);
            pitch = Gf(At::Number90);
        }
        const float l54 = lerp(offsetof(SwingSegment, lowest_angles[1])), l70 = lerp(offsetof(SwingSegment, bounce));
        float yaw = Gf(At::Number57_2958) * yawr;
        if (l50 > pitch) {
            pitch = l50;
            wx2 = Neg(l70 * wx2);
        } else if (const float l60 = lerp(offsetof(SwingSegment, highest_angles[0])); !(l60 >= pitch)) {
            pitch = l60;
            wx2 = Neg(l70 * wx2);
        }
        const float l58 = lerp(offsetof(SwingSegment, lowest_angles[2]));
        float roll = rollr * Gf(At::Number57_2958);
        if (l54 > yaw) {
            yaw = l54;
            wz2 = Neg(l70 * wz2);
        } else if (const float l64 = lerp(offsetof(SwingSegment, highest_angles[1])); !(l64 >= yaw)) {
            yaw = l64;
            wz2 = Neg(l70 * wz2);
        }
        bool bounce = false;
        if (l58 > roll) {
            roll = l58;
            bounce = true;
        } else if (const float l68 = lerp(offsetof(SwingSegment, highest_angles[2])); !(l68 >= roll)) {
            roll = l68;
            bounce = true;
        }
        if (bounce) {
            const float k = Neg(l70);
            va1b = va1b * k;
            vx2 = vx2 * k;
            va0b = va0b * k;
        }
        const auto fsin = [](float x, u32 cosine) {
            return reinterpret_cast<float(PS4_SYSV_ABI*)(float, u32, u32)>(Global(At::LibQuarterSine))(x, cosine, 0);
        };
        const float pr = pitch * Gf(At::Number0_0174533_3), yr = yaw * Gf(At::Number0_0174533_3), rr = roll * Gf(At::Number0_0174533_3);
        const float sp = fsin(pr, 0), cp = fsin(pr, 1), sy = fsin(yr, 0), cy = fsin(yr, 1), sr = fsin(rr, 0), cr = fsin(rr, 1);
        const float R00 = cr * cy + sr * (sy * sp);
        const float R01 = cr * (sy * sp) - sr * cy;
        const float R02 = sy * cp;
        const float X3 = sr * (cy * sp) - cr * sy;
        const float X4 = cr * (cy * sp) + sr * sy;
        const float crcp = cr * cp, srcp = sr * cp, cycp = cy * cp, nsp = Neg(sp);
        alignas(16) float rows[16];
        for (u32 k = 0; k < 4; ++k) {
            rows[k] = (R01 * b[k] + R00 * a[k]) + R02 * c[k];
            rows[4 + k] = crcp * b[k] + (srcp * a[k] + c[k] * nsp);
            rows[8 + k] = (X4 * b[k] + X3 * a[k]) + (cycp * c[k] + 0.f * t[k]);
            rows[12 + k] = t[k];
        }
        // 11. state out
        W<float>(o + offsetof(Swing, second_row_speed), va1b);
        W<float>(o + offsetof(Swing, second_row_speed[1]), vx2);
        W<float>(o + offsetof(Swing, second_row_speed[2]), va0b);
        W<u32>(o + offsetof(Swing, second_row_speed[3]), keep10c);
        W<float>(o + offsetof(Swing, third_row_speed), wz2);
        W<float>(o + offsetof(Swing, third_row_speed[1]), wx2);
        W<float>(o + offsetof(Swing, third_row_speed[2]), wy2);
        W<u32>(o + offsetof(Swing, third_row_speed[3]), keep11c);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, last_position)), t, 16);
        W<float>(o + offsetof(Swing, segment), fi);
        W<float>(o + offsetof(Swing, segment_position), pos);
        W<float>(o + offsetof(Swing, segment_time), s2f0);
        W<float>(o + offsetof(Swing, segment_duration), w300);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, rows)), rows, 64);
        // 12. the body's rotation: the rows' quaternion blended into + 0x1b0 by + 0x1c0
        alignas(16) float mat[16];
        if ((R<u8>(o + offsetof(Swing, swing_bits)) & 2) != 0) {
            std::memcpy(mat, rows, 64);
        } else {
            std::memcpy(mat, rows + 8, 16);
            std::memcpy(mat + 4, rows + 4, 16);
            std::memcpy(mat + 8, rows, 16);
            std::memcpy(mat + 12, rows + 12, 16);
        }
        alignas(16) float q[4], place[4];
        CallA(At::QuaternionFromMatrix, reinterpret_cast<u64>(q), reinterpret_cast<u64>(mat));
        std::memcpy(place, t, 16);
        float Q0[4];
        std::memcpy(Q0, reinterpret_cast<const void*>(o + offsetof(Swing, turned_rotation)), 16);
        const float alpha = R<float>(o + offsetof(Swing, turn_blend));
        const float qdot = (Q0[1] * q[1] + Q0[0] * q[0]) + (Q0[2] * q[2] + Q0[3] * q[3]);
        if (!(qdot >= 0.f)) {
            for (float& x : q) {
                x = Neg(x);
            }
        }
        const float ad = std::bit_cast<float>(std::bit_cast<u32>(qdot) & 0x7fffffffu);
        float out[4];
        if (!(ad >= Gf(At::Number0_95_5))) {
            const float lim = ad < Gf(At::Number1_29) ? ad : Gf(At::Number1_29);
            const float x = ad < Gf(At::NumberMinus1_11) ? Gf(At::NumberMinus1_11) : lim;
            const float th = reinterpret_cast<float(PS4_SYSV_ABI*)(float)>(Global(At::LibArcCosine))(x);
            const float is = SwInv(Gf(At::Number1_29) - ad * ad);
            const float w0 = fsin(th * (Gf(At::Number1_29) - alpha), 0) * is;
            const float w1 = fsin(th * alpha, 0) * is;
            for (u32 k = 0; k < 4; ++k) {
                out[k] = w0 * Q0[k] + w1 * q[k];
            }
        } else {
            const float d2 = (q[2] * Q0[2] + q[3] * Q0[3]) + (q[1] * Q0[1] + q[0] * Q0[0]);
            if (!(d2 >= 0.f)) {
                for (float& x : q) {
                    x = Neg(x);
                }
            }
            for (u32 k = 0; k < 4; ++k) {
                out[k] = (q[k] - Q0[k]) * alpha + Q0[k];
            }
            const float s = (out[1] * out[1] + out[0] * out[0]) + (out[2] * out[2] + out[3] * out[3]);
            if (s > Gf(At::Number1EMinus10_5)) {
                const float inv = SwInv(s);
                for (float& x : out) {
                    x = inv * x;
                }
            } else {
                std::memcpy(out, reinterpret_cast<const void*>(Global(At::SwingRestRotation)), 16);
            }
        }
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, turned_rotation)), out, 16);
        if ((R<u8>(o + offsetof(Swing, swing_bits)) & 2) == 0) {
            CallA(At::PlaceNode, body, reinterpret_cast<u64>(place));
        }
        CallA(At::TurnNode, body, o + offsetof(Swing, turned_rotation));
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, stored_position)), reinterpret_cast<const void*>(body + offsetof(SceneNode, local_position)), 16);
        std::memcpy(reinterpret_cast<void*>(o + offsetof(Swing, stored_rotation)), reinterpret_cast<const void*>(body + offsetof(SceneNode, local_rotation)), 16);
    }
    // 13. the body's transform is rebuilt and published under the world object lock
    WorldObjectEnter(true);
    CallA(At::Refresh, body);
    WorldObjectEnter(false);
    WorldObjectEnter(true);
    CallA(At::RefreshNodeTree, body, u64{0});
    WorldObjectEnter(false);
    return 1ull << 63;
}

namespace {
std::atomic<u64> mk_runs{0}, mk_idle{0}, mk_lists{0}, mk_sends{0}, mk_engine{0};
/// The body's write lock (+ 0x22c): 0 -> 0x10000 (the engine waits 100 us PS4 timer steps between tries; ours backs off).
void BodyLock(u64 word) {
    std::atomic_ref<u32> lock(*reinterpret_cast<u32*>(word));
    u32 tries = 0;
    for (;;) {
        u32 free = 0;
        if (lock.compare_exchange_strong(free, 0x10000u)) {
            return;
        }
        Backoff(tries);
    }
}
/// One pending-name list (data + at, count + at + 8) from index `start`: each name goes through KeepMarkerSend; kept names move to the done
/// list `done`, the others are dropped and closed up.
void MarkerList(u64 o, u32 at, u64 done, u32 start, u64 c, u64 d) {
    for (u32 i = start; i < R<u32>(o + at + offsetof(GameArray, count));) {
        const u64 slot = R<u64>(o + at) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i)));
        if (static_cast<u32>(CallA(At::KeepMarkerSend, o, o + offsetof(BreakableMarker, sends), slot, c, d)) == 0) {
            const u64 data = R<u64>(o + at);
            NameDrop(data + 4ull * i);
            const u64 now = R<u64>(o + at);
            std::memmove(reinterpret_cast<void*>(now + 4ull * i), reinterpret_cast<const void*>(now + 4ull * i + 4),
                         static_cast<u32>((R<u32>(o + at + offsetof(GameArray, count)) - i) * 4 - 4));
            W<u32>(o + at + offsetof(GameArray, count), R<u32>(o + at + offsetof(GameArray, count)) - 1);
            continue;
        }
        CallA(At::NamesPushBack, o + done, R<u64>(o + at) + 4ull * static_cast<u64>(static_cast<s64>(static_cast<s32>(i))));
        ++i;
    }
}
} // namespace
/// Callback StepBreakable (rdi = breakable marker): under the body's write lock (+ 0x28 + 0x22c), the per-frame part of the breakable / partial
/// object marker: the gate (world + 0x80 + 0x1c8), the delay count (+ 0x50), the pending-name lists (+ 0xd8 / + 0xf0 / + 0x108) and the
/// two marker sends (+ 0x70 + 0xa0 / + 0xb8, SendMarkerText). Set-up, tear-down and state changes are handed back to the engine before any write.
u64 PS4_SYSV_ABI MarkerTick(u64 o, u64, u64, u64, u64, u64, u64, u64) {
    mk_runs.fetch_add(1, std::memory_order_relaxed);
    const u64 body = R<u64>(o + offsetof(NodeObject, owner_node));
    if (body != 0) {
        BodyLock(body + offsetof(SceneNode, write_lock));
    }
    const auto done = [&] {
        if (body != 0) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(body + offsetof(SceneNode, write_lock))).exchange(0);
        }
        return 1ull << 63;
    };
    const auto engine = [&] {
        mk_engine.fetch_add(1, std::memory_order_relaxed);
        if (body != 0) {
            std::atomic_ref<u32>(*reinterpret_cast<u32*>(body + offsetof(SceneNode, write_lock))).exchange(0);
        }
        return u64{0};
    };
    if (R<s32>(o + offsetof(BreakableMarker, enabled)) == 0) {
        return done();
    }
    // set-up and tear-down states (the game's own would work): the engine
    if (R<s32>(o + offsetof(BreakableMarker, set_up_wanted)) != 0 || R<u32>(o + offsetof(BreakableMarker, set_up_count)) == 0 || R<u64>(o + offsetof(BreakableMarker, part_set)) == 0 || R<s32>(o + offsetof(BreakableMarker, is_set_up)) == 0) {
        return engine();
    }
    if (R<u32>(o + offsetof(BreakableMarker, shown_part)) == 0) {
        const u64 set = R<u64>(o + offsetof(BreakableMarker, part_set));
        const u32 n = R<u32>(set + offsetof(MarkerPartSet, parts.count));
        for (u32 i = 0; i < n; ++i) {
            const u64 part = R<u64>(R<u64>(set + offsetof(MarkerPartSet, parts)) + 8ull * i);
            if (R<s32>(part + offsetof(MarkerPart, switch_wanted)) != 0 || R<s32>(part + offsetof(MarkerPart, is_present)) == 0) {
                return engine(); // a part to switch to
            }
        }
    }
    if (R<s32>(o + offsetof(BreakableMarker, is_running)) == 0) {
        mk_idle.fetch_add(1, std::memory_order_relaxed);
        return done();
    }
    if (const u64 g = R<u64>(R<u64>(Global(At::Game)) + offsetof(GameState, ordered_task)); g != 0) {
        const u64 x = R<u64>(g + offsetof(OrderedTask, break_state));
        if (x == 0) {
            return done();
        }
        if (R<s32>(x + offsetof(BreakState, paused)) == 1 || static_cast<u32>(R<s32>(x + offsetof(BreakState, mode)) - 1) <= 1) {
            W<s32>(x + offsetof(BreakState, step), 5);
            return done();
        }
        if (R<s32>(x + offsetof(BreakState, step)) != 0) {
            return done();
        }
    }
    const s32 delay = R<s32>(o + offsetof(BreakableMarker, delay));
    if (delay > 0) {
        W<s32>(o + offsetof(BreakableMarker, delay), delay - 1);
        return done();
    }
    if (delay == 0 && R<s32>(o + offsetof(BreakableMarker, switch_after_delay)) != 0) {
        return engine();
    }
    const u64 b = R<u64>(o + offsetof(NodeObject, owner_node));
    if (b == 0 || (R<u8>(b + offsetof(SceneNode, state_flags)) & 1) == 0) {
        return done();
    }
    if (R<s32>(o + offsetof(BreakableMarker, delay)) == 0 && (R<s32>(o + offsetof(BreakableMarker, parts_switched)) == 0 || R<u32>(o + offsetof(BreakableMarker, shown_part)) != R<u32>(o + offsetof(BreakableMarker, wanted_part)))) {
        return engine();
    }
    if (R<u64>(o + offsetof(BreakableMarker, sends)) == 0) {
        return done();
    }
    mk_lists.fetch_add(1, std::memory_order_relaxed);
    MarkerList(o, offsetof(BreakableMarker, waiting_names[0]), offsetof(BreakableMarker, done_names[0]), R<u32>(o + offsetof(BreakableMarker, done_names[0].count)), 0, 0);
    MarkerList(o, offsetof(BreakableMarker, waiting_names[1]), offsetof(BreakableMarker, done_names[1]), R<u32>(o + offsetof(BreakableMarker, done_names[1].count)), 0, 1);
    MarkerList(o, offsetof(BreakableMarker, waiting_names[2]), offsetof(BreakableMarker, done_names[2]), R<u32>(o + offsetof(BreakableMarker, done_names[2].count)), 1, 0);
    if (0.f < R<float>(R<u64>(Global(At::App)) + offsetof(GameApp, scaled_step))) {
        for (const u32 at : {u32{offsetof(MarkerSends, first_send)}, u32{offsetof(MarkerSends, second_send)}}) {
            const u64 h = R<u64>(R<u64>(o + offsetof(BreakableMarker, sends)) + at);
            if (h == 0) {
                continue;
            }
            mk_sends.fetch_add(1, std::memory_order_relaxed);
            const u64 text = R<u64>(Global(At::NameTable) + sizeof(NameEntry) * R<u32>(o + offsetof(SceneNode, name)));
            AddRef(h);
            u64 holder = h;
            CallA(At::SendMarkerText, text, u64{0}, reinterpret_cast<u64>(&holder), u64{0});
            holder = 0;
            Release(h);
        }
    }
    return done();
}
namespace {
// ---- "no soldier sees the boy any more", said again
// The soldiers' manager (SoldierManager_UpdateGroupState, 0x0150a920, once a step) tells the boy with one message when a soldier has found him and one when none sees him any more,
// each only when its own flag changes. The boy's script (ai2/player/playereventhandler.lua, NotifyToPlayer) sets findBySoldier from them, and with it he stands in his emergency
// pose (B_stand_emergency). One "lost" that does not arrive leaves him like that until the next soldiers have come and gone. While the manager's flags are off the two "off"
// messages are said again once a second: the handler only sets the same words to the same values. Not while he is out of the world: his handler keeps 64 messages then, no more.
std::atomic<u64> c_boy_said_again{0};
bool HasAName(u64 entity) { // as the manager itself asks before it talks to him: is its class, or one above it, the class of things with a name?
    const u64 named = R<u64>(Global(At::NamedClass));
    if (named == 0 || !IsHeapPointer(entity)) {
        return false;
    }
    u64 kind = R<u64>(entity + offsetof(SceneNode, class_record));
    for (u32 i = 0; kind != 0 && i < 64; ++i) {
        if (kind == named) {
            return true;
        }
        kind = R<u64>(kind + offsetof(ClassRecord, parent));
    }
    return false;
}
u64 PS4_SYSV_ABI SoldierGroupState(u64 manager, u64 spell, u64 other, u64 out_hit, u64 out_exit) {
    static const u64 original = GuestHooks::OriginalEntry("SoldierGroupState");
    const u64 result = reinterpret_cast<u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64)>(original)(manager, spell, other, out_hit, out_exit);
    static const bool on = [] { const char* e = Core::Diag::Raw("TLG_BOY_LOST_AGAIN"); return e == nullptr || e[0] != '0'; }();
    static float said = 0.0f; // (one thread: the scripts' tick)
    const float now = R<float>(manager + offsetof(SoldierManager, clock));
    if (!on || (now >= said && now - said < 1.0f)) {
        return result;
    }
    said = now;
    const u64 boy = R<u64>(manager + offsetof(SoldierManager, boy));
    if (!IsHeapPointer(boy) || !HasAName(R<u64>(boy + offsetof(ObjectComponent, object)))) {
        return result;
    }
    const auto say = [](u64 what) { // (to the boy, from the soldiers, what)
        reinterpret_cast<void(PS4_SYSV_ABI*)(u32, u64, u64)>(Global(At::PostNamedMessage))(R<u32>(Global(At::BoyMessageTarget)), Global(At::SoldiersMessageSender), Global(what));
        c_boy_said_again.fetch_add(1, std::memory_order_relaxed);
    };
    if (R<u8>(manager + offsetof(SoldierManager, boy_found)) == 0) {
        say(At::BoyLostMessage);
    }
    if (R<u8>(manager + offsetof(SoldierManager, boy_found_by_any)) == 0) {
        say(At::BoyLostByAllMessage);
    }
    return result;
}
} // namespace

u64 FindHandler(const char* name) {
    const std::string_view n{name};
    if (n.starts_with("probe_count_")) {
        static constexpr u64 (PS4_SYSV_ABI* kProbes[4])(u64, u64, u64, u64, u64, u64, u64, u64) = {CountProbe<0>, CountProbe<1>, CountProbe<2>, CountProbe<3>};
        return reinterpret_cast<u64>(kProbes[(n.back() - '0') & 3]);
    }
    if (n == "systems_soldier_group") {
        return reinterpret_cast<u64>(&SoldierGroupState);
    }
    if (n == "systems_marker") {
        return reinterpret_cast<u64>(&MarkerTick);
    }
    if (n == "systems_swing") {
        return reinterpret_cast<u64>(&SwingTick);
    }
    if (n == "systems_areafx") {
        return reinterpret_cast<u64>(&AreaFxEmitters);
    }
    if (n == "systems_fade_cb") {
        return reinterpret_cast<u64>(&FadeCallback);
    }
    if (n == "systems_shape_cb") {
        return reinterpret_cast<u64>(&ShapeCallback);
    }
    if (n == "systems_spell") {
        return reinterpret_cast<u64>(&SpellTick);
    }
    if (n == "systems_overlay") {
        return reinterpret_cast<u64>(&OverlayTick);
    }
    if (n == "systems_fur") {
        return reinterpret_cast<u64>(&FurControlTick);
    }
    if (n == "systems_guide") {
        return reinterpret_cast<u64>(&GuideSystemTick);
    }
    if (n == "systems_environment") {
        return reinterpret_cast<u64>(&EnvironmentMgrTick);
    }
    if (n == "systems_navipoint") {
        return reinterpret_cast<u64>(&SmallAnimalNaviPointTick);
    }
    if (n == "systems_demo") {
        return reinterpret_cast<u64>(&DemoManagerTick);
    }
    if (n == "systems_birdhead") {
        return reinterpret_cast<u64>(&BirdHeadPostAnimTick);
    }
    if (n == "systems_missions") {
        return reinterpret_cast<u64>(&MissionCommandsTick);
    }
    if (n == "systems_menu") {
        return reinterpret_cast<u64>(&MenuManagerTick);
    }
    if (n == "systems_animal_precompute") {
        return reinterpret_cast<u64>(&SmallAnimalPreComputeTick);
    }
    if (n == "systems_mission_break") {
        return reinterpret_cast<u64>(&MissionCommandsBreakTick);
    }
    if (n == "systems_limiter") {
        return reinterpret_cast<u64>(&FramerateLimitterTick);
    }
    if (n == "systems_cond_eval") {
        return reinterpret_cast<u64>(&CondEvalTick);
    }
    if (n == "systems_timer") {
        return reinterpret_cast<u64>(&TimerExtTick);
    }
    if (n == "systems_subtitle") {
        return reinterpret_cast<u64>(&SubtitleTick);
    }
    if (n == "systems_animal_prepare") {
        return reinterpret_cast<u64>(&SmallAnimalPrepareTick);
    }
    return 0;
}

nlohmann::json Report() {
    return {{"cond_eval", {{"runs", cond_runs.load()}, {"objects", cond_objects.load()}, {"dropped", cond_dropped.load()}}},
            {"timer", {{"runs", timer_runs.load()}, {"objects", timer_objects.load()}}},
            {"subtitle", {{"runs", subtitle_runs.load()}}},
            {"animal_prepare",
             {{"runs", animal_runs.load()}, {"animals", animal_count.load()}, {"hidden", animal_hidden.load()},
              {"refreshes", animal_refreshes.load()}}},
            {"limiter", {{"runs", limiter_runs.load()}, {"switches", limiter_switches.load()}}},
            {"sr2_edge", {{"enabled", Core::EnginePreset::TricoOrder()}, {"adds", sr2_adds.load()}, {"refused", sr2_refused.load()}, {"missing_task", sr2_missing.load()}}},
            {"boy_lost_said_again", c_boy_said_again.load()},
            {"mission_break", {{"runs", break_runs.load()}, {"commands", break_commands.load()}, {"dropped", break_dropped.load()}}},
            {"animal_precompute",
             {{"runs", pre_runs.load()}, {"spawned", pre_spawned.load()}, {"flocks", pre_flocks.load()}, {"simple", pre_simple.load()},
              {"instanced", pre_instanced.load()}}},
            {"menu", {{"runs", menu_runs.load()}, {"debug_frames_to_engine", menu_debug_frames.load()}, {"paints", menu_paints.load()},
                      {"tables_read", Paint().ok}}},
            {"missions",
             {{"runs", mc_runs.load()}, {"commands", mc_commands.load()}, {"links", mc_links.load()}, {"blends", mc_blends.load()},
              {"blend_ends", mc_blend_ends.load()}, {"steps", mc_ticks.load()}}},
            {"birdhead",
             {{"runs", bh_runs.load()}, {"heads", bh_heads.load()}, {"cells", bh_cells.load()}, {"grids_made", bh_grids.load()},
              {"probes", bh_probes.load()}, {"stamps", bh_stamps.load()}}},
            {"demo",
             {{"runs", dm_runs.load()}, {"idle", dm_idle.load()}, {"demos", dm_demos.load()}, {"links", dm_links.load()},
              {"unlinks", dm_unlinks.load()}, {"missing_names", dm_missing_names.load()}, {"switches", dm_switches.load()}}},
            {"navipoint",
             {{"runs", nv_runs.load()}, {"requests", nv_requests.load()}, {"no_id", nv_no_id.load()}, {"curve", nv_curve.load()}, {"nodes_seen", nv_nodes.load()}, {"found", nv_found.load()}, {"steps", nv_steps.load()},
              {"boxes", nv_boxes.load()}, {"child", nv_child.load()}}},
            {"environment",
             {{"runs", env_runs.load()}, {"enters", env_enters.load()}, {"leaves", env_leaves.load()}, {"blends", env_blends.load()},
              {"settled", env_settled.load()}}},
            {"guide",
             {{"runs", gd_runs.load()}, {"guides", gd_guides.load()}, {"removed", gd_removed.load()}, {"switches", gd_switches.load()},
              {"panels", gd_panels.load()}, {"icons", gd_icons.load()}, {"total_us", gd_ns.load() / 1000}}},
            {"shape_cb", {{"runs", shc_runs.load()}, {"calls", shc_calls.load()}}},
            {"fade_cb", {{"runs", fdc_runs.load()}, {"steps", fdc_steps.load()}}},
            {"areafx", {{"runs", afx_runs.load()}, {"emitters", afx_emitters.load()}, {"bursts", afx_bursts.load()}, {"spawns", afx_spawns.load()}}},
            {"marker", {{"runs", mk_runs.load()}, {"idle", mk_idle.load()}, {"lists", mk_lists.load()}, {"sends", mk_sends.load()}, {"engine", mk_engine.load()}}},
            {"swing", {{"runs", sw_runs.load()}, {"steps", sw_steps.load()}, {"syncs", sw_syncs.load()}, {"hits", sw_hits.load()}, {"inverses", sw_inverses.load()}}},
            {"probe_counts", {pr_hits[0].load(), pr_hits[1].load(), pr_hits[2].load(), pr_hits[3].load()}},
            {"spell", {{"runs", sp_runs.load()}, {"idle", sp_idle.load()}, {"active", sp_active.load()}, {"messages", sp_messages.load()}, {"glyphs", sp_glyphs.load()}, {"skin", sp_skin.load()}}},
            {"overlay", {{"runs", ov_runs.load()}, {"engine", ov_engine.load()}, {"fades", ov_fades.load()}, {"spinners", ov_spinners.load()}, {"loads", ov_loads.load()}, {"pictures", ov_pictures.load()}, {"titles", ov_titles.load()}, {"rolls", ov_rolls.load()}}},
            {"fur", {{"runs", fur_runs.load()}, {"parts", fur_parts.load()}, {"setups", fur_setups.load()}, {"records", fur_records.load()}, {"us_per_run", fur_runs.load() ? fur_ns.load() / 1000 / fur_runs.load() : 0}}}};
}

} // namespace Core::NativeSystems
