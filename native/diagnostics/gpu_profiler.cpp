#include "diagnostics/gpu_profiler.h"

namespace mcptracer::diagnostics {

GpuTimestampProfiler::~GpuTimestampProfiler() {
    shutdown();
}

bool GpuTimestampProfiler::init(device::RtDevice& device,
                                uint32_t queryCount,
                                std::string* outError) {
    shutdown();
    if (!device.initialized() || queryCount == 0 || queryCount > kMaxQueries) {
        if (outError) *outError = "GpuTimestampProfiler::init 参数无效";
        return false;
    }

    VkPhysicalDeviceProperties props{};
    device.inst().GetPhysicalDeviceProperties(device.physicalDevice(), &props);
    if (props.limits.timestampComputeAndGraphics != VK_TRUE || props.limits.timestampPeriod <= 0.0f) {
        if (outError) *outError = "当前物理设备不支持计算队列硬件时间戳";
        return false;
    }

    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qci.queryCount = queryCount;
    if (device.vk().CreateQueryPool(device.handle(), &qci, nullptr, &pool_) != VK_SUCCESS) {
        if (outError) *outError = "vkCreateQueryPool(TIMESTAMP) 失败";
        return false;
    }

    device_ = &device;
    queryCount_ = queryCount;
    timestampPeriodNs_ = static_cast<double>(props.limits.timestampPeriod);
    return true;
}

void GpuTimestampProfiler::shutdown() {
    if (device_ && device_->initialized() && pool_ != VK_NULL_HANDLE) {
        device_->vk().DestroyQueryPool(device_->handle(), pool_, nullptr);
    }
    pool_ = VK_NULL_HANDLE;
    device_ = nullptr;
    queryCount_ = 0;
    timestampPeriodNs_ = 0.0;
}

void GpuTimestampProfiler::cmdReset(VkCommandBuffer cmd) const {
    if (!supported() || cmd == VK_NULL_HANDLE) return;
    device_->vk().CmdResetQueryPool(cmd, pool_, 0, queryCount_);
}

void GpuTimestampProfiler::cmdWrite(VkCommandBuffer cmd,
                                    VkPipelineStageFlagBits stage,
                                    uint32_t queryIndex) const {
    if (!supported() || cmd == VK_NULL_HANDLE || queryIndex >= queryCount_) return;
    device_->vk().CmdWriteTimestamp(cmd, stage, pool_, queryIndex);
}

bool GpuTimestampProfiler::readDurationMs(uint32_t beginIdx,
                                          uint32_t endIdx,
                                          double& outMs) const {
    outMs = 0.0;
    if (!supported() || beginIdx >= queryCount_ || endIdx >= queryCount_ || endIdx <= beginIdx) {
        return false;
    }
    uint64_t values[kMaxQueries] = {};
    const uint32_t count = (endIdx - beginIdx) + 1u;
    VkResult vr = device_->vk().GetQueryPoolResults(
        device_->handle(), pool_, beginIdx, count,
        sizeof(uint64_t) * count, values, sizeof(uint64_t),
        VK_QUERY_RESULT_64_BIT);
    if (vr != VK_SUCCESS) return false;
    const uint64_t ticks = (values[count - 1u] >= values[0]) ? (values[count - 1u] - values[0]) : 0ull;
    outMs = (static_cast<double>(ticks) * timestampPeriodNs_) * 1e-6;
    return true;
}

}  // namespace mcptracer::diagnostics
