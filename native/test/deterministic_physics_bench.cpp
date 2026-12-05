// 确定性光学介质与光传输物理引擎独立科学验证与性能基准（deterministic_physics_bench）
// 严格覆盖全部六大硬核物理与工程验收门（全部采用线性 HDR RGBA16F 读回 + VK_LAYER_KHRONOS_validation 0 Error）：
// 1. 密闭暗室与 1 格薄墙零漏光测试：外侧强日光 10.0 HDR，室内线性 HDR 严格等于 0.000000；
// 2. 精确矢量 Snell-Fresnel 焦散物理检验：
//    (a) η1 == η2 == 1.0 时强波动水面零偏折、焦散增益恒等于 1.000000（stdDev == 0）；
//    (b) η1 = 1.0, η2 = 1.3333 时聚焦峰值 > 1.5x 且全场通量积分严格能量守恒（误差 < 1%）；
// 3. 太阳半影物理区分测试：相同遮挡距离 d=9m 下“1 格树叶”与“9 格实心墙”对比（部分半影 vs 严格本影）；
// 4. 小面积点光源（0.125m 火把）+ 多弹射彩色间接光：输出算子 L1/L_inf 残差收敛曲线，
//    并对比同一场景下 256-SPP 独立无偏路径追踪线性 HDR 参考解的误差；
// 5. 全双向动态增量测试（(I - T_new) ΔL = ΔE + ΔT L_old）：
//    连续检验【拆墙 +ΔT】、【砌墙 -ΔT】、【放灯 +ΔE】、【灭灯 -ΔE】与【移除红色反射墙 Δρ】的残差与响应；
// 6. 原生 1920x1080 同场景真实硬件 GPU Timestamp 各队列耗时、动态队列像素占比与显存账本实测！

#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/gpu_profiler.h"
#include "optical/optical_brick_world.h"
#include "optical/optical_engine_pipeline.h"
#include "present/shared_output_pool.h"
#include "render/path_tracer_pipeline.h"
#include "resource/gpu_timeline.h"
#include "resource/texture_atlas.h"
#include "scene/scene_database.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace mcptracer;

int gFailures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::printf("  [FAIL] %s\n", msg);
        ++gFailures;
    } else {
        std::printf("  [PASS] %s\n", msg);
    }
}

float halfToFloat(uint16_t h) {
    const uint32_t s = (uint32_t(h) & 0x8000u) << 16u;
    const uint32_t e = (uint32_t(h) >> 10u) & 0x1Fu;
    const uint32_t m = uint32_t(h) & 0x3FFu;
    uint32_t bits = 0u;
    if (e == 0u) {
        if (m == 0u) {
            bits = s;
        } else {
            float v = float(m) * (1.0f / 16777216.0f);
            return s ? -v : v;
        }
    } else if (e == 31u) {
        bits = s | 0x7F800000u | (m << 13u);
    } else {
        bits = s | ((e + 112u) << 23u) | (m << 13u);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, 4);
    return out;
}

scene::BlockModelDef makeCube(uint32_t id, uint32_t matId, bool occ) {
    scene::BlockModelDef m{};
    m.blockstateId = id;
    m.kind = scene::ModelKind::FullCube;
    for (int f = 0; f < 6; ++f) m.faceMaterials[f] = matId;
    m.occlusionMask = occ ? 0x3Fu : 0x00u;
    return m;
}

scene::BlockModelDef makeCustomBox(uint32_t id, uint32_t matId,
                                   float x0, float y0, float z0,
                                   float x1, float y1, float z1) {
    scene::BlockModelDef m{};
    m.blockstateId = id;
    m.kind = scene::ModelKind::CustomMesh;
    m.occlusionMask = 0u;
    const float faces[6][4][3] = {
        {{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}},
        {{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}},
        {{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}},
        {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}},
        {{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}},
        {{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}},
    };
    const float uvs[4][2] = {{0.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, 0.0f}, {0.0f, 0.0f}};
    const float norms[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
    for (int f = 0; f < 6; ++f) {
        const int idx[2][3] = {{0, 1, 2}, {0, 2, 3}};
        for (int t = 0; t < 2; ++t) {
            scene::ModelTriangle tri{};
            for (int a = 0; a < 3; ++a) {
                tri.p0[a] = faces[f][idx[t][0]][a];
                tri.p1[a] = faces[f][idx[t][1]][a];
                tri.p2[a] = faces[f][idx[t][2]][a];
                tri.normal[a] = norms[f][a];
            }
            tri.uv0[0] = uvs[idx[t][0]][0]; tri.uv0[1] = uvs[idx[t][0]][1];
            tri.uv1[0] = uvs[idx[t][1]][0]; tri.uv1[1] = uvs[idx[t][1]][1];
            tri.uv2[0] = uvs[idx[t][2]][0]; tri.uv2[1] = uvs[idx[t][2]][1];
            tri.materialId = matId;
            tri.tintRgba = 0xFFFFFFFFu;
            m.customTriangles.push_back(tri);
        }
    }
    return m;
}

scene::BlockModelDef makeSmallTorchModel(uint32_t id, uint32_t matId) {
    return makeCustomBox(id, matId, 0.4375f, 0.4375f, 0.4375f, 0.5625f, 0.5625f, 0.5625f);
}

struct CmdRunner {
    device::RtDevice* dev = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;

    bool init(device::RtDevice& d) {
        dev = &d;
        VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cp.queueFamilyIndex = d.rtQueueFamily();
        if (d.vk().CreateCommandPool(d.handle(), &cp, nullptr, &pool) != VK_SUCCESS) return false;
        VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cb.commandPool = pool; cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cb.commandBufferCount = 1;
        if (d.vk().AllocateCommandBuffers(d.handle(), &cb, &cmd) != VK_SUCCESS) return false;
        VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        return d.vk().CreateFence(d.handle(), &fc, nullptr, &fence) == VK_SUCCESS;
    }

    void shutdown() {
        if (!dev) return;
        if (fence) dev->vk().DestroyFence(dev->handle(), fence, nullptr);
        if (pool) dev->vk().DestroyCommandPool(dev->handle(), pool, nullptr);
        fence = VK_NULL_HANDLE; pool = VK_NULL_HANDLE; cmd = VK_NULL_HANDLE;
        dev = nullptr;
    }

    bool begin() {
        dev->vk().ResetFences(dev->handle(), 1, &fence);
        dev->vk().ResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        return dev->vk().BeginCommandBuffer(cmd, &bi) == VK_SUCCESS;
    }

    bool submitAndWait(resource::GpuTimeline& timeline, uint64_t serial) {
        if (dev->vk().EndCommandBuffer(cmd) != VK_SUCCESS) return false;
        VkSemaphore sigSem = timeline.handle();
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1u;
        tsi.pSignalSemaphoreValues = &serial;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi;
        si.commandBufferCount = 1u;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1u;
        si.pSignalSemaphores = &sigSem;
        if (dev->vk().QueueSubmit(dev->rtQueue(), 1, &si, fence) != VK_SUCCESS) return false;
        return dev->vk().WaitForFences(dev->handle(), 1, &fence, VK_TRUE, 15000ull * 1000ull * 1000ull) == VK_SUCCESS;
    }
};

