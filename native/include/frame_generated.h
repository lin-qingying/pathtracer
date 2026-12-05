// GENERATED FILE - DO NOT EDIT. Regenerate: python tools/gen_structs.py
// Source: bridge/frame.idl (version 3)
#pragma once

#include <cstddef>
#include <cstdint>

namespace mcptracer {

inline constexpr uint32_t FRAME_MAGIC = 0x4D435054u;
inline constexpr uint32_t FRAME_VERSION = 3u;

struct Vec3 {
  float x;
  float y;
  float z;
};
static_assert(sizeof(Vec3) == 12, "Vec3 size mismatch");
static_assert(alignof(Vec3) == 4, "Vec3 align mismatch");
static_assert(offsetof(Vec3, x) == 0, "Vec3.x offset mismatch");
static_assert(offsetof(Vec3, y) == 4, "Vec3.y offset mismatch");
static_assert(offsetof(Vec3, z) == 8, "Vec3.z offset mismatch");

struct Mat4 {
  float m[16];
};
static_assert(sizeof(Mat4) == 64, "Mat4 size mismatch");
static_assert(alignof(Mat4) == 4, "Mat4 align mismatch");
static_assert(offsetof(Mat4, m) == 0, "Mat4.m offset mismatch");

struct CameraData {
  Mat4 view;
  Mat4 projection;
  Vec3 position;
  float game_time;
  uint32_t weather;
};
static_assert(sizeof(CameraData) == 148, "CameraData size mismatch");
static_assert(alignof(CameraData) == 4, "CameraData align mismatch");
static_assert(offsetof(CameraData, view) == 0, "CameraData.view offset mismatch");
static_assert(offsetof(CameraData, projection) == 64, "CameraData.projection offset mismatch");
static_assert(offsetof(CameraData, position) == 128, "CameraData.position offset mismatch");
static_assert(offsetof(CameraData, game_time) == 140, "CameraData.game_time offset mismatch");
static_assert(offsetof(CameraData, weather) == 144, "CameraData.weather offset mismatch");

struct Rect {
  int32_t x;
  int32_t y;
  uint32_t width;
  uint32_t height;
};
static_assert(sizeof(Rect) == 16, "Rect size mismatch");
static_assert(alignof(Rect) == 4, "Rect align mismatch");
static_assert(offsetof(Rect, x) == 0, "Rect.x offset mismatch");
static_assert(offsetof(Rect, y) == 4, "Rect.y offset mismatch");
static_assert(offsetof(Rect, width) == 8, "Rect.width offset mismatch");
static_assert(offsetof(Rect, height) == 12, "Rect.height offset mismatch");

struct FrameHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t frame_index;
  uint32_t byte_size;
};
static_assert(sizeof(FrameHeader) == 16, "FrameHeader size mismatch");
static_assert(alignof(FrameHeader) == 4, "FrameHeader align mismatch");
static_assert(offsetof(FrameHeader, magic) == 0, "FrameHeader.magic offset mismatch");
static_assert(offsetof(FrameHeader, version) == 4, "FrameHeader.version offset mismatch");
static_assert(offsetof(FrameHeader, frame_index) == 8, "FrameHeader.frame_index offset mismatch");
static_assert(offsetof(FrameHeader, byte_size) == 12, "FrameHeader.byte_size offset mismatch");

struct BlockUpdate {
  uint32_t local_index;
  uint32_t block_id;
};
static_assert(sizeof(BlockUpdate) == 8, "BlockUpdate size mismatch");
static_assert(alignof(BlockUpdate) == 4, "BlockUpdate align mismatch");
static_assert(offsetof(BlockUpdate, local_index) == 0, "BlockUpdate.local_index offset mismatch");
static_assert(offsetof(BlockUpdate, block_id) == 4, "BlockUpdate.block_id offset mismatch");

