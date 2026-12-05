// 基于 Vulkan 1.2 Timeline Semaphore 的 GPU 完成序号追踪与延迟回收队列。
// 硬约束：
// 1. 所有被替换的 GPU 资源必须绑定最后一次读取它的 GPU 完成序号（retireSerial）；
// 2. 回收器仅在 vkGetSemaphoreCounterValue >= retireSerial 时才释放资源，绝不依赖“等一帧”或 vkQueueWaitIdle；
// 3. 所有 CPU 等待操作必须带有限超时，超时返回 PT_ERR_GPU_TIMEOUT。
#pragma once

#include "device/rt_device.h"
#include "present/present_abi.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace mcptracer::resource {

class GpuTimeline {
public:
    GpuTimeline() = default;
    ~GpuTimeline();

    GpuTimeline(const GpuTimeline&) = delete;
    GpuTimeline& operator=(const GpuTimeline&) = delete;

    PtStatus init(device::RtDevice& device, uint32_t defaultTimeoutMs = 2000, std::string* outError = nullptr);
    void shutdown();

    bool initialized() const { return semaphore_ != VK_NULL_HANDLE; }
    VkSemaphore handle() const { return semaphore_; }

    // 分配下一个单调递增的提交序号（调用方必须在随后的 QueueSubmit 中 signal 该序号）。
    uint64_t allocateSerial() { return ++submittedSerial_; }

    // 最近已分配的提交序号。
    uint64_t lastSubmittedSerial() const { return submittedSerial_; }

    // 非阻塞查询 GPU 当前实际已完成的最大序号。
    uint64_t queryCompletedSerial();

    // 限时等待 GPU 达到目标序号（用于关闭排水或显式背压，绝不使用无限等待）。
    PtStatus waitForSerial(uint64_t targetSerial, uint32_t timeoutMs = 0);

private:
    device::RtDevice* device_ = nullptr;
    VkSemaphore semaphore_ = VK_NULL_HANDLE;
    uint64_t submittedSerial_ = 0;
    uint64_t cachedCompletedSerial_ = 0;
    uint64_t defaultTimeoutNs_ = 2000ull * 1000ull * 1000ull;
};

// 按 GPU 完成序号延迟释放旧资源的通用回收队列。
class DeferredReclaimQueue {
public:
    // 注册待释放动作：只有当 GPU 完成序号 >= retireSerial 时才会执行 fn。
    void enqueue(uint64_t retireSerial, std::function<void()> fn);

    // 非阻塞轮询并释放所有已到达完成序号的资源，返回本次释放数量。
    size_t poll(GpuTimeline& timeline);

    // 根据调用方已查询的 completedSerial 执行释放（避免重复调用 Vulkan）。
    size_t pollWithCompletedSerial(uint64_t completedSerial);

    // 在设备安全排水（例如 shutdown 等待所有在途工作结束）后强制清空并执行剩余回调。
    size_t flushAll();

    size_t pendingCount() const { return queue_.size(); }

private:
    struct Entry {
        uint64_t retireSerial = 0;
        std::function<void()> destroyFn;
    };
    std::deque<Entry> queue_;
};

}  // namespace mcptracer::resource
