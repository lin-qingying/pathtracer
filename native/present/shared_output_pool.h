// 规范化跨设备共享输出 Slot 池与 ready/released 双向状态机。
// 职责：
// 1. 按 Vulkan 规范查询并创建 OPAQUE_WIN32 可导出共享图像（含 Dedicated Allocation）；
// 2. 为每个 Slot 创建并导出 ready / released 两个 Win32 外部 Binary Semaphore；
// 3. 维护 FREE_INITIAL -> RT_RECORDING -> RT_IN_FLIGHT -> UI_ACQUIRED -> UI_RELEASED_PENDING 状态机；
// 4. 支持缩放/重建 Epoch 切换与双端完成证明驱动的延迟回收；
// 5. 所有 CPU fence 等待使用有限超时，超时/设备丢失进入 FAULTED 并生成结构化诊断。
#pragma once

#include "device/rt_device.h"
#include "present/present_abi.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mcptracer::present {

// 共享输出图像双端一致的标准 usage（支持 RT Compute 写入、UI 采样合成或 Blit）
inline constexpr VkImageUsageFlags kSharedOutputUsage =
    VK_IMAGE_USAGE_STORAGE_BIT |
    VK_IMAGE_USAGE_SAMPLED_BIT |
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

inline constexpr VkFormat kDefaultSharedOutputFormat = VK_FORMAT_R8G8B8A8_UNORM;
inline constexpr uint32_t kMaxOutputDimension = 8192;

// RT 侧获取一个可录制输出 Slot 后拿到的句柄与同步说明
struct RtSlotAcquire {
    uint64_t epoch = 0;
    uint32_t slotIndex = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImage image = VK_NULL_HANDLE;
    VkImageView imageView = VK_NULL_HANDLE;
    VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
    VkSemaphore readySemaphore = VK_NULL_HANDLE;
    VkSemaphore releasedSemaphore = VK_NULL_HANDLE;
    VkFence rtSubmitFence = VK_NULL_HANDLE;
    bool isFirstUse = false;         // true: UNDEFINED -> GENERAL，无需等待 releasedSemaphore
    bool needsReleasedWait = false;  // true: 提交时必须 GPU-wait releasedSemaphore
};

class SharedOutputPool {
public:
    SharedOutputPool() = default;
    ~SharedOutputPool();

    SharedOutputPool(const SharedOutputPool&) = delete;
    SharedOutputPool& operator=(const SharedOutputPool&) = delete;

    // 初始化首个 Epoch 的输出 Slot 池；vkFormat = VK_FORMAT_UNDEFINED 时使用默认 R8G8B8A8_UNORM。
    PtStatus init(device::RtDevice& device,
                  uint32_t width,
                  uint32_t height,
                  VkFormat format,
                  uint32_t slotCount,
                  uint32_t fenceTimeoutMs);

    // 窗口缩放或格式重建：分配新 Epoch，旧 Epoch 转入延迟回收队列（不调用 vkDeviceWaitIdle）。
    PtStatus resize(uint32_t width, uint32_t height, VkFormat format, uint64_t* outNewEpoch);

    // 读取指定 Epoch 与 Slot 的导出元数据（供 UI 端规范导入）。
    PtStatus getSlotExportInfo(uint64_t epoch, uint32_t slotIndex, PtSlotExportInfo* outInfo) const;

    // RT 侧获取空闲 Slot 并开始命令缓冲录制。
    PtStatus acquireRtSlot(uint64_t frameSequence, RtSlotAcquire& outAcquire);

    // 向命令缓冲录制 RT 侧获取屏障（首帧 UNDEFINED->GENERAL；复用帧 EXTERNAL->rtQueueFamily）。
    void cmdBarrierBeforeRtWrite(const RtSlotAcquire& acq) const;

    // 向命令缓冲录制 RT 侧释放屏障（rtQueueFamily -> VK_QUEUE_FAMILY_EXTERNAL, GENERAL）。
    void cmdBarrierAfterRtWrite(const RtSlotAcquire& acq) const;

    // 结束命令缓冲并提交到 RT 队列（按需 wait releasedSemaphore，signal readySemaphore，附带 rtSubmitFence）。
    PtStatus submitRtSlot(const RtSlotAcquire& acq);

    // 同上，但在同一次 QueueSubmit 中同时 signal 内部 Timeline Semaphore（供延迟回收与上传环追踪）。
    PtStatus submitRtSlotWithTimeline(const RtSlotAcquire& acq,
                                      VkSemaphore timelineSemaphore,
                                      uint64_t signalTimelineValue);