struct SectionDelta {
  int32_t section_x;
  int32_t section_y;
  int32_t section_z;
  uint32_t update_count;
  BlockUpdate updates[64];
};
static_assert(sizeof(SectionDelta) == 528, "SectionDelta size mismatch");
static_assert(alignof(SectionDelta) == 4, "SectionDelta align mismatch");
static_assert(offsetof(SectionDelta, section_x) == 0, "SectionDelta.section_x offset mismatch");
static_assert(offsetof(SectionDelta, section_y) == 4, "SectionDelta.section_y offset mismatch");
static_assert(offsetof(SectionDelta, section_z) == 8, "SectionDelta.section_z offset mismatch");
static_assert(offsetof(SectionDelta, update_count) == 12, "SectionDelta.update_count offset mismatch");
static_assert(offsetof(SectionDelta, updates) == 16, "SectionDelta.updates offset mismatch");

struct SectionFull {
  int32_t section_x;
  int32_t section_y;
  int32_t section_z;
  uint8_t blocks[4096];
};
static_assert(sizeof(SectionFull) == 4108, "SectionFull size mismatch");
static_assert(alignof(SectionFull) == 4, "SectionFull align mismatch");
static_assert(offsetof(SectionFull, section_x) == 0, "SectionFull.section_x offset mismatch");
static_assert(offsetof(SectionFull, section_y) == 4, "SectionFull.section_y offset mismatch");
static_assert(offsetof(SectionFull, section_z) == 8, "SectionFull.section_z offset mismatch");
static_assert(offsetof(SectionFull, blocks) == 12, "SectionFull.blocks offset mismatch");

struct EntityInstance {
  Mat4 transform;
  uint32_t model_id;
  uint32_t material_id;
  uint32_t flags;
};
static_assert(sizeof(EntityInstance) == 76, "EntityInstance size mismatch");
static_assert(alignof(EntityInstance) == 4, "EntityInstance align mismatch");
static_assert(offsetof(EntityInstance, transform) == 0, "EntityInstance.transform offset mismatch");
static_assert(offsetof(EntityInstance, model_id) == 64, "EntityInstance.model_id offset mismatch");
static_assert(offsetof(EntityInstance, material_id) == 68, "EntityInstance.material_id offset mismatch");
static_assert(offsetof(EntityInstance, flags) == 72, "EntityInstance.flags offset mismatch");

struct ParticleInstance {
  Vec3 position;
  float life;
  uint32_t texture_id;
  uint32_t color;
};
static_assert(sizeof(ParticleInstance) == 24, "ParticleInstance size mismatch");
static_assert(alignof(ParticleInstance) == 4, "ParticleInstance align mismatch");
static_assert(offsetof(ParticleInstance, position) == 0, "ParticleInstance.position offset mismatch");
static_assert(offsetof(ParticleInstance, life) == 12, "ParticleInstance.life offset mismatch");
static_assert(offsetof(ParticleInstance, texture_id) == 16, "ParticleInstance.texture_id offset mismatch");
static_assert(offsetof(ParticleInstance, color) == 20, "ParticleInstance.color offset mismatch");

struct MaterialDef {
  uint32_t id;
  float roughness;
  float metallic;
  uint32_t flags;
};
static_assert(sizeof(MaterialDef) == 16, "MaterialDef size mismatch");
static_assert(alignof(MaterialDef) == 4, "MaterialDef align mismatch");
static_assert(offsetof(MaterialDef, id) == 0, "MaterialDef.id offset mismatch");
static_assert(offsetof(MaterialDef, roughness) == 4, "MaterialDef.roughness offset mismatch");
static_assert(offsetof(MaterialDef, metallic) == 8, "MaterialDef.metallic offset mismatch");
static_assert(offsetof(MaterialDef, flags) == 12, "MaterialDef.flags offset mismatch");

