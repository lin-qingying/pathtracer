#include "mcptracer/vk_loader.h"

#include <cstdio>

namespace mcptracer::vk {

static HMODULE g_loader = nullptr;
static VkInstance g_instance = VK_NULL_HANDLE;
static PFN_vkGetInstanceProcAddr g_gipa = nullptr;

// Define all function pointer globals.
PFN_vkCreateInstance fpCreateInstance = nullptr;
PFN_vkDestroyInstance fpDestroyInstance = nullptr;
PFN_vkEnumeratePhysicalDevices fpEnumeratePhysicalDevices = nullptr;
PFN_vkGetPhysicalDeviceProperties fpGetPhysicalDeviceProperties = nullptr;
PFN_vkEnumerateDeviceExtensionProperties fpEnumerateDeviceExtensionProperties = nullptr;
PFN_vkGetPhysicalDeviceFeatures2 fpGetPhysicalDeviceFeatures2 = nullptr;
PFN_vkGetPhysicalDeviceQueueFamilyProperties fpGetPhysicalDeviceQueueFamilyProperties = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties fpGetPhysicalDeviceMemoryProperties = nullptr;
PFN_vkCreateDevice fpCreateDevice = nullptr;
PFN_vkDestroyDevice fpDestroyDevice = nullptr;
PFN_vkGetDeviceQueue fpGetDeviceQueue = nullptr;

PFN_vkCreateBuffer fpCreateBuffer = nullptr;
PFN_vkDestroyBuffer fpDestroyBuffer = nullptr;
PFN_vkGetBufferMemoryRequirements fpGetBufferMemoryRequirements = nullptr;
PFN_vkAllocateMemory fpAllocateMemory = nullptr;
PFN_vkFreeMemory fpFreeMemory = nullptr;
PFN_vkBindBufferMemory fpBindBufferMemory = nullptr;
PFN_vkMapMemory fpMapMemory = nullptr;
PFN_vkUnmapMemory fpUnmapMemory = nullptr;
PFN_vkFlushMappedMemoryRanges fpFlushMappedMemoryRanges = nullptr;

PFN_vkCreateCommandPool fpCreateCommandPool = nullptr;
PFN_vkDestroyCommandPool fpDestroyCommandPool = nullptr;
PFN_vkAllocateCommandBuffers fpAllocateCommandBuffers = nullptr;
PFN_vkBeginCommandBuffer fpBeginCommandBuffer = nullptr;
PFN_vkEndCommandBuffer fpEndCommandBuffer = nullptr;
PFN_vkQueueSubmit fpQueueSubmit = nullptr;
PFN_vkQueueWaitIdle fpQueueWaitIdle = nullptr;
PFN_vkCreateFence fpCreateFence = nullptr;
PFN_vkDestroyFence fpDestroyFence = nullptr;
PFN_vkWaitForFences fpWaitForFences = nullptr;
PFN_vkResetFences fpResetFences = nullptr;
PFN_vkFreeCommandBuffers fpFreeCommandBuffers = nullptr;

PFN_vkCreateImage fpCreateImage = nullptr;
PFN_vkDestroyImage fpDestroyImage = nullptr;
PFN_vkGetImageMemoryRequirements fpGetImageMemoryRequirements = nullptr;
PFN_vkBindImageMemory fpBindImageMemory = nullptr;
PFN_vkCreateImageView fpCreateImageView = nullptr;
PFN_vkDestroyImageView fpDestroyImageView = nullptr;
PFN_vkCmdCopyImageToBuffer fpCmdCopyImageToBuffer = nullptr;
PFN_vkCmdCopyImage fpCmdCopyImage = nullptr;
PFN_vkCmdClearColorImage fpCmdClearColorImage = nullptr;
PFN_vkCmdUpdateBuffer fpCmdUpdateBuffer = nullptr;

PFN_vkCreateDescriptorPool fpCreateDescriptorPool = nullptr;
PFN_vkDestroyDescriptorPool fpDestroyDescriptorPool = nullptr;
PFN_vkCreateDescriptorSetLayout fpCreateDescriptorSetLayout = nullptr;
PFN_vkDestroyDescriptorSetLayout fpDestroyDescriptorSetLayout = nullptr;
PFN_vkAllocateDescriptorSets fpAllocateDescriptorSets = nullptr;
PFN_vkFreeDescriptorSets fpFreeDescriptorSets = nullptr;
PFN_vkUpdateDescriptorSets fpUpdateDescriptorSets = nullptr;
PFN_vkCreatePipelineLayout fpCreatePipelineLayout = nullptr;
PFN_vkDestroyPipelineLayout fpDestroyPipelineLayout = nullptr;
PFN_vkCreateShaderModule fpCreateShaderModule = nullptr;
PFN_vkDestroyShaderModule fpDestroyShaderModule = nullptr;
PFN_vkCreateComputePipelines fpCreateComputePipelines = nullptr;
PFN_vkDestroyPipeline fpDestroyPipeline = nullptr;

PFN_vkCmdPipelineBarrier fpCmdPipelineBarrier = nullptr;
PFN_vkCmdBindPipeline fpCmdBindPipeline = nullptr;
PFN_vkCmdBindDescriptorSets fpCmdBindDescriptorSets = nullptr;
PFN_vkCmdDispatch fpCmdDispatch = nullptr;

PFN_vkCreateAccelerationStructureKHR fpCreateAccelerationStructureKHR = nullptr;
PFN_vkDestroyAccelerationStructureKHR fpDestroyAccelerationStructureKHR = nullptr;
PFN_vkGetAccelerationStructureBuildSizesKHR fpGetAccelerationStructureBuildSizesKHR = nullptr;
PFN_vkGetAccelerationStructureDeviceAddressKHR fpGetAccelerationStructureDeviceAddressKHR = nullptr;
PFN_vkBuildAccelerationStructuresKHR fpBuildAccelerationStructuresKHR = nullptr;
PFN_vkCmdBuildAccelerationStructuresKHR fpCmdBuildAccelerationStructuresKHR = nullptr;
PFN_vkGetBufferDeviceAddressKHR fpGetBufferDeviceAddressKHR = nullptr;

PFN_vkGetMemoryWin32HandleKHR fpGetMemoryWin32HandleKHR = nullptr;
PFN_vkGetMemoryWin32HandlePropertiesKHR fpGetMemoryWin32HandlePropertiesKHR = nullptr;

namespace {

template <typename T>
T getInst(VkInstance inst, const char* name) {
    return reinterpret_cast<T>(g_gipa(inst, name));
}

template <typename T>
T getDev(VkDevice dev, const char* name) {
    // Resolve via the device's dispatchable object through the loader
    // trampoline chain; needed for device-level extension functions whose
    // instance trampoline misbehaves on some drivers.
    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        g_gipa(g_instance, "vkGetDeviceProcAddr"));
    return reinterpret_cast<T>(gdpa(dev, name));
}

}  // namespace

