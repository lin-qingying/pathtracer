// Compose bridge (P9 path): imports the self-render-device's image into the
// GAME's VkDevice and blits it onto the game's swapchain-accessible image.
//
// Runtime wiring (game device/queue/image handles come from renderpearl) is
// validated in-game; everything below is loader-driven and self-contained so
// the spike suite cannot accidentally depend on game internals.
//
// ABI:
//   ptComposeInit(gameDevice, gameQueue, queueFamily, dstImage, w, h, format)
//       -> prepare a compose context on the game device. format = VkFormat of
//          the destination (swapchain image, e.g. 37 = B8G8R8A8_UNORM).
//   ptComposeBlit(srcHandle, w, h)
//       -> import one Win32 HANDLE (from Renderer::exportImageHandle), blit
//          onto dstImage, submit + wait. Returns 0 on success.
#include "mcptracer/vk_loader.h"

#include <jni.h>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace {

using namespace mcptracer;

struct GameCtx {
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    VkImage dstImage = VK_NULL_HANDLE;
    VkImage srcImage = VK_NULL_HANDLE;      // imported per blit
    VkDeviceMemory srcMemory = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat dstFormat = VK_FORMAT_UNDEFINED;

    // Device-dispatched functions (loaded via vkGetDeviceProcAddr).
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkBindImageMemory bindImageMemory = nullptr;
    PFN_vkGetImageMemoryRequirements getImageMemoryRequirements = nullptr;
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkFreeCommandBuffers freeCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    PFN_vkCmdBlitImage cmdBlitImage = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
    PFN_vkGetMemoryWin32HandlePropertiesKHR getMemoryWin32HandleProperties = nullptr;

    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    bool ready = false;
};

GameCtx g;
std::mutex gMutex;

#define GDPA(fn, name) \
    g.fn = reinterpret_cast<decltype(g.fn)>( \
        gdpa ? gdpa(g.device, name) : resolve(name)); \
    if (!g.fn) { std::fprintf(stderr, "[compose] missing %s\n", name); return -2; }

