// 基于 Vulkan Timestamp QueryPool 的真实 GPU 阶段耗时测量器。
// 遵循方案 §11：GPU 阶段使用硬件 timestamp，CPU 阶段使用单调时钟，禁止相加并行阶段冒充全帧耗时。
#pragma once

#include "device/rt_device.h"

#include <cstdint>
#include <string>

namespace mcptracer::diagnostics {

class GpuTimestampProfiler {
public:
    static constexpr uint32_t kMaxQueries = 16;

    GpuTimestampProfiler() = default;
    ~GpuTimestampProfiler();

    GpuTimestampProfiler(const GpuTimestampProfiler&) = delete;
    GpuTimestampProfiler& operator=(const GpuTimestampProfiler&) = delete;

    bool init(device::RtDevice& device, uint32_t queryCount = 8, std::string* outError = nullptr);
    void shutdown();

    bool supported() const { return pool_ != VK_NULL_HANDLE && timestampPeriodNs_ > 0.0; }

    // 在命令缓冲开头重置查询池。
    void cmdReset(VkCommandBuffer cmd) const;

    // 写入硬件时间戳（queryIndex < queryCount）。
    void cmdWrite(VkCommandBuffer cmd, VkPipelineStageFlagBits stage, uint32_t queryIndex) const;

    // 在 GPU 完成该帧后读取 [beginIdx, endIdx] 区间耗时（毫秒）；未就绪返回 false。
    bool readDurationMs(uint32_t beginIdx, uint32_t endIdx, double& outMs) const;

private:
    device::RtDevice* device_ = nullptr;
    VkQueryPool pool_ = VK_NULL_HANDLE;
    uint32_t queryCount_ = 0;
    double timestampPeriodNs_ = 0.0;
};

}  // namespace mcptracer::diagnostics
