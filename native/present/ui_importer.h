// UI 侧规范化共享输出导入器（仅操作外部图像与信号量导入、校验、屏障录制与销毁）。
// 硬约束：
// 1. 绝不私自调用 vkQueueSubmit 或 vkQueueWaitIdle；
// 2. 绝不对 OPAQUE_WIN32 调用 vkGetMemoryWin32HandlePropertiesKHR（遵守 VUID-00666）；
// 3. 绝不以 memoryTypeIndex = 0 兜底；
// 4. 绝不设置 initialLayout = VK_IMAGE_LAYOUT_GENERAL（遵守 VUID-00993）；
// 5. 不关闭 Native 导出的 Win32 HANDLE（句柄生命周期归 SharedOutputPool 所有）。
#pragma once

#include "device/rt_device.h"
#include "present/present_abi.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcptracer::present {

struct UiImportedSlot {
    uint32_t slotIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSemaphore readySemaphore = VK_NULL_HANDLE;
    VkSemaphore releasedSemaphore = VK_NULL_HANDLE;
};

class UiImporter {
public:
    UiImporter() = default;
    ~UiImporter();

    UiImporter(const UiImporter&) = delete;
    UiImporter& operator=(const UiImporter&) = delete;

    // 按规范在 UI VkDevice 上校验并导入一个 Epoch 的全部共享 Slot。
    // 若 expectedRtIdentity 非空，会强制校验 UI 物理 GPU 与 RT 物理 GPU 身份一致。
    PtStatus attachEpoch(VkInstance uiInstance,
                         VkPhysicalDevice uiPhysicalDevice,
                         VkDevice uiDevice,
                         uint32_t uiQueueFamily,
                         const PtPhysicalDeviceIdentity* expectedRtIdentity,
                         uint64_t epoch,
                         uint32_t slotCount,
                         const PtSlotExportInfo* slots,
                         std::string* outError = nullptr);

    // 读取指定 Epoch 与 Slot 的 UI 侧导入句柄。
    PtStatus getHandles(uint64_t epoch,
                        uint32_t slotIndex,
                        VkImage* outImage,
                        VkImageView* outView,
                        VkSemaphore* outReadySem,
                        VkSemaphore* outReleasedSem) const;

    // 向调用方提供的 UI VkCommandBuffer 录制 EXTERNAL -> uiQueueFamily 获取屏障。
    PtStatus cmdAcquire(VkCommandBuffer cmd, uint64_t epoch, uint32_t slotIndex) const;

    // 向调用方提供的 UI VkCommandBuffer 录制 uiQueueFamily -> EXTERNAL 释放屏障。
    PtStatus cmdRelease(VkCommandBuffer cmd, uint64_t epoch, uint32_t slotIndex) const;

    // 销毁 UI 侧已确认 GPU 空闲的旧 Epoch 导入资源。
    PtStatus destroyEpoch(uint64_t epoch);

    // 销毁所有已导入 Epoch（用于关闭清理）。
    void destroyAll();

    const std::string& lastError() const { return lastError_; }

private:
    struct ImportedEpoch {
        uint64_t epoch = 0;
        VkDevice device = VK_NULL_HANDLE;
        uint32_t queueFamily = 0;
        device::DeviceDispatch vk{};
        std::vector<UiImportedSlot> slots;
    };

    void destroyImportedEpoch(ImportedEpoch& ep);

    std::unordered_map<uint64_t, ImportedEpoch> epochs_;
    std::string lastError_;
};

}  // namespace mcptracer::present
