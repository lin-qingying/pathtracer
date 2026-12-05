// section_bridge: DLL exposing the world pipeline (SectionManager + Renderer)
// as a C ABI and JNI surface. The Java collector pushes IDL SectionFull /
// SectionDelta buffers straight into this module.
//
// C ABI (used by offline tests and future non-Java hosts):
//   ptInit / ptShutdown / ptSetSectionFull / ptApplySectionDelta /
//   ptSetPaletteColor / ptRebuild / ptRenderFrame / ptRenderStats /
//   ptSaveBmp / counts.
// JNI (com.minecraftpathtracer.bridge.SectionBridge):
//   nativeInit / nativeShutdown / nativeSetSectionFull /
//   nativeApplySectionDelta / nativeRebuild / nativeRenderFrame /
//   nativeStats / nativeSaveBmp / nativeVertexCount / nativeSectionCount.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"
#include "frame_generated.h"

#include <jni.h>

#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

using namespace mcptracer::rt;
using namespace mcptracer::world;
using mcptracer::render::CameraUbo;
using mcptracer::render::Renderer;
using mcptracer::render::classify;

namespace {

// Default internal target size. The game path overrides this through
// ptResize() once the real swapchain extent is known; the offline spikes and
// tests keep using 128x128 so their gold images stay valid.
constexpr uint32_t kDefaultW = 128, kDefaultH = 128;
constexpr uint32_t kMaxDim = 8192;

struct BridgeState {
    Context ctx;
    Renderer renderer;
    SectionManager mgr;
    Palette pal;
    // Java holds the authoritative copy per section so incremental
    // SectionDelta updates can be applied without a full re-push.
    std::map<std::tuple<int,int,int>, std::array<int8_t, 4096>> sections;
    std::vector<uint8_t> lastFrame;
    // Kept so ptResize() can rebuild the renderer without a reload.
    std::vector<uint32_t> spv;
    uint32_t width = kDefaultW;
    uint32_t height = kDefaultH;
    bool initialized = false;
    // False in CPU-only mode (terrain takeover path): SectionManager is fully usable
    // for section storage + meshing, but no RT device / renderer exists.
    bool ctxReady = false;
    bool hasFrame = false;
    uint64_t terrainMeshRevision = 0;
};

BridgeState* g = nullptr;
std::mutex gMutex;

bool loadSpv(const char* path, std::vector<uint32_t>& out) {
    FILE* f = nullptr;
    fopen_s(&f, path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || size % 4 != 0) { fclose(f); return false; }
    out.resize(size_t(size) / 4);
    bool ok = fread(out.data(), 4, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

void buildCamera(CameraUbo& cam, float px, float py, float pz,
                 float lx, float ly, float lz) {
    std::memset(&cam, 0, sizeof(cam));
    cam.camPos[0] = px; cam.camPos[1] = py; cam.camPos[2] = pz;
    cam.camPos[3] = 0.5774f;  // tan(30 deg), matches the spikes
    float l = std::sqrt(lx*lx + ly*ly + lz*lz);
    if (l <= 1e-6f) { lx = 0; ly = 0; lz = -1; l = 1; }
    float fwd[3] = {lx/l, ly/l, lz/l};
    float right[3] = {1.0f, 0.0f, 0.0f};
    float up[3] = {
        right[1]*fwd[2] - right[2]*fwd[1],
        right[2]*fwd[0] - right[0]*fwd[2],
        right[0]*fwd[1] - right[1]*fwd[0]};
    std::memcpy(cam.basisX, right, 12);
    std::memcpy(cam.basisY, up, 12);
    std::memcpy(cam.basisZ, fwd, 12);
    // Viewport tracks the live renderer size so the traced image matches the
    // swapchain extent the takeover path asks for.
    if (g && g->initialized) {
        cam.viewport[0] = float(g->width);
        cam.viewport[1] = float(g->height);
    } else {
        cam.viewport[0] = float(kDefaultW);
        cam.viewport[1] = float(kDefaultH);
    }
    cam.viewport[2] = 200.0f;
    float ldir[3] = {0.5f, 0.9f, 0.3f};
    float ll = std::sqrt(ldir[0]*ldir[0] + ldir[1]*ldir[1] + ldir[2]*ldir[2]);
    cam.lightDir[0] = ldir[0]/ll; cam.lightDir[1] = ldir[1]/ll; cam.lightDir[2] = ldir[2]/ll;
    mcptracer::render::applyDaySky(cam);
}

// Applies one IDL SectionDelta (528 bytes) to the local copies.
int applyDeltaBytes(const uint8_t* buf) {
    if (!g) return -1;
    auto* d = reinterpret_cast<const mcptracer::SectionDelta*>(buf);
    auto key = std::make_tuple(d->section_x, d->section_y, d->section_z);
    uint32_t count = d->update_count;
    if (count > 64) return -2;

    auto it = g->sections.find(key);
    if (it == g->sections.end()) return -3;  // unknown section: need SectionFull first

    auto& blocks = it->second;
    for (uint32_t i = 0; i < count; ++i) {
        const mcptracer::BlockUpdate& u = d->updates[i];
        if (u.local_index >= 4096) return -4;
        blocks[u.local_index] = static_cast<int8_t>(u.block_id);
    }
    g->mgr.setSection(std::get<0>(key), std::get<1>(key), std::get<2>(key),
                      blocks.data());
    return 0;
}

// Applies one IDL SectionFull (4108 bytes) to the local copies.
int applyFullBytes(const uint8_t* buf) {
    if (!g) return -1;
    auto* f = reinterpret_cast<const mcptracer::SectionFull*>(buf);
    std::array<int8_t, 4096> blocks{};
    std::memcpy(blocks.data(), f->blocks, 4096);
    g->sections[std::make_tuple(f->section_x, f->section_y, f->section_z)] = blocks;
    g->mgr.setSection(f->section_x, f->section_y, f->section_z, blocks.data());
    return 0;
}

}  // namespace

// ---------------------------------------------------------------------------
// C ABI
// ---------------------------------------------------------------------------

extern "C" {

// spvPath: path to world.comp.spv. Palette ids match the spikes:
// 1=grass 2=stone 3=wood.
__declspec(dllexport) int ptInit(const char* spvPath) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (g) return -10;  // already initialized
    g = new BridgeState();
    if (!g->ctx.init("mcptracer-section-bridge")) { delete g; g = nullptr; return -1; }
    if (!loadSpv(spvPath, g->spv)) { g->ctx.shutdown(); delete g; g = nullptr; return -2; }
    if (!g->renderer.init(g->ctx, g->spv, g->width, g->height)) {
        g->ctx.shutdown(); delete g; g = nullptr; return -3;
    }
    g->pal.set(1, 0.20f, 0.75f, 0.25f);  // grass
    g->pal.set(2, 0.55f, 0.55f, 0.58f);  // stone
    g->pal.set(3, 0.60f, 0.42f, 0.25f);  // wood
    g->mgr.setPalette(g->pal);
    g->ctxReady = true;
    g->initialized = true;
    return 0;
}

// CPU-only init for the terrain takeover path.
//
// This path draws the world through the game's own device (renderpearl), so it needs
// the section store and the CPU meshes - not the self-built RT device. The RT
// device is expensive and, at view distance 32, was what ran the 4 GB card out
// of memory. This entry point creates the SectionManager alone.
//
// The SPIR-V path is unused here; callers pass nullptr.
__declspec(dllexport) int ptInitCpuOnly() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (g) return -10;  // already initialized
    g = new BridgeState();
    g->pal.set(1, 0.20f, 0.75f, 0.25f);  // grass
    g->pal.set(2, 0.55f, 0.55f, 0.58f);  // stone
    g->pal.set(3, 0.60f, 0.42f, 0.25f);  // wood
    g->mgr.setPalette(g->pal);
    g->ctxReady = false;
    g->initialized = true;
    return 0;
}

// Rebuilds the renderer at a new internal resolution. The takeover path
// calls this with the real swapchain extent so the traced frame is presented
// at native window size instead of being stretched from 128x128.
// Returns 0 on success, -1 if not initialized, -2 for an invalid size,
// -3 if the Vulkan side failed to recreate (state is then unusable).
__declspec(dllexport) int ptResize(int width, int height) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    if (!g->ctxReady) return -1;  // CPU-only mode: there is no renderer to resize
    if (width <= 0 || height <= 0) return -2;
    if (uint32_t(width) > kMaxDim || uint32_t(height) > kMaxDim) return -2;
    if (uint32_t(width) == g->width && uint32_t(height) == g->height) return 0;

