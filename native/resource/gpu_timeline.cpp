#include "resource/gpu_timeline.h"

#include "diagnostics/diagnostics.h"

namespace mcptracer::resource {

GpuTimeline::~GpuTimeline() {
    shutdown();
}

PtStatus GpuTimeline::init(device::RtDevice& device, uint32_t defaultTimeoutMs, std::string* outError) {
    shutdown();
    if (!device.initialized()) {
        if (outError) *outError = "GpuTimeline::init: RT 设备未初始化";
        return PT_ERR_NOT_INITIALIZED;
    }

    VkSemaphoreTypeCreateInfo typeInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    typeInfo.initialValue = 0;

    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    sci.pNext = &typeInfo;

    VkResult vr = device.vk().CreateSemaphore(device.handle(), &sci, nullptr, &semaphore_);
    if (vr != VK_SUCCESS) {
        if (outError) {
            *outError = std::string("创建 Timeline Semaphore 失败: ") + diagnostics::vkResultToString(vr);
        }
        return PT_ERR_VULKAN_FAILED;
    }

    device_ = &device;
    submittedSerial_ = 0;
    cachedCompletedSerial_ = 0;
    const uint32_t ms = (defaultTimeoutMs == 0) ? 2000u : defaultTimeoutMs;
    defaultTimeoutNs_ = static_cast<uint64_t>(ms) * 1000ull * 1000ull;
    return PT_OK;
}

void GpuTimeline::shutdown() {
    if (device_ && device_->initialized() && semaphore_ != VK_NULL_HANDLE) {
        device_->vk().DestroySemaphore(device_->handle(), semaphore_, nullptr);
    }
    semaphore_ = VK_NULL_HANDLE;
    device_ = nullptr;
    submittedSerial_ = 0;
    cachedCompletedSerial_ = 0;
}

uint64_t GpuTimeline::queryCompletedSerial() {
    if (!device_ || !device_->initialized() || semaphore_ == VK_NULL_HANDLE) {
        return cachedCompletedSerial_;
    }
    uint64_t val = 0;
    VkResult vr = device_->vk().GetSemaphoreCounterValue(device_->handle(), semaphore_, &val);
    if (vr == VK_SUCCESS && val > cachedCompletedSerial_) {
        cachedCompletedSerial_ = val;
    }
    return cachedCompletedSerial_;
}

PtStatus GpuTimeline::waitForSerial(uint64_t targetSerial, uint32_t timeoutMs) {
    if (!device_ || !device_->initialized() || semaphore_ == VK_NULL_HANDLE) {
        return PT_ERR_NOT_INITIALIZED;
    }
    if (targetSerial <= cachedCompletedSerial_) {
        return PT_OK;
    }
    if (queryCompletedSerial() >= targetSerial) {
        return PT_OK;
    }

    const uint64_t timeoutNs =
        (timeoutMs == 0) ? defaultTimeoutNs_ : (static_cast<uint64_t>(timeoutMs) * 1000ull * 1000ull);

    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &semaphore_;
    wi.pValues = &targetSerial;

    VkResult vr = device_->vk().WaitSemaphores(device_->handle(), &wi, timeoutNs);
    if (vr == VK_SUCCESS) {
        if (targetSerial > cachedCompletedSerial_) cachedCompletedSerial_ = targetSerial;
        return PT_OK;
    }
    if (vr == VK_TIMEOUT) {
        diagnostics::logError("resource", "Timeline Semaphore 限时等待超时 (target=%llu completed=%llu)",
                              static_cast<unsigned long long>(targetSerial),
                              static_cast<unsigned long long>(cachedCompletedSerial_));
        return PT_ERR_GPU_TIMEOUT;
    }
    if (vr == VK_ERROR_DEVICE_LOST) {
        return PT_ERR_DEVICE_LOST;
    }
    return PT_ERR_VULKAN_FAILED;
}

void DeferredReclaimQueue::enqueue(uint64_t retireSerial, std::function<void()> fn) {
    if (!fn) return;
    queue_.push_back(Entry{retireSerial, std::move(fn)});
}

size_t DeferredReclaimQueue::poll(GpuTimeline& timeline) {
    return pollWithCompletedSerial(timeline.queryCompletedSerial());
}

size_t DeferredReclaimQueue::pollWithCompletedSerial(uint64_t completedSerial) {
    size_t freed = 0;
    auto it = queue_.begin();
    while (it != queue_.end()) {
        if (it->retireSerial <= completedSerial) {
            auto fn = std::move(it->destroyFn);
            it = queue_.erase(it);
            fn();
            ++freed;
        } else {
            ++it;
        }
    }
    return freed;
}

size_t DeferredReclaimQueue::flushAll() {
    size_t freed = 0;
    while (!queue_.empty()) {
        auto fn = std::move(queue_.front().destroyFn);
        queue_.pop_front();
        if (fn) fn();
        ++freed;
    }
    return freed;
}

}  // namespace mcptracer::resource
