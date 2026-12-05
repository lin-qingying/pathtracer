#include "device/rt_device.h"

#include <cstdio>
#include <cstring>
#include <vector>

namespace mcptracer::device {

namespace {

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

bool hasLayer(const std::vector<VkLayerProperties>& layers, const char* name) {
    for (const auto& l : layers) {
        if (std::strcmp(l.layerName, name) == 0) return true;
    }
    return false;
}

std::string formatUuid(const uint8_t uuid[16]) {
    char buf[40] = {};
    std::snprintf(buf, sizeof(buf),
                  "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  uuid[0], uuid[1], uuid[2], uuid[3],
                  uuid[4], uuid[5], uuid[6], uuid[7],
                  uuid[8], uuid[9], uuid[10], uuid[11],
                  uuid[12], uuid[13], uuid[14], uuid[15]);
    return std::string(buf);
}

}  // namespace

bool queryPhysicalDeviceIdentity(const InstanceDispatch& inst,
                                 VkPhysicalDevice physical,
                                 PtPhysicalDeviceIdentity* outIdentity,
                                 std::string* outError) {
    if (!outIdentity || physical == VK_NULL_HANDLE || !inst.GetPhysicalDeviceProperties2) {
        if (outError) *outError = "查询物理设备身份时传入空参数";
        return false;
    }
    std::memset(outIdentity, 0, sizeof(*outIdentity));

    VkPhysicalDeviceIDProperties idProps{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props2.pNext = &idProps;
    inst.GetPhysicalDeviceProperties2(physical, &props2);

    outIdentity->api_version = props2.properties.apiVersion;
    outIdentity->driver_version = props2.properties.driverVersion;
    outIdentity->vendor_id = props2.properties.vendorID;
    outIdentity->device_id = props2.properties.deviceID;
    std::memcpy(outIdentity->device_uuid, idProps.deviceUUID, VK_UUID_SIZE);
    std::memcpy(outIdentity->driver_uuid, idProps.driverUUID, VK_UUID_SIZE);
    std::memcpy(outIdentity->device_luid, idProps.deviceLUID, VK_LUID_SIZE);
    outIdentity->device_luid_valid = (idProps.deviceLUIDValid == VK_TRUE) ? 1u : 0u;
    return true;
}

bool queryPhysicalDeviceIdentity(VkInstance instance,
                                 VkPhysicalDevice physical,
                                 PtPhysicalDeviceIdentity* outIdentity,
                                 std::string* outError) {
    InstanceDispatch inst{};
    if (!inst.load(instance, outError)) {
        return false;
    }
    return queryPhysicalDeviceIdentity(inst, physical, outIdentity, outError);
}

bool identitiesMatch(const PtPhysicalDeviceIdentity& a, const PtPhysicalDeviceIdentity& b) {
    if (std::memcmp(a.device_uuid, b.device_uuid, VK_UUID_SIZE) != 0) return false;
    if (std::memcmp(a.driver_uuid, b.driver_uuid, VK_UUID_SIZE) != 0) return false;
    if (a.device_luid_valid || b.device_luid_valid) {
        if (!a.device_luid_valid || !b.device_luid_valid) return false;
        if (std::memcmp(a.device_luid, b.device_luid, VK_LUID_SIZE) != 0) return false;
    }
    return true;
}

ExternalImageSupport queryExternalImageSupport(const InstanceDispatch& inst,
                                               VkPhysicalDevice physical,
                                               VkFormat format,
                                               VkImageUsageFlags usage,
                                               VkImageCreateFlags flags) {
    ExternalImageSupport out{};
    if (physical == VK_NULL_HANDLE || !inst.GetPhysicalDeviceImageFormatProperties2) {
        return out;
    }

    VkPhysicalDeviceExternalImageFormatInfo extInfo{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
    extInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

    VkPhysicalDeviceImageFormatInfo2 fmtInfo{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
    fmtInfo.pNext = &extInfo;
    fmtInfo.format = format;
    fmtInfo.type = VK_IMAGE_TYPE_2D;
    fmtInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    fmtInfo.usage = usage;
    fmtInfo.flags = flags;

    VkExternalImageFormatProperties extProps{
        VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 props2{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    props2.pNext = &extProps;

    VkResult vr = inst.GetPhysicalDeviceImageFormatProperties2(physical, &fmtInfo, &props2);
    if (vr != VK_SUCCESS) {
        return out;
    }

    const auto& emp = extProps.externalMemoryProperties;
    out.formatSupported = true;
    out.exportable = (emp.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0;
    out.importable = (emp.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
    out.dedicatedOnly =
        (emp.externalMemoryFeatures & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
    out.compatibleOpaqueWin32 =
        (emp.compatibleHandleTypes & VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT) != 0;
    out.maxExtent = props2.imageFormatProperties.maxExtent;
    return out;
}

ExternalSemaphoreSupport queryExternalSemaphoreSupport(const InstanceDispatch& inst,
                                                       VkPhysicalDevice physical) {
    ExternalSemaphoreSupport out{};
    if (physical == VK_NULL_HANDLE || !inst.GetPhysicalDeviceExternalSemaphoreProperties) {
        return out;
    }
    VkPhysicalDeviceExternalSemaphoreInfo info{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO};
    info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;

    VkExternalSemaphoreProperties props{VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    inst.GetPhysicalDeviceExternalSemaphoreProperties(physical, &info, &props);

    out.exportable =
        (props.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
    out.importable =
        (props.externalSemaphoreFeatures & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0;
    out.compatibleOpaqueWin32 =
        (props.compatibleHandleTypes & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT) != 0;
    return out;
}

RtDevice::~RtDevice() {
    shutdown();
}

VKAPI_ATTR VkBool32 VKAPI_CALL RtDevice::debugCallback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT* callbackData,
    void* userData) {
    if (userData && callbackData && callbackData->pMessage) {
        auto* tracker = static_cast<diagnostics::ValidationTracker*>(userData);
        tracker->onMessage(severity, types, callbackData->pMessage);
    }
    return VK_FALSE;
}

PtStatus RtDevice::init(const RtDeviceCreateOptions& opts, std::string* outError) {
    shutdown();
    validationTracker_.reset();
    vramLedger_.reset();

    const auto& global = loadGlobalDispatch();
    if (!global.valid()) {
        if (outError) *outError = "无法加载系统 vulkan-1.dll";
        return PT_ERR_CAPABILITY_MISSING;
    }

    // 确认系统 Vulkan Loader 至少支持 1.3
    uint32_t loaderApi = VK_API_VERSION_1_0;
    if (global.EnumerateInstanceVersion) {
        global.EnumerateInstanceVersion(&loaderApi);
    }
    if (loaderApi < VK_API_VERSION_1_3) {
        if (outError) *outError = "系统 Vulkan Loader 版本低于 1.3";
        return PT_ERR_CAPABILITY_MISSING;
    }

    // 按需探测 Validation Layer 与 VK_EXT_debug_utils，不把未安装伪装为已启用
    std::vector<const char*> enabledLayers;
    std::vector<const char*> enabledInstExts;
    bool enableDebugUtils = false;

    if (opts.enableValidation &&
        global.EnumerateInstanceLayerProperties &&
        global.EnumerateInstanceExtensionProperties) {
        uint32_t layerCount = 0;
        global.EnumerateInstanceLayerProperties(&layerCount, nullptr);
        std::vector<VkLayerProperties> layers(layerCount);
        if (layerCount > 0) {
            global.EnumerateInstanceLayerProperties(&layerCount, layers.data());
        }

        uint32_t extCount = 0;
        global.EnumerateInstanceExtensionProperties(nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> instExts(extCount);
        if (extCount > 0) {
            global.EnumerateInstanceExtensionProperties(nullptr, &extCount, instExts.data());
        }

        if (hasLayer(layers, "VK_LAYER_KHRONOS_validation")) {
            enabledLayers.push_back("VK_LAYER_KHRONOS_validation");
            validationActive_ = true;
            if (hasExtension(instExts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
                enabledInstExts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                enableDebugUtils = true;
            }
        } else {
            validationActive_ = false;
            diagnostics::logWarn("device",
                                 "请求启用 VK_LAYER_KHRONOS_validation，但当前环境未安装 Vulkan SDK 校验层");
        }
    }

    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = opts.appName ? opts.appName : "mcptracer-rt";
    appInfo.applicationVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    appInfo.pEngineName = "mcptracer";
    appInfo.engineVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &appInfo;
    ici.enabledLayerCount = static_cast<uint32_t>(enabledLayers.size());
    ici.ppEnabledLayerNames = enabledLayers.empty() ? nullptr : enabledLayers.data();
    ici.enabledExtensionCount = static_cast<uint32_t>(enabledInstExts.size());
    ici.ppEnabledExtensionNames = enabledInstExts.empty() ? nullptr : enabledInstExts.data();

    VkDebugUtilsMessengerCreateInfoEXT dbgCreateInfo{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    if (enableDebugUtils) {
        dbgCreateInfo.messageSeverity =
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dbgCreateInfo.messageType =
            VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        dbgCreateInfo.pfnUserCallback = &RtDevice::debugCallback;
        dbgCreateInfo.pUserData = &validationTracker_;
        ici.pNext = &dbgCreateInfo;
    }

    VkResult vr = global.CreateInstance(&ici, nullptr, &instance_);
    if (vr != VK_SUCCESS) {
        if (outError) {
            *outError = std::string("vkCreateInstance 失败: ") + diagnostics::vkResultToString(vr);
        }
        return PT_ERR_VULKAN_FAILED;
    }

    if (!instDispatch_.load(instance_, outError)) {
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    if (enableDebugUtils && instDispatch_.CreateDebugUtilsMessengerEXT) {
        instDispatch_.CreateDebugUtilsMessengerEXT(
            instance_, &dbgCreateInfo, nullptr, &debugMessenger_);
    }

    // 枚举物理设备并按目标 UUID/LUID 精确匹配
    uint32_t gpuCount = 0;
    vr = instDispatch_.EnumeratePhysicalDevices(instance_, &gpuCount, nullptr);
    if (vr != VK_SUCCESS || gpuCount == 0) {
        if (outError) *outError = "未检测到任何 Vulkan 物理设备";
        shutdown();
        return PT_ERR_DEVICE_NOT_MATCHED;
    }
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    instDispatch_.EnumeratePhysicalDevices(instance_, &gpuCount, gpus.data());

    const char* requiredExts[] = {
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    };

    VkPhysicalDevice matchedPhysical = VK_NULL_HANDLE;
    PtPhysicalDeviceIdentity matchedIdentity{};
    std::vector<VkExtensionProperties> matchedExts;
    bool foundIdentityCandidate = false;
    std::string capabilityMissReason;

    for (VkPhysicalDevice gpu : gpus) {
        PtPhysicalDeviceIdentity id{};
        if (!queryPhysicalDeviceIdentity(instDispatch_, gpu, &id, nullptr)) {
            continue;
        }
        if (opts.targetIdentity) {
            if (!identitiesMatch(id, *opts.targetIdentity)) {
                continue;
            }
            foundIdentityCandidate = true;
        }

        if (id.api_version < VK_API_VERSION_1_3) {
            capabilityMissReason = "目标物理设备 Vulkan API 版本低于 1.3";
            continue;
        }

        uint32_t ec = 0;
        instDispatch_.EnumerateDeviceExtensionProperties(gpu, nullptr, &ec, nullptr);
        std::vector<VkExtensionProperties> exts(ec);
        if (ec > 0) {
            instDispatch_.EnumerateDeviceExtensionProperties(gpu, nullptr, &ec, exts.data());
        }

        bool allExtsOk = true;
        for (const char* reqExt : requiredExts) {
            if (!hasExtension(exts, reqExt)) {
                capabilityMissReason = std::string("目标物理设备缺少必需扩展: ") + reqExt;
                allExtsOk = false;
                break;
            }
        }
        if (!allExtsOk) continue;

        // 核验硬件 RT 与 Vulkan 1.2/1.3 必需特性
        VkPhysicalDeviceAccelerationStructureFeaturesKHR qAs{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayQueryFeaturesKHR qRq{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
        VkPhysicalDeviceVulkan12Features qVk12{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan13Features qVk13{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        qVk13.pNext = &qVk12;
        qVk12.pNext = &qRq;
        qRq.pNext = &qAs;

        VkPhysicalDeviceFeatures2 qF2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        qF2.pNext = &qVk13;
        instDispatch_.GetPhysicalDeviceFeatures2(gpu, &qF2);

        if (qAs.accelerationStructure != VK_TRUE ||
            qRq.rayQuery != VK_TRUE ||
            qVk12.bufferDeviceAddress != VK_TRUE ||
            qVk12.timelineSemaphore != VK_TRUE ||
            qVk13.synchronization2 != VK_TRUE) {
            capabilityMissReason =
                "目标物理设备缺少必需特性（accelerationStructure/rayQuery/bufferDeviceAddress/"
                "timelineSemaphore/synchronization2）";
            continue;
        }

        // 核验 Win32 OPAQUE 外部信号量双向能力
        ExternalSemaphoreSupport semSup = queryExternalSemaphoreSupport(instDispatch_, gpu);
        if (!semSup.exportable || !semSup.importable || !semSup.compatibleOpaqueWin32) {
            capabilityMissReason = "目标物理设备不支持 OPAQUE_WIN32 外部信号量导出/导入";
            continue;
        }

        matchedPhysical = gpu;
        matchedIdentity = id;
        matchedExts = std::move(exts);
        break;
    }

    if (matchedPhysical == VK_NULL_HANDLE) {
        if (opts.targetIdentity && !foundIdentityCandidate) {
            if (outError) {
                *outError = "未找到与游戏 UI 设备 UUID/LUID 匹配的同一物理 GPU (target=" +
                            formatUuid(opts.targetIdentity->device_uuid) + ")";
            }
            shutdown();
            return PT_ERR_DEVICE_NOT_MATCHED;
        }
        if (outError) {
            *outError = capabilityMissReason.empty()
                            ? "未找到满足硬件 RT 与 Win32 外部互操作能力的物理 GPU"
                            : capabilityMissReason;
        }
        shutdown();
        return PT_ERR_CAPABILITY_MISSING;
    }

    physical_ = matchedPhysical;
    identity_ = matchedIdentity;

    VkPhysicalDeviceProperties props{};
    instDispatch_.GetPhysicalDeviceProperties(physical_, &props);
    deviceName_ = props.deviceName;
    instDispatch_.GetPhysicalDeviceMemoryProperties(physical_, &memProps_);

    // 选择支持 COMPUTE（优先同时含 TRANSFER）的队列族
    uint32_t qfc = 0;
    instDispatch_.GetPhysicalDeviceQueueFamilyProperties(physical_, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfams(qfc);
    instDispatch_.GetPhysicalDeviceQueueFamilyProperties(physical_, &qfc, qfams.data());

    uint32_t fallbackCompute = UINT32_MAX;
    for (uint32_t i = 0; i < qfc; ++i) {
        if (qfams[i].queueCount == 0) continue;
        const VkQueueFlags flags = qfams[i].queueFlags;
        if ((flags & VK_QUEUE_COMPUTE_BIT) && (flags & VK_QUEUE_TRANSFER_BIT)) {
            rtQueueFamily_ = i;
            break;
        }
        if ((flags & VK_QUEUE_COMPUTE_BIT) && fallbackCompute == UINT32_MAX) {
            fallbackCompute = i;
        }
    }
    if (rtQueueFamily_ == UINT32_MAX) {
        rtQueueFamily_ = fallbackCompute;
    }
    if (rtQueueFamily_ == UINT32_MAX) {
        if (outError) *outError = "目标物理设备缺少 COMPUTE 队列族";
        shutdown();
        return PT_ERR_CAPABILITY_MISSING;
    }

    // 组装干净的启用扩展与特性链（仅开启明确需要的特性，不盲传全量查询结构）
    std::vector<const char*> devExts(std::begin(requiredExts), std::end(requiredExts));
    if (hasExtension(matchedExts, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
        devExts.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        hasMemoryBudget_ = true;
    }
    if (hasExtension(matchedExts, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
        hasComputeDerivatives_ = true;
    }

    VkPhysicalDeviceAccelerationStructureFeaturesKHR enAs{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    enAs.accelerationStructure = VK_TRUE;

    VkPhysicalDeviceRayQueryFeaturesKHR enRq{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    enRq.rayQuery = VK_TRUE;
    enRq.pNext = &enAs;

    VkPhysicalDeviceVulkan12Features matchedVk12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 matchedF2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    matchedF2.pNext = &matchedVk12;
    instDispatch_.GetPhysicalDeviceFeatures2(physical_, &matchedF2);

    VkPhysicalDeviceVulkan12Features enVk12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    enVk12.bufferDeviceAddress = VK_TRUE;
    enVk12.timelineSemaphore = VK_TRUE;
    enVk12.shaderFloat16 = matchedVk12.shaderFloat16;  // 供官方 FSR 2 / NRD / RTXDI 使用 FP16 计算
    enVk12.pNext = &enRq;

    VkPhysicalDeviceVulkan13Features enVk13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    enVk13.synchronization2 = VK_TRUE;
    enVk13.pNext = &enVk12;

    VkPhysicalDeviceFeatures2 enF2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    enF2.features.shaderInt16 = matchedF2.features.shaderInt16;
    enF2.features.shaderInt64 = matchedF2.features.shaderInt64;  // 供 GL_EXT_buffer_reference (BDA 指针运算) 使用
    enF2.features.shaderStorageImageWriteWithoutFormat = matchedF2.features.shaderStorageImageWriteWithoutFormat;
    enF2.features.shaderStorageImageReadWithoutFormat = matchedF2.features.shaderStorageImageReadWithoutFormat;
    enF2.pNext = &enVk13;

    const float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = rtQueueFamily_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queuePriority;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &enF2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(devExts.size());
    dci.ppEnabledExtensionNames = devExts.data();

    vr = instDispatch_.CreateDevice(physical_, &dci, nullptr, &device_);
    if (vr != VK_SUCCESS) {
        if (outError) {
            *outError = std::string("vkCreateDevice(RT) 失败: ") + diagnostics::vkResultToString(vr);
        }
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    if (!devDispatch_.load(instDispatch_, device_,
                           /*requireRtFunctions=*/true,
                           /*requireWin32Export=*/true,
                           /*requireWin32Import=*/true,
                           outError)) {
        shutdown();
        return PT_ERR_CAPABILITY_MISSING;
    }

    devDispatch_.GetDeviceQueue(device_, rtQueueFamily_, 0, &rtQueue_);

    uint64_t usageBytes = 0, budgetBytes = 0;
    queryDeviceLocalMemoryBudget(usageBytes, budgetBytes);
    diagnostics::logInfo(
        "device",
        "独立 RT 设备就绪: gpu=\"%s\" api=%u.%u.%u queueFamily=%u validation=%s "
        "memoryBudget=%s(usage=%.1fMiB/budget=%.1fMiB) uuid=%s",
        deviceName_.c_str(),
        VK_API_VERSION_MAJOR(identity_.api_version),
        VK_API_VERSION_MINOR(identity_.api_version),
        VK_API_VERSION_PATCH(identity_.api_version),
        rtQueueFamily_,
        validationActive_ ? "ON" : "UNAVAILABLE",
        hasMemoryBudget_ ? "YES" : "NO",
        double(usageBytes) / (1024.0 * 1024.0),
        double(budgetBytes) / (1024.0 * 1024.0),
        formatUuid(identity_.device_uuid).c_str());

    return PT_OK;
}

void RtDevice::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        if (devDispatch_.DeviceWaitIdle) {
            devDispatch_.DeviceWaitIdle(device_);
        }
        if (devDispatch_.DestroyDevice) {
            devDispatch_.DestroyDevice(device_, nullptr);
        }
        device_ = VK_NULL_HANDLE;
    }
    rtQueue_ = VK_NULL_HANDLE;
    rtQueueFamily_ = UINT32_MAX;
    devDispatch_ = DeviceDispatch{};

    if (debugMessenger_ != VK_NULL_HANDLE) {
        if (instDispatch_.DestroyDebugUtilsMessengerEXT && instance_ != VK_NULL_HANDLE) {
            instDispatch_.DestroyDebugUtilsMessengerEXT(instance_, debugMessenger_, nullptr);
        }
        debugMessenger_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        if (instDispatch_.DestroyInstance) {
            instDispatch_.DestroyInstance(instance_, nullptr);
        }
        instance_ = VK_NULL_HANDLE;
    }
    instDispatch_ = InstanceDispatch{};
    physical_ = VK_NULL_HANDLE;
    identity_ = PtPhysicalDeviceIdentity{};
    deviceName_.clear();
    validationActive_ = false;
    hasMemoryBudget_ = false;
    hasComputeDerivatives_ = false;
}

uint32_t RtDevice::findMemoryType(uint32_t typeBits,
                                  VkMemoryPropertyFlags required,
                                  VkMemoryPropertyFlags preferred) const {
    if (preferred != 0) {
        const VkMemoryPropertyFlags combined = required | preferred;
        for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
            if ((typeBits & (1u << i)) &&
                (memProps_.memoryTypes[i].propertyFlags & combined) == combined) {
                return i;
            }
        }
    }
    for (uint32_t i = 0; i < memProps_.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) &&
            (memProps_.memoryTypes[i].propertyFlags & required) == required) {
            return i;
        }
    }
    return UINT32_MAX;
}

bool RtDevice::queryDeviceLocalMemoryBudget(uint64_t& outUsageBytes,
                                            uint64_t& outBudgetBytes) const {
    outUsageBytes = 0;
    outBudgetBytes = 0;
    if (!hasMemoryBudget_ || physical_ == VK_NULL_HANDLE ||
        !instDispatch_.GetPhysicalDeviceMemoryProperties2) {
        return false;
    }

    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 mp2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    mp2.pNext = &budget;
    instDispatch_.GetPhysicalDeviceMemoryProperties2(physical_, &mp2);

    for (uint32_t h = 0; h < mp2.memoryProperties.memoryHeapCount; ++h) {
        if (mp2.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            outUsageBytes += budget.heapUsage[h];
            outBudgetBytes += budget.heapBudget[h];
        }
    }
    return true;
}

bool RtDevice::createBuffer(VkDeviceSize size,
                            VkBufferUsageFlags usage,
                            VkMemoryPropertyFlags memProps,
                            diagnostics::VramCategory category,
                            GpuBuffer& outBuf,
                            std::string* outError) {
    outBuf = GpuBuffer{};
    if (!initialized() || size == 0) {
        if (outError) *outError = "createBuffer: 设备未初始化或 size 为 0";
        return false;
    }

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkResult vr = devDispatch_.CreateBuffer(device_, &bci, nullptr, &outBuf.handle);
    if (vr != VK_SUCCESS) {
        if (outError) *outError = std::string("vkCreateBuffer 失败: ") + diagnostics::vkResultToString(vr);
        return false;
    }

    VkMemoryRequirements req{};
    devDispatch_.GetBufferMemoryRequirements(device_, outBuf.handle, &req);
    const uint32_t mt = findMemoryType(req.memoryTypeBits, memProps);
    if (mt == UINT32_MAX) {
        devDispatch_.DestroyBuffer(device_, outBuf.handle, nullptr);
        outBuf.handle = VK_NULL_HANDLE;
        if (outError) *outError = "createBuffer: 无满足要求的内存类型";
        return false;
    }

    // 规范强制要求：凡带有 SHADER_DEVICE_ADDRESS_BIT 的缓冲，分配内存必须挂接
    // VkMemoryAllocateFlagsInfo(VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT)。
    VkMemoryAllocateFlagsInfo flagsInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        mai.pNext = &flagsInfo;
    }

    vr = devDispatch_.AllocateMemory(device_, &mai, nullptr, &outBuf.memory);
    if (vr != VK_SUCCESS) {
        devDispatch_.DestroyBuffer(device_, outBuf.handle, nullptr);
        outBuf.handle = VK_NULL_HANDLE;
        if (outError) *outError = std::string("vkAllocateMemory 失败: ") + diagnostics::vkResultToString(vr);
        return false;
    }

    vr = devDispatch_.BindBufferMemory(device_, outBuf.handle, outBuf.memory, 0);
    if (vr != VK_SUCCESS) {
        devDispatch_.DestroyBuffer(device_, outBuf.handle, nullptr);
        devDispatch_.FreeMemory(device_, outBuf.memory, nullptr);
        outBuf = GpuBuffer{};
        if (outError) *outError = std::string("vkBindBufferMemory 失败: ") + diagnostics::vkResultToString(vr);
        return false;
    }

    if (memProps & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        // 规范要求使用 VK_WHOLE_SIZE 映射完整分配区间，以确保后续 FlushMappedMemoryRanges(VK_WHOLE_SIZE) 严格满足 VUID-01389
        vr = devDispatch_.MapMemory(device_, outBuf.memory, 0, VK_WHOLE_SIZE, 0, &outBuf.mapped);
        if (vr != VK_SUCCESS) {
            devDispatch_.DestroyBuffer(device_, outBuf.handle, nullptr);
            devDispatch_.FreeMemory(device_, outBuf.memory, nullptr);
            outBuf = GpuBuffer{};
            if (outError) *outError = std::string("vkMapMemory 失败: ") + diagnostics::vkResultToString(vr);
            return false;
        }
    }

    outBuf.size = size;
    outBuf.allocatedSize = req.size;
    outBuf.category = category;
    vramLedger_.recordAlloc(category, req.size);
    return true;
}

void RtDevice::destroyBuffer(GpuBuffer& buf) {
    if (device_ == VK_NULL_HANDLE) {
        buf = GpuBuffer{};
        return;
    }
    if (buf.mapped && buf.memory != VK_NULL_HANDLE) {
        devDispatch_.UnmapMemory(device_, buf.memory);
        buf.mapped = nullptr;
    }
    if (buf.handle != VK_NULL_HANDLE) {
        devDispatch_.DestroyBuffer(device_, buf.handle, nullptr);
        buf.handle = VK_NULL_HANDLE;
    }
    if (buf.memory != VK_NULL_HANDLE) {
        devDispatch_.FreeMemory(device_, buf.memory, nullptr);
        buf.memory = VK_NULL_HANDLE;
        vramLedger_.recordFree(buf.category, buf.allocatedSize);
    }
    buf.size = 0;
    buf.allocatedSize = 0;
}

bool RtDevice::uploadToBuffer(const GpuBuffer& buf, const void* data, VkDeviceSize byteSize) {
    if (!buf.mapped || !data || byteSize > buf.size) return false;
    std::memcpy(buf.mapped, data, static_cast<size_t>(byteSize));
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = buf.memory;
    range.offset = 0;
    range.size = VK_WHOLE_SIZE;
    return devDispatch_.FlushMappedMemoryRanges(device_, 1, &range) == VK_SUCCESS;
}

VkDeviceAddress RtDevice::bufferDeviceAddress(const GpuBuffer& buf) const {
    if (!initialized() || buf.handle == VK_NULL_HANDLE) return 0;
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = buf.handle;
    return devDispatch_.GetBufferDeviceAddress(device_, &info);
}

}  // namespace mcptracer::device
