// 完整 present_bridge.dll 端到端 C ABI 离线闭环验证：
// Mock UI 设备（无 RT 扩展） + present_bridge.dll（匹配同物理 GPU）
//   -> IDL v3 u32 材质/方块注册 + 4x1024 SectionFullPage 事务提交
//   -> ptSceneSubmitWorldFrame (内部 1280x720 6-bounce PT -> 官方 NRD v4.18.0 RELAX
//      -> 天空合成 -> 官方 AMD FSR 2 v2.2.1 Vulkan 720p->1080p -> ACES ToneMap -> 共享输出槽)
//   -> Mock UI 通过 ready/released 外部信号量消费并验证 1920x1080 最终画面！
#include "device/rt_device.h"
#include "frame_generated.h"
#include "present/present_abi.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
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

bool hasExt(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) if (std::strcmp(e.extensionName, name) == 0) return true;
    return false;
}

struct MockUi {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = UINT32_MAX;
    device::InstanceDispatch inst{};
    device::DeviceDispatch vk{};
    VkPhysicalDeviceMemoryProperties memProps{};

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
        const auto& g = device::loadGlobalDispatch();
        if (!g.valid()) return false;
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "full-bridge-mock-ui";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        if (g.CreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
        if (!inst.load(instance)) return false;

        uint32_t gc = 0;
        inst.EnumeratePhysicalDevices(instance, &gc, nullptr);
        std::vector<VkPhysicalDevice> gpus(gc);
        inst.EnumeratePhysicalDevices(instance, &gc, gpus.data());
        for (VkPhysicalDevice gpu : gpus) {
            uint32_t ec = 0;
            inst.EnumerateDeviceExtensionProperties(gpu, nullptr, &ec, nullptr);
            std::vector<VkExtensionProperties> exts(ec);
            if (ec) inst.EnumerateDeviceExtensionProperties(gpu, nullptr, &ec, exts.data());
            if (hasExt(exts, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_RAY_QUERY_EXTENSION_NAME)) {
                physical = gpu;
                break;
            }
        }
        if (!physical) return false;
        inst.GetPhysicalDeviceMemoryProperties(physical, &memProps);
        uint32_t qfc = 0;
        inst.GetPhysicalDeviceQueueFamilyProperties(physical, &qfc, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qfc);
        inst.GetPhysicalDeviceQueueFamilyProperties(physical, &qfc, qf.data());
        for (uint32_t i = 0; i < qfc; ++i) {
            if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { queueFamily = i; break; }
        }
        if (queueFamily == UINT32_MAX) return false;

        const char* exts[] = {
            VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
        };
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = queueFamily; qci.queueCount = 1; qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 2; dci.ppEnabledExtensionNames = exts;
        if (inst.CreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) return false;
        if (!vk.load(inst, device, false, false, true)) return false;
        vk.GetDeviceQueue(device, queueFamily, 0, &queue);
        for (uint32_t i = 0; i < kSlots; ++i) {
            VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cp.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT; cp.queueFamilyIndex = queueFamily;
            if (vk.CreateCommandPool(device, &cp, nullptr, &pools[i]) != VK_SUCCESS) return false;
            VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cb.commandPool = pools[i]; cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cb.commandBufferCount = 1;
            if (vk.AllocateCommandBuffers(device, &cb, &cmds[i]) != VK_SUCCESS) return false;
            VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vk.CreateFence(device, &fc, nullptr, &fences[i]) != VK_SUCCESS) return false;
        }
        return true;
    }

    bool attachEpoch(uint64_t epoch) {
        PtSlotExportInfo exp[kSlots]{};
        for (uint32_t i = 0; i < kSlots; ++i) {
            if (ptPresentGetSlotExportInfo(epoch, i, &exp[i]) != PT_OK) return false;
        }
        return ptUiImporterAttachEpoch(
                   reinterpret_cast<uint64_t>(instance),
                   reinterpret_cast<uint64_t>(physical),
                   reinterpret_cast<uint64_t>(device),
                   queueFamily, epoch, kSlots, exp) == PT_OK;
    }

    bool ensureVerify(VkDeviceSize bytes) {
        if (verifyCap >= bytes && verifyBuf) return true;
        if (verifyMapped && verifyMem) { vk.UnmapMemory(device, verifyMem); verifyMapped = nullptr; }
        if (verifyBuf) { vk.DestroyBuffer(device, verifyBuf, nullptr); verifyBuf = VK_NULL_HANDLE; }
        if (verifyMem) { vk.FreeMemory(device, verifyMem, nullptr); verifyMem = VK_NULL_HANDLE; }
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes; bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vk.CreateBuffer(device, &bci, nullptr, &verifyBuf) != VK_SUCCESS) return false;
        VkMemoryRequirements req{}; vk.GetBufferMemoryRequirements(device, verifyBuf, &req);
        const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        uint32_t mt = UINT32_MAX;
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
            if ((req.memoryTypeBits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & want) == want) {
                mt = i; break;
            }
        }
        if (mt == UINT32_MAX) return false;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size; mai.memoryTypeIndex = mt;
        if (vk.AllocateMemory(device, &mai, nullptr, &verifyMem) != VK_SUCCESS) return false;
        if (vk.BindBufferMemory(device, verifyBuf, verifyMem, 0) != VK_SUCCESS) return false;
        if (vk.MapMemory(device, verifyMem, 0, bytes, 0, &verifyMapped) != VK_SUCCESS) return false;
        verifyCap = bytes;
        return true;
    }

    bool consume(const PtPresentedFrameInfo& fi, bool sample, std::vector<uint8_t>* outRgba) {
        const uint32_t s = fi.slot_index;
        if (pending[s]) {
            if (vk.WaitForFences(device, 1, &fences[s], VK_TRUE, 5000ull * 1000ull * 1000ull) != VK_SUCCESS)
                return false;
            vk.ResetFences(device, 1, &fences[s]);
            pending[s] = false;
        }
        uint64_t hImg = 0, hView = 0, hReady = 0, hRel = 0;
        if (ptUiImporterGetHandles(fi.epoch, s, &hImg, &hView, &hReady, &hRel) != PT_OK) return false;
        const VkDeviceSize bytes = VkDeviceSize(fi.width) * fi.height * 4ull;
        if (sample && !ensureVerify(bytes)) return false;

        vk.ResetCommandPool(device, pools[s], 0);
        VkCommandBuffer cmd = cmds[s];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk.BeginCommandBuffer(cmd, &bi);
        ptUiImporterCmdAcquire(reinterpret_cast<uint64_t>(cmd), fi.epoch, s);
        if (sample) {
            VkBufferImageCopy reg{};
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.imageExtent = {fi.width, fi.height, 1};
            vk.CmdCopyImageToBuffer(cmd, reinterpret_cast<VkImage>(hImg), VK_IMAGE_LAYOUT_GENERAL,
                                    verifyBuf, 1, &reg);
        }
        ptUiImporterCmdRelease(reinterpret_cast<uint64_t>(cmd), fi.epoch, s);
        vk.EndCommandBuffer(cmd);

        VkSemaphore readySem = reinterpret_cast<VkSemaphore>(hReady);
        VkSemaphore relSem = reinterpret_cast<VkSemaphore>(hRel);
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1; si.pWaitSemaphores = &readySem; si.pWaitDstStageMask = &stage;
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &relSem;
        if (vk.QueueSubmit(queue, 1, &si, fences[s]) != VK_SUCCESS) return false;
        pending[s] = true;
        if (ptPresentMarkUiSubmitted(fi.epoch, s) != PT_OK) return false;

        if (sample && outRgba) {
            if (vk.WaitForFences(device, 1, &fences[s], VK_TRUE, 5000ull * 1000ull * 1000ull) != VK_SUCCESS)
                return false;
            vk.ResetFences(device, 1, &fences[s]);
            pending[s] = false;
            outRgba->assign(static_cast<const uint8_t*>(verifyMapped),
                            static_cast<const uint8_t*>(verifyMapped) + static_cast<size_t>(bytes));
        }
        return true;
    }

    void waitAll() {
        for (uint32_t i = 0; i < kSlots; ++i) {
            if (pending[i]) {
                vk.WaitForFences(device, 1, &fences[i], VK_TRUE, 5000ull * 1000ull * 1000ull);
                vk.ResetFences(device, 1, &fences[i]);
                pending[i] = false;
            }
        }
    }

    void shutdown() {
        if (device) {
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
        if (instance) inst.DestroyInstance(instance, nullptr);
    }
};