VkResult importSrc(GameCtx& c, HANDLE h, uint32_t w, uint32_t hgt, VkFormat fmt) {
    // Image (blit src; content arrives in GENERAL layout from the renderer).
    VkExternalMemoryImageCreateInfoKHR emi{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO_KHR};
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &emi;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, hgt, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkResult vr = c.createImage(c.device, &ici, nullptr, &c.srcImage);
    if (vr != VK_SUCCESS) return vr;

    VkMemoryRequirements req{};
    c.getImageMemoryRequirements(c.device, c.srcImage, &req);
    // Same-GPU: the exporter's memory type is valid here (verified in
    // m2-external-import.md; handleProperties query is unreliable on NV).
    VkImportMemoryWin32HandleInfoKHR imai{
        VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imai.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    imai.handle = h;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &imai;
    mai.allocationSize = req.size;
    // Prefer the driver's handle properties; on NVIDIA cross-instance queries
    // can fail (-3), in which case use type 0 (same-GPU, verified in the
    // cross-device spike) as a documented fallback.
    uint32_t mt = 0;
    VkMemoryWin32HandlePropertiesKHR hp{
        VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    if (c.getMemoryWin32HandleProperties &&
        c.getMemoryWin32HandleProperties(c.device,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT, h, &hp)
            == VK_SUCCESS && hp.memoryTypeBits != 0) {
        for (uint32_t i = 0; i < 32; ++i) {
            if (hp.memoryTypeBits & (1u << i)) { mt = i; break; }
        }
    } else {
        std::fprintf(stderr, "[compose] handleProperties unavailable; using type 0\n");
    }
    mai.memoryTypeIndex = mt;
    vr = c.allocateMemory(c.device, &mai, nullptr, &c.srcMemory);
    if (vr != VK_SUCCESS) return vr;
    return c.bindImageMemory(c.device, c.srcImage, c.srcMemory, 0);
}

int blitOnce(HANDLE srcHandle, uint32_t w, uint32_t h) {
    GameCtx& c = g;
    if (!c.ready) return -1;
    VkResult vr = importSrc(c, srcHandle, w, h, VK_FORMAT_R8G8B8A8_UNORM);
    if (vr != VK_SUCCESS) {
        std::fprintf(stderr, "[compose] import failed %d\n", int(vr));
        return -3;
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    c.beginCommandBuffer(c.cmd, &bi);

    // dst: UNDEFINED -> TRANSFER_DST; src stays GENERAL (blit src allowed).
    VkImageMemoryBarrier db{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    db.srcAccessMask = 0;
    db.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    db.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    db.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    db.image = c.dstImage;
    db.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    c.cmdPipelineBarrier(c.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &db);

    VkImageBlit region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffsets[1] = {int32_t(w), int32_t(h), 1};
    region.dstOffsets[1] = {int32_t(c.width), int32_t(c.height), 1};
    c.cmdBlitImage(c.cmd, c.srcImage, VK_IMAGE_LAYOUT_GENERAL,
                   c.dstImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &region, VK_FILTER_LINEAR);

    // dst back to GENERAL (renderpearl expects its images usable).
    db.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    db.dstAccessMask = 0;
    db.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    db.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    c.cmdPipelineBarrier(c.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &db);
    c.endCommandBuffer(c.cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &c.cmd;
    vr = c.queueSubmit(c.queue, 1, &si, VK_NULL_HANDLE);
    if (vr == VK_SUCCESS) c.queueWaitIdle(c.queue);

    // Cleanup imported objects (memory is imported, not owned; do not free
    // the foreign handle).
    c.destroyImage(c.device, c.srcImage, nullptr);
    c.srcImage = VK_NULL_HANDLE;
    c.srcMemory = VK_NULL_HANDLE;
    return vr == VK_SUCCESS ? 0 : -4;
}

}  // namespace

extern "C" __declspec(dllexport) int ptComposeInit(
        uint64_t gameInstance, uint64_t gameDevice, uint64_t gameQueue,
        uint32_t queueFamily, uint64_t dstImage, uint32_t w, uint32_t h,
        int32_t format) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (g.ready) return 0;

    // Resolve device functions via the game VkInstance's dispatch table.
    // vkGetDeviceProcAddr is not reachable through this DLL's loader copy,
    // but instance trampolines work for the core commands we need here.
    HMODULE vkModule = LoadLibraryA("vulkan-1.dll");
    auto gipa = vkModule ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                               GetProcAddress(vkModule, "vkGetInstanceProcAddr"))
                         : nullptr;
    VkInstance inst = reinterpret_cast<VkInstance>(gameInstance);
    auto resolve = [&](const char* name) {
        return gipa ? gipa(inst, name) : nullptr;
    };
    auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(resolve("vkGetDeviceProcAddr"));
    if (!gdpa) {
        std::fprintf(stderr, "[compose] no device dispatch; using instance trampolines\n");
    }
    g.device = reinterpret_cast<VkDevice>(gameDevice);
    g.queue = reinterpret_cast<VkQueue>(gameQueue);
    g.queueFamily = queueFamily;
    g.dstImage = reinterpret_cast<VkImage>(dstImage);
    g.width = w;
    g.height = h;
    g.dstFormat = static_cast<VkFormat>(format);

    GDPA(createImage, "vkCreateImage");
    GDPA(destroyImage, "vkDestroyImage");
    GDPA(allocateMemory, "vkAllocateMemory");
    GDPA(freeMemory, "vkFreeMemory");
    GDPA(bindImageMemory, "vkBindImageMemory");
    GDPA(getImageMemoryRequirements, "vkGetImageMemoryRequirements");
    GDPA(createCommandPool, "vkCreateCommandPool");
    GDPA(destroyCommandPool, "vkDestroyCommandPool");
    GDPA(allocateCommandBuffers, "vkAllocateCommandBuffers");
    GDPA(freeCommandBuffers, "vkFreeCommandBuffers");
    GDPA(beginCommandBuffer, "vkBeginCommandBuffer");
    GDPA(endCommandBuffer, "vkEndCommandBuffer");
    GDPA(cmdPipelineBarrier, "vkCmdPipelineBarrier");
    GDPA(cmdBlitImage, "vkCmdBlitImage");
    GDPA(queueSubmit, "vkQueueSubmit");
    GDPA(queueWaitIdle, "vkQueueWaitIdle");
    // Optional: the game device may not expose external memory extensions
    // (verified: MC 26.3's device does not). In that case fall back to the
    // same-GPU memory type 0 used by the cross-device spike.
    g.getMemoryWin32HandleProperties =
        reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
            gdpa ? gdpa(g.device, "vkGetMemoryWin32HandlePropertiesKHR")
                 : resolve("vkGetMemoryWin32HandlePropertiesKHR"));
    if (!g.getMemoryWin32HandleProperties) {
        std::fprintf(stderr,
            "[compose] no handleProperties; using fallback memory type 0\n");
    }

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queueFamily;
    if (g.createCommandPool(g.device, &pci, nullptr, &g.cmdPool) != VK_SUCCESS)
        return -3;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = g.cmdPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (g.allocateCommandBuffers(g.device, &ai, &g.cmd) != VK_SUCCESS) return -4;

    g.ready = true;
    std::fprintf(stderr, "[compose] ready: dst=%ux%u fmt=%d\n", w, h, format);
    return 0;
}

extern "C" __declspec(dllexport) int ptComposeSetTarget(
        uint64_t dstImage, uint32_t w, uint32_t h, int32_t format) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g.ready) return -1;
    g.dstImage = reinterpret_cast<VkImage>(dstImage);
    g.width = w;
    g.height = h;
    g.dstFormat = static_cast<VkFormat>(format);
    return 0;
}

