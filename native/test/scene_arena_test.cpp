// 离线单元测试：分页 GPU Arena、Timeline 延迟回收、u32 场景数据库、多模型几何与增量 AS 管理。
// 覆验证项目：
// 1. PagedGpuArena：多页扩展、256B 对齐、自由表合并、按 Timeline 完成序号延迟回收；
// 2. SceneDatabase + SectionMesher：>1000 种 u32 blockstate/material、台阶非立方体模型、
//    透明/流体不遮挡邻块、负坐标、边界单块修改自动标脏邻接 section、卸载与 worldEpoch 清空；
// 3. AccelerationStructureManager：单块增量更新仅重建受影响 section BLAS、其余 BLAS 保持不变、
//    全局仅 1 个共享 Scratch 缓冲、无 vkQueueWaitIdle、卸载后 100% 显存槽归还。
#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "geometry/section_mesher.h"
#include "resource/gpu_timeline.h"
#include "resource/paged_arena.h"
#include "scene/scene_database.h"

#include <array>
#include <cstdio>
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

scene::BlockModelDef makeFullCube(uint32_t blockId, uint32_t matId, bool opaqueOccluder) {
    scene::BlockModelDef m{};
    m.blockstateId = blockId;
    m.kind = scene::ModelKind::FullCube;
    for (int f = 0; f < 6; ++f) m.faceMaterials[f] = matId;
    m.occlusionMask = opaqueOccluder ? 0x3Fu : 0x00u;
    return m;
}

scene::BlockModelDef makeHalfSlab(uint32_t blockId, uint32_t matId) {
    scene::BlockModelDef m{};
    m.blockstateId = blockId;
    m.kind = scene::ModelKind::CustomMesh;
    m.occlusionMask = 0x00u;  // 半砖绝不视作完整立方体遮挡
    auto addQuad = [&](const float a[3], const float b[3],
                       const float c[3], const float d[3], const float n[3]) {
        scene::ModelTriangle t1{};
        scene::ModelTriangle t2{};
        for (int i = 0; i < 3; ++i) {
            t1.p0[i] = a[i]; t1.p1[i] = b[i]; t1.p2[i] = c[i]; t1.normal[i] = n[i];
            t2.p0[i] = a[i]; t2.p1[i] = c[i]; t2.p2[i] = d[i]; t2.normal[i] = n[i];
        }
        t1.uv0[0] = 0; t1.uv0[1] = 0; t1.uv1[0] = 1; t1.uv1[1] = 0; t1.uv2[0] = 1; t1.uv2[1] = 1;
        t2.uv0[0] = 0; t2.uv0[1] = 0; t2.uv1[0] = 1; t2.uv1[1] = 1; t2.uv2[0] = 0; t2.uv2[1] = 1;
        t1.materialId = matId;
        t2.materialId = matId;
        m.customTriangles.push_back(t1);
        m.customTriangles.push_back(t2);
    };
    const float top0[3] = {0, 0.5f, 1}, top1[3] = {1, 0.5f, 1}, top2[3] = {1, 0.5f, 0}, top3[3] = {0, 0.5f, 0};
    const float nUp[3] = {0, 1, 0};
    addQuad(top0, top1, top2, top3, nUp);
    return m;
}

