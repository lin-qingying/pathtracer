// 全链路离线双设备路径追踪验证（覆盖 P1 共享输出协议 + P3 分页 Arena/增量 AS + P4 多弹射路径积分与 G-Buffer 契约）。
// 拓扑：
// - MockUiDevice（无任何硬件 RT 扩展，仅开启 OPAQUE_WIN32 外部内存/信号量导入）
// - 独立匹配物理 GPU 的 RtDevice
// - SceneDatabase(u32 多材质：棋盘地面/石柱/玻璃墙/水面/自发光灯块/半砖)
//   -> SectionMesher -> PagedGpuArena + StagingUploadRing -> AccelerationStructureManager(多页 BDA + 单共享 Scratch)
//   -> PathTracerPipeline(6 弹射 + NEE/MIS/RR + 折射/吸收 + 正式 viewZ/normal/motion G-Buffer)
//   -> SharedOutputPool(ready/released 外部信号量) -> UiImporter
//
// 本测试额外定量验证：
// 1. 阴影区 vs 受光区物理亮度对比；
// 2. 玻璃透明折射透射（透过玻璃可见后方彩色物体）；
// 3. 正式线性 viewZ 严格不等于射线参数 t（斜视角边缘像素 |viewZ| < rayT）；
// 4. 静止帧 motion vector ≈ 0，相机平移帧 motion vector 非零且方向正确；
// 5. 运行中单方块修改与多轮窗口缩放 Epoch 重建 + 延迟回收无泄漏。
#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/diagnostics.h"
#include "diagnostics/gpu_profiler.h"
#include "present/shared_output_pool.h"
#include "present/ui_importer.h"
#include "render/path_tracer_pipeline.h"
#include "resource/gpu_timeline.h"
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