struct FrameData {
  FrameHeader header;
  CameraData camera;
  Rect viewport;
};
static_assert(sizeof(FrameData) == 180, "FrameData size mismatch");
static_assert(alignof(FrameData) == 4, "FrameData align mismatch");
static_assert(offsetof(FrameData, header) == 0, "FrameData.header offset mismatch");
static_assert(offsetof(FrameData, camera) == 16, "FrameData.camera offset mismatch");
static_assert(offsetof(FrameData, viewport) == 164, "FrameData.viewport offset mismatch");

struct ObjectHandle {
  uint32_t index;
  uint32_t generation;
};
static_assert(sizeof(ObjectHandle) == 8, "ObjectHandle size mismatch");
static_assert(alignof(ObjectHandle) == 4, "ObjectHandle align mismatch");
static_assert(offsetof(ObjectHandle, index) == 0, "ObjectHandle.index offset mismatch");
static_assert(offsetof(ObjectHandle, generation) == 4, "ObjectHandle.generation offset mismatch");

struct PageHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t payload_type;
  uint32_t record_count;
  uint64_t world_epoch;
  uint64_t resource_epoch;
  uint64_t transaction_id;
  uint32_t page_index;
  uint32_t total_pages;
  uint64_t object_revision;
};
static_assert(sizeof(PageHeader) == 56, "PageHeader size mismatch");
static_assert(alignof(PageHeader) == 8, "PageHeader align mismatch");
static_assert(offsetof(PageHeader, magic) == 0, "PageHeader.magic offset mismatch");
static_assert(offsetof(PageHeader, version) == 4, "PageHeader.version offset mismatch");
static_assert(offsetof(PageHeader, payload_type) == 8, "PageHeader.payload_type offset mismatch");
static_assert(offsetof(PageHeader, record_count) == 12, "PageHeader.record_count offset mismatch");
static_assert(offsetof(PageHeader, world_epoch) == 16, "PageHeader.world_epoch offset mismatch");
static_assert(offsetof(PageHeader, resource_epoch) == 24, "PageHeader.resource_epoch offset mismatch");
static_assert(offsetof(PageHeader, transaction_id) == 32, "PageHeader.transaction_id offset mismatch");
static_assert(offsetof(PageHeader, page_index) == 40, "PageHeader.page_index offset mismatch");
static_assert(offsetof(PageHeader, total_pages) == 44, "PageHeader.total_pages offset mismatch");
static_assert(offsetof(PageHeader, object_revision) == 48, "PageHeader.object_revision offset mismatch");

struct CameraPose {
  Mat4 view;
  Mat4 projection;
  Mat4 inv_view;
  Mat4 inv_projection;
  Vec3 position;
  float tan_half_fov_y;
  float near_plane;
  float far_plane;
  float jitter_x;
  float jitter_y;
};
static_assert(sizeof(CameraPose) == 288, "CameraPose size mismatch");
static_assert(alignof(CameraPose) == 4, "CameraPose align mismatch");
static_assert(offsetof(CameraPose, view) == 0, "CameraPose.view offset mismatch");
static_assert(offsetof(CameraPose, projection) == 64, "CameraPose.projection offset mismatch");
static_assert(offsetof(CameraPose, inv_view) == 128, "CameraPose.inv_view offset mismatch");
static_assert(offsetof(CameraPose, inv_projection) == 192, "CameraPose.inv_projection offset mismatch");
static_assert(offsetof(CameraPose, position) == 256, "CameraPose.position offset mismatch");
static_assert(offsetof(CameraPose, tan_half_fov_y) == 268, "CameraPose.tan_half_fov_y offset mismatch");
static_assert(offsetof(CameraPose, near_plane) == 272, "CameraPose.near_plane offset mismatch");
static_assert(offsetof(CameraPose, far_plane) == 276, "CameraPose.far_plane offset mismatch");
static_assert(offsetof(CameraPose, jitter_x) == 280, "CameraPose.jitter_x offset mismatch");
static_assert(offsetof(CameraPose, jitter_y) == 284, "CameraPose.jitter_y offset mismatch");

