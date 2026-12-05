// 独立离线双设备验证程序（同物理 GPU 双 VkDevice + 共享输出图像 + Win32 外部信号量双向循环 + Epoch 重建压测）。
// 模拟真实游戏拓扑：
// - MockUiDevice：仅启用核心 Vulkan 1.3 + VK_KHR_external_memory_win32 + VK_KHR_external_semaphore_win32
//                 （不启用任何硬件 RT 扩展，对应游戏 UI 设备）；
// - Native RT 设备：经 PtPhysicalDeviceIdentity 精确匹配同一物理 GPU，执行真实硬件 rayQueryEXT。
//
// 注意：本程序仅在离线校验检查点通过测试端临时缓冲核验像素内容；正式热路径（present_bridge）零回读。
// 遵循诚实报告原则：如实输出 Validation Layer 是否启用，不把离线验证宣称为真实游戏阶段验收。
#include "device/rt_device.h"
#include "diagnostics/diagnostics.h"
#include "present/present_abi.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using namespace mcptracer;

bool hasExt(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

bool hasLayer(const std::vector<VkLayerProperties>& layers, const char* name) {
    for (const auto& l : layers) {
        if (std::strcmp(l.layerName, name) == 0) return true;
    }
    return false;
}

// 模拟游戏 UI Vulkan 设备：无任何硬件 RT 扩展，仅开启外部内存与外部信号量导入能力。
struct MockUiDevice {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = UINT32_MAX;
    device::InstanceDispatch inst{};
    device::DeviceDispatch vk{};
    VkPhysicalDeviceMemoryProperties memProps{};
    bool validationActive = false;

    // 测试端独立命令池（2 槽轮换）与本地 Fence
    static constexpr uint32_t kCmdSlots = 4;
    VkCommandPool cmdPools[kCmdSlots] = {};
    VkCommandBuffer cmdBufs[kCmdSlots] = {};
    VkFence fences[kCmdSlots] = {};
    bool fencePending[kCmdSlots] = {};

    // 仅用于离线抽样校验像素的临时拷贝缓冲（非正式热路径）
    VkBuffer verifyBuf = VK_NULL_HANDLE;
    VkDeviceMemory verifyMem = VK_NULL_HANDLE;
    VkDeviceSize verifyCap = 0;
    void* verifyMapped = nullptr;

    bool init(bool requestValidation) {
        const auto& global = device::loadGlobalDispatch();
        if (!global.valid()) {
            std::fprintf(stderr, "[test] 无法加载 vulkan-1.dll\n");
            return false;
        }

        std::vector<const char*> layers;
        if (requestValidation && global.EnumerateInstanceLayerProperties) {
            uint32_t lc = 0;
            global.EnumerateInstanceLayerProperties(&lc, nullptr);
            std::vector<VkLayerProperties> avail(lc);
            if (lc > 0) global.EnumerateInstanceLayerProperties(&lc, avail.data());
            if (hasLayer(avail, "VK_LAYER_KHRONOS_validation")) {
                layers.push_back("VK_LAYER_KHRONOS_validation");
                validationActive = true;
            }
        }

        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "mock-ui-device";
        app.apiVersion = VK_API_VERSION_1_3;

        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &app;
        ici.enabledLayerCount = static_cast<uint32_t>(layers.size());
        ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

        if (global.CreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
            std::fprintf(stderr, "[test] MockUiDevice vkCreateInstance 失败\n");
            return false;
        }
        std::string err;
        if (!inst.load(instance, &err)) {
            std::fprintf(stderr, "[test] MockUiDevice InstanceDispatch 失败: %s\n", err.c_str());
            return false;
        }

        uint32_t count = 0;
        inst.EnumeratePhysicalDevices(instance, &count, nullptr);
        if (count == 0) return false;
        std::vector<VkPhysicalDevice> gpus(count);
        inst.EnumeratePhysicalDevices(instance, &count, gpus.data());

        // 优先选择具备 RT + 外部能力的物理卡作为主显示卡（模拟真实游戏跑在独显上）
        for (VkPhysicalDevice gpu : gpus) {
            uint32_t ec = 0;
            inst.EnumerateDeviceExtensionProperties(gpu, nullptr, &ec, nullptr);
            std::vector<VkExtensionProperties> exts(ec);
            if (ec > 0) inst.EnumerateDeviceExtensionProperties(gpu, nullptr, &ec, exts.data());
            if (hasExt(exts, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                hasExt(exts, VK_KHR_RAY_QUERY_EXTENSION_NAME)) {
                physical = gpu;
                break;
            }
        }
        if (physical == VK_NULL_HANDLE) {
            std::fprintf(stderr, "[test] 未找到支持外部互操作与硬件 RT 的物理 GPU\n");
            return false;
        }

        inst.GetPhysicalDeviceMemoryProperties(physical, &memProps);

        uint32_t qfc = 0;
        inst.GetPhysicalDeviceQueueFamilyProperties(physical, &qfc, nullptr);
        std::vector<VkQueueFamilyProperties> qfams(qfc);
        inst.GetPhysicalDeviceQueueFamilyProperties(physical, &qfc, qfams.data());
        for (uint32_t i = 0; i < qfc; ++i) {
            if (qfams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                queueFamily = i;
                break;
            }
        }
        if (queueFamily == UINT32_MAX) return false;

        // 刻意只启用外部内存/信号量扩展，绝不启用任何 RT 扩展（真实模拟游戏 UI 设备）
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

        if (inst.CreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) {
            std::fprintf(stderr, "[test] MockUiDevice vkCreateDevice 失败\n");
            return false;
        }
        if (!vk.load(inst, device, false, false, true, &err)) {
            std::fprintf(stderr, "[test] MockUiDevice DeviceDispatch 失败: %s\n", err.c_str());
            return false;
        }
        vk.GetDeviceQueue(device, queueFamily, 0, &queue);

        for (uint32_t i = 0; i < kCmdSlots; ++i) {
            VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            cpci.queueFamilyIndex = queueFamily;
            if (vk.CreateCommandPool(device, &cpci, nullptr, &cmdPools[i]) != VK_SUCCESS) return false;

            VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            cbai.commandPool = cmdPools[i];
            cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbai.commandBufferCount = 1;
            if (vk.AllocateCommandBuffers(device, &cbai, &cmdBufs[i]) != VK_SUCCESS) return false;

            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vk.CreateFence(device, &fci, nullptr, &fences[i]) != VK_SUCCESS) return false;
        }
        return true;
    }

    bool ensureVerifyBuffer(VkDeviceSize bytes) {
        if (verifyCap >= bytes && verifyBuf != VK_NULL_HANDLE) return true;
        destroyVerifyBuffer();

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
                (memProps.memoryTypes[i].propertyFlags & want) == want) {
                mt = i;
                break;
            }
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

    void destroyVerifyBuffer() {
        if (device == VK_NULL_HANDLE) return;
        if (verifyMapped && verifyMem != VK_NULL_HANDLE) {
            vk.UnmapMemory(device, verifyMem);
            verifyMapped = nullptr;
        }
        if (verifyBuf != VK_NULL_HANDLE) {
            vk.DestroyBuffer(device, verifyBuf, nullptr);
            verifyBuf = VK_NULL_HANDLE;
        }
        if (verifyMem != VK_NULL_HANDLE) {
            vk.FreeMemory(device, verifyMem, nullptr);
            verifyMem = VK_NULL_HANDLE;
        }
        verifyCap = 0;
    }

    bool waitAllUiFences(uint64_t timeoutNs = 2000ull * 1000ull * 1000ull) {
        std::vector<VkFence> pending;
        for (uint32_t i = 0; i < kCmdSlots; ++i) {
            if (fencePending[i]) pending.push_back(fences[i]);
        }
        if (pending.empty()) return true;
        VkResult vr = vk.WaitForFences(
            device, static_cast<uint32_t>(pending.size()), pending.data(), VK_TRUE, timeoutNs);
        if (vr != VK_SUCCESS) return false;
        vk.ResetFences(device, static_cast<uint32_t>(pending.size()), pending.data());
        for (uint32_t i = 0; i < kCmdSlots; ++i) fencePending[i] = false;
        return true;
    }

    // 模拟 UI 侧消费一帧共享图像：wait(ready) -> acquire -> (可选抽样校验) -> release -> signal(released)
    bool consumeFrame(const PtPresentedFrameInfo& frame,
                      bool samplePixels,
                      std::vector<uint8_t>* outSampleRgba) {
        const uint32_t slot = frame.slot_index;
        if (slot >= kCmdSlots) return false;

        if (fencePending[slot]) {
            VkResult vr = vk.WaitForFences(device, 1, &fences[slot], VK_TRUE, 2000ull * 1000ull * 1000ull);
            if (vr != VK_SUCCESS) return false;
            vk.ResetFences(device, 1, &fences[slot]);
            fencePending[slot] = false;
        }

        uint64_t hImage = 0, hView = 0, hReady = 0, hReleased = 0;
        if (ptUiImporterGetHandles(frame.epoch, slot, &hImage, &hView, &hReady, &hReleased) != PT_OK) {
            return false;
        }
        VkImage sharedImg = reinterpret_cast<VkImage>(hImage);
        VkSemaphore readySem = reinterpret_cast<VkSemaphore>(hReady);
        VkSemaphore releasedSem = reinterpret_cast<VkSemaphore>(hReleased);

        const VkDeviceSize pixelBytes =
            static_cast<VkDeviceSize>(frame.width) * frame.height * 4ull;
        if (samplePixels && !ensureVerifyBuffer(pixelBytes)) {
            return false;
        }

        if (vk.ResetCommandPool(device, cmdPools[slot], 0) != VK_SUCCESS) return false;
        VkCommandBuffer cmd = cmdBufs[slot];
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vk.BeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;

        // 1. 从 VK_QUEUE_FAMILY_EXTERNAL 获取所有权
        if (ptUiImporterCmdAcquire(reinterpret_cast<uint64_t>(cmd), frame.epoch, slot) != PT_OK) {
            return false;
        }

        // 2. 离线检查点：从 GENERAL 布局拷贝到测试校验缓冲（正式运行路径不做回读）
        if (samplePixels) {
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {frame.width, frame.height, 1};
            vk.CmdCopyImageToBuffer(cmd, sharedImg, VK_IMAGE_LAYOUT_GENERAL, verifyBuf, 1, &region);
        }

        // 3. 归还所有权给 VK_QUEUE_FAMILY_EXTERNAL
        if (ptUiImporterCmdRelease(reinterpret_cast<uint64_t>(cmd), frame.epoch, slot) != PT_OK) {
            return false;
        }

        if (vk.EndCommandBuffer(cmd) != VK_SUCCESS) return false;

        VkPipelineStageFlags waitStage =
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &readySem;
        si.pWaitDstStageMask = &waitStage;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &releasedSem;

        if (vk.QueueSubmit(queue, 1, &si, fences[slot]) != VK_SUCCESS) return false;
        fencePending[slot] = true;

        if (ptPresentMarkUiSubmitted(frame.epoch, slot) != PT_OK) return false;

        if (samplePixels && outSampleRgba) {
            VkResult vr = vk.WaitForFences(device, 1, &fences[slot], VK_TRUE, 2000ull * 1000ull * 1000ull);
            if (vr != VK_SUCCESS) return false;
            vk.ResetFences(device, 1, &fences[slot]);
            fencePending[slot] = false;
            outSampleRgba->assign(
                static_cast<const uint8_t*>(verifyMapped),
                static_cast<const uint8_t*>(verifyMapped) + static_cast<size_t>(pixelBytes));
        }
        return true;
    }

    void shutdown() {
        if (device != VK_NULL_HANDLE) {
            waitAllUiFences();
            destroyVerifyBuffer();
            for (uint32_t i = 0; i < kCmdSlots; ++i) {
                if (fences[i] != VK_NULL_HANDLE) {
                    vk.DestroyFence(device, fences[i], nullptr);
                    fences[i] = VK_NULL_HANDLE;
                }
                if (cmdPools[i] != VK_NULL_HANDLE) {
                    vk.DestroyCommandPool(device, cmdPools[i], nullptr);
                    cmdPools[i] = VK_NULL_HANDLE;
                    cmdBufs[i] = VK_NULL_HANDLE;
                }
            }
            vk.DestroyDevice(device, nullptr);
            device = VK_NULL_HANDLE;
        }
        if (instance != VK_NULL_HANDLE) {
            inst.DestroyInstance(instance, nullptr);
            instance = VK_NULL_HANDLE;
        }
    }
};

struct PixelStats {
    uint64_t skyPixels = 0;
    uint64_t greenPixels = 0;
    uint64_t grayPixels = 0;
    uint64_t brightWarmPixels = 0;
    uint64_t magentaErrorPixels = 0;
    uint64_t checksum = 0;
};

PixelStats analyzePixels(const std::vector<uint8_t>& rgba) {
    PixelStats s{};
    const size_t n = rgba.size() / 4;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t r = rgba[i * 4 + 0];
        const uint8_t g = rgba[i * 4 + 1];
        const uint8_t b = rgba[i * 4 + 2];
        s.checksum = s.checksum * 1315423911ull + (uint64_t(r) | (uint64_t(g) << 8) | (uint64_t(b) << 16));
        if (r > 200 && g < 40 && b > 200) {
            ++s.magentaErrorPixels;
        } else if (r > 190 && g > 170 && b > 120) {
            ++s.brightWarmPixels;
        } else if (b > r + 20 && b > g + 10) {
            ++s.skyPixels;
        } else if (g > r + 15 && g > b + 15) {
            ++s.greenPixels;
        } else if (r > 50 && g > 50 && b > 50 &&
                   std::abs(int(r) - int(g)) <= 20 && std::abs(int(g) - int(b)) <= 20) {
            ++s.grayPixels;
        }
    }
    return s;
}