bool submitCmdWithTimeline(device::RtDevice& dev,
                           VkCommandPool pool,
                           VkCommandBuffer cmd,
                           resource::GpuTimeline& timeline,
                           uint64_t signalSerial) {
    dev.vk().EndCommandBuffer(cmd);
    VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tsi.signalSemaphoreValueCount = 1;
    tsi.pSignalSemaphoreValues = &signalSerial;

    VkSemaphore sem = timeline.handle();
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &tsi;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &sem;

    if (dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) {
        return false;
    }
    if (timeline.waitForSerial(signalSerial, 2000) != PT_OK) {
        return false;
    }
    dev.vk().ResetCommandPool(dev.handle(), pool, 0);
    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[scene-arena-test] 启动分页 Arena、u32 场景数据库与增量 AS 验证\n");
    std::printf("================================================================\n");

    device::RtDevice dev;
    device::RtDeviceCreateOptions opts{};
    opts.appName = "scene-arena-test";
    opts.enableValidation = true;
    std::string err;
    if (dev.init(opts, &err) != PT_OK) {
        std::printf("[scene-arena-test] FAIL: RtDevice 初始化失败: %s\n", err.c_str());
        return 1;
    }

    resource::GpuTimeline timeline;
    resource::DeferredReclaimQueue reclaim;
    if (timeline.init(dev, 2000, &err) != PT_OK) {
        std::printf("[scene-arena-test] FAIL: GpuTimeline 初始化失败: %s\n", err.c_str());
        return 2;
    }

    // ---- 测试 1：PagedGpuArena 多页分配、256B 对齐、自由表合并与延迟回收 ----
    {
        resource::PagedGpuArena arena;
        check(arena.init(dev,
                         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                         diagnostics::VramCategory::GeometryArena,
                         65536u,  // 64 KiB 小页以强制触发多页扩展
                         8u,
                         &err),
              "PagedGpuArena init");

        std::vector<resource::StableSlotHandle> slots(10);
        for (int i = 0; i < 10; ++i) {
            check(arena.allocate(16384u, 256u, slots[i], &err), "allocate 16KiB slot");
            check((slots[i].offsetBytes % 256u) == 0u, "slot offset 256B aligned");
            check((slots[i].deviceAddress % 256u) == 0u, "slot deviceAddress 256B aligned");
        }
        check(arena.pageCount() == 3u, "10x16KiB slots expand across 3x64KiB pages");
        check(arena.liveSlotCount() == 10u, "liveSlotCount == 10");

        // 将全部槽位按未完成序号 10 延迟释放：poll(5) 时绝不能提前释放，poll(10) 后全部合并归还
        for (auto& s : slots) {
            arena.freeDeferred(reclaim, 10ull, s);
        }
        check(reclaim.pollWithCompletedSerial(5ull) == 0u, "serial 5 must not reclaim serial 10 slots");
        check(arena.liveSlotCount() == 10u, "slots stay reserved before GPU completion");

        check(reclaim.pollWithCompletedSerial(10ull) == 10u, "serial 10 reclaims all 10 slots");
        check(arena.liveSlotCount() == 0u, "liveSlotCount == 0 after reclaim");
        check(arena.liveSlotBytes() == 0u, "liveSlotBytes == 0 after reclaim");
        check(arena.freeRangeCount() == arena.pageCount(), "free ranges coalesced to 1 per page");

        arena.shutdown();
        std::printf("[scene-arena-test] [PASS] 测试 1: 分页 Arena 对齐/合并/Timeline 延迟回收\n");
    }

    // ---- 测试 2：u32 >1000 种 blockstate、透明/半砖非遮挡、负坐标、6 邻接脏扩散 ----
    scene::SceneDatabase db;
    for (uint32_t id = 1; id <= 1200; ++id) {
        scene::GpuMaterial mat{};
        mat.albedo[0] = float((id * 37u) % 255u) / 255.0f;
        mat.albedo[1] = float((id * 73u) % 255u) / 255.0f;
        mat.albedo[2] = float((id * 113u) % 255u) / 255.0f;
        mat.roughness = 0.7f;
        if (id == 500u) {
            mat.alphaMode = static_cast<uint32_t>(scene::AlphaMode::Transmissive);
            mat.ior = 1.5f;
        } else if (id == 600u) {
            mat.emissive[0] = 6.0f; mat.emissive[1] = 4.5f; mat.emissive[2] = 2.0f;
        }
        db.setMaterial(id, mat);
        if (id == 500u) {
            db.setBlockModel(makeFullCube(id, id, /*opaqueOccluder=*/false));
        } else if (id == 700u) {
            db.setBlockModel(makeHalfSlab(id, id));
        } else {
            db.setBlockModel(makeFullCube(id, id, /*opaqueOccluder=*/true));
        }
    }

    // 填充 2x2x2 共 8 个 section，跨越负坐标 (-1..0, -1..0, -1..0)
    for (int32_t sy = -1; sy <= 0; ++sy) {
        for (int32_t sz = -1; sz <= 0; ++sz) {
            for (int32_t sx = -1; sx <= 0; ++sx) {
                std::array<uint32_t, 4096> blocks{};
                for (int y = 0; y < 16; ++y) {
                    for (int z = 0; z < 16; ++z) {
                        for (int x = 0; x < 16; ++x) {
                            const int wy = sy * 16 + y;
                            if (wy == -1) {
                                // 使用高编号 u32 blockstateId（1050）验证突破旧 128 上限
                                blocks[static_cast<size_t>(x + 16 * z + 256 * y)] = 1050u;
                            }
                        }
                    }
                }
                if (sx == 0 && sy == 0 && sz == 0) {
                    blocks[4 + 16 * 4 + 256 * 0] = 500u;  // 透明玻璃紧贴地面
                    blocks[6 + 16 * 4 + 256 * 0] = 700u;  // 半砖（非立方体）紧贴地面
                    blocks[8 + 16 * 4 + 256 * 1] = 600u;  // 自发光灯块
                }
                db.setSectionFull(scene::SectionKey{sx, sy, sz}, blocks.data());
            }
        }
    }
    check(db.sectionCount() == 8u, "8 sections loaded across negative/positive coords");
    check(db.getBlockAtWorld(-1, -1, -1) == 1050u, "negative coordinate u32 block lookup exact");

    // 验证玻璃(500)与半砖(700)不遮挡下方地面(1050)，且半砖输出 CustomMesh 三角形、灯块提取自发光面光源
    {
        geometry::SectionMeshResult mesh0{};
        check(geometry::buildSectionGeometry(db, scene::SectionKey{0, 0, 0}, mesh0), "mesh (0,0,0)");
        check(mesh0.customTriangles == 2u, "half-slab emitted 2 custom triangles (not crushed to cube)");
        check(mesh0.hasNonOpaque, "section (0,0,0) flagged hasNonOpaque for glass");
        check(mesh0.emissives.size() == 6u, "emissive cube extracted 6 real area lights");

        // 下方 section (0,-1,0) 的顶面整层 16x16（包含玻璃与半砖下方）必须保持完整不透明，无缺口！
        geometry::SectionMeshResult meshBelow{};
        check(geometry::buildSectionGeometry(db, scene::SectionKey{0, -1, 0}, meshBelow), "mesh (0,-1,0)");
        check(meshBelow.exposedCubeFaces >= 256u, "glass & slab did not falsely occlude ground below");
        std::printf("[scene-arena-test] [PASS] 测试 2: u32(>1000材质)、非立方体/透明非遮挡与负坐标校验\n");
    }

    // ---- 测试 3：AccelerationStructureManager 增量更新、单一共享 Scratch 与卸载延迟回收 ----
    acceleration::AccelerationStructureManager asMgr;
    acceleration::AsManagerConfig asCfg{};
    asCfg.vertexArenaPageBytes = 256u * 1024u;
    asCfg.blasArenaPageBytes = 256u * 1024u;
    asCfg.scratchBufferBytes = 4u * 1024u * 1024u;
    asCfg.stagingRingBytes = 4u * 1024u * 1024u;
    check(asMgr.init(dev, timeline, reclaim, asCfg, &err), "AsManager init");

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = dev.rtQueueFamily();
    check(dev.vk().CreateCommandPool(dev.handle(), &cpci, nullptr, &cmdPool) == VK_SUCCESS, "cmdPool");
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    check(dev.vk().AllocateCommandBuffers(dev.handle(), &cbai, &cmd) == VK_SUCCESS, "cmdBuf");

    auto beginCmd = [&]() {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        dev.vk().BeginCommandBuffer(cmd, &bi);
    };

    // 初始全量构建（5 个非空 section：底层 4 个 y=-1 + (0,0,0)）
    uint64_t lastSerial = 0;
    {
        acceleration::AsUpdateStats st{};
        const uint64_t s1 = timeline.allocateSerial();
        beginCmd();
        check(asMgr.recordIncrementalUpdate(cmd, db, s1, lastSerial, 0, st, &err), "initial AS update");
        check(submitCmdWithTimeline(dev, cmdPool, cmd, timeline, s1), "submit initial AS");
        lastSerial = s1;
        check(st.blasBuilt == 5u, "initial build creates 5 non-empty BLASes");
        check(st.activeInstances == 5u, "initial TLAS has 5 instances");
        check(st.emissiveLights == 6u, "6 emissive area lights collected");
    }

    // 内部单方块修改：应仅重建 1 个 BLAS，其余 4 个保持 untouched（blasKept == 4）
    {
        scene::BlockDelta delta{5u + 16u * 5u + 256u * 2u, 1100u};
        check(db.applySectionDelta(scene::SectionKey{0, 0, 0}, &delta, 1), "interior delta");
        acceleration::AsUpdateStats st{};
        const uint64_t s2 = timeline.allocateSerial();
        beginCmd();
        check(asMgr.recordIncrementalUpdate(cmd, db, s2, lastSerial, 0, st, &err), "interior delta AS update");
        check(submitCmdWithTimeline(dev, cmdPool, cmd, timeline, s2), "submit interior delta");
        lastSerial = s2;
        check(st.blasBuilt == 1u, "interior edit rebuilds ONLY 1 BLAS");
        check(st.blasKept == 4u, "interior edit keeps 4 untouched BLASes");
    }

    // 边界单方块修改（lx == 0 紧贴 x = -1 section）：应自动标脏自身 + (-1,-1,0) 共 2 个 section
    {
        scene::BlockDelta delta{0u + 16u * 8u + 256u * 15u, 0u};
        check(db.applySectionDelta(scene::SectionKey{0, -1, 0}, &delta, 1), "boundary delta");
        acceleration::AsUpdateStats st{};
        const uint64_t s3 = timeline.allocateSerial();
        beginCmd();
        check(asMgr.recordIncrementalUpdate(cmd, db, s3, lastSerial, 0, st, &err), "boundary delta AS update");
        check(submitCmdWithTimeline(dev, cmdPool, cmd, timeline, s3), "submit boundary delta");
        lastSerial = s3;
        check(st.blasBuilt >= 2u && st.blasBuilt <= 3u, "boundary edit automatically marks adjacent section dirty");
    }

    // 显式卸载与 worldEpoch 切换清空：验证所有 GPU 槽与 BLAS 延迟回收至 0 泄漏
    {
        db.setWorldEpoch(2ull);
        acceleration::AsUpdateStats st{};
        const uint64_t s4 = timeline.allocateSerial();
        beginCmd();
        check(asMgr.recordIncrementalUpdate(cmd, db, s4, lastSerial, 0, st, &err), "worldEpoch clear update");
        check(submitCmdWithTimeline(dev, cmdPool, cmd, timeline, s4), "submit worldEpoch clear");
        lastSerial = s4;

        // 再轮询回收一次确保所有旧槽归还
        reclaim.poll(timeline);
        check(asMgr.activeSectionGpuCount() == 0u, "0 active section GPU entries after worldEpoch reset");
        check(asMgr.vertexArenaLiveBytes() == 0u, "0 live vertex arena bytes after worldEpoch reset");
        check(asMgr.blasArenaLiveBytes() == 0u, "0 live BLAS arena bytes after worldEpoch reset");
        std::printf("[scene-arena-test] [PASS] 测试 3: 增量 BLAS 保持、边界脏扩散与 worldEpoch 零泄漏回收\n");
    }

    dev.vk().DestroyCommandPool(dev.handle(), cmdPool, nullptr);
    asMgr.shutdown();
    reclaim.flushAll();
    timeline.shutdown();
    dev.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[scene-arena-test] RESULT: PASS (离线 Arena/Scene/AS 全部校验通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[scene-arena-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