    g->renderer.destroy(g->ctx);
    g->hasFrame = false;
    g->lastFrame.clear();
    g->width = uint32_t(width);
    g->height = uint32_t(height);
    if (!g->renderer.init(g->ctx, g->spv, g->width, g->height)) {
        g->initialized = false;
        return -3;
    }
    // The renderer owns new images; SectionManager resources are untouched.
    return 0;
}

__declspec(dllexport) int ptSize(int* out) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    out[0] = int(g->width);
    out[1] = int(g->height);
    return 0;
}

__declspec(dllexport) void ptShutdown() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g) return;
    if (g->ctxReady) {
        g->renderer.destroy(g->ctx);
        g->mgr.destroy(g->ctx);
        g->ctx.shutdown();
    }
    delete g;
    g = nullptr;
}

__declspec(dllexport) int ptSetSectionFull(const uint8_t* buf) {
    std::lock_guard<std::mutex> lock(gMutex);
    return applyFullBytes(buf);
}

__declspec(dllexport) int ptApplySectionDelta(const uint8_t* buf) {
    std::lock_guard<std::mutex> lock(gMutex);
    return applyDeltaBytes(buf);
}

__declspec(dllexport) int ptRebuild() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    if (!g->ctxReady) return -1;  // CPU-only mode: use ptRebuildTerrainMesh instead
    return g->mgr.rebuild(g->ctx) ? 0 : -2;
}

