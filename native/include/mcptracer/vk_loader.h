// Dynamic Vulkan loader: LoadLibrary("vulkan-1.dll") + vkGetInstanceProcAddr.
// Avoids requiring vulkan-1.lib. Loads instance and device entry points on demand.
#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

namespace mcptracer::vk {

// Global entry points (available before instance creation).
bool loadLoader();
// Exposes vkGetInstanceProcAddr for foreign-device consumers (compose bridge).
PFN_vkGetInstanceProcAddr getInstanceProcAddr();
VkInstanceCreateInfo defaultInstanceInfo(const char* appName, uint32_t apiVersion);

// Instance-level entry points. Call after creating the instance.
void loadInstanceFunctions(VkInstance instance);

// Device-level entry points. Call after creating the device.
void loadDeviceFunctions(VkInstance instance, VkDevice device);

// Function pointers (namespace-scope, single global loader state).
extern PFN_vkCreateInstance fpCreateInstance;
extern PFN_vkDestroyInstance fpDestroyInstance;
extern PFN_vkEnumeratePhysicalDevices fpEnumeratePhysicalDevices;
extern PFN_vkGetPhysicalDeviceProperties fpGetPhysicalDeviceProperties;
extern PFN_vkEnumerateDeviceExtensionProperties fpEnumerateDeviceExtensionProperties;
extern PFN_vkGetPhysicalDeviceFeatures2 fpGetPhysicalDeviceFeatures2;
extern PFN_vkGetPhysicalDeviceQueueFamilyProperties fpGetPhysicalDeviceQueueFamilyProperties;
extern PFN_vkGetPhysicalDeviceMemoryProperties fpGetPhysicalDeviceMemoryProperties;
extern PFN_vkCreateDevice fpCreateDevice;
extern PFN_vkDestroyDevice fpDestroyDevice;
extern PFN_vkGetDeviceQueue fpGetDeviceQueue;

extern PFN_vkCreateBuffer fpCreateBuffer;
extern PFN_vkDestroyBuffer fpDestroyBuffer;
extern PFN_vkGetBufferMemoryRequirements fpGetBufferMemoryRequirements;
extern PFN_vkAllocateMemory fpAllocateMemory;
extern PFN_vkFreeMemory fpFreeMemory;
extern PFN_vkBindBufferMemory fpBindBufferMemory;
extern PFN_vkMapMemory fpMapMemory;
extern PFN_vkUnmapMemory fpUnmapMemory;
extern PFN_vkFlushMappedMemoryRanges fpFlushMappedMemoryRanges;

extern PFN_vkCreateCommandPool fpCreateCommandPool;
extern PFN_vkDestroyCommandPool fpDestroyCommandPool;
extern PFN_vkAllocateCommandBuffers fpAllocateCommandBuffers;
extern PFN_vkBeginCommandBuffer fpBeginCommandBuffer;
extern PFN_vkEndCommandBuffer fpEndCommandBuffer;
extern PFN_vkQueueSubmit fpQueueSubmit;
extern PFN_vkQueueWaitIdle fpQueueWaitIdle;
extern PFN_vkCreateFence fpCreateFence;
extern PFN_vkDestroyFence fpDestroyFence;
extern PFN_vkWaitForFences fpWaitForFences;
extern PFN_vkResetFences fpResetFences;
extern PFN_vkFreeCommandBuffers fpFreeCommandBuffers;

// Images.
extern PFN_vkCreateImage fpCreateImage;
extern PFN_vkDestroyImage fpDestroyImage;
extern PFN_vkGetImageMemoryRequirements fpGetImageMemoryRequirements;
extern PFN_vkBindImageMemory fpBindImageMemory;
extern PFN_vkCreateImageView fpCreateImageView;
extern PFN_vkDestroyImageView fpDestroyImageView;
extern PFN_vkCmdCopyImageToBuffer fpCmdCopyImageToBuffer;
extern PFN_vkCmdCopyImage fpCmdCopyImage;
extern PFN_vkCmdClearColorImage fpCmdClearColorImage;
extern PFN_vkCmdUpdateBuffer fpCmdUpdateBuffer;

// Descriptors / pipelines.
extern PFN_vkCreateDescriptorPool fpCreateDescriptorPool;
extern PFN_vkDestroyDescriptorPool fpDestroyDescriptorPool;
extern PFN_vkCreateDescriptorSetLayout fpCreateDescriptorSetLayout;
extern PFN_vkDestroyDescriptorSetLayout fpDestroyDescriptorSetLayout;
extern PFN_vkAllocateDescriptorSets fpAllocateDescriptorSets;
extern PFN_vkFreeDescriptorSets fpFreeDescriptorSets;
extern PFN_vkUpdateDescriptorSets fpUpdateDescriptorSets;
extern PFN_vkCreatePipelineLayout fpCreatePipelineLayout;
extern PFN_vkDestroyPipelineLayout fpDestroyPipelineLayout;
extern PFN_vkCreateShaderModule fpCreateShaderModule;
extern PFN_vkDestroyShaderModule fpDestroyShaderModule;
extern PFN_vkCreateComputePipelines fpCreateComputePipelines;
extern PFN_vkDestroyPipeline fpDestroyPipeline;

// Command recording.
extern PFN_vkCmdPipelineBarrier fpCmdPipelineBarrier;
extern PFN_vkCmdBindPipeline fpCmdBindPipeline;
extern PFN_vkCmdBindDescriptorSets fpCmdBindDescriptorSets;
extern PFN_vkCmdDispatch fpCmdDispatch;

// Ray tracing entry points.
extern PFN_vkCreateAccelerationStructureKHR fpCreateAccelerationStructureKHR;
extern PFN_vkDestroyAccelerationStructureKHR fpDestroyAccelerationStructureKHR;
extern PFN_vkGetAccelerationStructureBuildSizesKHR fpGetAccelerationStructureBuildSizesKHR;
extern PFN_vkGetAccelerationStructureDeviceAddressKHR fpGetAccelerationStructureDeviceAddressKHR;
extern PFN_vkBuildAccelerationStructuresKHR fpBuildAccelerationStructuresKHR;
extern PFN_vkCmdBuildAccelerationStructuresKHR fpCmdBuildAccelerationStructuresKHR;
extern PFN_vkGetBufferDeviceAddressKHR fpGetBufferDeviceAddressKHR;

// Win32 external memory (export + import).
extern PFN_vkGetMemoryWin32HandleKHR fpGetMemoryWin32HandleKHR;
extern PFN_vkGetMemoryWin32HandlePropertiesKHR fpGetMemoryWin32HandlePropertiesKHR;

}  // namespace mcptracer::vk
