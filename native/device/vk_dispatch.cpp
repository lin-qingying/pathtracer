#include "device/vk_dispatch.h"

#include <mutex>

namespace mcptracer::device {

namespace {

std::once_flag gLoaderOnce;
HMODULE gVulkanModule = nullptr;
GlobalDispatch gGlobalDispatch{};

template <typename Fn>
Fn resolveInst(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, const char* name) {
    return reinterpret_cast<Fn>(gipa ? gipa(inst, name) : nullptr);
}

template <typename Fn>
Fn resolveDev(PFN_vkGetDeviceProcAddr gdpa, VkDevice dev, const char* name) {
    return reinterpret_cast<Fn>(gdpa ? gdpa(dev, name) : nullptr);
}

}  // namespace

const GlobalDispatch& loadGlobalDispatch() {
    std::call_once(gLoaderOnce, []() {
        gVulkanModule = LoadLibraryA("vulkan-1.dll");
        if (!gVulkanModule) return;
        gGlobalDispatch.GetInstanceProcAddr =
            reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                GetProcAddress(gVulkanModule, "vkGetInstanceProcAddr"));
        if (!gGlobalDispatch.GetInstanceProcAddr) return;

        auto gipa = gGlobalDispatch.GetInstanceProcAddr;
        gGlobalDispatch.CreateInstance =
            resolveInst<PFN_vkCreateInstance>(gipa, nullptr, "vkCreateInstance");
        gGlobalDispatch.EnumerateInstanceVersion =
            resolveInst<PFN_vkEnumerateInstanceVersion>(gipa, nullptr, "vkEnumerateInstanceVersion");
        gGlobalDispatch.EnumerateInstanceLayerProperties =
            resolveInst<PFN_vkEnumerateInstanceLayerProperties>(
                gipa, nullptr, "vkEnumerateInstanceLayerProperties");
        gGlobalDispatch.EnumerateInstanceExtensionProperties =
            resolveInst<PFN_vkEnumerateInstanceExtensionProperties>(
                gipa, nullptr, "vkEnumerateInstanceExtensionProperties");
    });
    return gGlobalDispatch;
}