struct FirstPersonView {
  Mat4 view;
  Mat4 projection;
  Mat4 prev_view;
  Mat4 prev_projection;
  uint32_t visible;
  uint32_t flags;
};
static_assert(sizeof(FirstPersonView) == 264, "FirstPersonView size mismatch");
static_assert(alignof(FirstPersonView) == 4, "FirstPersonView align mismatch");
static_assert(offsetof(FirstPersonView, view) == 0, "FirstPersonView.view offset mismatch");
static_assert(offsetof(FirstPersonView, projection) == 64, "FirstPersonView.projection offset mismatch");
static_assert(offsetof(FirstPersonView, prev_view) == 128, "FirstPersonView.prev_view offset mismatch");
static_assert(offsetof(FirstPersonView, prev_projection) == 192, "FirstPersonView.prev_projection offset mismatch");
static_assert(offsetof(FirstPersonView, visible) == 256, "FirstPersonView.visible offset mismatch");
static_assert(offsetof(FirstPersonView, flags) == 260, "FirstPersonView.flags offset mismatch");

struct FrameSnapshot {
  PageHeader header;
  uint64_t frame_sequence;
  CameraPose current_camera;
  CameraPose previous_camera;
  FirstPersonView first_person;
  Vec3 sun_direction;
  float exposure;
  Vec3 sky_zenith;
  float game_time;
  Vec3 sky_horizon;
  uint32_t weather_flags;
  uint32_t history_reset_flags;
  uint32_t render_width;
  uint32_t render_height;
  uint32_t output_width;
  uint32_t output_height;
  uint32_t reserved;
};
static_assert(sizeof(FrameSnapshot) == 976, "FrameSnapshot size mismatch");
static_assert(alignof(FrameSnapshot) == 8, "FrameSnapshot align mismatch");
static_assert(offsetof(FrameSnapshot, header) == 0, "FrameSnapshot.header offset mismatch");
static_assert(offsetof(FrameSnapshot, frame_sequence) == 56, "FrameSnapshot.frame_sequence offset mismatch");
static_assert(offsetof(FrameSnapshot, current_camera) == 64, "FrameSnapshot.current_camera offset mismatch");
static_assert(offsetof(FrameSnapshot, previous_camera) == 352, "FrameSnapshot.previous_camera offset mismatch");
static_assert(offsetof(FrameSnapshot, first_person) == 640, "FrameSnapshot.first_person offset mismatch");
static_assert(offsetof(FrameSnapshot, sun_direction) == 904, "FrameSnapshot.sun_direction offset mismatch");
static_assert(offsetof(FrameSnapshot, exposure) == 916, "FrameSnapshot.exposure offset mismatch");
static_assert(offsetof(FrameSnapshot, sky_zenith) == 920, "FrameSnapshot.sky_zenith offset mismatch");
static_assert(offsetof(FrameSnapshot, game_time) == 932, "FrameSnapshot.game_time offset mismatch");
static_assert(offsetof(FrameSnapshot, sky_horizon) == 936, "FrameSnapshot.sky_horizon offset mismatch");
static_assert(offsetof(FrameSnapshot, weather_flags) == 948, "FrameSnapshot.weather_flags offset mismatch");
static_assert(offsetof(FrameSnapshot, history_reset_flags) == 952, "FrameSnapshot.history_reset_flags offset mismatch");
static_assert(offsetof(FrameSnapshot, render_width) == 956, "FrameSnapshot.render_width offset mismatch");
static_assert(offsetof(FrameSnapshot, render_height) == 960, "FrameSnapshot.render_height offset mismatch");
static_assert(offsetof(FrameSnapshot, output_width) == 964, "FrameSnapshot.output_width offset mismatch");
static_assert(offsetof(FrameSnapshot, output_height) == 968, "FrameSnapshot.output_height offset mismatch");
static_assert(offsetof(FrameSnapshot, reserved) == 972, "FrameSnapshot.reserved offset mismatch");

