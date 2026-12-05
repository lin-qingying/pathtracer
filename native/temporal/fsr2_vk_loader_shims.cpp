// 为官方 AMD FidelityFX FSR 2 Vulkan 后端提供 5 个物理设备级 Vulkan 符号的动态转发。
// 本项目不静态链接 vulkan-1.lib，所有 Vulkan 入口统一动态解析自系统 vulkan-1.dll；
// 借此可直接无修改编译 native/third_party/fsr2 官方源码。
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <mutex>

namespace {

std::once_flag gShimOnce;
HMODULE gVkMod = nullptr;

PFN_vkEnumerateDeviceExtensionProperties pfnEnumDevExts = nullptr;
PFN_vkGetPhysicalDeviceProperties pfnGetPhysProps = nullptr;
PFN_vkGetPhysicalDeviceProperties2 pfnGetPhysProps2 = nullptr;
PFN_vkGetPhysicalDeviceFeatures2 pfnGetPhysFeats2 = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties pfnGetPhysMemProps = nullptr;
PFN_vkGetDeviceProcAddr pfnGetDevProcAddr = nullptr;

void ensureLoaded() {
    std::call_once(gShimOnce, []() {
        gVkMod = LoadLibraryA("vulkan-1.dll");
        if (!gVkMod) return;
        pfnEnumDevExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
            GetProcAddress(gVkMod, "vkEnumerateDeviceExtensionProperties"));
        pfnGetPhysProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            GetProcAddress(gVkMod, "vkGetPhysicalDeviceProperties"));
        pfnGetPhysProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
            GetProcAddress(gVkMod, "vkGetPhysicalDeviceProperties2"));
        pfnGetPhysFeats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            GetProcAddress(gVkMod, "vkGetPhysicalDeviceFeatures2"));
        pfnGetPhysMemProps = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
            GetProcAddress(gVkMod, "vkGetPhysicalDeviceMemoryProperties"));
        pfnGetDevProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            GetProcAddress(gVkMod, "vkGetDeviceProcAddr"));
    });
}

}  // namespace

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char* pLayerName,
    uint32_t* pPropertyCount,
    VkExtensionProperties* pProperties) {
    ensureLoaded();
    return pfnEnumDevExts
               ? pfnEnumDevExts(physicalDevice, pLayerName, pPropertyCount, pProperties)
               : VK_ERROR_INITIALIZATION_FAILED;
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties* pProperties) {
    ensureLoaded();
    if (pfnGetPhysProps) pfnGetPhysProps(physicalDevice, pProperties);
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceProperties2* pProperties) {
    ensureLoaded();
    if (pfnGetPhysProps2) pfnGetPhysProps2(physicalDevice, pProperties);
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2* pFeatures) {
    ensureLoaded();
    if (pfnGetPhysFeats2) pfnGetPhysFeats2(physicalDevice, pFeatures);
}

VKAPI_ATTR void VKAPI_CALL vkGetPhysicalDeviceMemoryProperties(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceMemoryProperties* pMemoryProperties) {
    ensureLoaded();
    if (pfnGetPhysMemProps) pfnGetPhysMemProps(physicalDevice, pMemoryProperties);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(
    VkDevice device,
    const char* pName) {
    ensureLoaded();
    return pfnGetDevProcAddr ? pfnGetDevProcAddr(device, pName) : nullptr;
}

}  // extern "C"