bool attachEpochOnUi(MockUiDevice& ui, uint64_t epoch, uint32_t slotCount) {
    std::vector<PtSlotExportInfo> exports(slotCount);
    for (uint32_t i = 0; i < slotCount; ++i) {
        if (ptPresentGetSlotExportInfo(epoch, i, &exports[i]) != PT_OK) {
            std::fprintf(stderr, "[test] 获取 Epoch=%llu Slot=%u 导出信息失败\n",
                         static_cast<unsigned long long>(epoch), i);
            return false;
        }
        if (exports[i].dedicated_allocation != 1 || exports[i].allocation_size == 0 ||
            exports[i].image_handle == 0 || exports[i].ready_semaphore_handle == 0 ||
            exports[i].released_semaphore_handle == 0) {
            std::fprintf(stderr, "[test] Slot 导出元数据非法\n");
            return false;
        }
    }
    int32_t rc = ptUiImporterAttachEpoch(
        reinterpret_cast<uint64_t>(ui.instance),
        reinterpret_cast<uint64_t>(ui.physical),
        reinterpret_cast<uint64_t>(ui.device),
        ui.queueFamily,
        epoch,
        slotCount,
        exports.data());
    if (rc != PT_OK) {
        std::fprintf(stderr, "[test] ptUiImporterAttachEpoch 失败 rc=%d\n", rc);
        return false;
    }
    return true;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[dual-device-test] 启动离线双设备共享输出与外部信号量验证\n");
    std::printf("================================================================\n");

    MockUiDevice ui;
    if (!ui.init(/*requestValidation=*/true)) {
        std::printf("[dual-device-test] FAIL: MockUiDevice 初始化失败\n");
        return 1;
    }

    PtPhysicalDeviceIdentity uiIdentity{};
    if (ptPresentQueryPhysicalDeviceIdentity(
            reinterpret_cast<uint64_t>(ui.instance),
            reinterpret_cast<uint64_t>(ui.physical),
            &uiIdentity) != PT_OK) {
        std::printf("[dual-device-test] FAIL: 查询 UI 物理设备身份失败\n");
        ui.shutdown();
        return 2;
    }

    // ---- 测试 1：非法参数与错误 UUID 严格拒绝 ----
    {
        PtPhysicalDeviceIdentity badId = uiIdentity;
        badId.device_uuid[0] ^= 0xFFu;
        int32_t rc = ptPresentInit(&badId, 640, 360, VK_FORMAT_R8G8B8A8_UNORM, 2, 2000, 1);
        if (rc != PT_ERR_DEVICE_NOT_MATCHED) {
            std::printf("[dual-device-test] FAIL: 篡改 UUID 应返回 PT_ERR_DEVICE_NOT_MATCHED(-3)，实际=%d\n", rc);
            ui.shutdown();
            return 3;
        }
        rc = ptPresentInit(&uiIdentity, 0, 360, VK_FORMAT_R8G8B8A8_UNORM, 2, 2000, 1);
        if (rc != PT_ERR_INVALID_ARG) {
            std::printf("[dual-device-test] FAIL: 非法分辨率应返回 PT_ERR_INVALID_ARG(-1)，实际=%d\n", rc);
            ui.shutdown();
            return 4;
        }
        std::printf("[dual-device-test] [PASS] 测试 1: 错误物理 GPU UUID 与非法参数严格拒绝\n");
    }

    // ---- 测试 2：同物理 GPU 匹配初始化 + UI 规范导入 + 背压验证 ----
    constexpr uint32_t kSlots = 2;
    if (ptPresentInit(&uiIdentity, 640, 360, VK_FORMAT_R8G8B8A8_UNORM, kSlots, 2000, 1) != PT_OK) {
        PtPresentDiagnostics d{};
        ptPresentGetDiagnostics(&d);
        std::printf("[dual-device-test] FAIL: ptPresentInit 失败: %s\n", d.last_error);
        ui.shutdown();
        return 5;
    }

    PtPresentDiagnostics initDiag{};
    ptPresentGetDiagnostics(&initDiag);
    uint64_t currentEpoch = initDiag.current_epoch;
    if (!attachEpochOnUi(ui, currentEpoch, kSlots)) {
        ptPresentShutdown();
        ui.shutdown();
        return 6;
    }

    // 背压测试：2 槽填满后第 3 次提交必须返回 PT_ERR_NO_FREE_SLOT（绝不覆盖在途 Slot）
    uint64_t frameSeq = 0;
    uint64_t epOut = 0;
    uint32_t slotOut = 0;
    if (ptPresentSubmitDiagnosticFrame(++frameSeq, &epOut, &slotOut) != PT_OK ||
        ptPresentSubmitDiagnosticFrame(++frameSeq, &epOut, &slotOut) != PT_OK) {
        std::printf("[dual-device-test] FAIL: 初始双槽提交失败\n");
        ptUiImporterDestroyEpoch(currentEpoch);
        ptPresentShutdown();
        ui.shutdown();
        return 7;
    }
    int32_t backpressureRc = ptPresentSubmitDiagnosticFrame(frameSeq + 1, &epOut, &slotOut);
    if (backpressureRc != PT_ERR_NO_FREE_SLOT) {
        std::printf("[dual-device-test] FAIL: 槽满背压应返回 PT_ERR_NO_FREE_SLOT(1)，实际=%d\n", backpressureRc);
        ptUiImporterDestroyEpoch(currentEpoch);
        ptPresentShutdown();
        ui.shutdown();
        return 8;
    }
    // 消费已排队的 2 帧并校验 FIFO 顺序
    for (int i = 0; i < 2; ++i) {
        PtPresentedFrameInfo fi{};
        if (ptPresentAcquireUiFrame(&fi) != PT_OK || fi.frame_sequence != static_cast<uint64_t>(i + 1)) {
            std::printf("[dual-device-test] FAIL: UI FIFO 认领顺序错误\n");
            ptUiImporterDestroyEpoch(currentEpoch);
            ptPresentShutdown();
            ui.shutdown();
            return 9;
        }
        if (!ui.consumeFrame(fi, false, nullptr)) {
            std::printf("[dual-device-test] FAIL: UI 消费背压帧失败\n");
            ptUiImporterDestroyEpoch(currentEpoch);
            ptPresentShutdown();
            ui.shutdown();
            return 10;
        }
    }
    std::printf("[dual-device-test] [PASS] 测试 2: 同 GPU 匹配、OPAQUE_WIN32 规范导入与槽满背压验证\n");

    // ---- 测试 3：120 帧硬件 RT + ready/released 双向信号量稳态循环与像素验证 ----
    constexpr int kLoopFrames = 120;
    std::vector<uint8_t> snapFirst, snapMid, snapLast;
    auto t0 = std::chrono::steady_clock::now();

    for (int f = 0; f < kLoopFrames; ++f) {
        if (ptPresentSubmitDiagnosticFrame(++frameSeq, &epOut, &slotOut) != PT_OK) {
            std::printf("[dual-device-test] FAIL: 第 %d 帧 RT 提交失败\n", f);
            ptUiImporterDestroyEpoch(currentEpoch);
            ptPresentShutdown();
            ui.shutdown();
            return 11;
        }
        PtPresentedFrameInfo fi{};
        if (ptPresentAcquireUiFrame(&fi) != PT_OK) {
            std::printf("[dual-device-test] FAIL: 第 %d 帧 UI 认领失败\n", f);
            ptUiImporterDestroyEpoch(currentEpoch);
            ptPresentShutdown();
            ui.shutdown();
            return 12;
        }
        const bool needSample = (f == 0 || f == kLoopFrames / 2 || f == kLoopFrames - 1);
        std::vector<uint8_t>* targetVec =
            (f == 0) ? &snapFirst : ((f == kLoopFrames / 2) ? &snapMid : &snapLast);
        if (!ui.consumeFrame(fi, needSample, needSample ? targetVec : nullptr)) {
            std::printf("[dual-device-test] FAIL: 第 %d 帧 UI 消费提交失败\n", f);
            ptUiImporterDestroyEpoch(currentEpoch);
            ptPresentShutdown();
            ui.shutdown();
            return 13;
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    const double loopMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    PixelStats stFirst = analyzePixels(snapFirst);
    PixelStats stMid = analyzePixels(snapMid);
    PixelStats stLast = analyzePixels(snapLast);
    if (stFirst.magentaErrorPixels > 0 || stMid.magentaErrorPixels > 0 || stLast.magentaErrorPixels > 0) {
        std::printf("[dual-device-test] FAIL: 检测到未定义材质错误像素\n");
        return 14;
    }
    if (stFirst.skyPixels < 1000 || stFirst.greenPixels < 1000 || stFirst.grayPixels < 500) {
        std::printf("[dual-device-test] FAIL: 硬件 RT 输出像素类别不足 (sky=%llu green=%llu gray=%llu)\n",
                    static_cast<unsigned long long>(stFirst.skyPixels),
                    static_cast<unsigned long long>(stFirst.greenPixels),
                    static_cast<unsigned long long>(stFirst.grayPixels));
        return 15;
    }
    if (stFirst.checksum == stMid.checksum || stMid.checksum == stLast.checksum) {
        std::printf("[dual-device-test] FAIL: 跨帧像素校验和未变化，可能停留在旧帧\n");
        return 16;
    }
    std::printf(
        "[dual-device-test] [PASS] 测试 3: 120 帧硬件 RT + ready/released 双向循环通过 "
        "(%.2f ms total, %.2f ms/frame, sky=%llu green=%llu gray=%llu warm=%llu)\n",
        loopMs, loopMs / kLoopFrames,
        static_cast<unsigned long long>(stFirst.skyPixels),
        static_cast<unsigned long long>(stFirst.greenPixels),
        static_cast<unsigned long long>(stFirst.grayPixels),
        static_cast<unsigned long long>(stFirst.brightWarmPixels));

    // ---- 测试 4：多轮窗口缩放 Epoch 重建与双端完成驱动的延迟回收压测 ----
    const uint32_t resizePlan[][2] = {
        {1280, 720},
        {1920, 1080},
        {800, 600},
    };
    for (const auto& sz : resizePlan) {
        const uint64_t oldEpoch = currentEpoch;
        uint64_t newEpoch = 0;
        if (ptPresentResize(sz[0], sz[1], VK_FORMAT_R8G8B8A8_UNORM, &newEpoch) != PT_OK) {
            std::printf("[dual-device-test] FAIL: Resize(%ux%u) 失败\n", sz[0], sz[1]);
            return 17;
        }
        currentEpoch = newEpoch;

        // 新 Epoch 导入并跑 8 帧，此时故意尚未归还旧 Epoch，验证旧 Epoch 绝不被提前释放
        if (!attachEpochOnUi(ui, currentEpoch, kSlots)) return 18;

        for (int k = 0; k < 8; ++k) {
            if (ptPresentSubmitDiagnosticFrame(++frameSeq, &epOut, &slotOut) != PT_OK) return 19;
            PtPresentedFrameInfo fi{};
            if (ptPresentAcquireUiFrame(&fi) != PT_OK || fi.epoch != currentEpoch ||
                fi.width != sz[0] || fi.height != sz[1]) {
                std::printf("[dual-device-test] FAIL: 新 Epoch 帧元数据不匹配\n");
                return 20;
            }
            if (!ui.consumeFrame(fi, k == 7, k == 7 ? &snapLast : nullptr)) return 21;
        }

        PtPresentDiagnostics dBefore{};
        ptPresentGetDiagnostics(&dBefore);
        if (dBefore.retired_epoch_count == 0) {
            std::printf("[dual-device-test] FAIL: 未收到 UI 归还前旧 Epoch 不应提前回收\n");
            return 22;
        }

        // 等待 UI 端旧 Epoch 全部提交完成后销毁 UI 端导入对象并通知 Native 延迟回收
        if (!ui.waitAllUiFences()) return 23;
        if (ptUiImporterDestroyEpoch(oldEpoch) != PT_OK) return 24;
        if (ptPresentReleaseUiEpoch(oldEpoch) != PT_OK) return 25;

        // 轮询回收（若 RT 侧旧 fence 刚好仍在收尾，再轻微等待一次推进）
        int32_t reclaimed = ptPresentPollReclaim();
        for (int tries = 0; tries < 50 && reclaimed == 0; ++tries) {
            PtPresentDiagnostics dt{};
            ptPresentGetDiagnostics(&dt);
            if (dt.retired_epoch_count == 0) break;
            Sleep(1);
            reclaimed = ptPresentPollReclaim();
        }

        PtPresentDiagnostics dAfter{};
        ptPresentGetDiagnostics(&dAfter);
        if (dAfter.retired_epoch_count != 0) {
            std::printf("[dual-device-test] FAIL: 旧 Epoch=%llu 未能完成延迟回收 (remaining=%llu)\n",
                        static_cast<unsigned long long>(oldEpoch),
                        static_cast<unsigned long long>(dAfter.retired_epoch_count));
            return 26;
        }

        PixelStats stResized = analyzePixels(snapLast);
        if (stResized.skyPixels < 1000 || stResized.greenPixels < 1000 || stResized.magentaErrorPixels > 0) {
            std::printf("[dual-device-test] FAIL: Resize(%ux%u) 后像素校验异常\n", sz[0], sz[1]);
            return 27;
        }
        std::printf("[dual-device-test] [PASS] Resize(%ux%u) Epoch=%llu -> 旧 Epoch=%llu 延迟回收完成\n",
                    sz[0], sz[1],
                    static_cast<unsigned long long>(currentEpoch),
                    static_cast<unsigned long long>(oldEpoch));
    }

    // ---- 测试 5：最终诊断快照与干净销毁 ----
    PtPresentDiagnostics finalDiag{};
    ptPresentGetDiagnostics(&finalDiag);
    std::printf(
        "[dual-device-test] 最终诊断: epoch=%llu submitted=%llu consumed=%llu state=%d "
        "vram=%.1f/%.1fMiB validation_layer=%s\n",
        static_cast<unsigned long long>(finalDiag.current_epoch),
        static_cast<unsigned long long>(finalDiag.submitted_frames),
        static_cast<unsigned long long>(finalDiag.consumed_frames),
        finalDiag.session_state,
        double(finalDiag.vram_usage_bytes) / (1024.0 * 1024.0),
        double(finalDiag.vram_budget_bytes) / (1024.0 * 1024.0),
        finalDiag.validation_layer_active ? "ACTIVE" : "UNAVAILABLE");

    if (!ui.waitAllUiFences()) return 28;
    if (ptUiImporterDestroyEpoch(currentEpoch) != PT_OK) return 29;
    if (ptPresentShutdown() != PT_OK) return 30;
    ui.shutdown();

    std::printf("================================================================\n");
    std::printf("[dual-device-test] RESULT: PASS (离线双设备协议验证通过; Validation=%s)\n",
                finalDiag.validation_layer_active ? "ACTIVE" : "UNAVAILABLE");
    std::printf("================================================================\n");
    return 0;
}