bool InstanceDispatch::load(VkInstance inst, std::string* outError) {
    *this = InstanceDispatch{};
    if (inst == VK_NULL_HANDLE) {
        if (outError) *outError = "VkInstance 为空";
        return false;
    }
    const auto& global = loadGlobalDispatch();
    if (!global.GetInstanceProcAddr) {
        if (outError) *outError = "无法加载 vulkan-1.dll 或 vkGetInstanceProcAddr";
        return false;
    }

    instance = inst;
    GetInstanceProcAddr = global.GetInstanceProcAddr;

#define LOAD_INST_REQ(field, vkName)                                              \
    do {                                                                          \
        field = resolveInst<decltype(field)>(GetInstanceProcAddr, inst, vkName);  \
        if (!field) {                                                             \
            if (outError) *outError = std::string("缺失实例函数: ") + vkName;     \
            return false;                                                         \
        }                                                                         \
    } while (0)

    LOAD_INST_REQ(GetDeviceProcAddr, "vkGetDeviceProcAddr");
    LOAD_INST_REQ(DestroyInstance, "vkDestroyInstance");
    LOAD_INST_REQ(EnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    LOAD_INST_REQ(GetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
    LOAD_INST_REQ(GetPhysicalDeviceProperties2, "vkGetPhysicalDeviceProperties2");
    LOAD_INST_REQ(GetPhysicalDeviceFeatures, "vkGetPhysicalDeviceFeatures");
    LOAD_INST_REQ(GetPhysicalDeviceFeatures2, "vkGetPhysicalDeviceFeatures2");
    LOAD_INST_REQ(GetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
    LOAD_INST_REQ(GetPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
    LOAD_INST_REQ(GetPhysicalDeviceMemoryProperties2, "vkGetPhysicalDeviceMemoryProperties2");
    LOAD_INST_REQ(EnumerateDeviceExtensionProperties, "vkEnumerateDeviceExtensionProperties");
    LOAD_INST_REQ(GetPhysicalDeviceImageFormatProperties2, "vkGetPhysicalDeviceImageFormatProperties2");
    LOAD_INST_REQ(GetPhysicalDeviceExternalSemaphoreProperties,
                  "vkGetPhysicalDeviceExternalSemaphoreProperties");
    LOAD_INST_REQ(CreateDevice, "vkCreateDevice");

#undef LOAD_INST_REQ

    // 可选 DebugUtils 函数（若未启用扩展则允许为空）
    CreateDebugUtilsMessengerEXT = resolveInst<PFN_vkCreateDebugUtilsMessengerEXT>(
        GetInstanceProcAddr, inst, "vkCreateDebugUtilsMessengerEXT");
    DestroyDebugUtilsMessengerEXT = resolveInst<PFN_vkDestroyDebugUtilsMessengerEXT>(
        GetInstanceProcAddr, inst, "vkDestroyDebugUtilsMessengerEXT");
    return true;
}

bool DeviceDispatch::load(const InstanceDispatch& inst, VkDevice dev,
                          bool requireRtFunctions,
                          bool requireWin32Export,
                          bool requireWin32Import,
                          std::string* outError) {
    *this = DeviceDispatch{};
    if (dev == VK_NULL_HANDLE || !inst.GetDeviceProcAddr) {
        if (outError) *outError = "VkDevice 或 vkGetDeviceProcAddr 无效";
        return false;
    }

    device = dev;
    auto gdpa = inst.GetDeviceProcAddr;

#define LOAD_DEV_REQ(field, vkName)                                         \
    do {                                                                    \
        field = resolveDev<decltype(field)>(gdpa, dev, vkName);             \
        if (!field) {                                                       \
            if (outError) *outError = std::string("缺失设备函数: ") + vkName;\
            return false;                                                   \
        }                                                                   \
    } while (0)

#define LOAD_DEV_OPT(field, vkName)                                         \
    do {                                                                    \
        field = resolveDev<decltype(field)>(gdpa, dev, vkName);             \
    } while (0)

    LOAD_DEV_REQ(DestroyDevice, "vkDestroyDevice");
    LOAD_DEV_REQ(DeviceWaitIdle, "vkDeviceWaitIdle");
    LOAD_DEV_REQ(GetDeviceQueue, "vkGetDeviceQueue");
    LOAD_DEV_REQ(QueueSubmit, "vkQueueSubmit");
    LOAD_DEV_REQ(QueueWaitIdle, "vkQueueWaitIdle");

    LOAD_DEV_REQ(CreateFence, "vkCreateFence");
    LOAD_DEV_REQ(DestroyFence, "vkDestroyFence");
    LOAD_DEV_REQ(WaitForFences, "vkWaitForFences");
    LOAD_DEV_REQ(ResetFences, "vkResetFences");
    LOAD_DEV_REQ(GetFenceStatus, "vkGetFenceStatus");
    LOAD_DEV_REQ(CreateSemaphore, "vkCreateSemaphore");
    LOAD_DEV_REQ(DestroySemaphore, "vkDestroySemaphore");
    if (requireRtFunctions) {
        LOAD_DEV_REQ(GetSemaphoreCounterValue, "vkGetSemaphoreCounterValue");
        LOAD_DEV_REQ(WaitSemaphores, "vkWaitSemaphores");
        LOAD_DEV_REQ(SignalSemaphore, "vkSignalSemaphore");
    } else {
        LOAD_DEV_OPT(GetSemaphoreCounterValue, "vkGetSemaphoreCounterValue");
        LOAD_DEV_OPT(WaitSemaphores, "vkWaitSemaphores");
        LOAD_DEV_OPT(SignalSemaphore, "vkSignalSemaphore");
    }

    LOAD_DEV_REQ(CreateCommandPool, "vkCreateCommandPool");
    LOAD_DEV_REQ(DestroyCommandPool, "vkDestroyCommandPool");
    LOAD_DEV_REQ(ResetCommandPool, "vkResetCommandPool");
    LOAD_DEV_REQ(AllocateCommandBuffers, "vkAllocateCommandBuffers");
    LOAD_DEV_REQ(FreeCommandBuffers, "vkFreeCommandBuffers");
    LOAD_DEV_REQ(BeginCommandBuffer, "vkBeginCommandBuffer");
    LOAD_DEV_REQ(EndCommandBuffer, "vkEndCommandBuffer");
    LOAD_DEV_REQ(ResetCommandBuffer, "vkResetCommandBuffer");

    LOAD_DEV_REQ(CreateBuffer, "vkCreateBuffer");
    LOAD_DEV_REQ(DestroyBuffer, "vkDestroyBuffer");
    LOAD_DEV_REQ(GetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
    LOAD_DEV_REQ(GetBufferMemoryRequirements2, "vkGetBufferMemoryRequirements2");
    LOAD_DEV_REQ(AllocateMemory, "vkAllocateMemory");
    LOAD_DEV_REQ(FreeMemory, "vkFreeMemory");
    LOAD_DEV_REQ(BindBufferMemory, "vkBindBufferMemory");
    LOAD_DEV_REQ(MapMemory, "vkMapMemory");
    LOAD_DEV_REQ(UnmapMemory, "vkUnmapMemory");
    LOAD_DEV_REQ(FlushMappedMemoryRanges, "vkFlushMappedMemoryRanges");

    LOAD_DEV_REQ(CreateImage, "vkCreateImage");
    LOAD_DEV_REQ(DestroyImage, "vkDestroyImage");
    LOAD_DEV_REQ(GetImageMemoryRequirements, "vkGetImageMemoryRequirements");
    LOAD_DEV_REQ(GetImageMemoryRequirements2, "vkGetImageMemoryRequirements2");
    LOAD_DEV_REQ(BindImageMemory, "vkBindImageMemory");
    LOAD_DEV_REQ(CreateImageView, "vkCreateImageView");
    LOAD_DEV_REQ(DestroyImageView, "vkDestroyImageView");

    LOAD_DEV_REQ(CreateDescriptorPool, "vkCreateDescriptorPool");
    LOAD_DEV_REQ(DestroyDescriptorPool, "vkDestroyDescriptorPool");
    LOAD_DEV_REQ(CreateDescriptorSetLayout, "vkCreateDescriptorSetLayout");
    LOAD_DEV_REQ(DestroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
    LOAD_DEV_REQ(AllocateDescriptorSets, "vkAllocateDescriptorSets");
    LOAD_DEV_REQ(FreeDescriptorSets, "vkFreeDescriptorSets");
    LOAD_DEV_REQ(UpdateDescriptorSets, "vkUpdateDescriptorSets");
    LOAD_DEV_REQ(CreatePipelineLayout, "vkCreatePipelineLayout");
    LOAD_DEV_REQ(DestroyPipelineLayout, "vkDestroyPipelineLayout");
    LOAD_DEV_REQ(CreateShaderModule, "vkCreateShaderModule");
    LOAD_DEV_REQ(DestroyShaderModule, "vkDestroyShaderModule");
    LOAD_DEV_REQ(CreateComputePipelines, "vkCreateComputePipelines");
    LOAD_DEV_REQ(DestroyPipeline, "vkDestroyPipeline");

    LOAD_DEV_REQ(CmdPipelineBarrier, "vkCmdPipelineBarrier");
    LOAD_DEV_REQ(CmdBindPipeline, "vkCmdBindPipeline");
    LOAD_DEV_REQ(CmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    LOAD_DEV_REQ(CmdPushConstants, "vkCmdPushConstants");
    LOAD_DEV_REQ(CmdDispatch, "vkCmdDispatch");
    LOAD_DEV_REQ(CmdDispatchIndirect, "vkCmdDispatchIndirect");
    LOAD_DEV_REQ(CmdCopyBuffer, "vkCmdCopyBuffer");
    LOAD_DEV_REQ(CmdFillBuffer, "vkCmdFillBuffer");
    LOAD_DEV_REQ(CmdCopyImage, "vkCmdCopyImage");
    LOAD_DEV_REQ(CmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
    LOAD_DEV_REQ(CmdBlitImage, "vkCmdBlitImage");
    LOAD_DEV_REQ(CmdClearColorImage, "vkCmdClearColorImage");

    LOAD_DEV_REQ(CreateQueryPool, "vkCreateQueryPool");
    LOAD_DEV_REQ(DestroyQueryPool, "vkDestroyQueryPool");
    LOAD_DEV_REQ(CmdResetQueryPool, "vkCmdResetQueryPool");
    LOAD_DEV_REQ(CmdWriteTimestamp, "vkCmdWriteTimestamp");
    LOAD_DEV_REQ(GetQueryPoolResults, "vkGetQueryPoolResults");

    if (requireRtFunctions) {
        // Vulkan 1.2 核心命令 vkGetBufferDeviceAddress，同时兼容 KHR 别名
        GetBufferDeviceAddress = resolveDev<PFN_vkGetBufferDeviceAddress>(
            gdpa, dev, "vkGetBufferDeviceAddress");
        if (!GetBufferDeviceAddress) {
            GetBufferDeviceAddress = resolveDev<PFN_vkGetBufferDeviceAddress>(
                gdpa, dev, "vkGetBufferDeviceAddressKHR");
        }
        if (!GetBufferDeviceAddress) {
            if (outError) *outError = "缺失设备函数: vkGetBufferDeviceAddress";
            return false;
        }
        LOAD_DEV_REQ(CreateAccelerationStructureKHR, "vkCreateAccelerationStructureKHR");
        LOAD_DEV_REQ(DestroyAccelerationStructureKHR, "vkDestroyAccelerationStructureKHR");
        LOAD_DEV_REQ(GetAccelerationStructureBuildSizesKHR,
                     "vkGetAccelerationStructureBuildSizesKHR");
        LOAD_DEV_REQ(GetAccelerationStructureDeviceAddressKHR,
                     "vkGetAccelerationStructureDeviceAddressKHR");
        LOAD_DEV_REQ(CmdBuildAccelerationStructuresKHR, "vkCmdBuildAccelerationStructuresKHR");
    } else {
        LOAD_DEV_OPT(GetBufferDeviceAddress, "vkGetBufferDeviceAddress");
    }

    if (requireWin32Export) {
        LOAD_DEV_REQ(GetMemoryWin32HandleKHR, "vkGetMemoryWin32HandleKHR");
        LOAD_DEV_REQ(GetSemaphoreWin32HandleKHR, "vkGetSemaphoreWin32HandleKHR");
    } else {
        LOAD_DEV_OPT(GetMemoryWin32HandleKHR, "vkGetMemoryWin32HandleKHR");
        LOAD_DEV_OPT(GetSemaphoreWin32HandleKHR, "vkGetSemaphoreWin32HandleKHR");
    }

    if (requireWin32Import) {
        LOAD_DEV_REQ(ImportSemaphoreWin32HandleKHR, "vkImportSemaphoreWin32HandleKHR");
    } else {
        LOAD_DEV_OPT(ImportSemaphoreWin32HandleKHR, "vkImportSemaphoreWin32HandleKHR");
    }

#undef LOAD_DEV_REQ
#undef LOAD_DEV_OPT
    return true;
}

}  // namespace mcptracer::device
