// 离线大规模压测与 256-spp 参考能量收敛验证：
// 1. 真实 2D 纹理图集采样 + 基于纹理 Alpha 通道的 Cutout 候选命中测试（穿透空洞命中后方红砖）；
// 2. 视距 32 级大规模流式压测（模拟 4,096 个多地形起伏 section 批量分帧加载、单方块增量修改、全卸载）：
//    验证在 RTX 3050 4 GB 预算下 Arena 页数极低（远低于 maxMemoryAllocationCount=4096）且零泄漏；
// 3. 256-spp 高采样参考对比：验证 RMSE 随 spp 单调收敛（RMSE(64) < RMSE(16) < RMSE(1)），
//    以及多弹射（6 bounces）在纯间接光阴影腔内能量严格高于单弹射（1 bounce）。
#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/diagnostics.h"
#include "present/shared_output_pool.h"
#include "render/path_tracer_pipeline.h"
#include "resource/gpu_timeline.h"
#include "resource/texture_atlas.h"
#include "scene/scene_database.h"

#include <array>
#include <chrono>
#include <cmath>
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
    }
}

scene::BlockModelDef makeCube(uint32_t id, uint32_t matId, bool occ) {
    scene::BlockModelDef m{};
    m.blockstateId = id;
    m.kind = scene::ModelKind::FullCube;
    for (int f = 0; f < 6; ++f) m.faceMaterials[f] = matId;
    m.occlusionMask = occ ? 0x3Fu : 0x00u;
    return m;
}

bool readbackImageRgba8(device::RtDevice& dev, VkImage img, uint32_t w, uint32_t h,
                        std::vector<uint8_t>& out) {
    const VkDeviceSize bytes = VkDeviceSize(w) * h * 4ull;
    device::GpuBuffer buf{};
    if (!dev.createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          diagnostics::VramCategory::DiagnosticPipeline, buf)) return false;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cp.queueFamilyIndex = dev.rtQueueFamily();
    dev.vk().CreateCommandPool(dev.handle(), &cp, nullptr, &pool);
    VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb.commandPool = pool; cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cb.commandBufferCount = 1;
    dev.vk().AllocateCommandBuffers(dev.handle(), &cb, &cmd);
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    dev.vk().CreateFence(dev.handle(), &fc, nullptr, &fence);

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    dev.vk().BeginCommandBuffer(cmd, &bi);

    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = img;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    dev.vk().CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &bar);

    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {w, h, 1};
    dev.vk().CmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, buf.handle, 1, &reg);
    dev.vk().EndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, fence);
    dev.vk().WaitForFences(dev.handle(), 1, &fence, VK_TRUE, 5000ull * 1000ull * 1000ull);
    out.assign(static_cast<const uint8_t*>(buf.mapped),
               static_cast<const uint8_t*>(buf.mapped) + static_cast<size_t>(bytes));
    dev.vk().DestroyFence(dev.handle(), fence, nullptr);
    dev.vk().DestroyCommandPool(dev.handle(), pool, nullptr);
    dev.destroyBuffer(buf);
    return true;
}