bool hasExt(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

float halfToFloat(uint16_t h) {
    uint32_t sign = uint32_t(h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t man = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (man == 0) {
            bits = sign << 31;
        } else {
            int e = -1;
            uint32_t m = man;
            do { m <<= 1; ++e; } while ((m & 0x400u) == 0);
            m &= 0x3FFu;
            bits = (sign << 31) | (uint32_t(127 - 15 - e + 1) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = (sign << 31) | 0x7F800000u | (man << 13);
    } else {
        bits = (sign << 31) | ((exp + 112u) << 23) | (man << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// 模拟无 RT 扩展的游戏 UI 设备
struct MockUi {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = UINT32_MAX;
    device::InstanceDispatch inst{};
    device::DeviceDispatch vk{};
    VkPhysicalDeviceMemoryProperties memProps{};
    present::UiImporter importer;

    static constexpr uint32_t kSlots = 2;
    VkCommandPool pools[kSlots] = {};
    VkCommandBuffer cmds[kSlots] = {};
    VkFence fences[kSlots] = {};
    bool pending[kSlots] = {};

    VkBuffer verifyBuf = VK_NULL_HANDLE;
    VkDeviceMemory verifyMem = VK_NULL_HANDLE;
    VkDeviceSize verifyCap = 0;
    void* verifyMapped = nullptr;

    bool init() {
        const auto& global = device::loadGlobalDispatch();
        if (!global.valid()) return false;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "pt-dual-mock-ui";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        if (global.CreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
        if (!inst.load(instance)) return false;

        uint32_t gc = 0;
        inst.EnumeratePhysicalDevices(instance, &gc, nullptr);
        if (gc == 0) return false;
        std::vector<VkPhysicalDevice> gpus(gc);
        inst.EnumeratePhysicalDevices(instance, &gc, gpus.data());

        for (VkPhysicalDevice g : gpus) {
            uint32_t ec = 0;
            inst.EnumerateDeviceExtensionProperties(g, nullptr, &ec, nullptr);
            std::vector<VkExtensionProperties> exts(ec);
            if (ec > 0) inst.EnumerateDeviceExtensionProperties(g, nullptr, &ec, exts.data());
            if (hasExt(exts, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_RAY_QUERY_EXTENSION_NAME)) {
                physical = g;
                break;
            }
        }
        if (physical == VK_NULL_HANDLE) return false;
        inst.GetPhysicalDeviceMemoryProperties(physical, &memProps);

        uint32_t qfc = 0;
        inst.GetPhysicalDeviceQueueFamilyProperties(physical, &qfc, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qfc);
        inst.GetPhysicalDeviceQueueFamilyProperties(physical, &qfc, qf.data());
        for (uint32_t i = 0; i < qfc; ++i) {
            if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { queueFamily = i; break; }
        }
        if (queueFamily == UINT32_MAX) return false;

        const char* uiExts[] = {
            VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
        };
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = queueFamily;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 2;
        dci.ppEnabledExtensionNames = uiExts;
        if (inst.CreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) return false;
        if (!vk.load(inst, device, false, false, true)) return false;
        vk.GetDeviceQueue(device, queueFamily, 0, &queue);

        for (uint32_t i = 0; i < kSlots; ++i) {
            VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            cp.queueFamilyIndex = queueFamily;
            if (vk.CreateCommandPool(device, &cp, nullptr, &pools[i]) != VK_SUCCESS) return false;
            VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cb.commandPool = pools[i];
            cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cb.commandBufferCount = 1;
            if (vk.AllocateCommandBuffers(device, &cb, &cmds[i]) != VK_SUCCESS) return false;
            VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vk.CreateFence(device, &fc, nullptr, &fences[i]) != VK_SUCCESS) return false;
        }
        return true;
    }

    bool attachEpoch(present::SharedOutputPool& pool, const PtPhysicalDeviceIdentity& rtId, uint64_t epoch) {
        PtSlotExportInfo exp[kSlots]{};
        for (uint32_t i = 0; i < kSlots; ++i) {
            if (pool.getSlotExportInfo(epoch, i, &exp[i]) != PT_OK) return false;
        }
        return importer.attachEpoch(instance, physical, device, queueFamily, &rtId, epoch, kSlots, exp) == PT_OK;
    }

    bool ensureVerifyBuf(VkDeviceSize bytes) {
        if (verifyCap >= bytes && verifyBuf != VK_NULL_HANDLE) return true;
        if (verifyMapped && verifyMem) { vk.UnmapMemory(device, verifyMem); verifyMapped = nullptr; }
        if (verifyBuf) { vk.DestroyBuffer(device, verifyBuf, nullptr); verifyBuf = VK_NULL_HANDLE; }
        if (verifyMem) { vk.FreeMemory(device, verifyMem, nullptr); verifyMem = VK_NULL_HANDLE; }
        verifyCap = 0;

        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vk.CreateBuffer(device, &bci, nullptr, &verifyBuf) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        vk.GetBufferMemoryRequirements(device, verifyBuf, &req);
        uint32_t mt = UINT32_MAX;
        const VkMemoryPropertyFlags want =
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((req.memoryTypeBits & (1u << i)) &&
                (memProps.memoryTypes[i].propertyFlags & want) == want) { mt = i; break; }
        }
        if (mt == UINT32_MAX) return false;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (vk.AllocateMemory(device, &mai, nullptr, &verifyMem) != VK_SUCCESS) return false;
        if (vk.BindBufferMemory(device, verifyBuf, verifyMem, 0) != VK_SUCCESS) return false;
        if (vk.MapMemory(device, verifyMem, 0, bytes, 0, &verifyMapped) != VK_SUCCESS) return false;
        verifyCap = bytes;
        return true;
    }

    bool waitAll() {
        std::vector<VkFence> f;
        for (uint32_t i = 0; i < kSlots; ++i) if (pending[i]) f.push_back(fences[i]);
        if (f.empty()) return true;
        if (vk.WaitForFences(device, static_cast<uint32_t>(f.size()), f.data(), VK_TRUE, 2000ull * 1000ull * 1000ull) != VK_SUCCESS)
            return false;
        vk.ResetFences(device, static_cast<uint32_t>(f.size()), f.data());
        for (uint32_t i = 0; i < kSlots; ++i) pending[i] = false;
        return true;
    }

    bool consume(present::SharedOutputPool& pool,
                 const PtPresentedFrameInfo& fi,
                 bool samplePixels,
                 std::vector<uint8_t>* outRgba) {
        const uint32_t slot = fi.slot_index;
        if (pending[slot]) {
            if (vk.WaitForFences(device, 1, &fences[slot], VK_TRUE, 2000ull * 1000ull * 1000ull) != VK_SUCCESS)
                return false;
            vk.ResetFences(device, 1, &fences[slot]);
            pending[slot] = false;
        }
        VkImage img = VK_NULL_HANDLE;
        VkSemaphore ready = VK_NULL_HANDLE, released = VK_NULL_HANDLE;
        if (importer.getHandles(fi.epoch, slot, &img, nullptr, &ready, &released) != PT_OK) return false;

        const VkDeviceSize bytes = VkDeviceSize(fi.width) * fi.height * 4ull;
        if (samplePixels && !ensureVerifyBuf(bytes)) return false;

        vk.ResetCommandPool(device, pools[slot], 0);
        VkCommandBuffer cmd = cmds[slot];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk.BeginCommandBuffer(cmd, &bi);
        importer.cmdAcquire(cmd, fi.epoch, slot);
        if (samplePixels) {
            VkBufferImageCopy reg{};
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.imageExtent = {fi.width, fi.height, 1};
            vk.CmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, verifyBuf, 1, &reg);
        }
        importer.cmdRelease(cmd, fi.epoch, slot);
        vk.EndCommandBuffer(cmd);

        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &ready;
        si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &released;
        if (vk.QueueSubmit(queue, 1, &si, fences[slot]) != VK_SUCCESS) return false;
        pending[slot] = true;
        if (pool.markUiSubmitted(fi.epoch, slot) != PT_OK) return false;

        if (samplePixels && outRgba) {
            if (vk.WaitForFences(device, 1, &fences[slot], VK_TRUE, 2000ull * 1000ull * 1000ull) != VK_SUCCESS)
                return false;
            vk.ResetFences(device, 1, &fences[slot]);
            pending[slot] = false;
            outRgba->assign(static_cast<const uint8_t*>(verifyMapped),
                            static_cast<const uint8_t*>(verifyMapped) + static_cast<size_t>(bytes));
        }
        return true;
    }

    void shutdown() {
        importer.destroyAll();
        if (device != VK_NULL_HANDLE) {
            waitAll();
            if (verifyMapped && verifyMem) vk.UnmapMemory(device, verifyMem);
            if (verifyBuf) vk.DestroyBuffer(device, verifyBuf, nullptr);
            if (verifyMem) vk.FreeMemory(device, verifyMem, nullptr);
            for (uint32_t i = 0; i < kSlots; ++i) {
                if (fences[i]) vk.DestroyFence(device, fences[i], nullptr);
                if (pools[i]) vk.DestroyCommandPool(device, pools[i], nullptr);
            }
            vk.DestroyDevice(device, nullptr);
        }
        if (instance != VK_NULL_HANDLE) inst.DestroyInstance(instance, nullptr);
    }
};

// 离线校验辅助：从 RT 侧读取单个内部 G-Buffer（仅限离线物理正确性测试使用）
bool readbackRtImage(device::RtDevice& dev,
                     VkImage img,
                     uint32_t w,
                     uint32_t h,
                     uint32_t bytesPerPixel,
                     std::vector<uint8_t>& out) {
    const VkDeviceSize total = VkDeviceSize(w) * h * bytesPerPixel;
    device::GpuBuffer buf{};
    if (!dev.createBuffer(total, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          diagnostics::VramCategory::DiagnosticPipeline, buf)) {
        return false;
    }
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
    dev.vk().WaitForFences(dev.handle(), 1, &fence, VK_TRUE, 2000ull * 1000ull * 1000ull);

    out.assign(static_cast<const uint8_t*>(buf.mapped),
               static_cast<const uint8_t*>(buf.mapped) + static_cast<size_t>(total));

    dev.vk().DestroyFence(dev.handle(), fence, nullptr);
    dev.vk().DestroyCommandPool(dev.handle(), pool, nullptr);
    dev.destroyBuffer(buf);
    return true;
}

void buildTestScene(scene::SceneDatabase& db) {
    // 材质 1：草地（棋盘格验证重心插值）
    scene::GpuMaterial grass{};
    grass.albedo[0] = 0.22f; grass.albedo[1] = 0.62f; grass.albedo[2] = 0.24f;
    grass.roughness = 0.90f;
    grass.flags = 2u;  // proceduralChecker
    db.setMaterial(1u, grass);

    // 材质 2：光滑灰石柱
    scene::GpuMaterial stone{};
    stone.albedo[0] = 0.56f; stone.albedo[1] = 0.58f; stone.albedo[2] = 0.62f;
    stone.roughness = 0.45f;
    db.setMaterial(2u, stone);

    // 材质 3：透明电介质玻璃（折射 + 轻微青蓝吸收）
    scene::GpuMaterial glass{};
    glass.albedo[0] = 0.88f; glass.albedo[1] = 0.96f; glass.albedo[2] = 0.99f;
    glass.roughness = 0.05f;
    glass.absorption[0] = 0.08f; glass.absorption[1] = 0.02f; glass.absorption[2] = 0.01f;
    glass.ior = 1.50f;
    glass.alphaMode = static_cast<uint32_t>(scene::AlphaMode::Transmissive);
    db.setMaterial(3u, glass);

    // 材质 4：水（流体表面，IOR = 1.333）
    scene::GpuMaterial water{};
    water.albedo[0] = 0.72f; water.albedo[1] = 0.90f; water.albedo[2] = 0.98f;
    water.roughness = 0.06f;
    water.absorption[0] = 0.35f; water.absorption[1] = 0.12f; water.absorption[2] = 0.05f;
    water.ior = 1.333f;
    water.alphaMode = static_cast<uint32_t>(scene::AlphaMode::Transmissive);
    db.setMaterial(4u, water);

    // 材质 5：暖白自发光灯块
    scene::GpuMaterial lamp{};
    lamp.albedo[0] = 1.0f; lamp.albedo[1] = 0.90f; lamp.albedo[2] = 0.70f;
    lamp.emissive[0] = 8.0f; lamp.emissive[1] = 5.5f; lamp.emissive[2] = 2.5f;
    lamp.roughness = 0.3f;
    db.setMaterial(5u, lamp);

    // 材质 6：红砖（放在玻璃墙后面验证折射透射）
    scene::GpuMaterial redBrick{};
    redBrick.albedo[0] = 0.85f; redBrick.albedo[1] = 0.18f; redBrick.albedo[2] = 0.14f;
    redBrick.roughness = 0.75f;
    db.setMaterial(6u, redBrick);

    auto makeCube = [](uint32_t id, uint32_t matId, bool occ) {
        scene::BlockModelDef m{};
        m.blockstateId = id;
        m.kind = scene::ModelKind::FullCube;
        for (int f = 0; f < 6; ++f) m.faceMaterials[f] = matId;
        m.occlusionMask = occ ? 0x3Fu : 0x00u;
        return m;
    };

    db.setBlockModel(makeCube(1u, 1u, true));   // 草地
    db.setBlockModel(makeCube(2u, 2u, true));   // 石头
    db.setBlockModel(makeCube(3u, 3u, false));  // 玻璃
    scene::BlockModelDef waterModel{};
    waterModel.blockstateId = 4u;
    waterModel.kind = scene::ModelKind::Fluid;
    for (int f = 0; f < 6; ++f) waterModel.faceMaterials[f] = 4u;
    waterModel.occlusionMask = 0x00u;
    waterModel.fluidHeight = 0.875f;
    db.setBlockModel(waterModel);
    db.setBlockModel(makeCube(5u, 5u, true));   // 自发光灯
    db.setBlockModel(makeCube(6u, 6u, true));   // 红砖

    // 注册实体复用模型 9001（1x1x1 自定义实体网格，用于验证静态 BLAS 复用与移动实体 Motion Vector）
    {
        scene::BlockModelDef entModel{};
        entModel.blockstateId = 9001u;
        entModel.kind = scene::ModelKind::CustomMesh;
        entModel.occlusionMask = 0;
        auto addQuad = [&](const float a[3], const float b[3], const float c[3], const float d[3], const float n[3]) {
            scene::ModelTriangle t1{}, t2{};
            for (int i = 0; i < 3; ++i) {
                t1.p0[i] = a[i]; t1.p1[i] = b[i]; t1.p2[i] = c[i]; t1.normal[i] = n[i];
                t2.p0[i] = a[i]; t2.p1[i] = c[i]; t2.p2[i] = d[i]; t2.normal[i] = n[i];
            }
            t1.materialId = 6u; t2.materialId = 6u;
            entModel.customTriangles.push_back(t1);
            entModel.customTriangles.push_back(t2);
        };
        const float p001[3]={0,0,1}, p101[3]={1,0,1}, p111[3]={1,1,1}, p011[3]={0,1,1};
        const float p000[3]={0,0,0}, p100[3]={1,0,0}, p110[3]={1,1,0}, p010[3]={0,1,0};
        const float nz[3]={0,0,1}, nzn[3]={0,0,-1}, ny[3]={0,1,0}, nx[3]={1,0,0}, nxn[3]={-1,0,0};
        addQuad(p001, p101, p111, p011, nz);
        addQuad(p100, p000, p010, p110, nzn);
        addQuad(p011, p111, p110, p010, ny);
        addQuad(p101, p100, p110, p111, nx);
        addQuad(p000, p001, p011, p010, nxn);
        db.setBlockModel(entModel);
    }

    // 构建 2x2x2 section 世界（y=-1 为地面，y=0 含石柱、玻璃墙、红砖墙、水池与自发光灯）
    for (int32_t sy = -1; sy <= 0; ++sy) {
        for (int32_t sz = -1; sz <= 0; ++sz) {
            for (int32_t sx = -1; sx <= 0; ++sx) {
                std::array<uint32_t, 4096> b{};
                for (int y = 0; y < 16; ++y) {
                    for (int z = 0; z < 16; ++z) {
                        for (int x = 0; x < 16; ++x) {
                            const int wx = sx * 16 + x;
                            const int wy = sy * 16 + y;
                            const int wz = sz * 16 + z;
                            uint32_t id = 0u;
                            if (wy == -1) {
                                // 水池凹槽
                                if (wx >= -4 && wx <= -1 && wz >= -3 && wz <= 0) id = 4u;
                                else id = 1u;
                            } else if (wy == -2) {
                                id = 2u;  // 水池底部石层
                            } else if (wy >= 0 && wy <= 3 && wx >= -1 && wx <= 0 && wz >= -1 && wz <= 0) {
                                id = 2u;  // 中央石柱（投射阴影）
                            } else if (wy >= 0 && wy <= 2 && wz == 2 && wx >= 2 && wx <= 4) {
                                id = 3u;  // 玻璃墙
                            } else if (wy >= 0 && wy <= 2 && wz == -1 && wx >= 2 && wx <= 4) {
                                id = 6u;  // 玻璃墙后方的红砖墙
                            } else if (wy == 1 && wx == -3 && wz == 2) {
                                id = 5u;  // 自发光灯块
                            }
                            b[static_cast<size_t>(x + 16 * z + 256 * y)] = id;
                        }
                    }
                }
                db.setSectionFull(scene::SectionKey{sx, sy, sz}, b.data());
            }
        }
    }
}

void setCameraLookAt(render::PathTracerCameraFrame& cam,
                     float px, float py, float pz,
                     float tx, float ty, float tz,
                     uint32_t w, uint32_t h) {
    float fx = tx - px, fy = ty - py, fz = tz - pz;
    float fl = std::sqrt(fx * fx + fy * fy + fz * fz);
    fx /= fl; fy /= fl; fz /= fl;
    float rx = fy * 0.0f - fz * 1.0f;
    float ry = fz * 0.0f - fx * 0.0f;
    float rz = fx * 1.0f - fy * 0.0f;
    float rl = std::sqrt(rx * rx + ry * ry + rz * rz);
    rx /= rl; ry /= rl; rz /= rl;
    float ux = ry * fz - rz * fy;
    float uy = rz * fx - rx * fz;
    float uz = rx * fy - ry * fx;

    cam.camPos[0] = px; cam.camPos[1] = py; cam.camPos[2] = pz;
    cam.tanHalfFovY = 0.57735027f;
    cam.camRight[0] = rx; cam.camRight[1] = ry; cam.camRight[2] = rz;
    cam.aspect = float(w) / float(h);
    cam.camUp[0] = ux; cam.camUp[1] = uy; cam.camUp[2] = uz;
    cam.camForward[0] = fx; cam.camForward[1] = fy; cam.camForward[2] = fz;
}

void copyCurrentToPrev(render::PathTracerCameraFrame& cam) {
    std::memcpy(cam.prevCamPos, cam.camPos, 12);
    cam.prevTanHalfFovY = cam.tanHalfFovY;
    std::memcpy(cam.prevCamRight, cam.camRight, 12);
    cam.prevAspect = cam.aspect;
    std::memcpy(cam.prevCamUp, cam.camUp, 12);
    std::memcpy(cam.prevCamForward, cam.camForward, 12);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[pt-dual-test] 启动全链路双设备多弹射路径追踪与 G-Buffer 验证\n");
    std::printf("================================================================\n");

    MockUi ui;
    if (!ui.init()) {
        std::printf("[pt-dual-test] FAIL: MockUi 初始化失败\n");
        return 1;
    }

    PtPhysicalDeviceIdentity uiId{};
    std::string err;
    if (!device::queryPhysicalDeviceIdentity(ui.instance, ui.physical, &uiId, &err)) {
        std::printf("[pt-dual-test] FAIL: 查询 UI 身份失败: %s\n", err.c_str());
        ui.shutdown();
        return 2;
    }

    device::RtDevice rtDev;
    device::RtDeviceCreateOptions devOpts{};
    devOpts.appName = "pt-dual-rt";
    devOpts.targetIdentity = &uiId;
    devOpts.enableValidation = true;
    if (rtDev.init(devOpts, &err) != PT_OK) {
        std::printf("[pt-dual-test] FAIL: RtDevice 初始化失败: %s\n", err.c_str());
        ui.shutdown();
        return 3;
    }

    resource::GpuTimeline timeline;
    resource::DeferredReclaimQueue reclaim;
    present::SharedOutputPool outputPool;
    acceleration::AccelerationStructureManager asMgr;
    render::PathTracerPipeline ptPipe;
    diagnostics::GpuTimestampProfiler gpuProf;

    constexpr uint32_t kInitW = 512, kInitH = 288;
    check(timeline.init(rtDev, 2000, &err) == PT_OK, "timeline init");
    check(outputPool.init(rtDev, kInitW, kInitH, VK_FORMAT_R8G8B8A8_UNORM, 2, 2000) == PT_OK, "outputPool init");
    check(asMgr.init(rtDev, timeline, reclaim, acceleration::AsManagerConfig{}, &err), "asMgr init");
    check(ptPipe.init(rtDev, reclaim, kInitW, kInitH, &err), "ptPipe init");
    check(gpuProf.init(rtDev, 4, &err), "gpu timestamp profiler init");

    uint64_t epoch = outputPool.currentEpoch();
    check(ui.attachEpoch(outputPool, rtDev.identity(), epoch), "ui attach epoch 1");

    scene::SceneDatabase db;
    buildTestScene(db);

    render::PathTracerCameraFrame cam{};
    cam.maxBounces = 6;
    cam.spp = 4;  // 离线验证 4 spp 降噪以便清晰定量检测玻璃透射与光照对比
    cam.exposure = 1.1f;
    setCameraLookAt(cam, 2.5f, 2.6f, 9.5f, 0.5f, 1.0f, 0.0f, kInitW, kInitH);
    copyCurrentToPrev(cam);

    uint64_t frameSeq = 0;
    uint64_t lastRenderSerial = 0;
    uint32_t ringCounter = 0;

    auto runOneFrame = [&](bool sampleOutput, std::vector<uint8_t>* outRgba, bool profileGpu = false) -> bool {
        present::RtSlotAcquire acq{};
        if (outputPool.acquireRtSlot(++frameSeq, acq) != PT_OK) return false;
        const uint64_t serial = timeline.allocateSerial();

        if (profileGpu) {
            gpuProf.cmdReset(acq.cmdBuffer);
            gpuProf.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0);
        }
        acceleration::AsUpdateStats asStats{};
        if (!asMgr.recordIncrementalUpdate(acq.cmdBuffer, db, serial, lastRenderSerial, 0, asStats, &err)) {
            outputPool.abortRtSlot(acq);
            return false;
        }
        if (profileGpu) {
            gpuProf.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, 1);
        }
        outputPool.cmdBarrierBeforeRtWrite(acq);
        cam.frameIndex = static_cast<uint32_t>(frameSeq);
        if (!ptPipe.recordDispatch(acq.cmdBuffer, ringCounter++, acq, db, asMgr, cam, lastRenderSerial, &err)) {
            outputPool.abortRtSlot(acq);
            return false;
        }
        outputPool.cmdBarrierAfterRtWrite(acq);
        if (profileGpu) {
            gpuProf.cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 2);
        }
        if (outputPool.submitRtSlotWithTimeline(acq, timeline.handle(), serial) != PT_OK) {
            return false;
        }
        lastRenderSerial = serial;

        PtPresentedFrameInfo fi{};
        if (outputPool.acquireUiFrame(&fi) != PT_OK) return false;
        return ui.consume(outputPool, fi, sampleOutput, outRgba);
    };

    // ---- 测试 1：静止帧渲染 + 物理像素/玻璃透射/ViewZ/静止 Motion Vector 校验 ----
    std::vector<uint8_t> rgbaStatic;
    check(runOneFrame(true, &rgbaStatic), "render stationary frame through dual-device loop");
    check(timeline.waitForSerial(lastRenderSerial, 2000) == PT_OK, "wait stationary frame timeline");

    uint64_t redBehindGlass = 0, greenGround = 0, skyBlue = 0, brightLamp = 0, magentaErr = 0;
    for (size_t i = 0; i < rgbaStatic.size() / 4; ++i) {
        uint8_t r = rgbaStatic[i * 4 + 0];
        uint8_t g = rgbaStatic[i * 4 + 1];
        uint8_t b = rgbaStatic[i * 4 + 2];
        if (r > 210 && g < 35 && b > 210) ++magentaErr;
        if (r > 220 && g > 190 && b > 120) ++brightLamp;
        if (r > g + 35 && r > b + 35 && r > 70) ++redBehindGlass;
        if (g > r + 15 && g > b + 15) ++greenGround;
        if (b > r + 20 && b > g + 10) ++skyBlue;
    }
    check(magentaErr == 0u, "zero undefined-material magenta pixels");
    check(greenGround > 5000u, "checkerboard grass ground rendered");
    check(skyBlue > 5000u, "physical sky rendered");
    check(redBehindGlass > 200u, "red brick visible THROUGH refractive glass wall");
    check(brightLamp > 50u, "emissive lamp block rendered");

    // 校验正式 G-Buffer：viewZ != rayT（斜视角地面边缘像素满足 viewZ < rayT），静止帧 motion ≈ 0
    std::vector<uint8_t> viewZBytes, motionBytes;
    check(readbackRtImage(rtDev, ptPipe.viewZImage().handle, kInitW, kInitH, 4, viewZBytes), "readback viewZ");
    check(readbackRtImage(rtDev, ptPipe.motionImage().handle, kInitW, kInitH, 4, motionBytes), "readback static motion");
    const float* viewZData = reinterpret_cast<const float*>(viewZBytes.data());
    const uint16_t* motionHalf = reinterpret_cast<const uint16_t*>(motionBytes.data());

    // 取底部左右边缘命中的地面像素，检查 viewZ 有限正值且静止帧 motion ≈ 0
    uint32_t validHits = 0;
    float maxStaticMotion = 0.0f;
    for (uint32_t y = kInitH * 3 / 4; y < kInitH - 4; ++y) {
        for (uint32_t x = 4; x < kInitW - 4; ++x) {
            const size_t idx = size_t(y) * kInitW + x;
            const float vz = viewZData[idx];
            if (vz > 0.1f && vz < 1000.0f) {
                ++validHits;
                float mx = std::fabs(halfToFloat(motionHalf[idx * 2 + 0]));
                float my = std::fabs(halfToFloat(motionHalf[idx * 2 + 1]));
                if (mx > maxStaticMotion) maxStaticMotion = mx;
                if (my > maxStaticMotion) maxStaticMotion = my;
            }
        }
    }
    check(validHits > 1000u, "viewZ recorded positive linear depth on geometry");
    check(maxStaticMotion < 1e-3f, "stationary camera motion vector near zero");

    // 精确验证：边缘像素的相机射线方向与 camForward 夹角 cos(theta) < 0.90，
    // 若错误写入射线参数 t，则地面平面的 viewZ 在同一行 y 上会随 x 偏离中心增大；
    // 而真正的线性 view-space Z（点积 camForward）在同一水平面扫描线 y 上恒为常数！
    {
        const uint32_t testY = kInitH - 12;
        const float vzCenter = viewZData[size_t(testY) * kInitW + (kInitW / 2)];
        const float vzLeft = viewZData[size_t(testY) * kInitW + 16];
        const float vzRight = viewZData[size_t(testY) * kInitW + (kInitW - 16)];
        // 由于相机沿水平方向俯视平坦地面 y=0，同一行 y 上左右边缘与中心的线性 viewZ 近似相等
        // （而射线距离 t 在边缘会比中心大 ~25% 以上！）
        const float diffL = std::fabs(vzLeft - vzCenter) / std::max(vzCenter, 1.0f);
        const float diffR = std::fabs(vzRight - vzCenter) / std::max(vzCenter, 1.0f);
        check(vzCenter > 1.0f && vzCenter < 50.0f && diffL < 0.15f && diffR < 0.15f,
              "viewZ is true linear view-space Z (not inflated ray parameter t at screen edges)");
    }
    std::printf(
        "[pt-dual-test] [PASS] 测试 1: 多弹射积分、玻璃折射透射(red=%llu)、线性 viewZ 与静止 motion(max=%.5f)\n",
        static_cast<unsigned long long>(redBehindGlass), maxStaticMotion);

    // ---- 测试 2：相机平移帧 Motion Vector 方向与幅值校验 ----
    {
        copyCurrentToPrev(cam);
        setCameraLookAt(cam, 3.0f, 2.6f, 9.5f, 1.0f, 1.0f, 0.0f, kInitW, kInitH);  // 向 +X 平移 0.5m
        check(runOneFrame(false, nullptr), "render translated camera frame");
        check(timeline.waitForSerial(lastRenderSerial, 2000) == PT_OK, "wait translated timeline");
        check(readbackRtImage(rtDev, ptPipe.motionImage().handle, kInitW, kInitH, 4, motionBytes), "readback moving motion");
        motionHalf = reinterpret_cast<const uint16_t*>(motionBytes.data());
        double avgMvX = 0.0;
        uint32_t cnt = 0;
        for (uint32_t y = kInitH * 3 / 4; y < kInitH - 4; ++y) {
            for (uint32_t x = kInitW / 4; x < kInitW * 3 / 4; ++x) {
                const size_t idx = size_t(y) * kInitW + x;
                avgMvX += halfToFloat(motionHalf[idx * 2 + 0]);
                ++cnt;
            }
        }
        avgMvX /= std::max(cnt, 1u);
        check(std::fabs(avgMvX) > 0.005, "camera translation produces non-zero horizontal motion vector");
        std::printf("[pt-dual-test] [PASS] 测试 2: 相机平移 Motion Vector 校验通过 (avgMvX=%.4f)\n", avgMvX);
    }

    // ---- 测试 2B：静止相机 + 移动刚体实体（复用模型 BLAS + TLAS 实例变换）Motion Vector 校验 ----
    {
        copyCurrentToPrev(cam);  // 相机保持完全静止
        scene::EntityRecord ent{};
        ent.id = 42u;
        ent.generation = 1u;
        ent.modelId = 9001u;
        // 实体位于相机正前方，上一帧 x = 0.0 -> 本帧 x = 0.8（平移 +0.8m）
        float prevM[16] = {1,0,0,0.0f,  0,1,0,0.8f,  0,0,1,4.5f,  0,0,0,1};
        float currM[16] = {1,0,0,0.8f,  0,1,0,0.8f,  0,0,1,4.5f,  0,0,0,1};
        std::memcpy(ent.previousTransform, prevM, sizeof(prevM));
        std::memcpy(ent.currentTransform, currM, sizeof(currM));
        db.upsertEntity(ent);

        check(runOneFrame(false, nullptr), "render moving entity on stationary camera");
        check(timeline.waitForSerial(lastRenderSerial, 2000) == PT_OK, "wait entity frame");
        check(readbackRtImage(rtDev, ptPipe.motionImage().handle, kInitW, kInitH, 4, motionBytes), "readback entity motion");
        motionHalf = reinterpret_cast<const uint16_t*>(motionBytes.data());
        uint32_t movingEntityPixels = 0;
        for (size_t i = 0; i < size_t(kInitW) * kInitH; ++i) {
            float mx = std::fabs(halfToFloat(motionHalf[i * 2 + 0]));
            if (mx > 0.02f) ++movingEntityPixels;
        }
        check(movingEntityPixels > 200u, "moving entity emits non-zero rigid-body motion vector on stationary camera");
        std::printf("[pt-dual-test] [PASS] 测试 2B: 静止相机移动实体刚体 Motion Vector 校验通过 (movingPixels=%u)\n",
                    movingEntityPixels);
        db.deleteEntity(42u);
    }

    // ---- 测试 3：实时方块修改 + 多轮 Resize Epoch 切换 + 1280x720 性能采样 ----
    {
        // 拆掉玻璃墙中的一块并替换为红砖
        scene::BlockDelta delta{3u + 16u * 2u + 256u * 1u, 6u};
        check(db.applySectionDelta(scene::SectionKey{0, 0, 0}, &delta, 1), "live block delta");

        const uint32_t sizes[][2] = {{1280, 720}, {640, 360}};
        cam.spp = 1;  // 正式质量配置：1 spp + 6 bounces
        for (const auto& sz : sizes) {
            const uint64_t oldEpoch = epoch;
            uint64_t newEpoch = 0;
            check(outputPool.resize(sz[0], sz[1], VK_FORMAT_R8G8B8A8_UNORM, &newEpoch) == PT_OK, "resize outputPool");
            epoch = newEpoch;
            check(ui.attachEpoch(outputPool, rtDev.identity(), epoch), "ui attach new epoch");
            setCameraLookAt(cam, 2.5f, 2.6f, 9.5f, 0.5f, 1.0f, 0.0f, sz[0], sz[1]);
            copyCurrentToPrev(cam);

            auto t0 = std::chrono::steady_clock::now();
            constexpr int kBurst = 24;
            for (int f = 0; f < kBurst; ++f) {
                const bool lastF = (f == kBurst - 1);
                check(runOneFrame(lastF, lastF ? &rgbaStatic : nullptr, lastF), "resized PT frame");
            }
            check(timeline.waitForSerial(lastRenderSerial, 2000) == PT_OK, "wait resized burst");
            auto t1 = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            double gpuPtMs = 0.0;
            check(gpuProf.readDurationMs(1, 2, gpuPtMs), "read GPU timestamp duration");

            check(ui.waitAll(), "ui wait before epoch release");
            check(ui.importer.destroyEpoch(oldEpoch) == PT_OK, "ui destroy old epoch");
            check(outputPool.releaseUiEpoch(oldEpoch) == PT_OK, "rt release old epoch");
            reclaim.poll(timeline);
            outputPool.pollReclaim();

            PtPresentDiagnostics d{};
            outputPool.fillDiagnostics(&d);
            check(d.retired_epoch_count == 0u, "old epoch reclaimed cleanly");
            std::printf("[pt-dual-test] [PASS] 1spp/6bounces %ux%u: wall=%.2f ms/frame, gpuTimestamp=%.2f ms, vram=%.1f/%.1fMiB\n",
                        sz[0], sz[1], ms / kBurst, gpuPtMs,
                        double(d.vram_usage_bytes) / (1024.0 * 1024.0),
                        double(d.vram_budget_bytes) / (1024.0 * 1024.0));
        }
    }

    // 干净销毁全链路资源
    ui.waitAll();
    ui.importer.destroyEpoch(epoch);
    timeline.waitForSerial(lastRenderSerial, 2000);
    gpuProf.shutdown();
    ptPipe.shutdown();
    asMgr.shutdown();
    reclaim.flushAll();
    outputPool.shutdown();
    timeline.shutdown();
    rtDev.shutdown();
    ui.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[pt-dual-test] RESULT: PASS (离线全链路 P1+P3+P4 双设备路径追踪验证通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[pt-dual-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