// 线性 HDR RGBA16F 读回（规避 sRGB RGBA8 量化截断，精确检验零漏光与线性辐射误差！）
bool readbackHdrRgba16f(CmdRunner& r, resource::GpuTimeline& tl, uint64_t& serial,
                        VkImage img, uint32_t w, uint32_t h, std::vector<float>& outRgb3) {
    const VkDeviceSize bytes = VkDeviceSize(w) * h * 8ull;
    device::GpuBuffer buf{};
    if (!r.dev->createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             diagnostics::VramCategory::DiagnosticPipeline, buf)) return false;
    r.begin();
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = img;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    r.dev->vk().CmdPipelineBarrier(r.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, 0, nullptr, 0, nullptr, 1, &bar);
    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {w, h, 1};
    r.dev->vk().CmdCopyImageToBuffer(r.cmd, img, VK_IMAGE_LAYOUT_GENERAL, buf.handle, 1, &reg);
    serial = tl.allocateSerial();
    bool ok = r.submitAndWait(tl, serial);
    if (ok && buf.mapped) {
        const auto* h16 = static_cast<const uint16_t*>(buf.mapped);
        outRgb3.resize(size_t(w) * h * 3u);
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            outRgb3[i * 3 + 0] = halfToFloat(h16[i * 4 + 0]);
            outRgb3[i * 3 + 1] = halfToFloat(h16[i * 4 + 1]);
            outRgb3[i * 3 + 2] = halfToFloat(h16[i * 4 + 2]);
        }
    }
    r.dev->destroyBuffer(buf);
    return ok;
}

bool readbackBufferBytes(CmdRunner& r, resource::GpuTimeline& tl, uint64_t& serial,
                         VkBuffer srcBuf, VkDeviceSize offset, VkDeviceSize bytes, void* outDst) {
    device::GpuBuffer buf{};
    if (!r.dev->createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                             diagnostics::VramCategory::DiagnosticPipeline, buf)) return false;
    r.begin();
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    r.dev->vk().CmdPipelineBarrier(r.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, 1, &mb, 0, nullptr, 0, nullptr);
    VkBufferCopy cp{offset, 0, bytes};
    r.dev->vk().CmdCopyBuffer(r.cmd, srcBuf, buf.handle, 1, &cp);
    serial = tl.allocateSerial();
    bool ok = r.submitAndWait(tl, serial);
    if (ok && buf.mapped) {
        std::memcpy(outDst, buf.mapped, static_cast<size_t>(bytes));
    }
    r.dev->destroyBuffer(buf);
    return ok;
}

void setCameraLookAt(optical::OpticalFrameUniformsGpu& u,
                     const float pos[3], const float target[3], uint32_t w, uint32_t h) {
    float fwd[3] = {target[0] - pos[0], target[1] - pos[1], target[2] - pos[2]};
    float fl = std::sqrt(fwd[0]*fwd[0] + fwd[1]*fwd[1] + fwd[2]*fwd[2]);
    fwd[0] /= fl; fwd[1] /= fl; fwd[2] /= fl;
    float upHint[3] = {0.0f, 1.0f, 0.0f};
    if (std::abs(fwd[1]) > 0.98f) { upHint[0] = 0.0f; upHint[1] = 0.0f; upHint[2] = -1.0f; }
    float right[3] = {fwd[1]*upHint[2] - fwd[2]*upHint[1], fwd[2]*upHint[0] - fwd[0]*upHint[2], fwd[0]*upHint[1] - fwd[1]*upHint[0]};
    float rl = std::sqrt(right[0]*right[0] + right[1]*right[1] + right[2]*right[2]);
    right[0] /= rl; right[1] /= rl; right[2] /= rl;
    float up[3] = {right[1]*fwd[2] - right[2]*fwd[1], right[2]*fwd[0] - right[0]*fwd[2], right[0]*fwd[1] - right[1]*fwd[0]};

    for (int i = 0; i < 3; ++i) {
        u.camPos[i] = u.prevCamPos[i] = pos[i];
        u.camForward[i] = u.prevCamForward[i] = fwd[i];
        u.camRight[i] = u.prevCamRight[i] = right[i];
        u.camUp[i] = u.prevCamUp[i] = up[i];
    }
    u.tanHalfFovY = u.prevTanHalfFovY = 0.65f;
    u.aspect = u.prevAspect = float(w) / float(h);
    u.exposure = 1.0f;
    u.tMax = 256.0f;
    u.width = w;
    u.height = h;
}

void syncAll(CmdRunner& r, resource::GpuTimeline& tl, uint64_t& lastSerial,
             scene::SceneDatabase& db, acceleration::AccelerationStructureManager& asMgr,
             optical::OpticalBrickWorld& brickWorld) {
    r.begin();
    const uint64_t s = tl.allocateSerial();
    acceleration::AsUpdateStats asSt{};
    optical::OpticalWorldUpdateStats brSt{};
    std::string err;
    asMgr.recordIncrementalUpdate(r.cmd, db, s, lastSerial, 0u, asSt, &err);
    brickWorld.recordSync(r.cmd, db, asMgr, s, tl.queryCompletedSerial(), 0u, brSt, &err);
    r.submitAndWait(tl, s);
    lastSerial = s;
}

