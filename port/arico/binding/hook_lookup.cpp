// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "arico/binding/hook_lookup.h"

#include <cstring>
#include <string>
#include "arico/device/native_device.h"
#include "arico/device/hook_calls.h"
#include "arico/frame/native_job_gen.h"
#include "arico/frame/native_render_frame.h"
#include "arico/frame/native_pass_loops.h"
#include "arico/frame/native_scene_prepare.h"
#include "arico/systems/native_physics.h"
#include "arico/systems/native_physics_delay.h"
#include "arico/systems/native_physics_trico.h"
#include "arico/frame/native_render_scene.h"
#include "arico/frame/native_frame_start.h"
#include "arico/frame/native_begin_recording.h"
#include "arico/frame/native_post_effects.h"
#include "arico/device/native_readbacks.h"
#include "arico/systems/native_animation.h"
#include "arico/systems/native_scripts.h"
#include "arico/systems/native_ai.h"
#include "arico/frame/native_frame.h"
#include "arico/frame/native_scene_prep.h"
#include "arico/device/native_memory.h"
#include "arico/systems/native_loading.h"
#include "arico/systems/native_sound.h"
#include "arico/systems/native_world.h"
#include "arico/systems/native_game_time.h"
#include "arico/systems/native_lua_dump.h"
#include "arico/systems/new_engine/engine.h"
#include "arico/frame/native_site_gen.h"
#include "arico/device/draw_entries.h"
#include "arico/device/draw_side_effects.h"
#include "arico/device/copy_entries.h"
#include "arico/device/fence_entries.h"
#include "arico/device/map_entries.h"
#include "arico/device/slot_ring.h"
#include "arico/device/resource_entries.h"
#include "arico/systems/job_entries.h"
#include "arico/device/file_loads.h"
#include "arico/frame/pass_entries.h"
#include "arico/diag/shader_names.h"
#include "arico/diag/job_spans.h"
#include "arico/diag/game_watch.h"

