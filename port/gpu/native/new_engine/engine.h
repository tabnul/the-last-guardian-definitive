// SPDX-License-Identifier: GPL-2.0-or-later
// The new engine for the game step (26 December 2026, from branch opus-new-engine; an experiment, off by default).
//
// The game's functions for one object, one character, one body stay the game's. What is ours: who runs what and when.
//   workers    all jobs of the game run through our own queues; who finishes a task starts the ones behind it; helpers stay awake while a step runs
//   plan       starts the 120 tasks of a step after the game's own inputs, or in an order of ours (plan_table.inc; TLG_NE_ORDER: no gain on the laptop, and "new" still crashes)
//   positions  one flat list of all objects; the walks over them stop only at those that changed
//   scripts    the script machine reads and writes the game's objects without the game's detour (scripts.cpp)
//   slices     work over many characters or bodies in small portions for whoever is free
//
// TLG_NEW_ENGINE=1 at start turns it on; without it nothing here runs. The start of the game, loading and everything outside normal play keep the game's own order.
// Live: /new_engine (report), ?order=game|safe|new, ?parts=bits. See docs/switches.md.

#pragma once

#include <nlohmann/json_fwd.hpp>
#include "common/types.h"

namespace Core::NewEngine {

/// Our scheduler runs the game's jobs and our plan its tasks. Decided once, at the start
[[nodiscard]] bool On();

enum class Part : u32 {
    Places = 1,   ///< the flat list of all objects, only what changed
    // 2 was "do not wait for the card's answer": the boy on Trico stood still for a step now and then (grip test, 26 December 2026). Not brought over
    Decide = 16,  ///< our own deciding part of a character's animation (decide.cpp; off)
    Slices = 4,   ///< the walks over the bodies before and after the physics in small portions for whoever is free
    MainWorks = 8, ///< the main thread runs jobs too while a step runs. Do not use: the game crashes when the boy takes hold of Trico (job 0x01272510 on the main thread, 30 December 2026); no gain either
    Bodies = 32,  ///< the bodies around the physics step: both lists in one go, shared out by our workers instead of the game's jobs, and the flat list at the end of the physics
    Scripts = 64, ///< the scripts reach the game's objects the short way (scripts.cpp)
    Scene = 128,  ///< SceneDraw's draw batches made by all free threads (scene_batches.inc)
    Ai = 256,     ///< our own versions of the AI task's busy functions (ai_work.cpp; on since 30 December 2026)
    Anim = 512,   ///< our own versions of the animation's busy functions (anim_work.cpp; being built, off)
    Materials = 1024, ///< the materials' constants are written only when they change (materials.cpp; on since 30 December 2026)
    Modules = 4096, ///< Trico's movement modules and what they wait for (trico_modules.cpp; being built, off)
    Late = 8192, ///< what runs after the physics and the culling (late_tasks.cpp; being built, off)
    Waits = 16384,    ///< waits inside a step that are longer than what is waited for (waits.cpp; off)
    Birds = 32768,    ///< the bird head's ray trace and segment lists in more portions (bird_rays.cpp; off)
    AfterPhysics = 65536, ///< a character's step after the physics (after_physics.cpp; being built, off)
    Lean = 131072,    ///< the small walks around the physics on the calling thread: no job, no sleeper woken, no wait (native_physics.cpp; off)
    HavokProbe = 262144, ///< which tasks Havok's queue runs, when and after which (havok_probe.cpp; only looks, off)
    CameraRays = 524288, ///< the game camera's eight target probe rays side by side (camera_rays.cpp; off)
    Machine = 1048576, ///< our own loop for the scripts' commands, the game's for the rare ones (script_machine.cpp)
    StepList = 2097152,  ///< the walk at the physics step's end asks for the objects ahead of time, from the last walk's list (bodies.cpp; off)
    Sorts = 4194304,     ///< the culling's draw lists sorted side by side, the camera view's by a free worker (native_scene_cull.cpp; off)
};
constexpr u32 AllParts = 2037 | 4096 | 8192 | 16384 | 32768 | 65536 | 131072 | 262144 | 524288 | 1048576 | 2097152 | 4194304, UsualParts = 1509 | 512 | 4096 | 8192 | 16384 | 65536 | 1048576;
/// On, and this part of it as well (TLG_NE_PARTS, /new_engine?parts=bits; UsualParts by default). A change counts from the next step on
[[nodiscard]] bool Has(Part part);
/// TLG_NEW_ENGINE=1 was set. Only then the hooks with a "new_engine_" handler are made: without it nothing of this costs anything
[[nodiscard]] bool Asked();

/// Part "bodies": helpers called for the walks of 0 PhysicsBegin, 1 PhysicsBeginPhase0, 2 PhysicsEndPhase0 (/new_engine?body_helpers=three digits)
[[nodiscard]] u32 BodyHelpers(u32 task);

/// Which order the tasks of a step get: the game's own inputs; ours with every order nobody has judged yet kept; ours
enum class Order : u32 { Game, Safe, New };
[[nodiscard]] Order WantedOrder();

/// A step of ours runs now (between the first task's start and the last one's end)
[[nodiscard]] bool InStep();
/// Time every step, also the game's own way with the new engine off (TLG_NE_STEP_TIME=1): /new_engine?lengths=1
[[nodiscard]] bool TimesSteps();

/// One piece inside a task (a character's animation, one AI entity), written into /new_engine?step=1 with TLG_NE_STEP_TIME=1: from here to the end of the scope
class Piece {
public:
    Piece(const char* what_, u64 object_, u32 stage_, u32 flags_);
    ~Piece();
    Piece(const Piece&) = delete;
    Piece& operator=(const Piece&) = delete;

private:
    const char* what;
    u64 object, from;
    u32 stage, flags;
};

/// Handlers of the hooks in data/CUSA03627.hooks.json that belong to the new engine ("new_engine_...")
[[nodiscard]] u64 FindHandler(const char* name);
[[nodiscard]] nlohmann::json Report();

} // namespace Core::NewEngine
