// Minimal Vulkan ray tracing core: device setup, buffer allocation,
// bottom-level and top-level acceleration structure construction.
#pragma once

#include "mcptracer/vk_loader.h"

#include <cstdint>
#include <vector>
#include <windows.h>

namespace mcptracer::rt {

struct Context {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue computeQueue = VK_NULL_HANDLE;
    uint32_t computeQueueFamily = 0;
    VkCommandPool commandPool = VK_NULL_HANDLE;

    // Create instance + select the gpuIndex-th RT-capable GPU + create device
    // with RT features. Call twice with different names to build two devices
    // on the same GPU (M2.3 cross-device external memory).
    bool init(const char* appName = "mcptracer", int gpuIndex = 0);
    void shutdown();
};

struct Buffer {
    VkBuffer handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    void* mapped = nullptr;

    bool create(Context& ctx, VkDeviceSize size, VkBufferUsageFlags usage,
                VkMemoryPropertyFlags props);
    // Variant whose backing memory is exportable as an opaque Win32 handle.
    bool createExportable(Context& ctx, VkDeviceSize size, VkBufferUsageFlags usage);
    // Releases a foreign handle's ownership (CloseHandle; does not free device
    // memory of the importing side).
    void destroy(Context& ctx);

    // Export the backing memory as a Win32 HANDLE. Caller owns the handle.
    HANDLE exportWin32(Context& ctx);
    // Import a foreign Win32 HANDLE (from another VkDevice/GPU) as this
    // buffer's memory. Size must match the exporter's allocation.
    bool importWin32(Context& ctx, HANDLE handle, VkDeviceSize byteSize);

    void upload(Context& ctx, const void* data, VkDeviceSize byteSize);
    VkDeviceAddress deviceAddress(Context& ctx);
};

// A 2D image whose memory can cross VkDevice boundaries via Win32 handles.
// Used to hand the ray-traced frame to the game's device (compose path).
struct ExternalImage {
    VkImage handle = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;

    bool createExportable(Context& ctx, uint32_t w, uint32_t h, VkFormat fmt,
                          VkImageUsageFlags usage);
    HANDLE exportWin32(Context& ctx);
    // Import a foreign handle; creates the image + view on this device.
    // The image is left in GENERAL layout (matching the exporter's final
    // layout) and ready for sampling / transfer.
    bool importFrom(Context& ctx, HANDLE handle, uint32_t w, uint32_t hgt,
                    VkFormat fmt, VkImageUsageFlags usage);
    void destroy(Context& ctx);
};

uint32_t findMemoryType(Context& ctx, uint32_t typeBits, VkMemoryPropertyFlags props);

struct Blas {
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    Buffer backing;   // AS storage buffer
    VkDeviceAddress address = 0;
    Buffer scratch;

    // triangles: array of 3 vertices per triangle (VK_FORMAT_R32G32B32_SFLOAT).
    // vertices: flat float array (x,y,z per vertex).
    bool build(Context& ctx, const std::vector<float>& vertices,
               uint32_t vertexStride, uint32_t triangleCount);
    void destroy(Context& ctx);
};

struct Tlas {
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    Buffer backing;   // AS storage buffer
    VkDeviceAddress address = 0;
    Buffer scratch;
    Buffer instanceBuffer;

    // instances: BLAS device addresses with optional transform (identity here).
    // customIndices (optional): per-instance gl_InstanceCustomIndexEXT value.
    // transforms (optional): row-major 3x4 matrices, one per instance.
    bool build(Context& ctx, const std::vector<VkDeviceAddress>& blasAddresses,
               const std::vector<uint32_t>& customIndices = {},
               const std::vector<float>& transforms = {});
    void destroy(Context& ctx);
};

}  // namespace mcptracer::rt