    // 若录制阶段出错，回退 Slot 状态避免卡死。
    void abortRtSlot(const RtSlotAcquire& acq);

    // UI 侧按 FIFO 顺序认领已就绪的世界帧（RT_IN_FLIGHT -> UI_ACQUIRED），零阻塞。
    PtStatus acquireUiFrame(PtPresentedFrameInfo* outFrame);

    // UI 侧在合法队列提交点提交 [wait(ready) -> 合成 -> signal(released)] 后推进状态。
    PtStatus markUiSubmitted(uint64_t epoch, uint32_t slotIndex);

    // UI 侧确认旧 Epoch 已完成 GPU 读并销毁导入对象后归还。
    PtStatus releaseUiEpoch(uint64_t oldEpoch);

    // 非阻塞轮询并回收所有满足“RT fences 全部完成 && UI 已归还”的旧 Epoch。
    int32_t pollReclaim();

    // 读取结构化诊断快照。
    void fillDiagnostics(PtPresentDiagnostics* outDiag) const;

    // 安全关闭：限时等待在途 RT fence，销毁所有 Epoch 并关闭所有 Win32 句柄。
    PtStatus shutdown();

    // 注册旧 Epoch 销毁回调（仅在双端 GPU 完成后触发，用于同步释放按 Epoch 绑定的描述符等资源）。
    void setOnEpochDestroyed(std::function<void(uint64_t)> cb) { onEpochDestroyed_ = std::move(cb); }

    uint64_t currentEpoch() const { return activeEpoch_ ? activeEpoch_->epoch : 0; }
    uint32_t activeWidth() const { return activeEpoch_ ? activeEpoch_->width : 0; }
    uint32_t activeHeight() const { return activeEpoch_ ? activeEpoch_->height : 0; }
    uint32_t slotCount() const { return slotCount_; }
    PtSessionState sessionState() const { return sessionState_; }
    const std::string& lastError() const { return lastError_; }

private:
    struct Slot {
        uint32_t index = 0;
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDeviceSize allocationSize = 0;
        uint32_t memoryTypeIndex = UINT32_MAX;
        bool dedicatedAllocation = true;

        // 所有导出的 Win32 OPAQUE_WIN32 HANDLE 归 Native 持有，在 Epoch 销毁时 CloseHandle。
        HANDLE imageHandle = nullptr;
        VkSemaphore readySemaphore = VK_NULL_HANDLE;
        HANDLE readyHandle = nullptr;
        VkSemaphore releasedSemaphore = VK_NULL_HANDLE;
        HANDLE releasedHandle = nullptr;

        VkCommandPool cmdPool = VK_NULL_HANDLE;
        VkCommandBuffer cmdBuffer = VK_NULL_HANDLE;
        VkFence rtSubmitFence = VK_NULL_HANDLE;
        bool hasPendingRtFence = false;

        PtSlotState state = PT_SLOT_FREE_INITIAL;
        PtSlotState preRecordState = PT_SLOT_FREE_INITIAL;
        uint64_t lastFrameSequence = 0;
        uint64_t submitOrder = 0;
    };

    struct Epoch {
        uint64_t epoch = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageUsageFlags usage = kSharedOutputUsage;
        std::vector<Slot> slots;
        bool retired = false;
        bool uiReleased = false;
    };

    PtStatus createEpoch(uint64_t epochId,
                         uint32_t width,
                         uint32_t height,
                         VkFormat format,
                         std::unique_ptr<Epoch>& outEpoch);
    void destroyEpoch(Epoch& ep);
    void destroySlot(Slot& s);
    bool allRtFencesComplete(Epoch& ep);
    void enterFaulted(PtStatus reason, VkResult vkRes, const std::string& msg);
    const Epoch* findEpochConst(uint64_t epochId) const;
    Epoch* findEpochMutable(uint64_t epochId);

    device::RtDevice* device_ = nullptr;
    uint32_t slotCount_ = 2;
    uint64_t fenceTimeoutNs_ = 2000ull * 1000ull * 1000ull;  // 默认 2000 ms
    uint64_t nextEpochId_ = 1;
    uint64_t submitOrderCounter_ = 0;
    uint64_t submittedFrames_ = 0;
    uint64_t consumedFrames_ = 0;

    std::unique_ptr<Epoch> activeEpoch_;
    std::deque<std::unique_ptr<Epoch>> retiredEpochs_;
    std::function<void(uint64_t)> onEpochDestroyed_;

    PtSessionState sessionState_ = PT_SESSION_UNINIT;
    VkResult lastVkResult_ = VK_SUCCESS;
    std::string lastError_;
};

}  // namespace mcptracer::present