extern "C" __declspec(dllexport) int ptComposeBlit(uint64_t srcWin32Handle,
                                                   uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lock(gMutex);
    return blitOnce(reinterpret_cast<HANDLE>(srcWin32Handle), w, h);
}

extern "C" __declspec(dllexport) int ptComposeShutdown() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!g.ready) return 0;
    g.freeCommandBuffers(g.device, g.cmdPool, 1, &g.cmd);
    g.destroyCommandPool(g.device, g.cmdPool, nullptr);
    g.ready = false;
    return 0;
}

// ---- JNI exports (com.minecraftpathtracer.bridge.ComposeBridge) ----
extern "C" {

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_ComposeBridge_nativeInit(
        JNIEnv*, jclass, jlong inst, jlong dev, jlong queue, jint family,
        jlong dst, jint w, jint h, jint fmt) {
    // This DLL may load before section_bridge; initialize its own loader
    // copy (idempotent) in case future code uses vk_loader helpers.
    vk::loadLoader();
    return ptComposeInit(static_cast<uint64_t>(inst),
                         static_cast<uint64_t>(dev),
                         static_cast<uint64_t>(queue),
                         static_cast<uint32_t>(family),
                         static_cast<uint64_t>(dst),
                         static_cast<uint32_t>(w),
                         static_cast<uint32_t>(h),
                         static_cast<int32_t>(fmt));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_ComposeBridge_nativeBlit(
        JNIEnv*, jclass, jlong handle, jint w, jint h) {
    return ptComposeBlit(static_cast<uint64_t>(handle),
                         static_cast<uint32_t>(w),
                         static_cast<uint32_t>(h));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_ComposeBridge_nativeSetTarget(
        JNIEnv*, jclass, jlong dst, jint w, jint h, jint fmt) {
    return ptComposeSetTarget(static_cast<uint64_t>(dst),
                              static_cast<uint32_t>(w),
                              static_cast<uint32_t>(h),
                              static_cast<int32_t>(fmt));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_ComposeBridge_nativeShutdown(JNIEnv*, jclass) {
    return ptComposeShutdown();
}

}  // extern "C"
