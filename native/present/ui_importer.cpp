#include "present/ui_importer.h"

#include "diagnostics/diagnostics.h"

#include <cstdio>

namespace mcptracer::present {

UiImporter::~UiImporter() {
    destroyAll();
}

void UiImporter::destroyImportedEpoch(ImportedEpoch& ep) {
    if (ep.device == VK_NULL_HANDLE) {
        ep.slots.clear();
        return;
    }
    const auto& vk = ep.vk;
    for (auto& s : ep.slots) {
        if (s.readySemaphore != VK_NULL_HANDLE) {
            vk.DestroySemaphore(ep.device, s.readySemaphore, nullptr);
            s.readySemaphore = VK_NULL_HANDLE;
        }
        if (s.releasedSemaphore != VK_NULL_HANDLE) {
            vk.DestroySemaphore(ep.device, s.releasedSemaphore, nullptr);
            s.releasedSemaphore = VK_NULL_HANDLE;
        }
        if (s.view != VK_NULL_HANDLE) {
            vk.DestroyImageView(ep.device, s.view, nullptr);
            s.view = VK_NULL_HANDLE;
        }
        if (s.image != VK_NULL_HANDLE) {
            vk.DestroyImage(ep.device, s.image, nullptr);
            s.image = VK_NULL_HANDLE;
        }
        if (s.memory != VK_NULL_HANDLE) {
            vk.FreeMemory(ep.device, s.memory, nullptr);
            s.memory = VK_NULL_HANDLE;
        }
    }
    ep.slots.clear();
}

PtStatus UiImporter::attachEpoch(VkInstance uiInstance,
                                 VkPhysicalDevice uiPhysicalDevice,
                                 VkDevice uiDevice,
                                 uint32_t uiQueueFamily,
                                 const PtPhysicalDeviceIdentity* expectedRtIdentity,
                                 uint64_t epoch,
                                 uint32_t slotCount,
                                 const PtSlotExportInfo* slots,
                                 std::string* outError) {
    auto fail = [&](PtStatus code, const std::string& msg) -> PtStatus {
        lastError_ = msg;
        if (outError) *outError = msg;
        diagnostics::logError("present", "UiImporter::attachEpoch 失败: %s", msg.c_str());
        return code;
    };

    if (uiInstance == VK_NULL_HANDLE || uiPhysicalDevice == VK_NULL_HANDLE ||
        uiDevice == VK_NULL_HANDLE || !slots || slotCount == 0 || slotCount > PT_MAX_OUTPUT_SLOTS) {
        return fail(PT_ERR_INVALID_ARG, "UI 设备句柄或 Slot 参数无效");
    }

    if (epochs_.find(epoch) != epochs_.end()) {
        return PT_OK;  // 已导入同一 epoch，幂等返回
    }

    // 1. 为 UI 实例与逻辑设备加载独立的按对象分发表
    device::InstanceDispatch uiInst{};
    std::string err;
    if (!uiInst.load(uiInstance, &err)) {
        return fail(PT_ERR_VULKAN_FAILED, "加载 UI VkInstance 函数表失败: " + err);
    }

    device::DeviceDispatch uiVk{};
    if (!uiVk.load(uiInst, uiDevice,
                   /*requireRtFunctions=*/false,
                   /*requireWin32Export=*/false,
                   /*requireWin32Import=*/true,
                   &err)) {
        return fail(PT_ERR_CAPABILITY_MISSING,
                    "UI VkDevice 未启用 VK_KHR_external_semaphore_win32 或缺少必需函数: " + err);
    }

    // 2. 校验物理 GPU 身份与 RT 设备完全一致
    PtPhysicalDeviceIdentity uiId{};
    if (!device::queryPhysicalDeviceIdentity(uiInst, uiPhysicalDevice, &uiId, &err)) {
        return fail(PT_ERR_VULKAN_FAILED, "查询 UI 物理设备身份失败: " + err);
    }
    if (expectedRtIdentity && !device::identitiesMatch(uiId, *expectedRtIdentity)) {
        return fail(PT_ERR_DEVICE_NOT_MATCHED,
                    "UI 物理 GPU 与 RT 物理 GPU 的 UUID/DriverUUID/LUID 不一致，拒绝导入");
    }

    // 3. 校验 UI 侧 OPAQUE_WIN32 外部信号量导入能力
    const auto semSup = device::queryExternalSemaphoreSupport(uiInst, uiPhysicalDevice);
    if (!semSup.importable || !semSup.compatibleOpaqueWin32) {
        return fail(PT_ERR_CAPABILITY_MISSING,
                    "UI 物理设备不支持 OPAQUE_WIN32 外部信号量导入");
    }

    // 4. 校验 UI 侧 OPAQUE_WIN32 外部图像格式与 usage 导入能力
    const VkFormat fmt = static_cast<VkFormat>(slots[0].vk_format);
    const VkImageUsageFlags usage = static_cast<VkImageUsageFlags>(slots[0].vk_usage);
    const auto imgSup = device::queryExternalImageSupport(uiInst, uiPhysicalDevice, fmt, usage, 0);
    if (!imgSup.formatSupported || !imgSup.importable || !imgSup.compatibleOpaqueWin32) {
        return fail(PT_ERR_CAPABILITY_MISSING,
                    "UI 物理设备不支持所选格式/usage 的 OPAQUE_WIN32 外部图像导入");
    }

    ImportedEpoch ep{};
    ep.epoch = epoch;
    ep.device = uiDevice;
    ep.queueFamily = uiQueueFamily;
    ep.vk = uiVk;
    ep.slots.resize(slotCount);

    for (uint32_t i = 0; i < slotCount; ++i) {
        const PtSlotExportInfo& src = slots[i];
        if (src.epoch != epoch || src.width == 0 || src.height == 0 ||
            !src.image_handle || !src.ready_semaphore_handle || !src.released_semaphore_handle) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_INVALID_ARG, "Slot 导出元数据不完整或 Epoch 不匹配");
        }

