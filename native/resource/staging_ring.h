// 基于单块 Host-Visible 环形缓冲的局部异步上传通道（StagingUploadRing）。
// 职责：
// 1. 复用单一持久映射环形缓冲完成增量局部上传（vkCmdCopyBuffer），避免单次更新申请/释放临时缓冲；
// 2. 按 Timeline Semaphore 完成序号推进环形尾指针，杜绝覆写仍在传输中的 Staging 区间；
// 3. 容量不足时返回显式背压（false），由上层调度按预算分批或等待最早完成序号。
#pragma once

#include "device/rt_device.h"
#include "resource/gpu_timeline.h"

#include <cstdint>
#include <deque>
#include <string>

namespace mcptracer::resource {

class StagingUploadRing {
public:
    StagingUploadRing() = default;
    ~StagingUploadRing();

    StagingUploadRing(const StagingUploadRing&) = delete;
    StagingUploadRing& operator=(const StagingUploadRing&) = delete;

    bool init(device::RtDevice& device, uint32_t capacityBytes, std::string* outError = nullptr);
    void shutdown();

    // 根据已完成 GPU 序号回收不再在途的环形区间。
    void reclaimCompleted(uint64_t completedSerial);

    // 拷贝 CPU 数据到环形缓冲并向 cmd 录制 vkCmdCopyBuffer（不插入全局等待）。
    // 返回 false 表示当前剩余连续空间不足（反压，调用方应提交当前批或分帧）。
    bool stageAndCopy(VkCommandBuffer cmd,
                      VkBuffer dstBuffer,
                      VkDeviceSize dstOffset,
                      const void* srcData,
                      uint32_t byteSize,
                      uint64_t submitSerial,
                      uint32_t alignment = 16u);

    // 录制从 TRANSFER_WRITE 到后续 AS 构建 / 着色器读取的内存屏障。
    void cmdBarrierTransfersToUse(VkCommandBuffer cmd,
                                  VkPipelineStageFlags dstStage,
                                  VkAccessFlags dstAccess) const;

    uint32_t capacityBytes() const { return capacity_; }
    uint32_t usedBytes() const { return usedBytes_; }
    uint64_t totalUploadedBytes() const { return totalUploadedBytes_; }

private:
    struct InFlightSpan {
        uint64_t serial = 0;
        uint32_t endOffset = 0;
        uint32_t spanBytes = 0;
    };

    device::RtDevice* device_ = nullptr;
    device::GpuBuffer buffer_{};
    uint32_t capacity_ = 0;
    uint32_t head_ = 0;  // 下一次写入位置
    uint32_t tail_ = 0;  // 最早仍在途区间起点
    uint32_t usedBytes_ = 0;
    uint64_t totalUploadedBytes_ = 0;
    std::deque<InFlightSpan> spans_;
};

}  // namespace mcptracer::resource
