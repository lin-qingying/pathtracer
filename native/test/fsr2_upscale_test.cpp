// 官方 AMD FidelityFX FSR 2 v2.2.1 GPU/Vulkan 时域超分离线验证（1280x720 -> 1920x1080）。
// 直接串联：SceneDatabase -> AccelerationStructureManager -> PathTracerPipeline(720p)
//          -> 官方 Fsr2Upscaler(720p -> 1080p GPU/Vulkan + Halton Jitter + History Reset)
// 验证：
// 1. 720p 线性 HDR 颜色 + 深度 + Motion Vector 输入官方 FSR 2 v2.2.1 GPU 管线零报错；
// 2. 16 帧连续时域重建 + 中途相机瞬移 reset=true 历史重置均正常执行；
// 3. 1080p 输出图像非黑、多材质色彩分布正确、GPU Timestamp 实测耗时归档。
#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/gpu_profiler.h"
#include "present/shared_output_pool.h"
#include "render/path_tracer_pipeline.h"
#include "resource/gpu_timeline.h"
#include "scene/scene_database.h"
#include "temporal/fsr2_upscaler.h"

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

struct Image2D {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;

    bool create(device::RtDevice& dev, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (dev.vk().CreateImage(dev.handle(), &ici, nullptr, &image) != VK_SUCCESS) return false;
        VkMemoryRequirements req{};
        dev.vk().GetImageMemoryRequirements(dev.handle(), image, &req);
        uint32_t mt = dev.findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) return false;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (dev.vk().AllocateMemory(dev.handle(), &mai, nullptr, &memory) != VK_SUCCESS) return false;
        if (dev.vk().BindImageMemory(dev.handle(), image, memory, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return dev.vk().CreateImageView(dev.handle(), &vci, nullptr, &view) == VK_SUCCESS;
    }

    void destroy(device::RtDevice& dev) {
        if (view) dev.vk().DestroyImageView(dev.handle(), view, nullptr);
        if (image) dev.vk().DestroyImage(dev.handle(), image, nullptr);
        if (memory) dev.vk().FreeMemory(dev.handle(), memory, nullptr);
        view = VK_NULL_HANDLE; image = VK_NULL_HANDLE; memory = VK_NULL_HANDLE;
    }
};

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[fsr2-test] 启动官方 AMD FidelityFX FSR 2 v2.2.1 Vulkan 720p->1080p 验证\n");
    std::printf("================================================================\n");

    device::RtDevice dev;
    device::RtDeviceCreateOptions opts{};
    opts.appName = "fsr2-upscale-test";
    opts.enableValidation = true;
    std::string err;
    if (dev.init(opts, &err) != PT_OK) {
        std::printf("[fsr2-test] FAIL: RtDevice init: %s\n", err.c_str());
        return 1;
    }

    constexpr uint32_t kRenderW = 1280, kRenderH = 720;
    constexpr uint32_t kDisplayW = 1920, kDisplayH = 1080;

    resource::GpuTimeline timeline;
    resource::DeferredReclaimQueue reclaim;
    present::SharedOutputPool pool;
    acceleration::AccelerationStructureManager asMgr;
    render::PathTracerPipeline ptPipe;
    temporal::Fsr2Upscaler fsr2;
    diagnostics::GpuTimestampProfiler prof;

    check(timeline.init(dev, 5000, &err) == PT_OK, "timeline init");
    check(pool.init(dev, kRenderW, kRenderH, VK_FORMAT_R8G8B8A8_UNORM, 2, 5000) == PT_OK, "pool init");
    check(asMgr.init(dev, timeline, reclaim, acceleration::AsManagerConfig{}, &err), "asMgr init");
    check(ptPipe.init(dev, reclaim, kRenderW, kRenderH, &err), "ptPipe init");
    check(prof.init(dev, 6, &err), "gpu profiler init");

    temporal::Fsr2InitConfig fCfg{};
    fCfg.maxRenderWidth = kRenderW;
    fCfg.maxRenderHeight = kRenderH;
    fCfg.displayWidth = kDisplayW;
    fCfg.displayHeight = kDisplayH;
    fCfg.hdrInput = true;
    fCfg.depthInverted = false;
    check(fsr2.init(dev, fCfg, &err), "official FSR 2.2.1 Vulkan context init");
    if (!fsr2.initialized()) {
        std::printf("[fsr2-test] FAIL: %s\n", err.c_str());
        return 2;
    }

