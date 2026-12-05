// 诊断、显存账本与 Vulkan 校验层统计工具。
// 所有日志前缀按模块职责命名（[device] / [present] / [diagnostics]），不含阶段号。
#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace mcptracer::diagnostics {

// 显存账本分类：用于在有限显存（如 4 GB Laptop GPU）下追踪各子系统峰值与归还情况。
enum class VramCategory : uint32_t {
    OutputSlots = 0,
    GeometryArena = 1,
    AccelerationStructure = 2,
    ScratchPool = 3,
    TemporalHistory = 4,
    DiagnosticPipeline = 5,
    Count = 6
};

// 将 VkResult 转换为可读错误名，便于日志与诊断快照归档。
const char* vkResultToString(VkResult result);

// 线程安全的显存账本，记录各类逻辑分配字节数与历史峰值。
class VramLedger {
public:
    void recordAlloc(VramCategory category, uint64_t bytes);
    void recordFree(VramCategory category, uint64_t bytes);
    uint64_t currentBytes(VramCategory category) const;
    uint64_t totalCurrentBytes() const;
    uint64_t totalPeakBytes() const;
    void reset();

private:
    mutable std::mutex mutex_;
    uint64_t current_[static_cast<size_t>(VramCategory::Count)] = {};
    uint64_t totalCurrent_ = 0;
    uint64_t totalPeak_ = 0;
};

// Vulkan DebugUtils / Validation Layer 消息收集器。
// 明确区分“校验层不可用”与“已启用且零错误”，绝不把未启用误报为通过。
class ValidationTracker {
public:
    void reset();
    void onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                   VkDebugUtilsMessageTypeFlagsEXT types,
                   const char* message);

    uint32_t errorCount() const { return errorCount_.load(std::memory_order_relaxed); }
    uint32_t warningCount() const { return warningCount_.load(std::memory_order_relaxed); }
    std::string lastError() const;

private:
    std::atomic<uint32_t> errorCount_{0};
    std::atomic<uint32_t> warningCount_{0};
    mutable std::mutex mutex_;
    std::string lastError_;
};

// 统一日志输出（输出到 stderr，避免污染标准输出流并保证即时刷新）。
void logInfo(const char* component, const char* fmt, ...);
void logWarn(const char* component, const char* fmt, ...);
void logError(const char* component, const char* fmt, ...);

}  // namespace mcptracer::diagnostics