void setLookAtViewColumnMajor(Mat4& outView, float px, float py, float pz, float tx, float ty, float tz) {
    float fx = tx - px, fy = ty - py, fz = tz - pz;
    float fl = std::sqrt(fx*fx + fy*fy + fz*fz);
    fx /= fl; fy /= fl; fz /= fl;
    float rx = fy*0.0f - fz*1.0f, ry = fz*0.0f - fx*0.0f, rz = fx*1.0f - fy*0.0f;
    float rl = std::sqrt(rx*rx + ry*ry + rz*rz);
    rx /= rl; ry /= rl; rz /= rl;
    float ux = ry*fz - rz*fy, uy = rz*fx - rx*fz, uz = rx*fy - ry*fx;
    std::memset(outView.m, 0, sizeof(outView.m));
    outView.m[0] = rx;  outView.m[4] = ry;  outView.m[8]  = rz;
    outView.m[1] = ux;  outView.m[5] = uy;  outView.m[9]  = uz;
    outView.m[2] = -fx; outView.m[6] = -fy; outView.m[10] = -fz;
    outView.m[15] = 1.0f;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[full-bridge-test] 启动 present_bridge.dll 全链路 C ABI 闭环验证\n");
    std::printf("================================================================\n");

    MockUi ui;
    check(ui.init(), "MockUi init");

    PtPhysicalDeviceIdentity uiId{};
    check(ptPresentQueryPhysicalDeviceIdentity(
              reinterpret_cast<uint64_t>(ui.instance),
              reinterpret_cast<uint64_t>(ui.physical), &uiId) == PT_OK,
          "query UI identity");

    constexpr uint32_t kDisplayW = 1920, kDisplayH = 1080;
    constexpr uint32_t kRenderW = 1280, kRenderH = 720;
    check(ptPresentInit(&uiId, kDisplayW, kDisplayH, VK_FORMAT_R8G8B8A8_UNORM, 2, 5000, 1) == PT_OK,
          "ptPresentInit(1920x1080)");

    PtPresentDiagnostics d{};
    ptPresentGetDiagnostics(&d);
    const uint64_t epoch = d.current_epoch;
    check(ui.attachEpoch(epoch), "UI attach epoch");

    // 1. 注册 u32 材质与方块模型（草地、石柱、暖光灯块）
    check(ptSceneSetWorldEpoch(1ull) == PT_OK, "setWorldEpoch");
    auto regMat = [](uint32_t id, float r, float g, float b, float rough, float er, float eg, float eb) {
        MaterialRecord rec{};
        rec.material_id = id;
        rec.albedo_r = r; rec.albedo_g = g; rec.albedo_b = b;
        rec.roughness = rough;
        rec.emissive_r = er; rec.emissive_g = eg; rec.emissive_b = eb;
        rec.ior = 1.5f;
        check(ptSceneRegisterMaterial(&rec, sizeof(rec)) == PT_OK, "register material");
    };
    regMat(1u, 0.24f, 0.65f, 0.26f, 0.90f, 0, 0, 0);
    regMat(2u, 0.56f, 0.58f, 0.62f, 0.50f, 0, 0, 0);
    regMat(3u, 1.00f, 0.90f, 0.70f, 0.30f, 9.0f, 7.0f, 4.0f);

    uint32_t m1[6] = {1,1,1,1,1,1};
    uint32_t m2[6] = {2,2,2,2,2,2};
    uint32_t m3[6] = {3,3,3,3,3,3};
    check(ptSceneRegisterBlockCube(1u, m1, 0x3Fu, 1u, 1.0f) == PT_OK, "register grass block");
    check(ptSceneRegisterBlockCube(2u, m2, 0x3Fu, 1u, 1.0f) == PT_OK, "register stone block");
    check(ptSceneRegisterBlockCube(3u, m3, 0x3Fu, 1u, 1.0f) == PT_OK, "register lamp block");

    // 2. 通过 IDL v3 4x1024 u32 分页事务提交 section (0,0,0)
    std::array<uint32_t, 4096> blocks{};
    for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            blocks[static_cast<size_t>(x + 16 * z)] = 1u;
    for (int y = 1; y <= 5; ++y)
        blocks[static_cast<size_t>(8 + 16 * 8 + 256 * y)] = 2u;
    blocks[static_cast<size_t>(10 + 16 * 9 + 256 * 2)] = 3u;

    for (uint32_t p = 0; p < 4u; ++p) {
        SectionFullPage page{};
        page.header.magic = FRAME_MAGIC;
        page.header.version = FRAME_VERSION;
        page.header.payload_type = 1u;
        page.header.record_count = 1024u;
        page.header.world_epoch = 1ull;
        page.header.resource_epoch = 1ull;
        page.header.transaction_id = 1001ull;
        page.header.page_index = p;
        page.header.total_pages = 4u;
        page.header.object_revision = 1ull;
        page.coord = {0, 0, 0, 0};
        page.offset = p * 1024u;
        page.count = 1024u;
        std::memcpy(page.blockstate_ids, blocks.data() + page.offset, 1024u * sizeof(uint32_t));
        check(ptSceneSubmitSectionFullPage(&page, sizeof(page)) == PT_OK, "submit SectionFullPage");
    }

    // 3. 连续提交 16 帧正式世界渲染（720p PT + NRD RELAX + 720p->1080p FSR 2 -> 共享输出槽 -> UI 消费）
    FrameSnapshot snap{};
    snap.header.magic = FRAME_MAGIC;
    snap.header.version = FRAME_VERSION;
    snap.header.payload_type = 10u;
    snap.header.record_count = 1u;
    snap.header.world_epoch = 1ull;
    snap.header.resource_epoch = 1ull;
    snap.header.total_pages = 1u;
    snap.current_camera.position = {8.0f, 3.8f, 15.0f};
    snap.current_camera.tan_half_fov_y = 0.57735027f;
    snap.current_camera.near_plane = 0.05f;
    snap.current_camera.far_plane = 512.0f;
    setLookAtViewColumnMajor(snap.current_camera.view, 8.0f, 3.8f, 15.0f, 8.0f, 1.5f, 8.0f);
    snap.previous_camera = snap.current_camera;
    snap.sun_direction = {0.45f, 0.85f, 0.28f};
    snap.exposure = 1.1f;
    snap.sky_zenith = {0.16f, 0.36f, 0.82f};
    snap.sky_horizon = {0.58f, 0.74f, 0.95f};
    snap.render_width = kRenderW;
    snap.render_height = kRenderH;
    snap.output_width = kDisplayW;
    snap.output_height = kDisplayH;

    std::vector<uint8_t> final1080p;
    auto t0 = std::chrono::steady_clock::now();
    constexpr int kFrames = 16;
    for (int f = 0; f < kFrames; ++f) {
        snap.frame_sequence = static_cast<uint64_t>(f + 1);
        snap.history_reset_flags = (f == 0) ? 1u : 0u;
        uint64_t outEp = 0;
        uint32_t outSlot = 0;
        check(ptSceneSubmitWorldFrame(&snap, sizeof(snap), 6u, 1u, 0.2f, &outEp, &outSlot) == PT_OK,
              "ptSceneSubmitWorldFrame (PT+NRD+FSR2)");
        PtPresentedFrameInfo fi{};
        check(ptPresentAcquireUiFrame(&fi) == PT_OK, "acquire UI frame");
        check(fi.width == kDisplayW && fi.height == kDisplayH, "UI receives full 1920x1080 frame");
        check(ui.consume(fi, f == kFrames - 1, f == kFrames - 1 ? &final1080p : nullptr),
              "UI consume 1080p frame");
    }
    auto t1 = std::chrono::steady_clock::now();
    const double msPerFrame = std::chrono::duration<double, std::milli>(t1 - t0).count() / kFrames;

    // 校验 Mock UI 收到的 1920x1080 最终画面（含蓝天、绿地、石柱/暖灯）
    uint64_t green = 0, sky = 0, bright = 0, magenta = 0;
    for (size_t i = 0; i < final1080p.size() / 4; ++i) {
        uint8_t r = final1080p[i*4+0], g = final1080p[i*4+1], b = final1080p[i*4+2];
        if (r > 210 && g < 35 && b > 210) ++magenta;
        else if (g > r + 15 && g > b + 15) ++green;
        else if (b > r + 20 && b > g + 10) ++sky;
        else if (r > 200 && g > 180 && b > 120) ++bright;
    }
    check(magenta == 0u, "zero magenta error pixels on 1080p UI output");
    check(sky > 400000u, "1080p UI output has sky");
    check(green > 300000u, "1080p UI output has denoised+upscaled green terrain");

    ptPresentGetDiagnostics(&d);
    std::printf(
        "[full-bridge-test] [PASS] present_bridge.dll 全链路 720p(PT+NRD_RELAX)->1080p(FSR2)->UI: "
        "%.2f ms/frame | sky=%llu green=%llu bright=%llu | vram=%.1f/%.1fMiB\n",
        msPerFrame,
        static_cast<unsigned long long>(sky),
        static_cast<unsigned long long>(green),
        static_cast<unsigned long long>(bright),
        double(d.vram_usage_bytes) / (1024.0 * 1024.0),
        double(d.vram_budget_bytes) / (1024.0 * 1024.0));

    ui.waitAll();
    ptUiImporterDestroyEpoch(epoch);
    check(ptPresentShutdown() == PT_OK, "ptPresentShutdown");
    ui.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[full-bridge-test] RESULT: PASS (present_bridge.dll 完整引擎 C ABI 闭环验证通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[full-bridge-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
