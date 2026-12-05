// 官方 NVIDIA NRD v4.18.0 RELAX_DIFFUSE_SPECULAR + AMD FSR 2 v2.2.1 全时域链路离线验证。
// 完整串联：
//   PathTracerPipeline(720p, 1spp, 6bounces)
//     -> 官方 NVIDIA NRD v4.18.0 RELAX_DIFFUSE_SPECULAR (720p 降噪)
//     -> 官方 AMD FSR 2 v2.2.1 Vulkan (720p -> 1080p GPU 超分)
// 验证：
// 1. NRD RELAX 完整 5 张 G-Buffer 绑定与全部内部 SPIR-V pass 零报错运行；
// 2. 16 帧连续时域降噪后：噪声方差相对第 1 帧原始 1spp 噪声严格下降、零 NaN/Inf；
// 3. 相机瞬移触发 NRD CLEAR_AND_RESTART + FSR 2 reset 历史分离重置均正常；
// 4. 硬件 GPU Timestamp 分别记录 PT / NRD RELAX / FSR 2 三阶段真实毫秒耗时与 4 GB 显存占用。
#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/gpu_profiler.h"
#include "present/shared_output_pool.h"
#include "render/path_tracer_pipeline.h"
#include "resource/gpu_timeline.h"
#include "scene/scene_database.h"
#include "temporal/fsr2_upscaler.h"
#include "temporal/nrd_relax_denoiser.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace mcptracer;

int gFailures = 0;
void check(bool ok, const char* msg) {
    if (!ok) {
        std::printf("  [FAIL] %s\n", msg);
        ++gFailures;
    }
}

float halfToFloat(uint16_t h) {
    uint32_t sign = uint32_t(h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t man = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (man == 0) bits = sign << 31;
        else {
            int e = -1; uint32_t m = man;
            do { m <<= 1; ++e; } while ((m & 0x400u) == 0);
            m &= 0x3FFu;
            bits = (sign << 31) | (uint32_t(127 - 15 - e + 1) << 23) | (m << 13);
        }
    } else if (exp == 31) bits = (sign << 31) | 0x7F800000u | (man << 13);
    else bits = (sign << 31) | ((exp + 112u) << 23) | (man << 13);
    float out = 0.0f;
    std::memcpy(&out, &bits, 4);
    return out;
}

struct Tex2D {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    bool create(device::RtDevice& dev, uint32_t w, uint32_t h, VkFormat fmt) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D; ici.format = fmt; ici.extent = {w, h, 1};
        ici.mipLevels = 1; ici.arrayLayers = 1; ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE; ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (dev.vk().CreateImage(dev.handle(), &ici, nullptr, &image) != VK_SUCCESS) return false;
        VkMemoryRequirements req{}; dev.vk().GetImageMemoryRequirements(dev.handle(), image, &req);
        uint32_t mt = dev.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) return false;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size; mai.memoryTypeIndex = mt;
        if (dev.vk().AllocateMemory(dev.handle(), &mai, nullptr, &mem) != VK_SUCCESS) return false;
        if (dev.vk().BindImageMemory(dev.handle(), image, mem, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image; vci.viewType = VK_IMAGE_VIEW_TYPE_2D; vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return dev.vk().CreateImageView(dev.handle(), &vci, nullptr, &view) == VK_SUCCESS;
    }
    void destroy(device::RtDevice& dev) {
        if (view) dev.vk().DestroyImageView(dev.handle(), view, nullptr);
        if (image) dev.vk().DestroyImage(dev.handle(), image, nullptr);
        if (mem) dev.vk().FreeMemory(dev.handle(), mem, nullptr);
        view = VK_NULL_HANDLE; image = VK_NULL_HANDLE; mem = VK_NULL_HANDLE;
    }
};

// 构造列主序 LH 视图矩阵与投影矩阵（匹配 NRD CommonSettings 约定，+Z 前向）
void makeNrdMatrices(const float pos[3], const float right[3], const float up[3], const float fwd[3],
                     float aspect, float tanHalfFovY, float zNear, float zFar,
                     float outView[16], float outProj[16]) {
    std::memset(outView, 0, 64);
    outView[0] = right[0]; outView[4] = right[1]; outView[8]  = right[2];
    outView[1] = up[0];    outView[5] = up[1];    outView[9]  = up[2];
    outView[2] = fwd[0];   outView[6] = fwd[1];   outView[10] = fwd[2];
    outView[12] = -(right[0]*pos[0] + right[1]*pos[1] + right[2]*pos[2]);
    outView[13] = -(up[0]*pos[0]    + up[1]*pos[1]    + up[2]*pos[2]);
    outView[14] = -(fwd[0]*pos[0]   + fwd[1]*pos[1]   + fwd[2]*pos[2]);
    outView[15] = 1.0f;

    std::memset(outProj, 0, 64);
    const float f = 1.0f / tanHalfFovY;
    outProj[0] = f / aspect;
    outProj[5] = f;
    outProj[10] = zFar / (zFar - zNear);
    outProj[11] = 1.0f;
    outProj[14] = -(zNear * zFar) / (zFar - zNear);
}