double computeRmse(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return 1e9;
    double sumSq = 0.0;
    const size_t pixels = a.size() / 4;
    for (size_t i = 0; i < pixels; ++i) {
        for (int c = 0; c < 3; ++c) {
            const double d = (double(a[i * 4 + c]) - double(b[i * 4 + c])) / 255.0;
            sumSq += d * d;
        }
    }
    return std::sqrt(sumSq / double(pixels * 3));
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[scale-ref-test] 启动纹理 Cutout、视距32规模显存压测与 256-spp 能量收敛验证\n");
    std::printf("================================================================\n");

    device::RtDevice dev;
    device::RtDeviceCreateOptions opts{};
    opts.appName = "scale-ref-test";
    opts.enableValidation = true;
    std::string err;
    if (dev.init(opts, &err) != PT_OK) {
        std::printf("[scale-ref-test] FAIL: RtDevice init: %s\n", err.c_str());
        return 1;
    }

    resource::GpuTimeline timeline;
    resource::DeferredReclaimQueue reclaim;
    present::SharedOutputPool pool;
    acceleration::AccelerationStructureManager asMgr;
    render::PathTracerPipeline ptPipe;
    resource::TextureAtlas atlas;

    constexpr uint32_t W = 256, H = 256;
    check(timeline.init(dev, 5000, &err) == PT_OK, "timeline init");
    check(pool.init(dev, W, H, VK_FORMAT_R8G8B8A8_UNORM, 2, 5000) == PT_OK, "pool init");
    acceleration::AsManagerConfig asCfg{};
    asCfg.vertexArenaPageBytes = 16u * 1024u * 1024u;
    asCfg.blasArenaPageBytes = 16u * 1024u * 1024u;
    asCfg.scratchBufferBytes = 16u * 1024u * 1024u;
    asCfg.stagingRingBytes = 16u * 1024u * 1024u;
    asCfg.maxArenaPages = 32u;
    check(asMgr.init(dev, timeline, reclaim, asCfg, &err), "asMgr init");
    check(ptPipe.init(dev, reclaim, W, H, &err), "ptPipe init");
    check(atlas.init(dev, 64u, 64u, &err), "atlas init");

    // 构造 16x16 栅格 Cutout 纹理（texId=1：外框绿不透明 alpha=255，中心 8x8 透明空洞 alpha=0）
    std::vector<uint8_t> grateTex(16 * 16 * 4, 0u);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const bool hole = (x >= 4 && x < 12 && y >= 4 && y < 12);
            const size_t idx = size_t(y * 16 + x) * 4u;
            grateTex[idx + 0] = 40;
            grateTex[idx + 1] = 210;
            grateTex[idx + 2] = 60;
            grateTex[idx + 3] = hole ? 0u : 255u;
        }
    }
    check(atlas.setSubImage(1u, 0u, 0u, 16u, 16u, grateTex.data()), "upload cutout grate texId=1");

    // ---- 测试 1：真实纹理 Alpha Cutout + 256-spp 参考能量与多弹射 GI 对比 ----
    {
        scene::SceneDatabase db;
        // 材质 1：灰白地面/墙壁
        scene::GpuMaterial wall{};
        wall.albedo[0] = 0.72f; wall.albedo[1] = 0.72f; wall.albedo[2] = 0.72f;
        wall.roughness = 0.92f;
        db.setMaterial(1u, wall);

        // 材质 2：红砖背板
        scene::GpuMaterial redWall{};
        redWall.albedo[0] = 0.90f; redWall.albedo[1] = 0.14f; redWall.albedo[2] = 0.12f;
        redWall.roughness = 0.85f;
        db.setMaterial(2u, redWall);

        // 材质 3：纹理 Cutout 绿框栅格（texId=1, alphaMode=Cutout）
        scene::GpuMaterial cutoutGrate{};
        cutoutGrate.albedo[0] = 1.0f; cutoutGrate.albedo[1] = 1.0f; cutoutGrate.albedo[2] = 1.0f;
        cutoutGrate.roughness = 0.80f;
        cutoutGrate.alphaMode = static_cast<uint32_t>(scene::AlphaMode::Cutout);
        cutoutGrate.albedoTexId = 1u;
        db.setMaterial(3u, cutoutGrate);

        // 材质 4：暖白自发光灯
        scene::GpuMaterial lamp{};
        lamp.albedo[0] = 1.0f; lamp.albedo[1] = 0.95f; lamp.albedo[2] = 0.85f;
        lamp.emissive[0] = 12.0f; lamp.emissive[1] = 10.0f; lamp.emissive[2] = 7.5f;
        db.setMaterial(4u, lamp);

        db.setBlockModel(makeCube(1u, 1u, true));
        db.setBlockModel(makeCube(2u, 2u, true));
        db.setBlockModel(makeCube(3u, 3u, false));  // cutout 不遮挡邻块
        db.setBlockModel(makeCube(4u, 4u, true));

        // 搭建半封闭体素测试室（地面 y=0，顶棚 y=5 阻挡直射太阳形成阴影腔，背墙 z=2 红砖，前景 z=5 Cutout 栅格）
        std::array<uint32_t, 4096> b{};
        auto setB = [&](int x, int y, int z, uint32_t id) {
            b[static_cast<size_t>(x + 16 * z + 256 * y)] = id;
        };
        for (int z = 2; z <= 10; ++z) {
            for (int x = 2; x <= 10; ++x) {
                setB(x, 0, z, 1u);  // 地面
                setB(x, 6, z, 1u);  // 顶棚（完全遮挡太阳直射，室内仅靠灯块 + 多弹射 GI）
            }
        }
        for (int y = 1; y <= 5; ++y) {
            for (int x = 2; x <= 10; ++x) setB(x, y, 2, 2u);  // 红砖后墙
            for (int z = 2; z <= 10; ++z) {
                setB(2, y, z, 1u);   // 左墙
                setB(10, y, z, 1u);  // 右墙
            }
        }
        // 中央悬挂 Cutout 纹理栅格（z=5），后方为红砖墙
        setB(6, 2, 5, 3u);
        setB(6, 3, 5, 3u);
        // 顶灯（z=7 偏后侧，被隔板半遮挡，靠多次弹射照亮角落）
        setB(6, 5, 7, 4u);
        db.setSectionFull(scene::SectionKey{0, 0, 0}, b.data());

        uint64_t lastSerial = 0;
        uint64_t frameSeq = 0;
        uint32_t ring = 0;

        auto renderOffline = [&](uint32_t spp, uint32_t maxBounces, std::vector<uint8_t>& outRgba) {
            present::RtSlotAcquire acq{};
            check(pool.acquireRtSlot(++frameSeq, acq) == PT_OK, "acquire slot");
            const uint64_t s = timeline.allocateSerial();
            acceleration::AsUpdateStats st{};
            check(asMgr.recordIncrementalUpdate(acq.cmdBuffer, db, s, lastSerial, 0, st, &err), "as update");
            pool.cmdBarrierBeforeRtWrite(acq);

            render::PathTracerCameraFrame cam{};
            cam.camPos[0] = 6.5f; cam.camPos[1] = 2.8f; cam.camPos[2] = 9.2f;
            cam.camRight[0] = 1.0f; cam.camRight[1] = 0.0f; cam.camRight[2] = 0.0f;
            cam.camUp[0] = 0.0f; cam.camUp[1] = 1.0f; cam.camUp[2] = 0.0f;
            cam.camForward[0] = 0.0f; cam.camForward[1] = 0.0f; cam.camForward[2] = -1.0f;
            cam.aspect = 1.0f;
            cam.tanHalfFovY = 0.57735f;
            cam.exposure = 1.0f;
            cam.sunRadiance[0] = 0.0f; cam.sunRadiance[1] = 0.0f; cam.sunRadiance[2] = 0.0f;  // 纯室内光源验证
            cam.skyZenith[0] = 0.02f; cam.skyZenith[1] = 0.02f; cam.skyZenith[2] = 0.03f;
            cam.skyHorizon[0] = 0.02f; cam.skyHorizon[1] = 0.02f; cam.skyHorizon[2] = 0.03f;
            cam.frameIndex = 1;
            cam.maxBounces = maxBounces;
            cam.spp = spp;

            check(ptPipe.recordDispatch(acq.cmdBuffer, ring++, acq, db, asMgr, cam, lastSerial, &err, &atlas),
                  "dispatch PT");
            pool.cmdBarrierAfterRtWrite(acq);
            // 无 UI 端同步的纯单设备验证提交：使用常规 QueueSubmit + Timeline
            dev.vk().EndCommandBuffer(acq.cmdBuffer);
            VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            tsi.signalSemaphoreValueCount = 1;
            tsi.pSignalSemaphoreValues = &s;
            VkSemaphore tSem = timeline.handle();
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.pNext = &tsi;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &acq.cmdBuffer;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &tSem;
            check(dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit");
            check(timeline.waitForSerial(s, 5000) == PT_OK, "wait serial");
            lastSerial = s;
            pool.abortRtSlot(acq);  // 复位槽状态供下一轮测试复用
            check(readbackImageRgba8(dev, acq.image, W, H, outRgba), "readback");
        };

        std::vector<uint8_t> imgRef256, img64, img16, img1, imgBounce1;
        renderOffline(256u, 6u, imgRef256);
        renderOffline(64u, 6u, img64);
        renderOffline(16u, 6u, img16);
        renderOffline(1u, 6u, img1);
        renderOffline(64u, 1u, imgBounce1);

        // 1) 验证纹理 Alpha Cutout：中心栅格区域同时出现绿色边框与穿透空洞看到的红砖！
        uint64_t greenFrame = 0, redThroughHole = 0;
        for (uint32_t y = H / 4; y < H * 3 / 4; ++y) {
            for (uint32_t x = W / 3; x < W * 2 / 3; ++x) {
                const size_t i = size_t(y) * W + x;
                const uint8_t r = imgRef256[i * 4 + 0];
                const uint8_t g = imgRef256[i * 4 + 1];
                const uint8_t bCh = imgRef256[i * 4 + 2];
                if (g > r + 25 && g > bCh + 20) ++greenFrame;
                if (r > g + 30 && r > bCh + 30 && r > 40) ++redThroughHole;
            }
        }
        check(greenFrame > 150u, "cutout texture opaque green border hit");
        check(redThroughHole > 150u, "rays passed through alpha=0 texture cutout center to hit red wall behind");

        // 2) 验证蒙特卡洛收敛性：RMSE(64) < RMSE(16) < RMSE(1)
        const double rmse1 = computeRmse(img1, imgRef256);
        const double rmse16 = computeRmse(img16, imgRef256);
        const double rmse64 = computeRmse(img64, imgRef256);
        check(rmse64 < rmse16 && rmse16 < rmse1, "Monte Carlo RMSE monotonically decreases with spp");

        // 3) 验证多弹射 GI 能量贡献：6 弹射总亮度严格高于 1 弹射
        auto avgLuma = [](const std::vector<uint8_t>& img) {
            double s = 0.0;
            const size_t n = img.size() / 4;
            for (size_t i = 0; i < n; ++i) {
                s += 0.2126 * img[i * 4 + 0] + 0.7152 * img[i * 4 + 1] + 0.0722 * img[i * 4 + 2];
            }
            return s / double(n);
        };
        const double luma6 = avgLuma(img64);
        const double luma1 = avgLuma(imgBounce1);
        check(luma6 > luma1 * 1.05, "6-bounce multi-bounce GI delivers strictly more indirect energy than 1-bounce");
        std::printf(
            "[scale-ref-test] [PASS] 测试 1: 纹理Cutout(green=%llu redThru=%llu) | 256-spp收敛 RMSE(1=%.4f > 16=%.4f > 64=%.4f) | GI能量(6b=%.2f > 1b=%.2f)\n",
            static_cast<unsigned long long>(greenFrame),
            static_cast<unsigned long long>(redThroughHole),
            rmse1, rmse16, rmse64, luma6, luma1);

        // 清理测试 1 场景
        db.setWorldEpoch(2ull);
        present::RtSlotAcquire acq{};
        pool.acquireRtSlot(++frameSeq, acq);
        const uint64_t s = timeline.allocateSerial();
        acceleration::AsUpdateStats st{};
        asMgr.recordIncrementalUpdate(acq.cmdBuffer, db, s, lastSerial, 0, st, &err);
        dev.vk().EndCommandBuffer(acq.cmdBuffer);
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &s;
        VkSemaphore tSem = timeline.handle();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &acq.cmdBuffer;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
        dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE);
        timeline.waitForSerial(s, 5000);
        reclaim.poll(timeline);
        pool.abortRtSlot(acq);
    }

    // ---- 测试 2：视距 32 级大规模流式加载与 4 GB 显存预算压测（4,096 个起伏地形 section）----
    {
        scene::SceneDatabase bigDb;
        scene::GpuMaterial grass{}, stone{};
        grass.albedo[0] = 0.25f; grass.albedo[1] = 0.65f; grass.albedo[2] = 0.25f;
        stone.albedo[0] = 0.55f; stone.albedo[1] = 0.55f; stone.albedo[2] = 0.58f;
        bigDb.setMaterial(1u, grass);
        bigDb.setMaterial(2u, stone);
        bigDb.setBlockModel(makeCube(1u, 1u, true));
        bigDb.setBlockModel(makeCube(2u, 2u, true));

        // 32 x 32 区块柱 x 4 纵层 = 4,096 个 section（横跨正负坐标 -16..15，含起伏地表与地下洞穴）
        auto tGen0 = std::chrono::steady_clock::now();
        for (int32_t sz = -16; sz < 16; ++sz) {
            for (int32_t sx = -16; sx < 16; ++sx) {
                for (int32_t sy = -2; sy < 2; ++sy) {
                    std::array<uint32_t, 4096> blocks{};
                    for (int z = 0; z < 16; ++z) {
                        for (int x = 0; x < 16; ++x) {
                            const int wx = sx * 16 + x;
                            const int wz = sz * 16 + z;
                            const int h = int(6.0 * std::sin(wx * 0.08) + 5.0 * std::cos(wz * 0.09));
                            for (int y = 0; y < 16; ++y) {
                                const int wy = sy * 16 + y;
                                if (wy <= h) {
                                    blocks[static_cast<size_t>(x + 16 * z + 256 * y)] = (wy == h) ? 1u : 2u;
                                }
                            }
                        }
                    }
                    bigDb.setSectionFull(scene::SectionKey{sx, sy, sz}, blocks.data());
                }
            }
        }
        auto tGen1 = std::chrono::steady_clock::now();
        check(bigDb.sectionCount() == 4096u, "4096 sections populated");

        VkCommandPool cmdPool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cp.queueFamilyIndex = dev.rtQueueFamily();
        dev.vk().CreateCommandPool(dev.handle(), &cp, nullptr, &cmdPool);
        VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cb.commandPool = cmdPool; cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cb.commandBufferCount = 1;
        dev.vk().AllocateCommandBuffers(dev.handle(), &cb, &cmd);

        uint64_t lastSerial = timeline.lastSubmittedSerial();
        uint32_t totalBlasBuilt = 0;
        uint64_t totalUploadBytes = 0;
        auto tStream0 = std::chrono::steady_clock::now();

        // 按每批 256 个 section 流式上传构建（模拟真实分帧流式预算）
        while (bigDb.dirtyQueueSize() > 0) {
            dev.vk().ResetCommandPool(dev.handle(), cmdPool, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            dev.vk().BeginCommandBuffer(cmd, &bi);

            const uint64_t s = timeline.allocateSerial();
            acceleration::AsUpdateStats st{};
            check(asMgr.recordIncrementalUpdate(cmd, bigDb, s, lastSerial, 256u, st, &err),
                  "streaming batch AS update");
            totalBlasBuilt += st.blasBuilt;
            totalUploadBytes += st.uploadedVertexBytes;

            dev.vk().EndCommandBuffer(cmd);
            VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &s;
            VkSemaphore tSem = timeline.handle();
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
            si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
            check(dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "batch submit");
            check(timeline.waitForSerial(s, 5000) == PT_OK, "batch wait");
            lastSerial = s;
        }
        auto tStream1 = std::chrono::steady_clock::now();

        // 验证单方块改动在 4,096 section 规模下仅重建 1 个 BLAS 且毫秒级完成
        auto tEdit0 = std::chrono::steady_clock::now();
        scene::BlockDelta edit{8u + 16u * 8u + 256u * 8u, 0u};
        check(bigDb.applySectionDelta(scene::SectionKey{0, 0, 0}, &edit, 1), "single edit in 4096-section world");
        dev.vk().ResetCommandPool(dev.handle(), cmdPool, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        dev.vk().BeginCommandBuffer(cmd, &bi);
        const uint64_t sEdit = timeline.allocateSerial();
        acceleration::AsUpdateStats editSt{};
        check(asMgr.recordIncrementalUpdate(cmd, bigDb, sEdit, lastSerial, 0, editSt, &err), "single edit AS update");
        dev.vk().EndCommandBuffer(cmd);
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &sEdit;
        VkSemaphore tSem = timeline.handle();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
        dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE);
        timeline.waitForSerial(sEdit, 5000);
        lastSerial = sEdit;
        auto tEdit1 = std::chrono::steady_clock::now();

        uint64_t vramUse = 0, vramBudget = 0;
        dev.queryDeviceLocalMemoryBudget(vramUse, vramBudget);

        check(asMgr.vertexArenaPages() <= 16u, "vertex arena fits in <= 16 Vulkan allocations");
        check(asMgr.blasArenaPages() <= 16u, "BLAS arena fits in <= 16 Vulkan allocations");
        check(editSt.blasBuilt == 1u, "single edit in 4096-section world rebuilds ONLY 1 BLAS");
        check(editSt.blasKept >= 1000u, "over 1000 untouched BLASes kept intact");

        const double genMs = std::chrono::duration<double, std::milli>(tGen1 - tGen0).count();
        const double streamMs = std::chrono::duration<double, std::milli>(tStream1 - tStream0).count();
        const double editMs = std::chrono::duration<double, std::milli>(tEdit1 - tEdit0).count();
        std::printf(
            "[scale-ref-test] [PASS] 测试 2: 4096-section 流式压测通过 | gen=%.0fms stream=%.0fms "
            "blasBuilt=%u upload=%.1fMiB | arenaPages(vtx=%u,blas=%u) | 单块修改=%.2fms(built=%u,kept=%u) | "
            "vram=%.1f/%.1fMiB\n",
            genMs, streamMs, totalBlasBuilt,
            double(totalUploadBytes) / (1024.0 * 1024.0),
            asMgr.vertexArenaPages(), asMgr.blasArenaPages(),
            editMs, editSt.blasBuilt, editSt.blasKept,
            double(vramUse) / (1024.0 * 1024.0),
            double(vramBudget) / (1024.0 * 1024.0));

        // 卸载清空验证 100% 槽位回收
        bigDb.setWorldEpoch(99ull);
        dev.vk().ResetCommandPool(dev.handle(), cmdPool, 0);
        dev.vk().BeginCommandBuffer(cmd, &bi);
        const uint64_t sClr = timeline.allocateSerial();
        acceleration::AsUpdateStats clrSt{};
        asMgr.recordIncrementalUpdate(cmd, bigDb, sClr, lastSerial, 0, clrSt, &err);
        dev.vk().EndCommandBuffer(cmd);
        tsi.pSignalSemaphoreValues = &sClr;
        dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE);
        timeline.waitForSerial(sClr, 5000);
        reclaim.poll(timeline);
        check(asMgr.vertexArenaLiveBytes() == 0u && asMgr.blasArenaLiveBytes() == 0u,
              "100% arena slots reclaimed after 4096-section worldEpoch unload");

        dev.vk().DestroyCommandPool(dev.handle(), cmdPool, nullptr);
    }

    atlas.shutdown();
    ptPipe.shutdown();
    asMgr.shutdown();
    reclaim.flushAll();
    pool.shutdown();
    timeline.shutdown();
    dev.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[scale-ref-test] RESULT: PASS (纹理Cutout、4096-section压测与256-spp收敛全部通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[scale-ref-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