bool loadLoader() {
    g_loader = LoadLibraryA("vulkan-1.dll");
    if (!g_loader) return false;
    g_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(g_loader, "vkGetInstanceProcAddr"));
    if (!g_gipa) return false;
    fpCreateInstance = getInst<PFN_vkCreateInstance>(nullptr, "vkCreateInstance");
    fpDestroyInstance = getInst<PFN_vkDestroyInstance>(nullptr, "vkDestroyInstance");
    return fpCreateInstance != nullptr;
}

PFN_vkGetInstanceProcAddr getInstanceProcAddr() { return g_gipa; }

VkInstanceCreateInfo defaultInstanceInfo(const char* appName, uint32_t apiVersion) {
    static VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = appName;
    app.apiVersion = apiVersion;
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    return ici;
}

void loadInstanceFunctions(VkInstance instance) {
    g_instance = instance;
#define LOAD_INST(fn, vkname) fn = getInst<decltype(fn)>(instance, vkname)
    LOAD_INST(fpEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    LOAD_INST(fpGetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
    LOAD_INST(fpEnumerateDeviceExtensionProperties, "vkEnumerateDeviceExtensionProperties");
    LOAD_INST(fpGetPhysicalDeviceFeatures2, "vkGetPhysicalDeviceFeatures2");
    LOAD_INST(fpGetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
    LOAD_INST(fpGetPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
    LOAD_INST(fpCreateDevice, "vkCreateDevice");
    LOAD_INST(fpDestroyDevice, "vkDestroyDevice");
    LOAD_INST(fpGetDeviceQueue, "vkGetDeviceQueue");
#undef LOAD_INST
}

void loadDeviceFunctions(VkInstance instance, VkDevice device) {
    g_instance = instance;
#define LOAD_DEV(fn, vkname) fn = getInst<decltype(fn)>(instance, vkname)
#define LOAD_DEV_DEVICE(fn, vkname) fn = getDev<decltype(fn)>(device, vkname)
    // Win32 external-memory helpers must come from the device dispatch table;
    // the instance trampoline returns wrong results on some drivers.
    LOAD_DEV_DEVICE(fpGetMemoryWin32HandleKHR, "vkGetMemoryWin32HandleKHR");
    LOAD_DEV_DEVICE(fpGetMemoryWin32HandlePropertiesKHR, "vkGetMemoryWin32HandlePropertiesKHR");
    LOAD_DEV(fpCreateBuffer, "vkCreateBuffer");
    LOAD_DEV(fpDestroyBuffer, "vkDestroyBuffer");
    LOAD_DEV(fpGetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
    LOAD_DEV(fpAllocateMemory, "vkAllocateMemory");
    LOAD_DEV(fpFreeMemory, "vkFreeMemory");
    LOAD_DEV(fpBindBufferMemory, "vkBindBufferMemory");
    LOAD_DEV(fpMapMemory, "vkMapMemory");
    LOAD_DEV(fpUnmapMemory, "vkUnmapMemory");
    LOAD_DEV(fpFlushMappedMemoryRanges, "vkFlushMappedMemoryRanges");
    LOAD_DEV(fpCreateCommandPool, "vkCreateCommandPool");
    LOAD_DEV(fpDestroyCommandPool, "vkDestroyCommandPool");
    LOAD_DEV(fpAllocateCommandBuffers, "vkAllocateCommandBuffers");
    LOAD_DEV(fpBeginCommandBuffer, "vkBeginCommandBuffer");
    LOAD_DEV(fpEndCommandBuffer, "vkEndCommandBuffer");
    LOAD_DEV(fpQueueSubmit, "vkQueueSubmit");
    LOAD_DEV(fpQueueWaitIdle, "vkQueueWaitIdle");
    LOAD_DEV(fpCreateFence, "vkCreateFence");
    LOAD_DEV(fpDestroyFence, "vkDestroyFence");
    LOAD_DEV(fpWaitForFences, "vkWaitForFences");
    LOAD_DEV(fpResetFences, "vkResetFences");
    LOAD_DEV(fpFreeCommandBuffers, "vkFreeCommandBuffers");
    LOAD_DEV(fpCreateImage, "vkCreateImage");
    LOAD_DEV(fpDestroyImage, "vkDestroyImage");
    LOAD_DEV(fpGetImageMemoryRequirements, "vkGetImageMemoryRequirements");
    LOAD_DEV(fpBindImageMemory, "vkBindImageMemory");
    LOAD_DEV(fpCreateImageView, "vkCreateImageView");
    LOAD_DEV(fpDestroyImageView, "vkDestroyImageView");
    LOAD_DEV(fpCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer");
    LOAD_DEV(fpCmdCopyImage, "vkCmdCopyImage");
    LOAD_DEV(fpCmdClearColorImage, "vkCmdClearColorImage");
    LOAD_DEV(fpCmdUpdateBuffer, "vkCmdUpdateBuffer");
    LOAD_DEV(fpCreateDescriptorPool, "vkCreateDescriptorPool");
    LOAD_DEV(fpDestroyDescriptorPool, "vkDestroyDescriptorPool");
    LOAD_DEV(fpCreateDescriptorSetLayout, "vkCreateDescriptorSetLayout");
    LOAD_DEV(fpDestroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
    LOAD_DEV(fpAllocateDescriptorSets, "vkAllocateDescriptorSets");
    LOAD_DEV(fpFreeDescriptorSets, "vkFreeDescriptorSets");
    LOAD_DEV(fpUpdateDescriptorSets, "vkUpdateDescriptorSets");
    LOAD_DEV(fpCreatePipelineLayout, "vkCreatePipelineLayout");
    LOAD_DEV(fpDestroyPipelineLayout, "vkDestroyPipelineLayout");
    LOAD_DEV(fpCreateShaderModule, "vkCreateShaderModule");
    LOAD_DEV(fpDestroyShaderModule, "vkDestroyShaderModule");
    LOAD_DEV(fpCreateComputePipelines, "vkCreateComputePipelines");
    LOAD_DEV(fpDestroyPipeline, "vkDestroyPipeline");
    LOAD_DEV(fpCmdPipelineBarrier, "vkCmdPipelineBarrier");
    LOAD_DEV(fpCmdBindPipeline, "vkCmdBindPipeline");
    LOAD_DEV(fpCmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    LOAD_DEV(fpCmdDispatch, "vkCmdDispatch");
    LOAD_DEV(fpCreateAccelerationStructureKHR, "vkCreateAccelerationStructureKHR");
    LOAD_DEV(fpDestroyAccelerationStructureKHR, "vkDestroyAccelerationStructureKHR");
    LOAD_DEV(fpGetAccelerationStructureBuildSizesKHR, "vkGetAccelerationStructureBuildSizesKHR");
    LOAD_DEV(fpGetAccelerationStructureDeviceAddressKHR, "vkGetAccelerationStructureDeviceAddressKHR");
    LOAD_DEV(fpBuildAccelerationStructuresKHR, "vkBuildAccelerationStructuresKHR");
    LOAD_DEV(fpCmdBuildAccelerationStructuresKHR, "vkCmdBuildAccelerationStructuresKHR");
    LOAD_DEV(fpGetBufferDeviceAddressKHR, "vkGetBufferDeviceAddressKHR");
    // Win32 external-memory functions already loaded via device dispatch above.
#undef LOAD_DEV
    (void)device;
}

}  // namespace mcptracer::vk