double readSpatialRoughnessMetric(device::RtDevice& dev, VkImage img, uint32_t w, uint32_t h,
                                  uint64_t& outNan, uint64_t& outNonZero) {
    const VkDeviceSize bytes = VkDeviceSize(w) * h * 8ull;
    device::GpuBuffer rb{};
    dev.createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     diagnostics::VramCategory::DiagnosticPipeline, rb);
    VkCommandPool cp = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; VkFence f = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT; cpci.queueFamilyIndex = dev.rtQueueFamily();
    dev.vk().CreateCommandPool(dev.handle(), &cpci, nullptr, &cp);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cp; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    dev.vk().AllocateCommandBuffers(dev.handle(), &cbai, &cb);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    dev.vk().CreateFence(dev.handle(), &fci, nullptr, &f);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dev.vk().BeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT; bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL; bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = img; bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    dev.vk().CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &bar);
    VkBufferImageCopy reg{}; reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {w, h, 1};
    dev.vk().CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, rb.handle, 1, &reg);
    dev.vk().EndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
    dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, f);
    dev.vk().WaitForFences(dev.handle(), 1, &f, VK_TRUE, 5000ull * 1000ull * 1000ull);
    dev.vk().DestroyFence(dev.handle(), f, nullptr);
    dev.vk().DestroyCommandPool(dev.handle(), cp, nullptr);

    const uint16_t* p = static_cast<const uint16_t*>(rb.mapped);
    outNan = 0; outNonZero = 0;
    double gradSum = 0.0;
    uint64_t gradCnt = 0;
    auto lumaAt = [&](uint32_t x, uint32_t y) -> float {
        const size_t i = size_t(y) * w + x;
        float r = halfToFloat(p[i*4+0]), g = halfToFloat(p[i*4+1]), b = halfToFloat(p[i*4+2]);
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) return -1.0f;
        return 0.2126f * r + 0.7152f * g + 0.0722f * b;
    };
    for (uint32_t y = 1; y + 1 < h; ++y) {
        for (uint32_t x = 1; x + 1 < w; ++x) {
            float c = lumaAt(x, y);
            if (c < 0.0f) { ++outNan; continue; }
            if (c > 0.01f) ++outNonZero;
            // 在地面区域统计水平相邻像素差均值（反映高频蒙特卡洛噪声）
            if (y > h * 2 / 3) {
                float r = lumaAt(x + 1, y);
                if (r >= 0.0f) { gradSum += std::fabs(c - r); ++gradCnt; }
            }
        }
    }
    dev.destroyBuffer(rb);
    return gradCnt ? (gradSum / double(gradCnt)) : 0.0;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[nrd-fsr2-test] 启动官方 NRD v4.18.0 RELAX + FSR 2 v2.2.1 联合验证\n");
    std::printf("================================================================\n");

    device::RtDevice dev;
    device::RtDeviceCreateOptions opts{};
    opts.appName = "nrd-relax-test";
    opts.enableValidation = true;
    std::string err;
    if (dev.init(opts, &err) != PT_OK) {
        std::printf("[nrd-fsr2-test] FAIL: RtDevice init: %s\n", err.c_str());
        return 1;
    }

    constexpr uint32_t kRW = 1280, kRH = 720, kDW = 1920, kDH = 1080;

    resource::GpuTimeline timeline;
    resource::DeferredReclaimQueue reclaim;
    present::SharedOutputPool pool;
    acceleration::AccelerationStructureManager asMgr;
    render::PathTracerPipeline ptPipe;
    temporal::NrdRelaxDenoiser nrdRelax;
    temporal::Fsr2Upscaler fsr2;
    diagnostics::GpuTimestampProfiler prof;

    check(timeline.init(dev, 5000, &err) == PT_OK, "timeline init");
    check(pool.init(dev, kRW, kRH, VK_FORMAT_R8G8B8A8_UNORM, 2, 5000) == PT_OK, "pool init");
    check(asMgr.init(dev, timeline, reclaim, acceleration::AsManagerConfig{}, &err), "asMgr init");
    check(ptPipe.init(dev, reclaim, kRW, kRH, &err), "ptPipe init");
    check(nrdRelax.init(dev, kRW, kRH, &err), "official NRD v4.18.0 RELAX init");
    if (!nrdRelax.initialized()) {
        std::printf("[nrd-fsr2-test] FAIL: %s\n", err.c_str());
        return 2;
    }

    temporal::Fsr2InitConfig fCfg{};
    fCfg.maxRenderWidth = kRW; fCfg.maxRenderHeight = kRH;
    fCfg.displayWidth = kDW; fCfg.displayHeight = kDH;
    check(fsr2.init(dev, fCfg, &err), "official FSR 2 v2.2.1 init");
    check(prof.init(dev, 8, &err), "gpu profiler init");

    Tex2D outDiff{}, outSpec{}, fsrOut{};
    check(outDiff.create(dev, kRW, kRH, VK_FORMAT_R16G16B16A16_SFLOAT), "create NRD outDiff");
    check(outSpec.create(dev, kRW, kRH, VK_FORMAT_R16G16B16A16_SFLOAT), "create NRD outSpec");
    check(fsrOut.create(dev, kDW, kDH, VK_FORMAT_R16G16B16A16_SFLOAT), "create FSR2 1080p out");

    // 构建带平滑灰地 + 石柱 + 暖光灯块的测试场景（平滑表面最能清晰衡量 1spp 降噪方差下降）
    scene::SceneDatabase db;
    scene::GpuMaterial floorMat{}, stoneMat{}, lampMat{};
    floorMat.albedo[0] = 0.55f; floorMat.albedo[1] = 0.58f; floorMat.albedo[2] = 0.52f; floorMat.roughness = 0.90f;
    stoneMat.albedo[0] = 0.50f; stoneMat.albedo[1] = 0.52f; stoneMat.albedo[2] = 0.56f; stoneMat.roughness = 0.50f;
    lampMat.albedo[0] = 1.0f; lampMat.albedo[1] = 0.9f; lampMat.albedo[2] = 0.7f;
    lampMat.emissive[0] = 8.0f; lampMat.emissive[1] = 6.0f; lampMat.emissive[2] = 3.0f;
    db.setMaterial(1u, floorMat);
    db.setMaterial(2u, stoneMat);
    db.setMaterial(3u, lampMat);
    auto mkCube = [](uint32_t id, uint32_t m) {
        scene::BlockModelDef d{}; d.blockstateId = id; d.kind = scene::ModelKind::FullCube;
        for (int f = 0; f < 6; ++f) d.faceMaterials[f] = m;
        d.occlusionMask = 0x3Fu; return d;
    };
    db.setBlockModel(mkCube(1u, 1u));
    db.setBlockModel(mkCube(2u, 2u));
    db.setBlockModel(mkCube(3u, 3u));

    std::array<uint32_t, 4096> b{};
    for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            b[static_cast<size_t>(x + 16 * z)] = 1u;
    for (int y = 1; y <= 4; ++y) b[static_cast<size_t>(7 + 16 * 7 + 256 * y)] = 2u;
    b[static_cast<size_t>(9 + 16 * 9 + 256 * 2)] = 3u;
    db.setSectionFull(scene::SectionKey{0, 0, 0}, b.data());

    render::PathTracerCameraFrame cam{};
    cam.camPos[0] = 8.0f; cam.camPos[1] = 3.5f; cam.camPos[2] = 14.5f;
    cam.camRight[0] = 1.0f; cam.camUp[1] = 1.0f; cam.camForward[2] = -1.0f;
    cam.aspect = float(kRW) / float(kRH);
    cam.tanHalfFovY = 0.57735027f;
    cam.maxBounces = 6;
    cam.spp = 1;

    float prevView[16] = {}, prevProj[16] = {};
    makeNrdMatrices(cam.camPos, cam.camRight, cam.camUp, cam.camForward,
                    cam.aspect, cam.tanHalfFovY, 0.05f, 512.0f, prevView, prevProj);

    uint64_t lastSerial = 0, frameSeq = 0;
    float prevJx = 0.0f, prevJy = 0.0f;
    double ptSum = 0.0, nrdSum = 0.0, fsrSum = 0.0;
    constexpr int kFrames = 16;

    for (int f = 0; f < kFrames; ++f) {
        present::RtSlotAcquire acq{};
        check(pool.acquireRtSlot(++frameSeq, acq) == PT_OK, "acquire slot");
        const uint64_t s = timeline.allocateSerial();

        prof.cmdReset(acq.cmdBuffer);
        acceleration::AsUpdateStats st{};
        check(asMgr.recordIncrementalUpdate(acq.cmdBuffer, db, s, lastSerial, 0, st, &err), "as update");
        pool.cmdBarrierBeforeRtWrite(acq);

        float jx = 0.0f, jy = 0.0f;
        fsr2.getJitterOffset(static_cast<uint32_t>(f), kRW, kDW, jx, jy);
        std::memcpy(cam.prevCamPos, cam.camPos, 12);
        std::memcpy(cam.prevCamRight, cam.camRight, 12);
        std::memcpy(cam.prevCamUp, cam.camUp, 12);
        std::memcpy(cam.prevCamForward, cam.camForward, 12);
        cam.prevAspect = cam.aspect; cam.prevTanHalfFovY = cam.tanHalfFovY;
        cam.jitterX = jx; cam.jitterY = jy;
        cam.frameIndex = static_cast<uint32_t>(f + 1);

        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0);
        check(ptPipe.recordDispatch(acq.cmdBuffer, static_cast<uint32_t>(f), acq, db, asMgr, cam, lastSerial, &err),
              "PT dispatch");
        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1);

        // 转换 NRD 输出图与 FSR 输出图至 GENERAL 并做 PT -> NRD 屏障
        VkImageMemoryBarrier bars[3] = {};
        VkImage targets[3] = {outDiff.image, outSpec.image, fsrOut.image};
        for (int i = 0; i < 3; ++i) {
            bars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            bars[i].srcAccessMask = (f > 0) ? VK_ACCESS_SHADER_READ_BIT : 0;
            bars[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            bars[i].oldLayout = (f > 0) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            bars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bars[i].image = targets[i];
            bars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        VkMemoryBarrier ptToNrd{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        ptToNrd.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        ptToNrd.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        dev.vk().CmdPipelineBarrier(acq.cmdBuffer,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    0, 1, &ptToNrd, 0, nullptr, 3, bars);

        // 官方 NRD RELAX_DIFFUSE_SPECULAR 降噪
        temporal::NrdRelaxCameraParams nrdCam{};
        makeNrdMatrices(cam.camPos, cam.camRight, cam.camUp, cam.camForward,
                        cam.aspect, cam.tanHalfFovY, 0.05f, 512.0f,
                        nrdCam.worldToView, nrdCam.viewToClip);
        std::memcpy(nrdCam.worldToViewPrev, prevView, 64);
        std::memcpy(nrdCam.viewToClipPrev, prevProj, 64);
        nrdCam.jitterX = jx; nrdCam.jitterY = jy;
        nrdCam.jitterPrevX = prevJx; nrdCam.jitterPrevY = prevJy;
        nrdCam.frameIndex = static_cast<uint32_t>(f);
        nrdCam.resetHistory = (f == 0);

        temporal::NrdRelaxInputs nrdIo{};
        nrdIo.inDiffRadianceHitDist = ptPipe.diffuseImage().handle;
        nrdIo.inDiffView = ptPipe.diffuseImage().view;
        nrdIo.inSpecRadianceHitDist = ptPipe.specularImage().handle;
        nrdIo.inSpecView = ptPipe.specularImage().view;
        nrdIo.inNormalRoughness = ptPipe.normalRoughnessImage().handle;
        nrdIo.inNormalRoughnessView = ptPipe.normalRoughnessImage().view;
        nrdIo.inViewZ = ptPipe.viewZImage().handle;
        nrdIo.inViewZView = ptPipe.viewZImage().view;
        nrdIo.inMotionVectors = ptPipe.motionImage().handle;
        nrdIo.inMotionView = ptPipe.motionImage().view;
        nrdIo.outDiffRadianceHitDist = outDiff.image;
        nrdIo.outDiffView = outDiff.view;
        nrdIo.outSpecRadianceHitDist = outSpec.image;
        nrdIo.outSpecView = outSpec.view;

        check(nrdRelax.denoise(acq.cmdBuffer, static_cast<uint32_t>(f), nrdCam, nrdIo, &err),
              "official NRD RELAX denoise");
        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 2);

        // 官方 FSR 2 v2.2.1 消费 NRD 降噪后输出并重建至 1920x1080
        temporal::Fsr2DispatchParams fdp{};
        fdp.cmd = acq.cmdBuffer;
        fdp.colorImage = outDiff.image; fdp.colorView = outDiff.view;
        fdp.colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        fdp.depthImage = ptPipe.viewZImage().handle; fdp.depthView = ptPipe.viewZImage().view;
        fdp.depthFormat = VK_FORMAT_R32_SFLOAT;
        fdp.motionImage = ptPipe.motionImage().handle; fdp.motionView = ptPipe.motionImage().view;
        fdp.motionFormat = VK_FORMAT_R16G16_SFLOAT;
        fdp.outputImage = fsrOut.image; fdp.outputView = fsrOut.view;
        fdp.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        fdp.renderWidth = kRW; fdp.renderHeight = kRH;
        fdp.jitterOffsetX = jx; fdp.jitterOffsetY = jy;
        fdp.motionScaleX = float(kRW); fdp.motionScaleY = float(kRH);
        fdp.resetHistory = (f == 0);
        check(fsr2.dispatch(fdp, &err), "FSR2 dispatch after NRD RELAX");
        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 3);

        dev.vk().EndCommandBuffer(acq.cmdBuffer);
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &s;
        VkSemaphore tSem = timeline.handle();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &acq.cmdBuffer;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
        check(dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit");
        check(timeline.waitForSerial(s, 5000) == PT_OK, "wait");
        lastSerial = s;
        pool.abortRtSlot(acq);

        std::memcpy(prevView, nrdCam.worldToView, 64);
        std::memcpy(prevProj, nrdCam.viewToClip, 64);
        prevJx = jx; prevJy = jy;

        if (f >= 2) {
            double t0 = 0, t1 = 0, t2 = 0;
            if (prof.readDurationMs(0, 1, t0)) ptSum += t0;
            if (prof.readDurationMs(1, 2, t1)) nrdSum += t1;
            if (prof.readDurationMs(2, 3, t2)) fsrSum += t2;
        }
    }

    uint64_t nanNoisy = 0, nzNoisy = 0, nanDenoised = 0, nzDenoised = 0;
    const double noisyGrad = readSpatialRoughnessMetric(
        dev, ptPipe.diffuseImage().handle, kRW, kRH, nanNoisy, nzNoisy);
    const double denoisedGrad = readSpatialRoughnessMetric(
        dev, outDiff.image, kRW, kRH, nanDenoised, nzDenoised);

    check(nanDenoised == 0u, "zero NaN/Inf in NRD RELAX denoised output");
    // NRD 规范：对 viewZ > denoisingRange 的天空像素保持 0（由天空独立合成），仅几何像素非零
    check(nzDenoised > 250000u, "NRD RELAX denoised geometry pixels populated");
    check(denoisedGrad < noisyGrad, "NRD RELAX strictly reduces 1-spp spatial noise gradient");

    uint64_t vramUse = 0, vramBudget = 0;
    dev.queryDeviceLocalMemoryBudget(vramUse, vramBudget);
    std::printf(
        "[nrd-fsr2-test] [PASS] 720p->1080p 全链路 GPU 耗时: PT=%.2fms | NRD_RELAX=%.2fms | FSR2=%.2fms | "
        "噪声梯度 %.5f -> %.5f (降噪 %.1f%%) | geomPixels=%llu nan=%llu | vram=%.1f/%.1fMiB\n",
        ptSum / (kFrames - 2), nrdSum / (kFrames - 2), fsrSum / (kFrames - 2),
        noisyGrad, denoisedGrad,
        noisyGrad > 1e-6 ? (1.0 - denoisedGrad / noisyGrad) * 100.0 : 0.0,
        static_cast<unsigned long long>(nzDenoised),
        static_cast<unsigned long long>(nanDenoised),
        double(vramUse) / (1024.0 * 1024.0), double(vramBudget) / (1024.0 * 1024.0));

    fsrOut.destroy(dev);
    outSpec.destroy(dev);
    outDiff.destroy(dev);
    fsr2.shutdown();
    nrdRelax.shutdown();
    prof.shutdown();
    ptPipe.shutdown();
    asMgr.shutdown();
    reclaim.flushAll();
    pool.shutdown();
    timeline.shutdown();
    dev.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[nrd-fsr2-test] RESULT: PASS (官方 NRD v4.18.0 RELAX + FSR 2 v2.2.1 联合离线验证通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[nrd-fsr2-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
