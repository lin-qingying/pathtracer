#include "diagnostics/diagnostics.h"

#include <cstdarg>
#include <cstdio>

namespace mcptracer::diagnostics {

const char* vkResultToString(VkResult result) {
    switch (result) {
        case VK_SUCCESS: return "VK_SUCCESS";
        case VK_NOT_READY: return "VK_NOT_READY";
        case VK_TIMEOUT: return "VK_TIMEOUT";
        case VK_EVENT_SET: return "VK_EVENT_SET";
        case VK_EVENT_RESET: return "VK_EVENT_RESET";
        case VK_INCOMPLETE: return "VK_INCOMPLETE";
        case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_LAYER_NOT_PRESENT: return "VK_ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT: return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER: return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
        case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        default: return "VK_RESULT_UNKNOWN";
    }
}

void VramLedger::recordAlloc(VramCategory category, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t idx = static_cast<size_t>(category);
    if (idx >= static_cast<size_t>(VramCategory::Count)) return;
    current_[idx] += bytes;
    totalCurrent_ += bytes;
    if (totalCurrent_ > totalPeak_) {
        totalPeak_ = totalCurrent_;
    }
}

void VramLedger::recordFree(VramCategory category, uint64_t bytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t idx = static_cast<size_t>(category);
    if (idx >= static_cast<size_t>(VramCategory::Count)) return;
    current_[idx] = (current_[idx] >= bytes) ? (current_[idx] - bytes) : 0;
    totalCurrent_ = (totalCurrent_ >= bytes) ? (totalCurrent_ - bytes) : 0;
}

uint64_t VramLedger::currentBytes(VramCategory category) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t idx = static_cast<size_t>(category);
    if (idx >= static_cast<size_t>(VramCategory::Count)) return 0;
    return current_[idx];
}

uint64_t VramLedger::totalCurrentBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return totalCurrent_;
}

uint64_t VramLedger::totalPeakBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return totalPeak_;
}

void VramLedger::reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& v : current_) v = 0;
    totalCurrent_ = 0;
    totalPeak_ = 0;
}

void ValidationTracker::reset() {
    errorCount_.store(0, std::memory_order_relaxed);
    warningCount_.store(0, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(mutex_);
    lastError_.clear();
}

void ValidationTracker::onMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                  VkDebugUtilsMessageTypeFlagsEXT /*types*/,
                                  const char* message) {
    if (!message) return;
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        errorCount_.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            lastError_ = message;
        }
        logError("validation", "%s", message);
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        warningCount_.fetch_add(1, std::memory_order_relaxed);
        logWarn("validation", "%s", message);
    }
}

std::string ValidationTracker::lastError() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastError_;
}

namespace {

void vLog(const char* level, const char* component, const char* fmt, va_list args) {
    std::fprintf(stderr, "[%s][%s] ", component, level);
    std::vfprintf(stderr, fmt, args);
    std::fputc('\n', stderr);
    std::fflush(stderr);
}

}  // namespace

void logInfo(const char* component, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vLog("INFO", component, fmt, args);
    va_end(args);
}

void logWarn(const char* component, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vLog("WARN", component, fmt, args);
    va_end(args);
}

void logError(const char* component, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vLog("ERROR", component, fmt, args);
    va_end(args);
}

}  // namespace mcptracer::diagnostics