struct SectionCoord {
  int32_t sec_x;
  int32_t sec_y;
  int32_t sec_z;
  uint32_t flags;
};
static_assert(sizeof(SectionCoord) == 16, "SectionCoord size mismatch");
static_assert(alignof(SectionCoord) == 4, "SectionCoord align mismatch");
static_assert(offsetof(SectionCoord, sec_x) == 0, "SectionCoord.sec_x offset mismatch");
static_assert(offsetof(SectionCoord, sec_y) == 4, "SectionCoord.sec_y offset mismatch");
static_assert(offsetof(SectionCoord, sec_z) == 8, "SectionCoord.sec_z offset mismatch");
static_assert(offsetof(SectionCoord, flags) == 12, "SectionCoord.flags offset mismatch");

struct SectionFullPage {
  PageHeader header;
  SectionCoord coord;
  uint32_t offset;
  uint32_t count;
  uint32_t blockstate_ids[1024];
};
static_assert(sizeof(SectionFullPage) == 4176, "SectionFullPage size mismatch");
static_assert(alignof(SectionFullPage) == 8, "SectionFullPage align mismatch");
static_assert(offsetof(SectionFullPage, header) == 0, "SectionFullPage.header offset mismatch");
static_assert(offsetof(SectionFullPage, coord) == 56, "SectionFullPage.coord offset mismatch");
static_assert(offsetof(SectionFullPage, offset) == 72, "SectionFullPage.offset offset mismatch");
static_assert(offsetof(SectionFullPage, count) == 76, "SectionFullPage.count offset mismatch");
static_assert(offsetof(SectionFullPage, blockstate_ids) == 80, "SectionFullPage.blockstate_ids offset mismatch");

struct BlockStateDelta {
  uint32_t local_index;
  uint32_t blockstate_id;
};
static_assert(sizeof(BlockStateDelta) == 8, "BlockStateDelta size mismatch");
static_assert(alignof(BlockStateDelta) == 4, "BlockStateDelta align mismatch");
static_assert(offsetof(BlockStateDelta, local_index) == 0, "BlockStateDelta.local_index offset mismatch");
static_assert(offsetof(BlockStateDelta, blockstate_id) == 4, "BlockStateDelta.blockstate_id offset mismatch");

struct SectionDeltaPage {
  PageHeader header;
  SectionCoord coord;
  BlockStateDelta updates[256];
};
static_assert(sizeof(SectionDeltaPage) == 2120, "SectionDeltaPage size mismatch");
static_assert(alignof(SectionDeltaPage) == 8, "SectionDeltaPage align mismatch");
static_assert(offsetof(SectionDeltaPage, header) == 0, "SectionDeltaPage.header offset mismatch");
static_assert(offsetof(SectionDeltaPage, coord) == 56, "SectionDeltaPage.coord offset mismatch");
static_assert(offsetof(SectionDeltaPage, updates) == 72, "SectionDeltaPage.updates offset mismatch");

struct SectionUnloadBatch {
  PageHeader header;
  SectionCoord coords[128];
};
static_assert(sizeof(SectionUnloadBatch) == 2104, "SectionUnloadBatch size mismatch");
static_assert(alignof(SectionUnloadBatch) == 8, "SectionUnloadBatch align mismatch");
static_assert(offsetof(SectionUnloadBatch, header) == 0, "SectionUnloadBatch.header offset mismatch");
static_assert(offsetof(SectionUnloadBatch, coords) == 56, "SectionUnloadBatch.coords offset mismatch");