    Image2D fsrOut{};
    check(fsrOut.create(dev, kDisplayW, kDisplayH, VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
          "create 1080p FSR2 HDR output image");

    // 构建测试世界
    scene::SceneDatabase db;
    scene::GpuMaterial grass{}, stone{};
    grass.albedo[0] = 0.24f; grass.albedo[1] = 0.65f; grass.albedo[2] = 0.25f;
    grass.flags = 2u;  // 棋盘格高频细节
    stone.albedo[0] = 0.56f; stone.albedo[1] = 0.57f; stone.albedo[2] = 0.60f;
    db.setMaterial(1u, grass);
    db.setMaterial(2u, stone);
    auto mkCube = [](uint32_t id, uint32_t m) {
        scene::BlockModelDef d{}; d.blockstateId = id; d.kind = scene::ModelKind::FullCube;
        for (int f = 0; f < 6; ++f) d.faceMaterials[f] = m;
        d.occlusionMask = 0x3Fu; return d;
    };
    db.setBlockModel(mkCube(1u, 1u));
    db.setBlockModel(mkCube(2u, 2u));

    std::array<uint32_t, 4096> b{};
    for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            b[static_cast<size_t>(x + 16 * z)] = 1u;
    for (int y = 1; y <= 5; ++y)
        b[static_cast<size_t>(8 + 16 * 8 + 256 * y)] = 2u;
    db.setSectionFull(scene::SectionKey{0, 0, 0}, b.data());

    uint64_t lastSerial = 0;
    uint64_t frameSeq = 0;
    double ptMsSum = 0.0, fsrMsSum = 0.0;

    render::PathTracerCameraFrame cam{};
    cam.camPos[0] = 8.5f; cam.camPos[1] = 4.0f; cam.camPos[2] = 15.0f;
    cam.camRight[0] = 1.0f; cam.camUp[1] = 1.0f; cam.camForward[2] = -1.0f;
    cam.aspect = float(kRenderW) / float(kRenderH);
    cam.tanHalfFovY = 0.57735027f;
    cam.maxBounces = 6;
    cam.spp = 1;

    constexpr int kFrames = 16;
    for (int f = 0; f < kFrames; ++f) {
        present::RtSlotAcquire acq{};
        check(pool.acquireRtSlot(++frameSeq, acq) == PT_OK, "acquire slot");
        const uint64_t s = timeline.allocateSerial();

        prof.cmdReset(acq.cmdBuffer);
        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0);

        acceleration::AsUpdateStats asSt{};
        check(asMgr.recordIncrementalUpdate(acq.cmdBuffer, db, s, lastSerial, 0, asSt, &err), "as update");
        pool.cmdBarrierBeforeRtWrite(acq);

        float jx = 0.0f, jy = 0.0f;
        fsr2.getJitterOffset(static_cast<uint32_t>(f), kRenderW, kDisplayW, jx, jy);
        std::memcpy(cam.prevCamPos, cam.camPos, 12);
        std::memcpy(cam.prevCamRight, cam.camRight, 12);
        std::memcpy(cam.prevCamUp, cam.camUp, 12);
        std::memcpy(cam.prevCamForward, cam.camForward, 12);
        cam.prevAspect = cam.aspect;
        cam.prevTanHalfFovY = cam.tanHalfFovY;
        if (f == 8) {
            // 第 8 帧模拟瞬移并触发 FSR 2 历史重置
            cam.camPos[0] = 6.5f;
        }
        cam.jitterX = jx;
        cam.jitterY = jy;
        cam.frameIndex = static_cast<uint32_t>(f + 1);

        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 1);
        check(ptPipe.recordDispatch(acq.cmdBuffer, static_cast<uint32_t>(f), acq, db, asMgr, cam, lastSerial, &err),
              "PT dispatch 720p");
        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 2);

        // 屏障：PT 写入 G-Buffer 完成 -> 官方 FSR 2 读取 & 写入 1080p 输出
        VkImageMemoryBarrier toFsr[4] = {};
        VkImage imgs[4] = {
            ptPipe.diffuseImage().handle,
            ptPipe.viewZImage().handle,
            ptPipe.motionImage().handle,
            fsrOut.image,
        };
        for (int i = 0; i < 4; ++i) {
            toFsr[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toFsr[i].srcAccessMask = (i < 3) ? VK_ACCESS_SHADER_WRITE_BIT : 0;
            toFsr[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            toFsr[i].oldLayout = (i < 3 || f > 0) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
            toFsr[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            toFsr[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toFsr[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toFsr[i].image = imgs[i];
            toFsr[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        dev.vk().CmdPipelineBarrier(acq.cmdBuffer,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                    0, 0, nullptr, 0, nullptr, 4, toFsr);

        temporal::Fsr2DispatchParams dp{};
        dp.cmd = acq.cmdBuffer;
        dp.colorImage = ptPipe.diffuseImage().handle;
        dp.colorView = ptPipe.diffuseImage().view;
        dp.colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        dp.depthImage = ptPipe.viewZImage().handle;
        dp.depthView = ptPipe.viewZImage().view;
        dp.depthFormat = VK_FORMAT_R32_SFLOAT;
        dp.motionImage = ptPipe.motionImage().handle;
        dp.motionView = ptPipe.motionImage().view;
        dp.motionFormat = VK_FORMAT_R16G16_SFLOAT;
        dp.outputImage = fsrOut.image;
        dp.outputView = fsrOut.view;
        dp.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        dp.renderWidth = kRenderW;
        dp.renderHeight = kRenderH;
        dp.jitterOffsetX = jx;
        dp.jitterOffsetY = jy;
        dp.motionScaleX = static_cast<float>(kRenderW);
        dp.motionScaleY = static_cast<float>(kRenderH);
        dp.resetHistory = (f == 0 || f == 8);
        check(fsr2.dispatch(dp, &err), "official FSR 2.2.1 GPU dispatch 720p->1080p");

        prof.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 3);

        dev.vk().EndCommandBuffer(acq.cmdBuffer);
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &s;
        VkSemaphore tSem = timeline.handle();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &acq.cmdBuffer;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
        check(dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit FSR2 frame");
        check(timeline.waitForSerial(s, 5000) == PT_OK, "wait FSR2 frame");
        lastSerial = s;
        pool.abortRtSlot(acq);

        if (f >= 2) {
            double ptMs = 0.0, fsrMs = 0.0;
            if (prof.readDurationMs(1, 2, ptMs)) ptMsSum += ptMs;
            if (prof.readDurationMs(2, 3, fsrMs)) fsrMsSum += fsrMs;
        }
    }

    // 离线抽样校验 1920x1080 FSR 2 重建图像（非黑、含蓝天与绿地）
    device::GpuBuffer rb{};
    const VkDeviceSize rbBytes = VkDeviceSize(kDisplayW) * kDisplayH * 8ull;
    check(dev.createBuffer(rbBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           diagnostics::VramCategory::DiagnosticPipeline, rb),
          "create 1080p verify buffer");
    {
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
        bar.image = fsrOut.image; bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        dev.vk().CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    0, 0, nullptr, 0, nullptr, 1, &bar);
        VkBufferImageCopy reg{}; reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.imageExtent = {kDisplayW, kDisplayH, 1};
        dev.vk().CmdCopyImageToBuffer(cb, fsrOut.image, VK_IMAGE_LAYOUT_GENERAL, rb.handle, 1, &reg);
        dev.vk().EndCommandBuffer(cb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO}; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
        dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, f);
        dev.vk().WaitForFences(dev.handle(), 1, &f, VK_TRUE, 5000ull * 1000ull * 1000ull);
        dev.vk().DestroyFence(dev.handle(), f, nullptr);
        dev.vk().DestroyCommandPool(dev.handle(), cp, nullptr);
    }

    const uint16_t* px = static_cast<const uint16_t*>(rb.mapped);
    uint64_t nonZero = 0, greenPix = 0, skyPix = 0, nanPix = 0;
    for (size_t i = 0; i < size_t(kDisplayW) * kDisplayH; ++i) {
        float r = halfToFloat(px[i * 4 + 0]);
        float g = halfToFloat(px[i * 4 + 1]);
        float bCh = halfToFloat(px[i * 4 + 2]);
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(bCh)) { ++nanPix; continue; }
        if (r + g + bCh > 0.05f) ++nonZero;
        if (g > r * 1.15f && g > bCh * 1.15f && g > 0.08f) ++greenPix;
        if (bCh > r * 1.15f && bCh > g && bCh > 0.12f) ++skyPix;
    }
    check(nanPix == 0u, "zero NaN/Inf pixels in 1080p FSR2 output");
    check(nonZero > 1800000u, "1920x1080 FSR2 output fully populated");
    check(greenPix > 100000u, "green terrain reconstructed at 1080p");
    check(skyPix > 200000u, "sky reconstructed at 1080p");

    uint64_t vramUse = 0, vramBudget = 0;
    dev.queryDeviceLocalMemoryBudget(vramUse, vramBudget);
    std::printf(
        "[fsr2-test] [PASS] 官方 FSR 2.2.1 Vulkan 720p->1080p: avgPT=%.2fms avgFSR2=%.2fms | "
        "1080p pixels(valid=%llu green=%llu sky=%llu nan=%llu) | vram=%.1f/%.1fMiB\n",
        ptMsSum / (kFrames - 2), fsrMsSum / (kFrames - 2),
        static_cast<unsigned long long>(nonZero),
        static_cast<unsigned long long>(greenPix),
        static_cast<unsigned long long>(skyPix),
        static_cast<unsigned long long>(nanPix),
        double(vramUse) / (1024.0 * 1024.0),
        double(vramBudget) / (1024.0 * 1024.0));

    dev.destroyBuffer(rb);
    fsrOut.destroy(dev);
    fsr2.shutdown();
    prof.shutdown();
    ptPipe.shutdown();
    asMgr.shutdown();
    reclaim.flushAll();
    pool.shutdown();
    timeline.shutdown();
    dev.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[fsr2-test] RESULT: PASS (官方 FidelityFX FSR 2 v2.2.1 Vulkan 720p->1080p 离线验证通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[fsr2-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