// Terrain: CPU-only dirty-section re-mesh. No Vulkan/BLAS work on the self-built
// device - the game-device renderpearl path uploads the resulting CPU meshes.
// `maxSections` bounds the work per call (0 = unlimited) so streaming the world
// in cannot stall the render thread.
// Returns the number of sections re-meshed, or -1 when not initialized.
__declspec(dllexport) int ptRebuildTerrainMesh(int maxSections) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    uint32_t before = g->mgr.stats().remeshed;
    int done = g->mgr.rebuildMeshOnly(maxSections);
    if (g->mgr.stats().remeshed != before) g->terrainMeshRevision++;
    return done;
}

__declspec(dllexport) uint64_t ptTerrainMeshRevision() {
    std::lock_guard<std::mutex> lock(gMutex);
    return g ? g->terrainMeshRevision : 0;
}

// Dynamic palette entry (rare path): new block type colors.
//
// Deliberately does NOT mark sections dirty: the id is published before any
// section referencing it is pushed, so existing meshes cannot contain it yet.
// Marking all dirty here made every newly seen block re-mesh the whole world
// and re-upload the mesh every frame.
__declspec(dllexport) int ptSetPaletteColor(int id, float r, float gg, float b) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    if (id <= 0 || id >= Palette::kMaxBlocks) return -2;
    g->pal.set(static_cast<uint8_t>(id), r, gg, b);
    g->mgr.setPalette(g->pal);
    return 0;
}

// Per-face atlas rect for one block id (terrain takeover path).
// face order: +X, -X, +Y, -Y, +Z, -Z. Values are normalised atlas coords.
// Same no-invalidate rule as ptSetPaletteColor: ids are published before use.
__declspec(dllexport) int ptSetBlockFaceUv(int id, int face,
                                           float u0, float v0,
                                           float u1, float v1) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    if (id <= 0 || id >= Palette::kMaxBlocks) return -2;
    if (face < 0 || face >= 6) return -3;
    g->pal.setFaceUv(static_cast<uint8_t>(id), face, u0, v0, u1, v1);
    g->mgr.setPalette(g->pal);
    return 0;
}

// Opaque-terrain membership for one block id. Hidden blocks (water, glass, ice)
// belong to the vanilla translucent pass and must not be emitted by the terrain
// mesher; they also stop occluding their neighbours.
// Ids are published before any section uses them, so this does not invalidate
// existing meshes.
__declspec(dllexport) int ptSetBlockTerrainHidden(int id, int hidden) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    if (id <= 0 || id >= Palette::kMaxBlocks) return -2;
    g->pal.setHidden(static_cast<uint8_t>(id), hidden != 0);
    g->mgr.setPalette(g->pal);
    return 0;
}

