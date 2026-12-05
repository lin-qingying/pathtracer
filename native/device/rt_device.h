// 独立硬件光线追踪 Vulkan 设备与物理 GPU 能力探测。
// 职责：
// 1. 按物理设备 UUID / DriverUUID / LUID 精确匹配游戏 UI 设备所在的同一物理 GPU；
// 2. 启用硬件 RT（AS + RayQuery + BDA）与 Win32 外部内存/信号量扩展；
// 3. 提供双端一致的外部图像格式与外部信号量能力查询、显存预算查询与合规缓冲分配。
#pragma once

#include "device/vk_dispatch.h"
#include "diagnostics/diagnostics.h"
#include "present/present_abi.h"

#include <cstdint>
#include <string>

namespace mcptracer::device {

// 共享外部图像能力查询结果（单端）
struct ExternalImageSupport {
    bool formatSupported = false;
    bool exportable = false;
    bool importable = false;
    bool dedicatedOnly = false;
    bool compatibleOpaqueWin32 = false;
    VkExtent3D maxExtent{};
};

// 共享外部信号量能力查询结果（单端）
struct ExternalSemaphoreSupport {
    bool exportable = false;
    bool importable = false;
    bool compatibleOpaqueWin32 = false;
};

// 从任意合法的 VkInstance + VkPhysicalDevice 读取物理设备身份（UUID / DriverUUID / LUID）。
bool queryPhysicalDeviceIdentity(VkInstance instance,
                                 VkPhysicalDevice physical,
                                 PtPhysicalDeviceIdentity* outIdentity,
                                 std::string* outError = nullptr);

// 从已加载的 InstanceDispatch 读取物理设备身份。
bool queryPhysicalDeviceIdentity(const InstanceDispatch& inst,
                                 VkPhysicalDevice physical,
                                 PtPhysicalDeviceIdentity* outIdentity,
                                 std::string* outError = nullptr);

// 严格比对两个物理设备身份是否指向同一物理 GPU 与兼容驱动。
bool identitiesMatch(const PtPhysicalDeviceIdentity& a, const PtPhysicalDeviceIdentity& b);

// 查询指定格式/usage 在 OPAQUE_WIN32 外部内存句柄下的导出/导入能力与 dedicated 要求。
ExternalImageSupport queryExternalImageSupport(const InstanceDispatch& inst,
                                               VkPhysicalDevice physical,
                                               VkFormat format,
                                               VkImageUsageFlags usage,
                                               VkImageCreateFlags flags = 0);

// 查询指定物理设备对 OPAQUE_WIN32 外部信号量的导出/导入能力。
ExternalSemaphoreSupport queryExternalSemaphoreSupport(const InstanceDispatch& inst,
                                                       VkPhysicalDevice physical);

// 独立 RT 设备创建配置
struct RtDeviceCreateOptions {
    const char* appName = "mcptracer-rt";
    const PtPhysicalDeviceIdentity* targetIdentity = nullptr;  // 非空时强制精确匹配
    bool enableValidation = false;
};

// 规范化的 GPU 缓冲封装（带 BDA 所需的 VkMemoryAllocateFlagsInfo，失败零泄漏）。
struct GpuBuffer {
    VkBuffer handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    VkDeviceSize allocatedSize = 0;
    void* mapped = nullptr;
    diagnostics::VramCategory category = diagnostics::VramCategory::DiagnosticPipeline;
};

// 独立硬件光线追踪设备：拥有独立的 VkInstance、VkDevice、队列与按对象分发表。
class RtDevice {
public:
    RtDevice() = default;
    ~RtDevice();

    RtDevice(const RtDevice&) = delete;
    RtDevice& operator=(const RtDevice&) = delete;

    PtStatus init(const RtDeviceCreateOptions& opts, std::string* outError = nullptr);
    void shutdown();

    bool initialized() const { return device_ != VK_NULL_HANDLE; }
    bool validationLayerActive() const { return validationActive_; }
    bool hasMemoryBudgetExt() const { return hasMemoryBudget_; }
    bool hasComputeShaderDerivatives() const { return hasComputeDerivatives_; }

    VkInstance instance() const { return instance_; }
    VkPhysicalDevice physicalDevice() const { return physical_; }
    VkDevice handle() const { return device_; }
    VkQueue rtQueue() const { return rtQueue_; }
    uint32_t rtQueueFamily() const { return rtQueueFamily_; }
    const InstanceDispatch& inst() const { return instDispatch_; }
    const DeviceDispatch& vk() const { return devDispatch_; }
    const PtPhysicalDeviceIdentity& identity() const { return identity_; }
    const std::string& deviceName() const { return deviceName_; }
    const VkPhysicalDeviceMemoryProperties& memoryProperties() const { return memProps_; }

    diagnostics::VramLedger& vramLedger() { return vramLedger_; }
    const diagnostics::VramLedger& vramLedger() const { return vramLedger_; }
    diagnostics::ValidationTracker& validationTracker() { return validationTracker_; }
    const diagnostics::ValidationTracker& validationTracker() const { return validationTracker_; }

    // 按所需内存属性查找兼容内存类型索引；找不到返回 UINT32_MAX（严禁兜底返回 0）。
    uint32_t findMemoryType(uint32_t typeBits,
                            VkMemoryPropertyFlags required,
                            VkMemoryPropertyFlags preferred = 0) const;

    // 查询设备本地显存用量与系统预算（需 VK_EXT_memory_budget；不支持时输出 0）。
    bool queryDeviceLocalMemoryBudget(uint64_t& outUsageBytes, uint64_t& outBudgetBytes) const;

    // 创建规范化缓冲：若 usage 包含 SHADER_DEVICE_ADDRESS_BIT，自动挂接
    // VkMemoryAllocateFlagsInfo(VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)。
    bool createBuffer(VkDeviceSize size,
                      VkBufferUsageFlags usage,
                      VkMemoryPropertyFlags memProps,
                      diagnostics::VramCategory category,
                      GpuBuffer& outBuf,
                      std::string* outError = nullptr);

    void destroyBuffer(GpuBuffer& buf);

    // 写入已映射的 Host-Visible 缓冲（若非 HOST_COHERENT 则自动 flush）。
    bool uploadToBuffer(const GpuBuffer& buf, const void* data, VkDeviceSize byteSize);

    // 获取缓冲的 GPU 设备地址（要求缓冲带有 SHADER_DEVICE_ADDRESS_BIT）。
    VkDeviceAddress bufferDeviceAddress(const GpuBuffer& buf) const;

private:
    static VKAPI_ATTR VkBool32 VKAPI_CALL debugCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT types,
        const VkDebugUtilsMessengerCallbackDataEXT* callbackData,
        void* userData);

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debugMessenger_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue rtQueue_ = VK_NULL_HANDLE;
    uint32_t rtQueueFamily_ = UINT32_MAX;

    InstanceDispatch instDispatch_{};
    DeviceDispatch devDispatch_{};
    PtPhysicalDeviceIdentity identity_{};
    VkPhysicalDeviceMemoryProperties memProps_{};
    std::string deviceName_;

    bool validationActive_ = false;
    bool hasMemoryBudget_ = false;
    bool hasComputeDerivatives_ = false;

    diagnostics::VramLedger vramLedger_;
    diagnostics::ValidationTracker validationTracker_;
};

}  // namespace mcptracer::device