        UiImportedSlot& dst = ep.slots[i];
        dst.slotIndex = src.slot_index;
        dst.width = src.width;
        dst.height = src.height;
        dst.format = static_cast<VkFormat>(src.vk_format);

        // 5. 以与导出端完全一致的参数创建导入图像（initialLayout 严格为 UNDEFINED）
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &emi;
        ici.flags = 0;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = dst.format;
        ici.extent = {src.width, src.height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = static_cast<VkImageTiling>(src.vk_tiling);
        ici.usage = static_cast<VkImageUsageFlags>(src.vk_usage);
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkResult vr = uiVk.CreateImage(uiDevice, &ici, nullptr, &dst.image);
        if (vr != VK_SUCCESS) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_VULKAN_FAILED,
                        std::string("UI 创建导入图像失败: ") + diagnostics::vkResultToString(vr));
        }

        // 6. 规范校验内存需求与 Dedicated 要求（严禁调用 vkGetMemoryWin32HandlePropertiesKHR，严禁 mt=0 兜底）
        VkImageMemoryRequirementsInfo2 reqInfo{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        reqInfo.image = dst.image;

        VkMemoryDedicatedRequirements dedReq{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 memReq2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        memReq2.pNext = &dedReq;
        uiVk.GetImageMemoryRequirements2(uiDevice, &reqInfo, &memReq2);

        if (memReq2.memoryRequirements.size > src.allocation_size) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_MEMORY_INCOMPATIBLE,
                        "UI 导入图像内存需求大于导出端 allocation_size");
        }
        if (src.memory_type_index >= 32 ||
            (memReq2.memoryRequirements.memoryTypeBits & (1u << src.memory_type_index)) == 0) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_MEMORY_INCOMPATIBLE,
                        "导出端 memory_type_index 不在 UI 导入图像的兼容 memoryTypeBits 内");
        }
        if ((dedReq.requiresDedicatedAllocation == VK_TRUE || imgSup.dedicatedOnly) &&
            src.dedicated_allocation == 0) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_MEMORY_INCOMPATIBLE,
                        "UI 侧要求 Dedicated Allocation，但导出端未启用");
        }

        VkMemoryDedicatedAllocateInfo dedAlloc{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedAlloc.image = dst.image;

        VkImportMemoryWin32HandleInfoKHR importInfo{
            VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
        importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        importInfo.handle = reinterpret_cast<HANDLE>(src.image_handle);
        if (src.dedicated_allocation != 0) {
            importInfo.pNext = &dedAlloc;
        }

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &importInfo;
        mai.allocationSize = src.allocation_size;
        mai.memoryTypeIndex = src.memory_type_index;

        vr = uiVk.AllocateMemory(uiDevice, &mai, nullptr, &dst.memory);
        if (vr != VK_SUCCESS) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_VULKAN_FAILED,
                        std::string("UI 导入共享图像内存失败: ") + diagnostics::vkResultToString(vr));
        }

        vr = uiVk.BindImageMemory(uiDevice, dst.image, dst.memory, 0);
        if (vr != VK_SUCCESS) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_VULKAN_FAILED,
                        std::string("UI 绑定导入图像内存失败: ") + diagnostics::vkResultToString(vr));
        }

        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = dst.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = dst.format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vr = uiVk.CreateImageView(uiDevice, &vci, nullptr, &dst.view);
        if (vr != VK_SUCCESS) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_VULKAN_FAILED,
                        std::string("UI 创建导入图像视图失败: ") + diagnostics::vkResultToString(vr));
        }

        // 7. 永久导入 ready 与 released 两个 Win32 外部 Binary Semaphore（flags = 0）
        auto importSem = [&](uint64_t rawHandle, VkSemaphore& outSem) -> bool {
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            VkResult r = uiVk.CreateSemaphore(uiDevice, &sci, nullptr, &outSem);
            if (r != VK_SUCCESS) {
                lastError_ = std::string("UI 创建信号量失败: ") + diagnostics::vkResultToString(r);
                return false;
            }
            VkImportSemaphoreWin32HandleInfoKHR ishi{
                VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
            ishi.semaphore = outSem;
            ishi.flags = 0;  // 永久导入：与 RT 端共享同一底层内核同步负载
            ishi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            ishi.handle = reinterpret_cast<HANDLE>(rawHandle);
            r = uiVk.ImportSemaphoreWin32HandleKHR(uiDevice, &ishi);
            if (r != VK_SUCCESS) {
                lastError_ = std::string("UI 导入外部信号量失败: ") + diagnostics::vkResultToString(r);
                return false;
            }
            return true;
        };

        if (!importSem(src.ready_semaphore_handle, dst.readySemaphore) ||
            !importSem(src.released_semaphore_handle, dst.releasedSemaphore)) {
            destroyImportedEpoch(ep);
            return fail(PT_ERR_VULKAN_FAILED, lastError_);
        }
    }

    epochs_.emplace(epoch, std::move(ep));
    diagnostics::logInfo("present", "UI 侧已规范导入 Epoch=%llu (%u slots, %ux%u fmt=%d)",
                         static_cast<unsigned long long>(epoch), slotCount,
                         slots[0].width, slots[0].height, static_cast<int>(fmt));
    return PT_OK;
}