__declspec(dllexport) int ptRenderFrame(float px, float py, float pz,
                                        float lx, float ly, float lz) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    if (!g->ctxReady) return -1;  // CPU-only mode: the game device draws instead
    CameraUbo cam{};
    buildCamera(cam, px, py, pz, lx, ly, lz);
    g->lastFrame = g->renderer.render(g->ctx, cam, g->mgr.tlasHandle(),
                                      g->mgr.vertexBuffer());
    g->hasFrame = !g->lastFrame.empty();
    return g->hasFrame ? 0 : -2;
}

// out must have 4 ints: grass, stone, wood, sky.
__declspec(dllexport) int ptRenderStats(int* out) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->hasFrame) return -1;
    auto c = classify(g->lastFrame, g->width, g->height);
    out[0] = c.grass; out[1] = c.stone; out[2] = c.wood; out[3] = c.sky;
    return 0;
}

__declspec(dllexport) int ptSaveBmp(const char* path) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->hasFrame) return -1;
    return mcptracer::render::saveBmp(path, g->lastFrame, g->width, g->height) ? 0 : -2;
}

__declspec(dllexport) uint64_t ptExportImageHandle() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return 0;
    HANDLE h = g->renderer.exportImageHandle(g->ctx);
    return reinterpret_cast<uint64_t>(h);
}

__declspec(dllexport) int ptCopyLastFrame(uint8_t* dst, int capacity) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->hasFrame) return -1;
    size_t n = g->lastFrame.size();
    if (size_t(capacity) < n) return -2;
    std::memcpy(dst, g->lastFrame.data(), n);
    return int(n);
}

__declspec(dllexport) int ptVertexCount() {
    std::lock_guard<std::mutex> lock(gMutex);
    return g ? static_cast<int>(g->mgr.vertexCount()) : -1;
}

__declspec(dllexport) int ptSectionCount() {
    std::lock_guard<std::mutex> lock(gMutex);
    return g ? static_cast<int>(g->mgr.sectionCount()) : -1;
}

// Terrain: exposed block faces before greedy merging (no copy, no buffer).
__declspec(dllexport) int ptTerrainFaceCount() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    return static_cast<int>(g->mgr.meshFaceCount());
}

// Terrain: number of vertices in the cached CPU mesh (no copy, no buffer).
__declspec(dllexport) int ptTerrainMeshVertexCount() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    return static_cast<int>(g->mgr.meshVertexCount());
}

// zero-readback mesh export. The cached CPU meshes (36 bytes per vertex:
// pos3f + tileUV2f + atlasRect4xunorm16 + rgba8 + light2xi16) are copied into
// `dst`; the renderpearl path uploads them straight into a game-device
// GpuBuffer for the terrain renderer's own pipeline.
// Returns the number of vertices written, -1 if not initialized, or
// -(requiredFloatCount + 2) if `capFloats` is too small (caller can recover the
// requirement as -rc - 2).
__declspec(dllexport) int ptCopyTerrainMesh(float* dst, int capFloats) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g || !g->initialized) return -1;
    std::vector<TerrainVertex> all;
    g->mgr.copyAllMeshes(all);
    constexpr int64_t kFloatsPerVertex = sizeof(TerrainVertex) / sizeof(float);
    int64_t needFloats = static_cast<int64_t>(all.size()) * kFloatsPerVertex;
    if (capFloats < 0 || static_cast<int64_t>(capFloats) < needFloats) {
        return -static_cast<int>(needFloats + 2);
    }
    if (needFloats > 0) {
        std::memcpy(dst, all.data(), static_cast<size_t>(needFloats) * sizeof(float));
    }
    return static_cast<int>(all.size());
}