struct MaterialRecord {
  uint32_t material_id;
  uint32_t alpha_mode;
  uint32_t flags;
  uint32_t albedo_tex_id;
  float albedo_r;
  float albedo_g;
  float albedo_b;
  float roughness;
  float emissive_r;
  float emissive_g;
  float emissive_b;
  float metallic;
  float absorption_r;
  float absorption_g;
  float absorption_b;
  float ior;
};
static_assert(sizeof(MaterialRecord) == 64, "MaterialRecord size mismatch");
static_assert(alignof(MaterialRecord) == 4, "MaterialRecord align mismatch");
static_assert(offsetof(MaterialRecord, material_id) == 0, "MaterialRecord.material_id offset mismatch");
static_assert(offsetof(MaterialRecord, alpha_mode) == 4, "MaterialRecord.alpha_mode offset mismatch");
static_assert(offsetof(MaterialRecord, flags) == 8, "MaterialRecord.flags offset mismatch");
static_assert(offsetof(MaterialRecord, albedo_tex_id) == 12, "MaterialRecord.albedo_tex_id offset mismatch");
static_assert(offsetof(MaterialRecord, albedo_r) == 16, "MaterialRecord.albedo_r offset mismatch");
static_assert(offsetof(MaterialRecord, albedo_g) == 20, "MaterialRecord.albedo_g offset mismatch");
static_assert(offsetof(MaterialRecord, albedo_b) == 24, "MaterialRecord.albedo_b offset mismatch");
static_assert(offsetof(MaterialRecord, roughness) == 28, "MaterialRecord.roughness offset mismatch");
static_assert(offsetof(MaterialRecord, emissive_r) == 32, "MaterialRecord.emissive_r offset mismatch");
static_assert(offsetof(MaterialRecord, emissive_g) == 36, "MaterialRecord.emissive_g offset mismatch");
static_assert(offsetof(MaterialRecord, emissive_b) == 40, "MaterialRecord.emissive_b offset mismatch");
static_assert(offsetof(MaterialRecord, metallic) == 44, "MaterialRecord.metallic offset mismatch");
static_assert(offsetof(MaterialRecord, absorption_r) == 48, "MaterialRecord.absorption_r offset mismatch");
static_assert(offsetof(MaterialRecord, absorption_g) == 52, "MaterialRecord.absorption_g offset mismatch");
static_assert(offsetof(MaterialRecord, absorption_b) == 56, "MaterialRecord.absorption_b offset mismatch");
static_assert(offsetof(MaterialRecord, ior) == 60, "MaterialRecord.ior offset mismatch");

struct EntityStateRecord {
  ObjectHandle handle;
  uint32_t model_id;
  uint32_t material_override_id;
  Mat4 current_transform;
  Mat4 previous_transform;
  uint32_t visibility_flags;
  uint32_t reserved;
};
static_assert(sizeof(EntityStateRecord) == 152, "EntityStateRecord size mismatch");
static_assert(alignof(EntityStateRecord) == 4, "EntityStateRecord align mismatch");
static_assert(offsetof(EntityStateRecord, handle) == 0, "EntityStateRecord.handle offset mismatch");
static_assert(offsetof(EntityStateRecord, model_id) == 8, "EntityStateRecord.model_id offset mismatch");
static_assert(offsetof(EntityStateRecord, material_override_id) == 12, "EntityStateRecord.material_override_id offset mismatch");
static_assert(offsetof(EntityStateRecord, current_transform) == 16, "EntityStateRecord.current_transform offset mismatch");
static_assert(offsetof(EntityStateRecord, previous_transform) == 80, "EntityStateRecord.previous_transform offset mismatch");
static_assert(offsetof(EntityStateRecord, visibility_flags) == 144, "EntityStateRecord.visibility_flags offset mismatch");
static_assert(offsetof(EntityStateRecord, reserved) == 148, "EntityStateRecord.reserved offset mismatch");

struct EntityDeleteBatch {
  PageHeader header;
  ObjectHandle handles[128];
};
static_assert(sizeof(EntityDeleteBatch) == 1080, "EntityDeleteBatch size mismatch");
static_assert(alignof(EntityDeleteBatch) == 8, "EntityDeleteBatch align mismatch");
static_assert(offsetof(EntityDeleteBatch, header) == 0, "EntityDeleteBatch.header offset mismatch");
static_assert(offsetof(EntityDeleteBatch, handles) == 56, "EntityDeleteBatch.handles offset mismatch");

}  // namespace mcptracer