PtStatus UiImporter::getHandles(uint64_t epoch,
                                uint32_t slotIndex,
                                VkImage* outImage,
                                VkImageView* outView,
                                VkSemaphore* outReadySem,
                                VkSemaphore* outReleasedSem) const {
    auto it = epochs_.find(epoch);
    if (it == epochs_.end()) return PT_ERR_EPOCH_STALE;
    if (slotIndex >= it->second.slots.size()) return PT_ERR_INVALID_ARG;

    const UiImportedSlot& s = it->second.slots[slotIndex];
    if (outImage) *outImage = s.image;
    if (outView) *outView = s.view;
    if (outReadySem) *outReadySem = s.readySemaphore;
    if (outReleasedSem) *outReleasedSem = s.releasedSemaphore;
    return PT_OK;
}

PtStatus UiImporter::cmdAcquire(VkCommandBuffer cmd, uint64_t epoch, uint32_t slotIndex) const {
    if (cmd == VK_NULL_HANDLE) return PT_ERR_INVALID_ARG;
    auto it = epochs_.find(epoch);
    if (it == epochs_.end()) return PT_ERR_EPOCH_STALE;
    if (slotIndex >= it->second.slots.size()) return PT_ERR_INVALID_ARG;

    const ImportedEpoch& ep = it->second;
    const UiImportedSlot& s = ep.slots[slotIndex];

    // 从 VK_QUEUE_FAMILY_EXTERNAL 获取所有权至 UI 队列族，保持 GENERAL 交接布局
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = 0;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    bar.dstQueueFamilyIndex = ep.queueFamily;
    bar.image = s.image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    ep.vk.CmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &bar);
    return PT_OK;
}

PtStatus UiImporter::cmdRelease(VkCommandBuffer cmd, uint64_t epoch, uint32_t slotIndex) const {
    if (cmd == VK_NULL_HANDLE) return PT_ERR_INVALID_ARG;
    auto it = epochs_.find(epoch);
    if (it == epochs_.end()) return PT_ERR_EPOCH_STALE;
    if (slotIndex >= it->second.slots.size()) return PT_ERR_INVALID_ARG;

    const ImportedEpoch& ep = it->second;
    const UiImportedSlot& s = ep.slots[slotIndex];

    // UI 读取完毕，将队列族所有权交还 VK_QUEUE_FAMILY_EXTERNAL，保持 GENERAL 交接布局
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    bar.dstAccessMask = 0;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = ep.queueFamily;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    bar.image = s.image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    ep.vk.CmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &bar);
    return PT_OK;
}

PtStatus UiImporter::destroyEpoch(uint64_t epoch) {
    auto it = epochs_.find(epoch);
    if (it == epochs_.end()) return PT_OK;  // 幂等
    destroyImportedEpoch(it->second);
    epochs_.erase(it);
    diagnostics::logInfo("present", "UI 侧已销毁旧 Epoch=%llu 导入对象",
                         static_cast<unsigned long long>(epoch));
    return PT_OK;
}

void UiImporter::destroyAll() {
    for (auto& kv : epochs_) {
        destroyImportedEpoch(kv.second);
    }
    epochs_.clear();
}

}  // namespace mcptracer::present