// ---------------------------------------------------------------------------
// JNI: com.minecraftpathtracer.bridge.SectionBridge
// ---------------------------------------------------------------------------

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeInit(JNIEnv* env, jclass,
                                                             jstring spvPath) {
    const char* path = env->GetStringUTFChars(spvPath, nullptr);
    int rc = ptInit(path);
    env->ReleaseStringUTFChars(spvPath, path);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeInitCpuOnly(JNIEnv*, jclass) {
    return ptInitCpuOnly();
}

JNIEXPORT void JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeShutdown(JNIEnv*, jclass) {
    ptShutdown();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSetSectionFull(
        JNIEnv* env, jclass, jobject buf) {
    auto* p = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buf));
    if (!p) return -20;
    return ptSetSectionFull(p);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeApplySectionDelta(
        JNIEnv* env, jclass, jobject buf) {
    auto* p = static_cast<const uint8_t*>(env->GetDirectBufferAddress(buf));
    if (!p) return -20;
    return ptApplySectionDelta(p);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSetPaletteColor(
        JNIEnv*, jclass, jint id, jfloat r, jfloat g, jfloat b) {
    return ptSetPaletteColor(id, r, g, b);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSetBlockFaceUv(
        JNIEnv*, jclass, jint id, jint face,
        jfloat u0, jfloat v0, jfloat u1, jfloat v1) {
    return ptSetBlockFaceUv(id, face, u0, v0, u1, v1);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSetBlockTerrainHidden(
        JNIEnv*, jclass, jint id, jboolean hidden) {
    return ptSetBlockTerrainHidden(id, hidden ? 1 : 0);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeRebuild(JNIEnv*, jclass) {
    return ptRebuild();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeRebuildTerrainMesh(
        JNIEnv*, jclass, jint maxSections) {
    return ptRebuildTerrainMesh(maxSections);
}

JNIEXPORT jlong JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeTerrainMeshRevision(JNIEnv*, jclass) {
    return static_cast<jlong>(ptTerrainMeshRevision());
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeRenderFrame(
        JNIEnv*, jclass, jfloat px, jfloat py, jfloat pz,
        jfloat lx, jfloat ly, jfloat lz) {
    return ptRenderFrame(px, py, pz, lx, ly, lz);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeStats(
        JNIEnv* env, jclass, jintArray out) {
    // jint is `long` on Windows while the C ABI takes int[4]; both are 32-bit.
    static_assert(sizeof(jint) == sizeof(int), "ABI mismatch");
    jint stats[4];
    int rc = ptRenderStats(reinterpret_cast<int*>(stats));
    if (rc == 0) {
        env->SetIntArrayRegion(out, 0, 4, stats);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSaveBmp(
        JNIEnv* env, jclass, jstring path) {
    const char* p = env->GetStringUTFChars(path, nullptr);
    int rc = ptSaveBmp(p);
    env->ReleaseStringUTFChars(path, p);
    return rc;
}

JNIEXPORT jlong JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeExportImageHandle(
        JNIEnv*, jclass) {
    return static_cast<jlong>(ptExportImageHandle());
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeCopyLastFrame(
        JNIEnv* env, jclass, jobject buf) {
    void* p = env->GetDirectBufferAddress(buf);
    if (!p) return -20;
    jint cap = env->GetDirectBufferCapacity(buf);
    return ptCopyLastFrame(static_cast<uint8_t*>(p), cap);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeResize(
        JNIEnv*, jclass, jint width, jint height) {
    return ptResize(width, height);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSize(
        JNIEnv* env, jclass, jintArray out) {
    jint size[2] = {0, 0};
    int rc = ptSize(reinterpret_cast<int*>(size));
    if (rc == 0) {
        env->SetIntArrayRegion(out, 0, 2, size);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeVertexCount(JNIEnv*, jclass) {
    return ptVertexCount();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeSectionCount(JNIEnv*, jclass) {
    return ptSectionCount();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeTerrainFaceCount(JNIEnv*, jclass) {
    return ptTerrainFaceCount();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeTerrainMeshVertexCount(
        JNIEnv*, jclass) {
    return ptTerrainMeshVertexCount();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_SectionBridge_nativeCopyTerrainMesh(
        JNIEnv* env, jclass, jobject buf) {
    float* p = static_cast<float*>(env->GetDirectBufferAddress(buf));
    if (!p) return -20;
    jint cap = env->GetDirectBufferCapacity(buf) / 4;  // floats
    return ptCopyTerrainMesh(p, cap);
}

}  // extern "C"