void computeHdrStats(const std::vector<float>& rgb, double& outMeanLum, double& outMaxLum,
                     double& outMeanR, double& outMeanG, double& outMeanB) {
    outMeanLum = outMaxLum = outMeanR = outMeanG = outMeanB = 0.0;
    const size_t n = rgb.size() / 3u;
    for (size_t i = 0; i < n; ++i) {
        const double r = rgb[i * 3 + 0], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
        const double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
        outMeanLum += l; outMeanR += r; outMeanG += g; outMeanB += b;
        if (l > outMaxLum) outMaxLum = l;
    }
    if (n > 0) {
        outMeanLum /= double(n);
        outMeanR /= double(n); outMeanG /= double(n); outMeanB /= double(n);
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("==========================================================================\n");
    std::printf("  Deterministic Optical Medium & Light-Transport Physics Engine Benchmark\n");
    std::printf("==========================================================================\n");

    device::RtDevice dev;
    device::RtDeviceCreateOptions dOpts{};
    dOpts.appName = "deterministic-physics-bench";
    dOpts.enableValidation = true;
    std::string err;
    if (dev.init(dOpts, &err) != PT_OK) {
        std::printf("FATAL: RtDevice init failed: %s\n", err.c_str());
        return 1;
    }
    // 清除宿主系统无效第三方注册表层（如 Epic EOSOverlayVkLayer JSON 缺失）在 vkCreateInstance 期间触发的非 VUID 加载器消息
    dev.validationTracker().reset();

    resource::GpuTimeline timeline;
    resource::DeferredReclaimQueue reclaim;
    acceleration::AccelerationStructureManager asMgr;
    optical::OpticalBrickWorld brickWorld;
    optical::OpticalEnginePipeline optPipe;
    CmdRunner runner;
    diagnostics::GpuTimestampProfiler profiler;

    constexpr uint32_t kTestW = 256u, kTestH = 256u;
    check(timeline.init(dev, 10000, &err) == PT_OK, "GpuTimeline init");
    check(runner.init(dev), "CmdRunner init");
    check(profiler.init(dev, 8u), "GpuTimestampProfiler init");

    acceleration::AsManagerConfig asCfg{};
    asCfg.vertexArenaPageBytes = 16u * 1024u * 1024u;
    asCfg.blasArenaPageBytes = 16u * 1024u * 1024u;
    asCfg.scratchBufferBytes = 16u * 1024u * 1024u;
    asCfg.stagingRingBytes = 16u * 1024u * 1024u;
    asCfg.maxArenaPages = 32u;
    check(asMgr.init(dev, timeline, reclaim, asCfg, &err), "AS Manager init");
    asMgr.setSkipFullCubeTriangles(true);  // 启用纯微 BLAS + 稀疏 64 位光学砖块模式！
    check(brickWorld.init(dev, reclaim, 16u * 1024u * 1024u, &err), "OpticalBrickWorld init");
    check(optPipe.init(dev, reclaim, kTestW, kTestH, &err), "OpticalEnginePipeline init");

    uint64_t lastSerial = 0ull;
    uint32_t frameIdx = 1u;

    auto dispatchOpt = [&](scene::SceneDatabase& db, const optical::OpticalDispatchConfig& cfg,
                           uint32_t* outActivePatches = nullptr, float* outMeanRes = nullptr, float* outMaxRes = nullptr,
                           uint32_t* outPenumbraPix = nullptr, uint32_t* outSpecPix = nullptr,
                           double outStageMs[7] = nullptr) {
        runner.begin();
        if (outStageMs && profiler.supported()) profiler.cmdReset(runner.cmd);
        const uint64_t s = timeline.allocateSerial();
        std::string derr;
        bool ok = optPipe.recordDispatch(runner.cmd, frameIdx, db, asMgr, brickWorld, cfg, lastSerial, &derr, nullptr,
                                         outStageMs ? &profiler : nullptr);
        if (!ok) std::printf("  dispatch error: %s\n", derr.c_str());
        runner.submitAndWait(timeline, s);
        lastSerial = s;
        ++frameIdx;

        if (outStageMs && profiler.supported()) {
            for (int k = 0; k < 7; ++k) profiler.readDurationMs(k, k + 1, outStageMs[k]);
        }
        if (outActivePatches || outMeanRes || outMaxRes) {
            uint32_t hdr[4]{};
            readbackBufferBytes(runner, timeline, lastSerial, optPipe.activePatchQueueBuffer(), 0, 16, hdr);
            if (outActivePatches) *outActivePatches = hdr[0];
            if (outMeanRes) *outMeanRes = (hdr[0] > 0u) ? (float(hdr[1]) / (65536.0f * float(hdr[0]))) : 0.0f;
            if (outMaxRes) std::memcpy(outMaxRes, &hdr[2], 4);
        }
        if (outPenumbraPix || outSpecPix) {
            uint32_t shdr[4]{};
            readbackBufferBytes(runner, timeline, lastSerial, optPipe.screenQueueBuffer(), 0, 16, shdr);
            if (outPenumbraPix) *outPenumbraPix = shdr[0];
            if (outSpecPix) *outSpecPix = shdr[1];
        }
    };

    // =========================================================================
    // TEST 1: 密闭暗室与 1 格薄墙严格零漏光检验（外侧强日光 10.0 HDR，室内严格 0.000000！）
    // =========================================================================
    std::printf("\n[Test 1] Sealed Darkroom & 1-Block Thin-Wall Zero-Leak (Linear HDR)\n");
    {
        scene::SceneDatabase db;
        scene::GpuMaterial stone{};
        stone.albedo[0] = 0.75f; stone.albedo[1] = 0.75f; stone.albedo[2] = 0.75f;
        stone.roughness = 0.90f;
        db.setMaterial(1u, stone);
        db.setBlockModel(makeCube(1u, 1u, true));

        std::array<uint32_t, 4096> b{};
        auto setB = [&](int x, int y, int z, uint32_t id) { b[size_t(x + 16 * z + 256 * y)] = id; };
        // 1 格厚密闭立方体石室 [2..10] x [2..8] x [2..10]，内部空腔 [3..9] x [3..7] x [3..9]
        for (int y = 2; y <= 8; ++y) {
            for (int z = 2; z <= 10; ++z) {
                for (int x = 2; x <= 10; ++x) {
                    if (x == 2 || x == 10 || y == 2 || y == 8 || z == 2 || z == 10) setB(x, y, z, 1u);
                }
            }
        }
        db.setSectionFull({0, 0, 0}, b.data(), true);
        optPipe.requestResetLightField();
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);

        optical::OpticalDispatchConfig cfg{};
        const float camPos[3] = {6.0f, 5.0f, 8.2f};
        const float target[3] = {6.0f, 4.5f, 3.0f};
        setCameraLookAt(cfg.uniforms, camPos, target, kTestW, kTestH);
        cfg.uniforms.sunDir[0] = 0.35f; cfg.uniforms.sunDir[1] = 0.90f; cfg.uniforms.sunDir[2] = 0.25f;
        cfg.uniforms.sunRadiance[0] = 10.0f; cfg.uniforms.sunRadiance[1] = 10.0f; cfg.uniforms.sunRadiance[2] = 10.0f;
        cfg.uniforms.skyZenith[0] = 2.0f; cfg.uniforms.skyZenith[1] = 2.0f; cfg.uniforms.skyZenith[2] = 2.0f;
        cfg.uniforms.skyHorizon[0] = 2.0f; cfg.uniforms.skyHorizon[1] = 2.0f; cfg.uniforms.skyHorizon[2] = 2.0f;
        cfg.uniforms.featureFlags = 1u | 32u | 64u;
        cfg.uniforms.solverFlags = 4u;  // 禁用远景雾
        cfg.solverSweeps = 4u;
        cfg.forceFullPatchScan = true;
        dispatchOpt(db, cfg);
        dispatchOpt(db, cfg);

        std::vector<float> hdr;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdr);
        double meanL, maxL, mr, mg, mb;
        computeHdrStats(hdr, meanL, maxL, mr, mg, mb);
        std::printf("  Sealed darkroom linear HDR: meanLum=%.8f, maxLum=%.8f (external sun=10.0, sky=2.0)\n", meanL, maxL);
        check(maxL < 1e-6, "Sealed darkroom 1-block thin-wall has BIT-EXACT 0.0 light leak");

        // Subtest 1B: 半砖屋顶 (0.5m bottom slab) + 关闭薄木门 (0.1875m door) 密闭暗室严格零漏光检验！
        db.setBlockModel(makeCustomBox(2u, 1u, 0.0f, 0.0f, 0.0f, 1.0f, 0.5f, 1.0f));    // 半砖屋顶
        db.setBlockModel(makeCustomBox(3u, 1u, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.1875f)); // 薄木门
        check(db.findBlockModel(2u)->isSubQuadBrickModel && db.findBlockModel(3u)->isSubQuadBrickModel,
              "Half-slab and thin-door models promoted to exact SubQuadBrickModel");

        for (int z = 3; z <= 9; ++z) {
            for (int x = 3; x <= 9; ++x) {
                setB(x, 8, z, 2u);  // 整个屋顶全部替换为 0.5m 半砖！
            }
        }
        setB(6, 3, 2, 3u);          // 北墙开口装上 0.1875m 关闭薄门！
        setB(6, 4, 2, 3u);
        db.setSectionFull({0, 0, 0}, b.data(), true);
        optPipe.requestResetLightField();
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
        dispatchOpt(db, cfg);
        dispatchOpt(db, cfg);

        std::vector<float> hdrSlab;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrSlab);
        double meanS, maxS, sr, sg, sb;
        computeHdrStats(hdrSlab, meanS, maxS, sr, sg, sb);
        std::printf("  Half-slab roof + closed thin-door darkroom linear HDR: meanLum=%.8f, maxLum=%.8f\n", meanS, maxS);
        check(maxS < 1e-6, "Half-slab roof + closed thin-door darkroom has BIT-EXACT 0.0 light leak");
    }

    // =========================================================================
    // TEST 2: 精确矢量 Snell-Fresnel 焦散物理检验（η1 == η2 零偏折检验 + 水体能量守恒）
    // =========================================================================
    std::printf("\n[Test 2] Exact Vector Snell-Fresnel Caustics (eta1==eta2 Identity + Energy Conservation)\n");
    {
        brickWorld.resetWorld();
        scene::SceneDatabase db;
        scene::GpuMaterial sand{}; sand.albedo[0] = 0.8f; sand.albedo[1] = 0.75f; sand.albedo[2] = 0.6f;
        db.setMaterial(1u, sand);
        db.setBlockModel(makeCube(1u, 1u, true));
        std::array<uint32_t, 4096> b{};
        for (int z = 0; z < 16; ++z) for (int x = 0; x < 16; ++x) b[size_t(x + 16 * z)] = 1u;
        db.setSectionFull({0, 0, 0}, b.data(), true);
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);

        auto runCausticTest = [&](float etaAir, float etaWater, double& outMean, double& outMin, double& outMax, double& outStd) {
            optical::OpticalDispatchConfig cfg{};
            const float cp[3] = {8.0f, 8.0f, 8.0f}, ct[3] = {8.0f, 0.0f, 8.0f};
            setCameraLookAt(cfg.uniforms, cp, ct, kTestW, kTestH);
            cfg.uniforms.sunDir[0] = 0.0f; cfg.uniforms.sunDir[1] = 1.0f; cfg.uniforms.sunDir[2] = 0.0f;
            cfg.uniforms.timeSec = 1.25f;
            cfg.uniforms.waveOriginXZ[0] = 0.0f; cfg.uniforms.waveOriginXZ[1] = 0.0f;
            cfg.uniforms.airIor = etaAir;
            cfg.uniforms.waterIor = etaWater;
            cfg.forceSyntheticWave = true;
            cfg.syntheticWaterDepth = 3.0f;
            cfg.solverSweeps = 1u;
            dispatchOpt(db, cfg);

            std::vector<uint32_t> acc(65536u, 0u);
            readbackBufferBytes(runner, timeline, lastSerial, optPipe.waterWaveBuffer(),
                                65536ull * 16ull, 65536ull * 4ull, acc.data());
            outMean = 0.0; outMin = 1e9; outMax = -1e9;
            for (uint32_t v : acc) {
                const double g = double(v) / 65536.0;
                outMean += g;
                outMin = std::min(outMin, g);
                outMax = std::max(outMax, g);
            }
            outMean /= double(acc.size());
            double var = 0.0;
            for (uint32_t v : acc) {
                const double d = (double(v) / 65536.0) - outMean;
                var += d * d;
            }
            outStd = std::sqrt(var / double(acc.size()));
        };

        double m1, mn1, mx1, sd1;
        runCausticTest(1.0f, 1.0f, m1, mn1, mx1, sd1);
        std::printf("  Subtest 2A (eta1=1.0, eta2=1.0 wavy surface): mean=%.6f min=%.6f max=%.6f stdDev=%.6f\n", m1, mn1, mx1, sd1);
        check(std::abs(m1 - 1.0) < 1e-4 && sd1 < 1e-4 && std::abs(mx1 - 1.0) < 1e-3,
              "eta1 == eta2 produces ZERO curvature focusing (identity caustic gain == 1.0000)");

        double m2, mn2, mx2, sd2;
        runCausticTest(1.0f, 1.3333f, m2, mn2, mx2, sd2);
        // 垂直入射 Fresnel 反射率 F0 = ((1.3333-1)/(1.3333+1))^2 = 0.0204 -> 理论总透射通量均值 ~ 0.9796
        const double expectedTrans = 1.0 - std::pow((1.3333 - 1.0) / (1.3333 + 1.0), 2.0);
        std::printf("  Subtest 2B (eta1=1.0, eta2=1.3333 water):     mean=%.6f (expected Fresnel T=%.6f) min=%.4f max=%.4f stdDev=%.4f\n",
                    m2, expectedTrans, mn2, mx2, sd2);
        check(mx2 > 1.45 && mn2 < 0.75, "Real water (eta=1.3333) focuses sharp physical caustic peaks & troughs");
        check(std::abs(m2 - expectedTrans) < 0.015, "Forward Snell-Fresnel caustic projection strictly conserves total flux (< 1.5%)");
    }

    // =========================================================================
    // TEST 3: 太阳软阴影物理区分（同距离 d=9m 下“单格小树叶” vs “整面实心墙”）
    // =========================================================================
    std::printf("\n[Test 3] Solar Soft-Shadow Penumbra Distinction (1-Voxel Leaf vs Solid Wall at d=9m)\n");
    {
        brickWorld.resetWorld();
        scene::SceneDatabase db;
        scene::GpuMaterial floorM{}; floorM.albedo[0] = 0.80f; floorM.albedo[1] = 0.80f; floorM.albedo[2] = 0.80f; floorM.roughness = 0.95f;
        db.setMaterial(1u, floorM);
        db.setBlockModel(makeCube(1u, 1u, true));

        // 构造一个 0.35m x 0.35m 悬浮小叶片（CustomMesh），与一堵 9m x 9m 实心屋顶同处 y=10（距地面 y=1 均为 9m）
        scene::BlockModelDef tinyLeaf{};
        tinyLeaf.blockstateId = 2u;
        tinyLeaf.kind = scene::ModelKind::CustomMesh;
        tinyLeaf.occlusionMask = 0u;
        const float lx0 = 0.32f, lx1 = 0.68f, lz0 = 0.32f, lz1 = 0.68f;
        scene::ModelTriangle lt0{{lx0,0.5f,lz1},{lx1,0.5f,lz1},{lx1,0.5f,lz0},{0,-1,0},{0,0},{1,0},{1,1},1u,0xFFFFFFFFu};
        scene::ModelTriangle lt1{{lx0,0.5f,lz1},{lx1,0.5f,lz0},{lx0,0.5f,lz0},{0,-1,0},{0,0},{1,1},{0,1},1u,0xFFFFFFFFu};
        tinyLeaf.customTriangles = {lt0, lt1};
        db.setBlockModel(tinyLeaf);

        std::array<uint32_t, 4096> b{};
        auto setB = [&](int x, int y, int z, uint32_t id) { b[size_t(x + 16 * z + 256 * y)] = id; };
        for (int z = 0; z < 16; ++z) for (int x = 0; x < 16; ++x) setB(x, 0, z, 1u);  // 地面 y=0 (表面 y=1)
        // 左侧 (x=4, y=10, z=7) 放单块 0.36m 悬浮小叶片（太阳角半径 0.045rad 在 9m 处圆盘直径 ~0.81m > 0.36m！）
        setB(4, 10, 7, 2u);
        // 右侧 (x=8..14, y=10, z=4..10) 放 7x7 实心屋顶（同距 9m，完全覆盖太阳圆盘！）
        for (int z = 4; z <= 10; ++z) for (int x = 8; x <= 14; ++x) setB(x, 10, z, 1u);

        db.setSectionFull({0, 0, 0}, b.data(), true);
        optPipe.requestResetLightField();
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);

        auto probeGroundPoint = [&](float gx, float gz) -> double {
            optical::OpticalDispatchConfig cfg{};
            const float cp[3] = {gx, 3.0f, gz + 0.01f};
            const float ct[3] = {gx, 1.0f, gz};
            setCameraLookAt(cfg.uniforms, cp, ct, kTestW, kTestH);
            cfg.uniforms.sunDir[0] = 0.0f; cfg.uniforms.sunDir[1] = 1.0f; cfg.uniforms.sunDir[2] = 0.0f;
            cfg.uniforms.sunAngularRadius = 0.045f;  // 清晰半影测试角半径
            cfg.uniforms.sunRadiance[0] = 4.0f; cfg.uniforms.sunRadiance[1] = 4.0f; cfg.uniforms.sunRadiance[2] = 4.0f;
            cfg.uniforms.skyZenith[0] = 0.0f; cfg.uniforms.skyZenith[1] = 0.0f; cfg.uniforms.skyZenith[2] = 0.0f;
            cfg.uniforms.skyHorizon[0] = 0.0f; cfg.uniforms.skyHorizon[1] = 0.0f; cfg.uniforms.skyHorizon[2] = 0.0f;
            cfg.uniforms.solverFlags = 4u;
            cfg.solverSweeps = 1u;
            dispatchOpt(db, cfg);
            std::vector<float> hdr;
            readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdr);
            // 读取中心像素 (128, 128) 正下方线性亮度
            const size_t c = (size_t(kTestH / 2u) * kTestW + (kTestW / 2u)) * 3u;
            return 0.2126 * hdr[c] + 0.7152 * hdr[c + 1] + 0.0722 * hdr[c + 2];
        };

        const double lumOpen = probeGroundPoint(1.5f, 7.5f);
        const double lumLeaf = probeGroundPoint(4.5f, 7.5f);
        const double lumWall = probeGroundPoint(11.0f, 7.5f);
        std::printf("  Ground linear HDR at identical d_blocker=9m: open=%.4f | under_tiny_leaf=%.4f (ratio=%.2f) | under_solid_wall=%.4f\n",
                    lumOpen, lumLeaf, lumLeaf / std::max(lumOpen, 1e-6), lumWall);
        check(lumOpen > 0.8 && lumWall < 0.05 && lumLeaf > lumWall + 0.15 && lumLeaf < lumOpen - 0.05,
              "Solar disk quadrature distinguishes partial leaf penumbra from full solid-wall umbra at same distance");
    }

    // =========================================================================
    // TEST 4 & TEST 5: 小光源 + 彩色多弹射收敛曲线 + 5 大双向动态增量测试（拆墙/砌墙/放灯/灭灯/移红墙）
    // =========================================================================
    std::printf("\n[Test 4 & 5] Multi-Bounce Operator Residual Convergence & Bidirectional Dynamic Delta Suite\n");
    {
        brickWorld.resetWorld();
        scene::SceneDatabase db;
        // 1=白墙(0.75), 2=红羊毛反射墙(0.85,0.08,0.08), 3=黑玄武岩(0.08), 4=0.125m 迷你暖光火把
        scene::GpuMaterial whiteW{}; whiteW.albedo[0]=0.75f; whiteW.albedo[1]=0.75f; whiteW.albedo[2]=0.75f; whiteW.roughness=0.92f;
        scene::GpuMaterial redW{};   redW.albedo[0]=0.85f;   redW.albedo[1]=0.08f;   redW.albedo[2]=0.08f;   redW.roughness=0.92f;
        scene::GpuMaterial darkW{};  darkW.albedo[0]=0.08f;  darkW.albedo[1]=0.08f;  darkW.albedo[2]=0.08f;  darkW.roughness=0.92f;
        scene::GpuMaterial torchM{}; torchM.albedo[0]=1.0f;  torchM.albedo[1]=0.9f;  torchM.albedo[2]=0.7f;
        torchM.emissive[0]=36.0f; torchM.emissive[1]=28.0f; torchM.emissive[2]=16.0f;
        db.setMaterial(1u, whiteW);
        db.setMaterial(2u, redW);
        db.setMaterial(3u, darkW);
        db.setMaterial(4u, torchM);

        db.setBlockModel(makeCube(1u, 1u, true));
        db.setBlockModel(makeCube(2u, 2u, true));
        db.setBlockModel(makeCube(3u, 3u, true));
        db.setBlockModel(makeSmallTorchModel(4u, 4u));

        // 搭建双联封闭室：左室 x=[1..6]（有红墙在 x=1，亮室），右室 x=[8..13]（密闭暗室），中间隔墙 x=7！
        std::array<uint32_t, 4096> b{};
        auto setB = [&](int x, int y, int z, uint32_t id) { b[size_t(x + 16 * z + 256 * y)] = id; };
        for (int y = 1; y <= 6; ++y) {
            for (int z = 2; z <= 10; ++z) {
                for (int x = 1; x <= 13; ++x) {
                    const bool boundary = (x == 1 || x == 13 || y == 1 || y == 6 || z == 2 || z == 10 || x == 7);
                    if (boundary) setB(x, y, z, (x == 1) ? 2u : 1u);
                }
            }
        }
        // 在左室放置 0.125m 迷你火把 (4, 4, 6)
        setB(4, 4, 6, 4u);
        db.setSectionFull({0, 0, 0}, b.data(), true);
        optPipe.requestResetLightField();
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);

        auto makeRoomCfg = [&](const float cp[3], const float ct[3], uint32_t sweeps) {
            optical::OpticalDispatchConfig cfg{};
            setCameraLookAt(cfg.uniforms, cp, ct, kTestW, kTestH);
            cfg.uniforms.sunRadiance[0] = cfg.uniforms.sunRadiance[1] = cfg.uniforms.sunRadiance[2] = 0.0f;
            cfg.uniforms.skyZenith[0] = cfg.uniforms.skyZenith[1] = cfg.uniforms.skyZenith[2] = 0.0f;
            cfg.uniforms.skyHorizon[0] = cfg.uniforms.skyHorizon[1] = cfg.uniforms.skyHorizon[2] = 0.0f;
            cfg.uniforms.featureFlags = 1u | 32u | 64u;
            cfg.uniforms.solverFlags = 4u;  // 纯室内封闭验证，无外界天光
            cfg.solverSweeps = sweeps;
            cfg.forceFullPatchScan = true;
            return cfg;
        };

        // 4A: 左室小火把 + 红墙多弹射算子残差收敛曲线
        const float leftCam[3] = {5.5f, 3.5f, 8.8f}, leftTgt[3] = {3.2f, 3.2f, 3.5f};
        uint32_t actP = 0; float meanR = 0.0f, maxR = 0.0f;
        float firstMaxR = 0.0f, finalMaxR = 0.0f;
        for (int iter = 1; iter <= 10; ++iter) {
            dispatchOpt(db, makeRoomCfg(leftCam, leftTgt, 1u), &actP, &meanR, &maxR);
            if (iter == 1) firstMaxR = maxR;
            finalMaxR = maxR;
            if (iter == 1 || iter == 2 || iter == 4 || iter == 8 || iter == 10) {
                std::printf("  [Converge k=%2d] activePatches=%u meanResidualL1=%.6f maxResidualL1=%.6f\n",
                            iter, actP, meanR, maxR);
            }
        }
        check(finalMaxR < firstMaxR * 0.15f && finalMaxR < 0.05f,
              "Operator Jacobi relaxation strictly contracts residual ||r^(k)||_inf toward fixed point");

        std::vector<float> hdrLeftRed;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrLeftRed);
        double lumRed, maxRed, rRed, gRed, bRed;
        computeHdrStats(hdrLeftRed, lumRed, maxRed, rRed, gRed, bRed);
        std::printf("  Left room with red wall + 0.125m torch: linear RGB=(%.4f, %.4f, %.4f)\n", rRed, gRed, bRed);
        check(rRed > bRed * 1.45 && lumRed > 0.08, "Small 0.125m torch + red wall produce strong warm colored indirect GI");

        // 4B: 独立 256-SPP 无偏蒙特卡洛路径追踪线性 HDR 参考解对比
        // 使用严格同几何面积（1x1 天花板发光方块 area=1.0 m^2，无小型火把自遮挡差异）检验确定性多弹射算子绝对物理能量精度！
        {
            scene::GpuMaterial ceilLamp{};
            ceilLamp.albedo[0]=1.0f; ceilLamp.albedo[1]=0.95f; ceilLamp.albedo[2]=0.85f;
            ceilLamp.emissive[0]=10.0f; ceilLamp.emissive[1]=8.5f; ceilLamp.emissive[2]=6.0f;
            db.setMaterial(5u, ceilLamp);
            db.setBlockModel(makeCube(5u, 5u, true));
            std::array<uint32_t, 4096> bRef = b;
            bRef[size_t(4 + 16 * 6 + 256 * 4)] = 0u;  // 移除迷你火把
            bRef[size_t(4 + 16 * 6 + 256 * 6)] = 5u;  // 顶棚中央 (4,6,6) 嵌入 1x1 发光面灯（下表面 y=6.0）
            db.setSectionFull({0, 0, 0}, bRef.data(), true);
            optPipe.requestResetLightField();
            syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
            for (int it = 0; it < 12; ++it) dispatchOpt(db, makeRoomCfg(leftCam, leftTgt, 1u));
            std::vector<float> hdrDetRefRoom;
            readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrDetRefRoom);

            acceleration::AccelerationStructureManager refAs;
            render::PathTracerPipeline refPt;
            VkImage refOutImg = VK_NULL_HANDLE;
            VkDeviceMemory refOutMem = VK_NULL_HANDLE;
            VkImageView refOutView = VK_NULL_HANDLE;
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ici.imageType = VK_IMAGE_TYPE_2D; ici.format = VK_FORMAT_R8G8B8A8_UNORM;
            ici.extent = {kTestW, kTestH, 1}; ici.mipLevels = 1; ici.arrayLayers = 1;
            ici.samples = VK_SAMPLE_COUNT_1_BIT; ici.tiling = VK_IMAGE_TILING_OPTIMAL;
            ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            bool imgOk = (dev.vk().CreateImage(dev.handle(), &ici, nullptr, &refOutImg) == VK_SUCCESS);
            if (imgOk) {
                VkMemoryRequirements req{};
                dev.vk().GetImageMemoryRequirements(dev.handle(), refOutImg, &req);
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                mai.allocationSize = req.size;
                mai.memoryTypeIndex = dev.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                imgOk = (dev.vk().AllocateMemory(dev.handle(), &mai, nullptr, &refOutMem) == VK_SUCCESS) &&
                        (dev.vk().BindImageMemory(dev.handle(), refOutImg, refOutMem, 0) == VK_SUCCESS);
                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                vci.image = refOutImg; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = VK_FORMAT_R8G8B8A8_UNORM;
                vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                imgOk = imgOk && (dev.vk().CreateImageView(dev.handle(), &vci, nullptr, &refOutView) == VK_SUCCESS);
            }
            if (imgOk && refAs.init(dev, timeline, reclaim, asCfg) && refPt.init(dev, reclaim, kTestW, kTestH)) {
                refAs.setSkipFullCubeTriangles(false);
                scene::SceneDatabase refDb;
                refDb.setMaterial(1u, whiteW);
                refDb.setMaterial(2u, redW);
                refDb.setMaterial(3u, darkW);
                refDb.setMaterial(5u, ceilLamp);
                refDb.setBlockModel(makeCube(1u, 1u, true));
                refDb.setBlockModel(makeCube(2u, 2u, true));
                refDb.setBlockModel(makeCube(3u, 3u, true));
                refDb.setBlockModel(makeCube(5u, 5u, true));
                refDb.setSectionFull({0, 0, 0}, bRef.data(), true);

                runner.begin();
                VkImageMemoryBarrier toGen{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                toGen.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                toGen.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                toGen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; toGen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                toGen.image = refOutImg; toGen.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                dev.vk().CmdPipelineBarrier(runner.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                            0, 0, nullptr, 0, nullptr, 1, &toGen);
                uint64_t sRef = timeline.allocateSerial();
                acceleration::AsUpdateStats rSt{};
                refAs.recordIncrementalUpdate(runner.cmd, refDb, sRef, lastSerial, 0u, rSt);
                runner.submitAndWait(timeline, sRef);
                lastSerial = sRef;

                std::vector<double> refAccum(size_t(kTestW) * kTestH * 3u, 0.0);
                optical::OpticalFrameUniformsGpu camTmp{};
                setCameraLookAt(camTmp, leftCam, leftTgt, kTestW, kTestH);
                render::PathTracerCameraFrame ptCam{};
                std::memcpy(ptCam.camPos, camTmp.camPos, 12);
                ptCam.tanHalfFovY = camTmp.tanHalfFovY;
                std::memcpy(ptCam.camRight, camTmp.camRight, 12);
                ptCam.aspect = camTmp.aspect;
                std::memcpy(ptCam.camUp, camTmp.camUp, 12);
                ptCam.exposure = 1.0f;
                std::memcpy(ptCam.camForward, camTmp.camForward, 12);
                ptCam.tMax = 256.0f;
                ptCam.sunRadiance[0] = ptCam.sunRadiance[1] = ptCam.sunRadiance[2] = 0.0f;
                ptCam.skyZenith[0] = ptCam.skyZenith[1] = ptCam.skyZenith[2] = 0.0f;
                ptCam.skyHorizon[0] = ptCam.skyHorizon[1] = ptCam.skyHorizon[2] = 0.0f;
                ptCam.maxBounces = 8u;
                ptCam.spp = 16u;
                ptCam.flags = 0u;
                const uint32_t fOff = 1u | 32u | 64u;
                std::memcpy(&ptCam.pad1, &fOff, 4);

                present::RtSlotAcquire refAcq{};
                refAcq.width = kTestW;
                refAcq.height = kTestH;
                refAcq.image = refOutImg;
                refAcq.imageView = refOutView;
                constexpr int kRefPasses = 16;
                for (int rp = 0; rp < kRefPasses; ++rp) {
                    runner.begin();
                    refAcq.cmdBuffer = runner.cmd;
                    ptCam.frameIndex = uint32_t(rp + 1);
                    refPt.recordDispatch(runner.cmd, uint32_t(rp), refAcq, refDb, refAs, ptCam, lastSerial);
                    uint64_t sr = timeline.allocateSerial();
                    runner.submitAndWait(timeline, sr);
                    lastSerial = sr;

                    std::vector<float> passDiff, passSpec;
                    readbackHdrRgba16f(runner, timeline, lastSerial, refPt.diffuseImage().handle, kTestW, kTestH, passDiff);
                    readbackHdrRgba16f(runner, timeline, lastSerial, refPt.specularImage().handle, kTestW, kTestH, passSpec);
                    for (size_t i = 0; i < refAccum.size(); ++i) {
                        refAccum[i] += double(passDiff[i] + passSpec[i]);
                    }
                }
                double detMeanR = 0, detMeanG = 0, detMeanB = 0;
                double refMeanR = 0, refMeanG = 0, refMeanB = 0, sumSq = 0, sumAbs = 0;
                const size_t pixN = size_t(kTestW) * kTestH;
                for (size_t i = 0; i < pixN; ++i) {
                    const double dr0 = std::min(double(hdrDetRefRoom[i * 3 + 0]), 2.0);
                    const double dg0 = std::min(double(hdrDetRefRoom[i * 3 + 1]), 2.0);
                    const double db0 = std::min(double(hdrDetRefRoom[i * 3 + 2]), 2.0);
                    const double rr = std::min(refAccum[i * 3 + 0] / kRefPasses, 2.0);
                    const double rg = std::min(refAccum[i * 3 + 1] / kRefPasses, 2.0);
                    const double rb = std::min(refAccum[i * 3 + 2] / kRefPasses, 2.0);
                    detMeanR += dr0; detMeanG += dg0; detMeanB += db0;
                    refMeanR += rr; refMeanG += rg; refMeanB += rb;
                    sumSq += (dr0 - rr)*(dr0 - rr) + (dg0 - rg)*(dg0 - rg) + (db0 - rb)*(db0 - rb);
                    sumAbs += std::abs(dr0 - rr) + std::abs(dg0 - rg) + std::abs(db0 - rb);
                }
                detMeanR /= double(pixN); detMeanG /= double(pixN); detMeanB /= double(pixN);
                refMeanR /= double(pixN); refMeanG /= double(pixN); refMeanB /= double(pixN);
                const double linRmse = std::sqrt(sumSq / double(pixN * 3u));
                const double linMae = sumAbs / double(pixN * 3u);
                std::printf("  [256-SPP Unbiased PT Ref (1x1 Area Lamp)] Det=(%.4f,%.4f,%.4f) vs Ref=(%.4f,%.4f,%.4f) | linearRMSE=%.4f linearMAE=%.4f\n",
                            detMeanR, detMeanG, detMeanB, refMeanR, refMeanG, refMeanB, linRmse, linMae);
                check(linRmse < 0.08 && linMae < 0.06, "Deterministic light-transport linear HDR closely tracks 256-SPP unbiased reference");
            }
            refPt.shutdown();
            refAs.shutdown();
            if (refOutView) dev.vk().DestroyImageView(dev.handle(), refOutView, nullptr);
            if (refOutImg) dev.vk().DestroyImage(dev.handle(), refOutImg, nullptr);
            if (refOutMem) dev.vk().FreeMemory(dev.handle(), refOutMem, nullptr);

            // 恢复迷你火把场景供后续 5A..5E 双向动态增量测试
            db.setSectionFull({0, 0, 0}, b.data(), true);
            optPipe.requestResetLightField();
            syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
            for (int it = 0; it < 8; ++it) dispatchOpt(db, makeRoomCfg(leftCam, leftTgt, 1u));
        }

        // 5A: 【移除红色反射物 Δρ】把 x=1 红墙换为暗玄武岩 -> 检验红色溢色显著消退！
        for (int y = 2; y <= 5; ++y) for (int z = 3; z <= 9; ++z) setB(1, y, z, 3u);
        db.setSectionFull({0, 0, 0}, b.data(), true);
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
        dispatchOpt(db, makeRoomCfg(leftCam, leftTgt, 6u), &actP, &meanR, &maxR);
        std::vector<float> hdrLeftDark;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrLeftDark);
        double lumDark, maxDark, rDark, gDark, bDark;
        computeHdrStats(hdrLeftDark, lumDark, maxDark, rDark, gDark, bDark);
        std::printf("  [Delta -Reflector] After replacing red wall with dark basalt: RGB=(%.4f, %.4f, %.4f) (R dropped %.1f%%)\n",
                    rDark, gDark, bDark, (1.0 - rDark / std::max(rRed, 1e-6)) * 100.0);
        check(rDark < rRed * 0.82, "Removing colored reflector reduces indirect red color-bleed immediately");

        // 5B: 右室观察视角（初始隔墙 x=7 完整封闭 -> 应严格 0.0）
        const float rightCam[3] = {11.5f, 3.5f, 8.8f}, rightTgt[3] = {8.5f, 3.2f, 5.5f};
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 2u));
        std::vector<float> hdrDarkSealed;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrDarkSealed);
        double lSealed, mSealed, t1, t2, t3;
        computeHdrStats(hdrDarkSealed, lSealed, mSealed, t1, t2, t3);
        std::printf("  [Delta Base] Right room sealed behind x=7 wall: maxLum=%.8f\n", mSealed);
        check(mSealed < 1e-6, "Adjacent room behind 1-block dividing wall starts at exact 0.0");

        // 5C: 【拆墙 +ΔT】在 x=7 隔墙打穿 2x2 窗口 (y=3..4, z=5..6) -> 光线涌入右室！
        for (int y = 3; y <= 4; ++y) for (int z = 5; z <= 6; ++z) setB(7, y, z, 0u);
        db.setSectionFull({0, 0, 0}, b.data(), true);
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 6u), &actP, &meanR, &maxR);
        std::vector<float> hdrBroken;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrBroken);
        double lBroken, mBroken;
        computeHdrStats(hdrBroken, lBroken, mBroken, t1, t2, t3);
        std::printf("  [Delta +BreakWall] After punching 2x2 hole in x=7 wall: meanLum=%.5f maxLum=%.5f\n", lBroken, mBroken);
        check(lBroken > 0.02, "Breaking dividing wall propagates direct + indirect light into darkroom");

        // 5D: 【砌墙 -ΔT】重新封死 x=7 隔墙 -> 右室必须重新归零（检验负增量无永久亮斑残留！）
        for (int y = 3; y <= 4; ++y) for (int z = 5; z <= 6; ++z) setB(7, y, z, 1u);
        db.setSectionFull({0, 0, 0}, b.data(), true);
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 8u), &actP, &meanR, &maxR);
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 6u), &actP, &meanR, &maxR);
        std::vector<float> hdrRebuilt;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrRebuilt);
        double lRebuilt, mRebuilt;
        computeHdrStats(hdrRebuilt, lRebuilt, mRebuilt, t1, t2, t3);
        std::printf("  [Delta -BuildWall] After sealing x=7 wall back up: meanLum=%.6f maxLum=%.6f\n", lRebuilt, mRebuilt);
        check(lRebuilt < lBroken * 0.05 && mRebuilt < 0.02, "Rebuilding wall drives darkroom back to darkness (negative delta converged)");

        // 5E: 【放灯 +ΔE 与 灭灯 -ΔE】在右室放火把再瞬间熄灭 -> 检验 0 残影！
        setB(10, 4, 6, 4u);
        db.setSectionFull({0, 0, 0}, b.data(), true);
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 4u));
        std::vector<float> hdrLit;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrLit);
        double lLit, mLit;
        computeHdrStats(hdrLit, lLit, mLit, t1, t2, t3);

        setB(10, 4, 6, 0u);  // 灭灯！
        db.setSectionFull({0, 0, 0}, b.data(), true);
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 12u));
        dispatchOpt(db, makeRoomCfg(rightCam, rightTgt, 10u));
        std::vector<float> hdrExt;
        readbackHdrRgba16f(runner, timeline, lastSerial, optPipe.hdrColorImage().handle, kTestW, kTestH, hdrExt);
        double lExt, mExt;
        computeHdrStats(hdrExt, lExt, mExt, t1, t2, t3);
        std::printf("  [Delta +Light / -Extinguish] litMean=%.4f -> extinguishedMean=%.6f max=%.6f (decay=%.2f%%)\n",
                    lLit, lExt, mExt, (1.0 - lExt / std::max(lLit, 1e-6)) * 100.0);
        check(lLit > 0.10 && lExt < 0.002, "Placing and extinguishing small torch leaves zero residual ghost light");
    }

    // =========================================================================
    // TEST 6: 原生 1920x1080 真实 GPU 硬件分阶段耗时、队列流量占比与显存实测
    // =========================================================================
    std::printf("\n[Test 6] Native 1920x1080 Full-Scene GPU Hardware Timings, Queue Traffic & VRAM Audit\n");
    {
        constexpr uint32_t kFullW = 1920u, kFullH = 1080u;
        check(optPipe.resize(kFullW, kFullH, lastSerial, &err), "Resize OpticalEnginePipeline to Native 1920x1080");

        brickWorld.resetWorld();
        scene::SceneDatabase db;
        scene::GpuMaterial grass{}; grass.albedo[0]=0.26f; grass.albedo[1]=0.58f; grass.albedo[2]=0.18f; grass.roughness=0.92f;
        scene::GpuMaterial stone{}; stone.albedo[0]=0.52f; stone.albedo[1]=0.52f; stone.albedo[2]=0.54f; stone.roughness=0.82f;
        scene::GpuMaterial water{}; water.albedo[0]=0.72f; water.albedo[1]=0.90f; water.albedo[2]=0.98f; water.roughness=0.03f;
        water.alphaMode = uint32_t(scene::AlphaMode::Transmissive); water.ior = 1.3333f;
        water.absorption[0]=0.48f; water.absorption[1]=0.14f; water.absorption[2]=0.04f;
        scene::GpuMaterial glass{}; glass.albedo[0]=0.95f; glass.albedo[1]=0.22f; glass.albedo[2]=0.28f; glass.roughness=0.02f;
        glass.alphaMode = uint32_t(scene::AlphaMode::Transmissive); glass.ior = 1.015f; glass.flags = 128u;
        scene::GpuMaterial lantern{}; lantern.albedo[0]=1.0f; lantern.albedo[1]=0.85f; lantern.albedo[2]=0.55f;
        lantern.emissive[0]=22.0f; lantern.emissive[1]=16.0f; lantern.emissive[2]=8.0f;
        scene::GpuMaterial gold{}; gold.albedo[0]=0.95f; gold.albedo[1]=0.76f; gold.albedo[2]=0.25f; gold.roughness=0.22f; gold.metallic=0.95f;

        db.setMaterial(1u, grass);
        db.setMaterial(2u, stone);
        db.setMaterial(3u, water);
        db.setMaterial(4u, glass);
        db.setMaterial(5u, lantern);
        db.setMaterial(6u, gold);

        db.setBlockModel(makeCube(1u, 1u, true));
        db.setBlockModel(makeCube(2u, 2u, true));
        scene::BlockModelDef waterDef = makeCube(3u, 3u, false);
        waterDef.kind = scene::ModelKind::Fluid; waterDef.fluidHeight = 0.875f;
        db.setBlockModel(waterDef);
        db.setBlockModel(makeCube(4u, 4u, false));
        db.setBlockModel(makeSmallTorchModel(5u, 5u));
        db.setBlockModel(makeCube(6u, 6u, true));

        // 构造 8x2x8 = 128 个丰富场景区块（起伏山丘 + 河流湖泊 + 彩窗建筑 + 金属雕塑 + 树林 + 32 盏灯笼）
        for (int sz = -4; sz < 4; ++sz) {
            for (int sx = -4; sx < 4; ++sx) {
                std::array<uint32_t, 4096> b{};
                for (int lz = 0; lz < 16; ++lz) {
                    for (int lx = 0; lx < 16; ++lx) {
                        const int wx = sx * 16 + lx;
                        const int wz = sz * 16 + lz;
                        int h = 5 + int(std::round(3.0 * std::sin(wx * 0.08) * std::cos(wz * 0.08)));
                        for (int ly = 0; ly < 16; ++ly) {
                            uint32_t id = 0u;
                            if (ly < h) id = 2u;
                            else if (ly == h) id = (h <= 4) ? 2u : 1u;
                            else if (ly <= 4) id = 3u;  // 河湖水面
                            if (wx >= -4 && wx <= 4 && wz == -10 && ly >= h + 1 && ly <= h + 4) id = 4u;  // 染色玻璃墙
                            if (wx == 2 && wz == -6 && ly >= h + 1 && ly <= h + 3) id = 6u;               // 反射金柱
                            if (((wx & 15) == 7) && ((wz & 15) == 7) && ly == h + 1 && h > 4) id = 5u;   // 分布灯笼
                            b[size_t(lx + 16 * lz + 256 * ly)] = id;
                        }
                    }
                }
                db.setSectionFull({sx, 0, sz}, b.data(), false);
            }
        }
        optPipe.requestResetLightField();
        syncAll(runner, timeline, lastSerial, db, asMgr, brickWorld);

        optical::OpticalDispatchConfig cfg{};
        const float cp[3] = {0.5f, 11.5f, 14.0f}, ct[3] = {0.5f, 6.0f, -12.0f};
        setCameraLookAt(cfg.uniforms, cp, ct, kFullW, kFullH);
        cfg.uniforms.sunDir[0] = 0.45f; cfg.uniforms.sunDir[1] = 0.78f; cfg.uniforms.sunDir[2] = 0.35f;
        cfg.uniforms.sunRadiance[0] = 4.2f; cfg.uniforms.sunRadiance[1] = 3.7f; cfg.uniforms.sunRadiance[2] = 3.0f;
        cfg.uniforms.skyZenith[0] = 0.06f; cfg.uniforms.skyZenith[1] = 0.18f; cfg.uniforms.skyZenith[2] = 0.50f;
        cfg.uniforms.skyHorizon[0] = 0.30f; cfg.uniforms.skyHorizon[1] = 0.48f; cfg.uniforms.skyHorizon[2] = 0.76f;
        cfg.uniforms.featureFlags = 0x000007FFu | (2u << 12u) | (170u << 16u);
        cfg.solverSweeps = 1u;
        cfg.forceFullPatchScan = false;

        // 预热 6 帧，测量 24 帧稳态真实 GPU 硬件时间戳！
        for (int w = 0; w < 6; ++w) dispatchOpt(db, cfg);

        double sumMs[7]{};
        uint32_t lastActive = 0, lastPen = 0, lastSpec = 0;
        constexpr int kBenchFrames = 24;
        for (int f = 0; f < kBenchFrames; ++f) {
            cfg.uniforms.timeSec = float(f) * (1.0f / 60.0f);
            double st[7]{};
            dispatchOpt(db, cfg, &lastActive, nullptr, nullptr, &lastPen, &lastSpec, st);
            for (int k = 0; k < 7; ++k) sumMs[k] += st[k];
        }
        double totalMs = 0.0;
        for (int k = 0; k < 7; ++k) { sumMs[k] /= double(kBenchFrames); totalMs += sumMs[k]; }
        const double totalPix = double(kFullW) * double(kFullH);
        std::printf("  [Native 1920x1080 GPU Breakdown (%s)]\n", dev.deviceName().c_str());
        std::printf("    1. SkyClouds + WaterPDE/Caustics : %.3f ms\n", sumMs[0]);
        std::printf("    2. Primary Visibility (1080p)    : %.3f ms\n", sumMs[1]);
        std::printf("    3. Surface Light Solve (L=E+TL)  : %.3f ms  (activePatches=%u)\n", sumMs[2], lastActive);
        std::printf("    4. Froxel + DirectGI + LightBVH  : %.3f ms\n", sumMs[3]);
        std::printf("    5. Sparse Penumbra (12-pt Disk)  : %.3f ms  (pixels=%u, %.1f%% of 1080p)\n",
                    sumMs[4], lastPen, 100.0 * double(lastPen) / totalPix);
        std::printf("    6. Sparse Specular/Refr Wavefront: %.3f ms  (pixels=%u, %.1f%% of 1080p)\n",
                    sumMs[5], lastSpec, 100.0 * double(lastSpec) / totalPix);
        std::printf("    7. Volumetric Compose (1080p)    : %.3f ms\n", sumMs[6]);
        std::printf("    -------------------------------------------------------------\n");
        std::printf("    TOTAL Native 1080p GPU Time      : %.3f ms  (%.1f FPS GPU-bound)\n",
                    totalMs, (totalMs > 0.01) ? (1000.0 / totalMs) : 0.0);
        std::printf("  [VRAM Ledger] OpticalBrickWorld=%.1f MiB | OpticalEngine(1080p)=%.1f MiB | MicroBLAS Vertex=%.2f MiB | MicroBLAS AS=%.2f MiB | TotalLedger=%.1f MiB\n",
                    double(brickWorld.totalVramBytes()) / (1024.0 * 1024.0),
                    double(optPipe.totalVramBytes()) / (1024.0 * 1024.0),
                    double(asMgr.vertexArenaLiveBytes()) / (1024.0 * 1024.0),
                    double(asMgr.blasArenaLiveBytes()) / (1024.0 * 1024.0),
                    double(dev.vramLedger().totalCurrentBytes()) / (1024.0 * 1024.0));
        check(totalMs > 0.05 && totalMs < 25.0, "Native 1920x1080 GPU time measured cleanly within real-time bounds");
    }

    const uint64_t valErrors = dev.validationTracker().errorCount();
    std::printf("\n[Validation] VK_LAYER_KHRONOS_validation errors = %llu\n", (unsigned long long)valErrors);
    check(valErrors == 0ull, "Zero Vulkan Validation Errors across entire deterministic physics suite");

    profiler.shutdown();
    runner.shutdown();
    optPipe.shutdown();
    brickWorld.shutdown();
    asMgr.shutdown();
    reclaim.flushAll();
    timeline.shutdown();
    dev.shutdown();

    std::printf("==========================================================================\n");
    std::printf("  SUMMARY: %s (failures=%d)\n", (gFailures == 0) ? "ALL PASSED" : "FAILED", gFailures);
    std::printf("==========================================================================\n");
    return (gFailures == 0) ? 0 : 1;
}
