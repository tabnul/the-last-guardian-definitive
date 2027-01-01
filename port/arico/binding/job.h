// SPDX-License-Identifier: GPL-2.0-or-later
// Game records: job. Known only from what our own code in port/arico does with them.

#pragma once

#include <cstddef>

#include "base/types.h"
#include "arico/binding/game_array.h"

namespace Core::Binding {

/// one job of the job pool
struct JobRecord {
    u64 owner_task; ///< the TaskNode that waits for this job, 0 = none
    u64 callback;
    u64 group; ///< address of the JobGroup it counts in, released when the job is done, 0 = none
    u64 sync_word; ///< address of a word the job waits for, 0 = none
    u32 sync_mask; ///< the job waits while one of these bits is set in the word
    u32 kind; ///< bit 6 = run at a raised priority
    u32 references; ///< whoever still builds the job; at 0 it goes to the pool
    u8 unused_02c[0x4];
    u64 payload_functions; ///< address of the payload's table of virtual functions; the payload itself starts at payload
    u64 group_id; ///< generation (upper half) and index of the group, 0 = none
    u64 payload[5]; ///< each kind of job has its own
};
static_assert(offsetof(JobRecord, owner_task) == 0x0);
static_assert(offsetof(JobRecord, callback) == 0x8);
static_assert(offsetof(JobRecord, group) == 0x10);
static_assert(offsetof(JobRecord, sync_word) == 0x18);
static_assert(offsetof(JobRecord, sync_mask) == 0x20);
static_assert(offsetof(JobRecord, kind) == 0x24);
static_assert(offsetof(JobRecord, references) == 0x28);
static_assert(offsetof(JobRecord, payload_functions) == 0x30);
static_assert(offsetof(JobRecord, group_id) == 0x38);
static_assert(offsetof(JobRecord, payload) == 0x40);

struct JobOwner {
    u8 unused_000[0x1c];
    u32 handle_high;
    u32 handle_low;
};
static_assert(offsetof(JobOwner, handle_high) == 0x1c);
static_assert(offsetof(JobOwner, handle_low) == 0x20);

/// steps a run of volumes
struct VolumeTask {
    u64 task_functions; ///< address of the task's function table
    u64 owner_handle;
    u64 volumes; ///< address of the array of volumes
    float frame_time;
    s32 first;
    u32 count;
    u8 unused_024[0x4];
};
static_assert(offsetof(VolumeTask, task_functions) == 0x0);
static_assert(offsetof(VolumeTask, owner_handle) == 0x8);
static_assert(offsetof(VolumeTask, volumes) == 0x10);
static_assert(offsetof(VolumeTask, frame_time) == 0x18);
static_assert(offsetof(VolumeTask, first) == 0x1c);
static_assert(offsetof(VolumeTask, count) == 0x20);
static_assert(sizeof(VolumeTask) == 0x28);

struct VolumeJob {
    u8 unused_000[0x10];
    u64 owner; ///< address of the JobOwner
    u8 unused_018[0x18];
    VolumeTask task;
};
static_assert(offsetof(VolumeJob, owner) == 0x10);
static_assert(offsetof(VolumeJob, task) == 0x30);

struct NearestPointJob {
    u8 unused_000[0x40];
    u64 query; ///< address of the query
};
static_assert(offsetof(NearestPointJob, query) == 0x40);

/// resolves one hit of a query mesh
struct MeshHitJob {
    u8 unused_000[0x40];
    u64 nodes; ///< address of the array of QueryContact
    u64 node_slots; ///< address of the array of NodeSlot
    u32 hit_index;
    u8 unused_054[0x4];
    u64 result_list;
    u64 triangles; ///< address of the array of TriangleRecord
    u64 hit; ///< address of the ProbeHit
    u32 surface_mask;
    u32 hit_settings[2];
    u8 unused_07c[0x4];
    float direction[4];
    s32 triangle; ///< index; -1: none
    u8 unused_094[0x4];
    u64 owner_word;
};
static_assert(offsetof(MeshHitJob, nodes) == 0x40);
static_assert(offsetof(MeshHitJob, node_slots) == 0x48);
static_assert(offsetof(MeshHitJob, hit_index) == 0x50);
static_assert(offsetof(MeshHitJob, result_list) == 0x58);
static_assert(offsetof(MeshHitJob, triangles) == 0x60);
static_assert(offsetof(MeshHitJob, hit) == 0x68);
static_assert(offsetof(MeshHitJob, surface_mask) == 0x70);
static_assert(offsetof(MeshHitJob, hit_settings) == 0x74);
static_assert(offsetof(MeshHitJob, direction) == 0x80);
static_assert(offsetof(MeshHitJob, triangle) == 0x90);
static_assert(offsetof(MeshHitJob, owner_word) == 0x98);

/// jobs that are waited for together
struct JobGroup {
    GameArray jobs;
    u32 waiting; ///< what still has to finish before the group's jobs start; 0 = the group is not in use
    u32 generation; ///< a new number each time the entry is used again
    u32 index; ///< its place in JobPoolRecord::groups
    u8 unused_024[0x4];
};
static_assert(offsetof(JobGroup, jobs) == 0x0);
static_assert(offsetof(JobGroup, waiting) == 0x18);
static_assert(offsetof(JobGroup, generation) == 0x1c);
static_assert(offsetof(JobGroup, index) == 0x20);
static_assert(sizeof(JobGroup) == 0x28);

/// a ring of waiting records
struct JobRing {
    u64 entries; ///< address of a list of records
    u32 size; ///< a power of two
    u32 read_index;
    u32 write_index;
    u32 lock;
};
static_assert(offsetof(JobRing, entries) == 0x0);
static_assert(offsetof(JobRing, size) == 0x8);
static_assert(offsetof(JobRing, read_index) == 0xc);
static_assert(offsetof(JobRing, write_index) == 0x10);
static_assert(offsetof(JobRing, lock) == 0x14);
static_assert(sizeof(JobRing) == 0x18);

/// the job system itself
struct JobPoolRecord {
    u8 unused_000[0xa0];
    u64 groups; ///< all JobGroup records, by index
    u8 unused_0a8[0x10];
    JobRing free_jobs;
    JobRing free_groups;
    u8 unused_0e8[0x8];
    u64 on_worker_start; ///< function each worker calls first, 0 = none
    u64 on_worker_exit; ///< function each worker calls last, 0 = none
    u8 run_at_once; ///< bit 0 = a job that is ready is run right here instead of handed to the pool
    u8 unused_101[0x3];
    u32 start_up_phase; ///< not 0: the task graph runs every task on the calling thread
    u8 unused_108[0x8];
    s32 awake_workers;
    s32 running_workers;
    u32 quit_wanted;
    u8 unused_11c[0x2c];
    JobRing second_ring;
    JobRing main_ring; ///< the only ring that workers of a kind below 6 look at first
    JobRing third_ring;
    JobRing blocked_ring; ///< jobs that still wait for their sync word
    u64 work_semaphore; ///< workers sleep on it until there is work
    u64 idle_semaphore; ///< raised when a worker goes to sleep and when a job's owner has nothing left to wait for
};
static_assert(offsetof(JobPoolRecord, groups) == 0xa0);
static_assert(offsetof(JobPoolRecord, free_jobs) == 0xb8);
static_assert(offsetof(JobPoolRecord, free_groups) == 0xd0);
static_assert(offsetof(JobPoolRecord, on_worker_start) == 0xf0);
static_assert(offsetof(JobPoolRecord, on_worker_exit) == 0xf8);
static_assert(offsetof(JobPoolRecord, run_at_once) == 0x100);
static_assert(offsetof(JobPoolRecord, start_up_phase) == 0x104);
static_assert(offsetof(JobPoolRecord, awake_workers) == 0x110);
static_assert(offsetof(JobPoolRecord, running_workers) == 0x114);
static_assert(offsetof(JobPoolRecord, quit_wanted) == 0x118);
static_assert(offsetof(JobPoolRecord, second_ring) == 0x148);
static_assert(offsetof(JobPoolRecord, main_ring) == 0x160);
static_assert(offsetof(JobPoolRecord, third_ring) == 0x178);
static_assert(offsetof(JobPoolRecord, blocked_ring) == 0x190);
static_assert(offsetof(JobPoolRecord, work_semaphore) == 0x1a8);
static_assert(offsetof(JobPoolRecord, idle_semaphore) == 0x1b0);

/// a JobRecord whose payload walks a part of a list
struct RangeJob {
    u8 unused_000[0x40];
    u64 holder; ///< address of what the walk needs
    u64 list; ///< the GameArray
    u32 first;
    u32 end;
    u64 done_count; ///< address of the count of finished parts
};
static_assert(offsetof(RangeJob, holder) == 0x40);
static_assert(offsetof(RangeJob, list) == 0x48);
static_assert(offsetof(RangeJob, first) == 0x50);
static_assert(offsetof(RangeJob, end) == 0x54);
static_assert(offsetof(RangeJob, done_count) == 0x58);

/// a JobRecord whose payload is one object's step
struct ObjectJob {
    u8 unused_000[0x40];
    u64 object;
    u32 step_time; ///< the bits of a float, s
};
static_assert(offsetof(ObjectJob, object) == 0x40);
static_assert(offsetof(ObjectJob, step_time) == 0x48);

/// what a worker thread gets when it is made
struct WorkerStart {
    u8 unused_000[0x8];
    s32 kind;
};
static_assert(offsetof(WorkerStart, kind) == 0x8);

/// what a new job is made from
struct JobDescription {
    u64 callback;
    u32 kind; ///< with bit 0, 2 or 3 set the job gets no owner
    u8 unused_00c[0x4];
    u64 signal_group;
    u64 sync_word;
    u32 sync_mask;
};
static_assert(offsetof(JobDescription, callback) == 0x0);
static_assert(offsetof(JobDescription, kind) == 0x8);
static_assert(offsetof(JobDescription, signal_group) == 0x10);
static_assert(offsetof(JobDescription, sync_word) == 0x18);
static_assert(offsetof(JobDescription, sync_mask) == 0x20);

} // namespace Core::Binding