namespace Core::NativeDraw {

u64 FindHandler(const std::string& name) {
    for (const auto find : {&FindDrawHandler, &FindCopyHandler, &FindFenceHandler, &FindMapHandler, &FindSlotRingHandler, &FindResourceHandler, &FindTrackingHandler,
                            &FindJobHandler, &FindFileHandler, &FindPassHandler, &FindShaderNameHandler, &FindSpanHandler, &FindWatchHandler}) {
        if (const u64 handler = find(name); handler != 0) {
            return handler;
        }
    }
    if (const u64 site_handler = NativeSiteGen::FindHandler(std::string(name).c_str()); site_handler != 0) {
        return site_handler;
    }
    if (name == "render_frame_lights") {
        return reinterpret_cast<u64>(&NativeRenderFrame::LightRecords);
    }
    if (name == "render_frame_queries") { // A4k
        return reinterpret_cast<u64>(&NativeRenderFrame::QueryResults);
    }
    if (name == "render_frame_env") { // A4j
        return reinterpret_cast<u64>(&NativeRenderFrame::EnvPingPong);
    }
    if (name == "render_frame_compute_list") { // A4i
        return reinterpret_cast<u64>(&NativeRenderFrame::ComputeList);
    }
    if (name == "extra_frames") { // decoupling prototype: the render thread's gap after SubmitAndFlip
        return reinterpret_cast<u64>(&NativeRenderFrame::ExtraFrames);
    }
    if (name == "render_frame_atlas") { // A4h
        return reinterpret_cast<u64>(&NativeRenderFrame::ShadowAtlas);
    }
    if (name == "render_frame_exposure") { // A4g
        return reinterpret_cast<u64>(&NativeRenderFrame::AutoExposure);
    }
    if (name == "render_frame_jobs") { // A4f
        return reinterpret_cast<u64>(&NativeRenderFrame::RenderJobs);
    }
    if (name == "render_frame_views") { // A4e
        return reinterpret_cast<u64>(&NativeRenderFrame::ViewScan);
    }
    if (name == "render_frame_dynamic") { // A4d
        return reinterpret_cast<u64>(&NativeRenderFrame::DynamicResources);
    }
    if (name == "render_frame_secondary") { // A4c
        return reinterpret_cast<u64>(&NativeRenderFrame::SecondaryViews);
    }
    if (name == "render_frame_motion") { // A4b
        return reinterpret_cast<u64>(&NativeRenderFrame::MotionHistory);
    }
    if (const u64 h = NativePhysics::FindHandler(name.c_str()); h != 0) { // A15
        return h;
    }
    if (const u64 h = NativePhysicsDelay::FindHandler(name.c_str()); h != 0) { // A15 delayed tasks
        return h;
    }
    if (const u64 h = NativePhysicsTrico::FindHandler(name.c_str()); h != 0) { // A15 Trico
        return h;
    }
    if (const u64 h = NativeScenePrepare::FindHandler(name.c_str()); h != 0) { // A1b / A1c
        return h;
    }
    if (const u64 h = NativePassLoops::FindHandler(name.c_str()); h != 0) { // A5b
        return h;
    }
    if (name == "render_frame_dyntex") { // A4 rest
        return reinterpret_cast<u64>(&NativeRenderFrame::DynamicTextures);
    }
    if (name == "render_frame_label_a") { // A4 rest
        return reinterpret_cast<u64>(&NativeRenderFrame::LabelBeforeJobs);
    }
    if (name == "render_frame_label_b") { // A4 rest
        return reinterpret_cast<u64>(&NativeRenderFrame::LabelInstancesWait);
    }
    if (name == "render_scene_ids") {
        return reinterpret_cast<u64>(&NativeRenderScene::ObjectIdBuffers);
    }
    if (name == "render_scene_s1") {
        return reinterpret_cast<u64>(&NativeRenderScene::CascadeShadows);
    }
    if (name == "render_scene_s2") {
        return reinterpret_cast<u64>(&NativeRenderScene::SceneSetup);
    }
    if (name == "render_scene_s3") {
        return reinterpret_cast<u64>(&NativeRenderScene::LightRecords);
    }
    if (name == "render_scene_s4") { // S4 also ends S3's verify (same address)
        return reinterpret_cast<u64>(&NativeRenderScene::SceneRecords);
    }
    if (name == "render_scene_s4_probe_mapped") {
        return reinterpret_cast<u64>(&NativeRenderScene::SceneRecordsProbeMapped);
    }
    if (name == "render_scene_s4_items_mapped") {
        return reinterpret_cast<u64>(&NativeRenderScene::SceneRecordsItemsMapped);
    }
    if (name == "render_scene_s5") {
        return reinterpret_cast<u64>(&NativeRenderScene::GBufferFirst);
    }
    if (name == "render_scene_s6") {
        return reinterpret_cast<u64>(&NativeRenderScene::GBufferSecond);
    }
    if (name == "render_scene_s7") {
        return reinterpret_cast<u64>(&NativeRenderScene::DeferredDecals);
    }
    if (name == "render_scene_s8_start") {
        return reinterpret_cast<u64>(&NativeRenderScene::CascadeConstantsStart);
    }
    if (name == "render_scene_s8_end") {
        return reinterpret_cast<u64>(&NativeRenderScene::AsyncLabel);
    }
    if (name == "render_scene_s10a") {
        return reinterpret_cast<u64>(&NativeRenderScene::ParticleSetup);
    }
    if (name == "render_scene_s11") {
        return reinterpret_cast<u64>(&NativeRenderScene::ShadowMasks);
    }
    if (name == "render_scene_s12") {
        return reinterpret_cast<u64>(&NativeRenderScene::Sky);
    }
    if (name == "render_scene_s12_end") {
        return reinterpret_cast<u64>(&NativeRenderScene::LightCull);
    }
    if (name == "render_scene_s14") {
        return reinterpret_cast<u64>(&NativeRenderScene::DeferredLighting);
    }
    if (name == "render_scene_s15") {
        return reinterpret_cast<u64>(&NativeRenderScene::AmbientOcclusion);
    }
    if (name == "render_scene_s16") {
        return reinterpret_cast<u64>(&NativeRenderScene::ForwardPasses);
    }
    if (name == "render_scene_s17a") {
        return reinterpret_cast<u64>(&NativeRenderScene::FogConstants);
    }
    if (name == "render_scene_s18a") {
        return reinterpret_cast<u64>(&NativeRenderScene::FogApply);
    }
    if (name == "render_scene_s18b") {
        return reinterpret_cast<u64>(&NativeRenderScene::LateDecals);
    }
    if (name == "render_scene_s19") {
        return reinterpret_cast<u64>(&NativeRenderScene::Transparents);
    }
    if (name == "render_scene_s20") {
        return reinterpret_cast<u64>(&NativeRenderScene::TemporalResolve);
    }
    if (name == "render_scene_s21") {
        return reinterpret_cast<u64>(&NativeRenderScene::LateCallbacks);
    }
    if (name == "render_scene_s22") {
        return reinterpret_cast<u64>(&NativeRenderScene::BentNormals);
    }
    if (name == "render_scene_s23") {
        return reinterpret_cast<u64>(&NativeRenderScene::PostFilters);
    }
    if (name == "render_scene_s24") {
        return reinterpret_cast<u64>(&NativeRenderScene::FinalAa);
    }
    if (name == "render_scene_s25") {
        return reinterpret_cast<u64>(&NativeRenderScene::FinalCopy);
    }
    if (name == "render_scene_s26") {
        return reinterpret_cast<u64>(&NativeRenderScene::OverlayItems);
    }
    if (name == "render_scene_s27") {
        return reinterpret_cast<u64>(&NativeRenderScene::OverlayLists);
    }
    if (name == "render_scene_s28") {
        return reinterpret_cast<u64>(&NativeRenderScene::UiSprites);
    }
    if (name == "frame_rotate") {
        return reinterpret_cast<u64>(&NativeFrameStart::FrameRotate);
    }
    if (name == "begin_recording_b1") {
        return reinterpret_cast<u64>(&NativeBeginRecording::FrameStart);
    }
    if (name == "begin_recording_b2") {
        return reinterpret_cast<u64>(&NativeBeginRecording::RayGroup);
    }
    if (name == "begin_recording_b3") {
        return reinterpret_cast<u64>(&NativeBeginRecording::BoxGroup);
    }
    if (name == "begin_recording_b3_probe") {
        return reinterpret_cast<u64>(&NativeBeginRecording::BoxProbe);
    }
    if (name == "begin_recording_b3_end") {
        return reinterpret_cast<u64>(&NativeBeginRecording::ItemGroup);
    }
    if (name == "begin_recording_b5") {
        return reinterpret_cast<u64>(&NativeBeginRecording::Finish);
    }
    if (const u64 post_handler = NativePostEffects::FindHandler(std::string(name).c_str()); post_handler != 0) {
        return post_handler;
    }
    if (const u64 readback_handler = NativeReadbacks::FindHandler(std::string(name).c_str()); readback_handler != 0) {
        return readback_handler;
    }
    if (const u64 animation_handler = NativeAnimation::FindHandler(std::string(name).c_str()); animation_handler != 0) {
        return animation_handler;
    }
    if (const u64 scripts_handler = NativeScripts::FindHandler(std::string(name).c_str()); scripts_handler != 0) {
        return scripts_handler;
    }
    if (const u64 ai_handler = NativeAi::FindHandler(std::string(name).c_str()); ai_handler != 0) {
        return ai_handler;
    }
    if (const u64 frame_handler = NativeFrame::FindHandler(std::string(name).c_str()); frame_handler != 0) {
        return frame_handler;
    }
    if (const u64 new_engine_handler = NewEngine::FindHandler(std::string(name).c_str()); new_engine_handler != 0) { // the new engine for the game step
        return new_engine_handler;
    }
    if (const u64 scene_prep_handler = NativeScenePrep::FindHandler(std::string(name).c_str()); scene_prep_handler != 0) {
        return scene_prep_handler;
    }
    if (const u64 memory_handler = NativeMemory::FindHandler(std::string(name).c_str()); memory_handler != 0) {
        return memory_handler;
    }
    if (const u64 loading_handler = NativeLoading::FindHandler(std::string(name).c_str()); loading_handler != 0) {
        return loading_handler;
    }
    if (const u64 sound_handler = NativeSound::FindHandler(std::string(name).c_str()); sound_handler != 0) {
        return sound_handler;
    }
    if (const u64 world_handler = NativeWorld::FindHandler(std::string(name).c_str()); world_handler != 0) {
        return world_handler;
    }
    if (name == "job_loop_top") {
        return reinterpret_cast<u64>(&NativeJobGen::JobLoopTop);
    }
    if (const u64 time_handler = NativeGameTime::FindHandler(name.c_str()); time_handler != 0) {
        return time_handler;
    }
    if (const u64 dump_handler = NativeLuaDump::FindHandler(name.c_str()); dump_handler != 0) {
        return dump_handler;
    }
    if (name == "b11_clear_rtv") {
        return reinterpret_cast<u64>(&NativeDevice::ClearRtvEnter);
    }
    if (name == "b11_clear_dsv") {
        return reinterpret_cast<u64>(&NativeDevice::ClearDsvEnter);
    }
    if (name == "native_view_srv") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedSrv);
    }
    if (name == "native_view_uav") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedUav);
    }
    if (name == "native_view_rtv") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedRtv);
    }
    if (name == "native_view_dsv") {
        return reinterpret_cast<u64>(&NativeDevice::ViewCreatedDsv);
    }
    if (name == "vkb_occlusion_begin") {
        return reinterpret_cast<u64>(&Device::Hooks::OcclusionBegin);
    }
    if (name == "vkb_occlusion_end") {
        return reinterpret_cast<u64>(&Device::Hooks::OcclusionEnd);
    }
    if (name == "native_gomalloc_alloc") {
        return reinterpret_cast<u64>(&NativeDevice::GomallocAlloc);
    }
    if (name == "native_material_pressure") {
        return reinterpret_cast<u64>(&NativeDevice::MaterialPressureProbe);
    }
    if (name == "native_material_move") {
        return reinterpret_cast<u64>(&NativeDevice::MaterialMoveProbe);
    }
    if (name == "native_gomalloc_stats") {
        return reinterpret_cast<u64>(&NativeDevice::GomallocStats);
    }
    if (name == "native_begin_frame_tick") {
        return reinterpret_cast<u64>(&NativeDevice::BeginFrameTick);
    }
    if (name == "native_gomalloc_free") {
        return reinterpret_cast<u64>(&NativeDevice::GomallocFree);
    }
    if (name == "native_delay_delete") {
        return reinterpret_cast<u64>(&NativeDevice::DelayDelete);
    }
    return 0;
}

} // namespace Core::NativeDraw
