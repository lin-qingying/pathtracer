#include "present/shared_output_pool.h"

#include "diagnostics/diagnostics.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace mcptracer::present {

SharedOutputPool::~SharedOutputPool() {
    shutdown();
}

void SharedOutputPool::enterFaulted(PtStatus /*reason*/, VkResult vkRes, const std::string& msg) {
    sessionState_ = PT_SESSION_FAULTED;
    lastVkResult_ = vkRes;
    lastError_ = msg;
    diagnostics::logError("present", "呈现会话进入故障态: %s (VkResult=%s)",
                          msg.c_str(), diagnostics::vkResultToString(vkRes));
}

const SharedOutputPool::Epoch* SharedOutputPool::findEpochConst(uint64_t epochId) const {
    if (activeEpoch_ && activeEpoch_->epoch == epochId) return activeEpoch_.get();
    for (const auto& ep : retiredEpochs_) {
        if (ep && ep->epoch == epochId) return ep.get();
    }
    return nullptr;
}

SharedOutputPool::Epoch* SharedOutputPool::findEpochMutable(uint64_t epochId) {
    if (activeEpoch_ && activeEpoch_->epoch == epochId) return activeEpoch_.get();
    for (auto& ep : retiredEpochs_) {
        if (ep && ep->epoch == epochId) return ep.get();
    }
    return nullptr;
}

PtStatus SharedOutputPool::init(device::RtDevice& device,
                                uint32_t width,
                                uint32_t height,
                                VkFormat format,
                                uint32_t slotCount,
                                uint32_t fenceTimeoutMs) {
    shutdown();
    if (!device.initialized()) {
        lastError_ = "RT 设备尚未初始化";
        return PT_ERR_NOT_INITIALIZED;
    }
    if (width == 0 || height == 0 || width > kMaxOutputDimension || height > kMaxOutputDimension) {
        lastError_ = "非法的共享输出分辨率";
        return PT_ERR_INVALID_ARG;
    }
    if (slotCount < 2 || slotCount > PT_MAX_OUTPUT_SLOTS) {
        lastError_ = "slotCount 必须在 [2, 4] 范围内";
        return PT_ERR_INVALID_ARG;
    }

    device_ = &device;
    slotCount_ = slotCount;
    const uint32_t clampedTimeout = (fenceTimeoutMs == 0) ? 2000u : fenceTimeoutMs;
    fenceTimeoutNs_ = static_cast<uint64_t>(clampedTimeout) * 1000ull * 1000ull;
    nextEpochId_ = 1;
    submitOrderCounter_ = 0;
    submittedFrames_ = 0;
    consumedFrames_ = 0;
    lastVkResult_ = VK_SUCCESS;
    lastError_.clear();

    const VkFormat resolvedFormat =
        (format == VK_FORMAT_UNDEFINED) ? kDefaultSharedOutputFormat : format;

    std::unique_ptr<Epoch> ep;
    PtStatus st = createEpoch(nextEpochId_++, width, height, resolvedFormat, ep);
    if (st != PT_OK) {
        device_ = nullptr;
        sessionState_ = PT_SESSION_UNINIT;
        return st;
    }

    activeEpoch_ = std::move(ep);
    sessionState_ = PT_SESSION_READY;
    diagnostics::logInfo("present",
                         "共享输出池初始化完成: epoch=%llu size=%ux%u fmt=%d slots=%u timeout=%ums",
                         static_cast<unsigned long long>(activeEpoch_->epoch),
                         width, height, static_cast<int>(resolvedFormat), slotCount_, clampedTimeout);
    return PT_OK;
}

PtStatus SharedOutputPool::createEpoch(uint64_t epochId,
                                       uint32_t width,
                                       uint32_t height,
                                       VkFormat format,
                                       std::unique_ptr<Epoch>& outEpoch) {
    const auto& inst = device_->inst();
    const auto& vk = device_->vk();

    // 1. 按 Vulkan 规范查询当前物理设备对该格式 + usage 的 OPAQUE_WIN32 导出能力
    const auto imgSup = device::queryExternalImageSupport(
        inst, device_->physicalDevice(), format, kSharedOutputUsage, 0);
    if (!imgSup.formatSupported || !imgSup.exportable || !imgSup.compatibleOpaqueWin32) {
        lastError_ = "RT 物理设备不支持所选共享输出格式的 OPAQUE_WIN32 导出";
        return PT_ERR_CAPABILITY_MISSING;
    }
    if (width > imgSup.maxExtent.width || height > imgSup.maxExtent.height) {
        lastError_ = "请求的共享输出分辨率超过设备支持上限";
        return PT_ERR_INVALID_ARG;
    }

    auto ep = std::make_unique<Epoch>();
    ep->epoch = epochId;
    ep->width = width;
    ep->height = height;
    ep->format = format;
    ep->usage = kSharedOutputUsage;
    ep->slots.resize(slotCount_);

    for (uint32_t i = 0; i < slotCount_; ++i) {
        Slot& s = ep->slots[i];
        s.index = i;

        // 2. 创建共享导出图像（initialLayout 严格为 VK_IMAGE_LAYOUT_UNDEFINED）
        VkExternalMemoryImageCreateInfo emi{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &emi;
        ici.flags = 0;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format;
        ici.extent = {width, height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = kSharedOutputUsage;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkResult vr = vk.CreateImage(device_->handle(), &ici, nullptr, &s.image);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("创建共享输出图像失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        // 3. 查询 VkMemoryDedicatedRequirements 并统一采用 Dedicated Allocation
        VkImageMemoryRequirementsInfo2 reqInfo{VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2};
        reqInfo.image = s.image;

        VkMemoryDedicatedRequirements dedReq{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
        VkMemoryRequirements2 memReq2{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        memReq2.pNext = &dedReq;
        vk.GetImageMemoryRequirements2(device_->handle(), &reqInfo, &memReq2);

        const uint32_t mt = device_->findMemoryType(
            memReq2.memoryRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) {
            lastError_ = "找不到满足共享输出图像的 DEVICE_LOCAL 内存类型";
            destroyEpoch(*ep);
            return PT_ERR_MEMORY_INCOMPATIBLE;
        }

        s.allocationSize = memReq2.memoryRequirements.size;
        s.memoryTypeIndex = mt;
        s.dedicatedAllocation = true;  // 跨设备 OPTIMAL 共享图像统一使用 Dedicated Allocation

        VkMemoryDedicatedAllocateInfo dedAlloc{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedAlloc.image = s.image;

        VkExportMemoryAllocateInfo exportAlloc{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        exportAlloc.pNext = &dedAlloc;
        exportAlloc.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &exportAlloc;
        mai.allocationSize = s.allocationSize;
        mai.memoryTypeIndex = s.memoryTypeIndex;

        vr = vk.AllocateMemory(device_->handle(), &mai, nullptr, &s.memory);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("分配共享输出显存失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }
        device_->vramLedger().recordAlloc(diagnostics::VramCategory::OutputSlots, s.allocationSize);

        vr = vk.BindImageMemory(device_->handle(), s.image, s.memory, 0);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("绑定共享输出图像内存失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        // 4. 导出图像 Win32 OPAQUE 句柄（由 Native 持有至 Epoch 销毁）
        VkMemoryGetWin32HandleInfoKHR getMemH{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
        getMemH.memory = s.memory;
        getMemH.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        vr = vk.GetMemoryWin32HandleKHR(device_->handle(), &getMemH, &s.imageHandle);
        if (vr != VK_SUCCESS || !s.imageHandle) {
            lastVkResult_ = vr;
            lastError_ = std::string("导出共享图像 Win32 句柄失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = s.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vr = vk.CreateImageView(device_->handle(), &vci, nullptr, &s.view);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("创建共享图像视图失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        // 5. 创建并导出 ready / released 两个外部 Binary Semaphore
        auto createExportableSem = [&](VkSemaphore& outSem, HANDLE& outHandle) -> bool {
            VkExportSemaphoreCreateInfo esci{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
            esci.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
            sci.pNext = &esci;
            VkResult r = vk.CreateSemaphore(device_->handle(), &sci, nullptr, &outSem);
            if (r != VK_SUCCESS) {
                lastVkResult_ = r;
                lastError_ = std::string("创建外部信号量失败: ") + diagnostics::vkResultToString(r);
                return false;
            }
            VkSemaphoreGetWin32HandleInfoKHR gshi{
                VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR};
            gshi.semaphore = outSem;
            gshi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
            r = vk.GetSemaphoreWin32HandleKHR(device_->handle(), &gshi, &outHandle);
            if (r != VK_SUCCESS || !outHandle) {
                lastVkResult_ = r;
                lastError_ = std::string("导出外部信号量句柄失败: ") + diagnostics::vkResultToString(r);
                return false;
            }
            return true;
        };

        if (!createExportableSem(s.readySemaphore, s.readyHandle) ||
            !createExportableSem(s.releasedSemaphore, s.releasedHandle)) {
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        // 6. 每个 Slot 独立命令池与本地提交 Fence（杜绝在途命令缓冲冲突与泄漏）
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        cpci.queueFamilyIndex = device_->rtQueueFamily();
        vr = vk.CreateCommandPool(device_->handle(), &cpci, nullptr, &s.cmdPool);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("创建 Slot 命令池失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = s.cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        vr = vk.AllocateCommandBuffers(device_->handle(), &cbai, &s.cmdBuffer);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("分配 Slot 命令缓冲失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }

        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vr = vk.CreateFence(device_->handle(), &fci, nullptr, &s.rtSubmitFence);
        if (vr != VK_SUCCESS) {
            lastVkResult_ = vr;
            lastError_ = std::string("创建 Slot Fence 失败: ") + diagnostics::vkResultToString(vr);
            destroyEpoch(*ep);
            return PT_ERR_VULKAN_FAILED;
        }
    }

    outEpoch = std::move(ep);
    return PT_OK;
}

void SharedOutputPool::destroySlot(Slot& s) {
    if (!device_ || !device_->initialized()) return;
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    if (s.rtSubmitFence != VK_NULL_HANDLE) {
        vk.DestroyFence(dev, s.rtSubmitFence, nullptr);
        s.rtSubmitFence = VK_NULL_HANDLE;
    }
    if (s.cmdPool != VK_NULL_HANDLE) {
        vk.DestroyCommandPool(dev, s.cmdPool, nullptr);
        s.cmdPool = VK_NULL_HANDLE;
        s.cmdBuffer = VK_NULL_HANDLE;
    }
    if (s.readySemaphore != VK_NULL_HANDLE) {
        vk.DestroySemaphore(dev, s.readySemaphore, nullptr);
        s.readySemaphore = VK_NULL_HANDLE;
    }
    if (s.releasedSemaphore != VK_NULL_HANDLE) {
        vk.DestroySemaphore(dev, s.releasedSemaphore, nullptr);
        s.releasedSemaphore = VK_NULL_HANDLE;
    }
    if (s.view != VK_NULL_HANDLE) {
        vk.DestroyImageView(dev, s.view, nullptr);
        s.view = VK_NULL_HANDLE;
    }
    if (s.image != VK_NULL_HANDLE) {
        vk.DestroyImage(dev, s.image, nullptr);
        s.image = VK_NULL_HANDLE;
    }
    if (s.memory != VK_NULL_HANDLE) {
        vk.FreeMemory(dev, s.memory, nullptr);
        s.memory = VK_NULL_HANDLE;
        device_->vramLedger().recordFree(diagnostics::VramCategory::OutputSlots, s.allocationSize);
    }

    // 统一在 Epoch 安全释放时关闭 Win32 OPAQUE_WIN32 内核句柄
    if (s.imageHandle) {
        CloseHandle(s.imageHandle);
        s.imageHandle = nullptr;
    }
    if (s.readyHandle) {
        CloseHandle(s.readyHandle);
        s.readyHandle = nullptr;
    }
    if (s.releasedHandle) {
        CloseHandle(s.releasedHandle);
        s.releasedHandle = nullptr;
    }
    s.allocationSize = 0;
    s.hasPendingRtFence = false;
}

void SharedOutputPool::destroyEpoch(Epoch& ep) {
    const uint64_t id = ep.epoch;
    for (auto& s : ep.slots) {
        destroySlot(s);
    }
    ep.slots.clear();
    if (onEpochDestroyed_ && id != 0) {
        onEpochDestroyed_(id);
    }
}

bool SharedOutputPool::allRtFencesComplete(Epoch& ep) {
    if (!device_ || !device_->initialized()) return true;
    const auto& vk = device_->vk();
    for (auto& s : ep.slots) {
        if (!s.hasPendingRtFence) continue;
        VkResult vr = vk.GetFenceStatus(device_->handle(), s.rtSubmitFence);
        if (vr == VK_SUCCESS) {
            s.hasPendingRtFence = false;
        } else if (vr == VK_ERROR_DEVICE_LOST) {
            enterFaulted(PT_ERR_DEVICE_LOST, vr, "轮询旧 Epoch fence 时检测到 VK_ERROR_DEVICE_LOST");
            return false;
        } else {
            return false;
        }
    }
    return true;
}

PtStatus SharedOutputPool::resize(uint32_t width,
                                  uint32_t height,
                                  VkFormat format,
                                  uint64_t* outNewEpoch) {
    if (sessionState_ == PT_SESSION_FAULTED) return PT_ERR_SESSION_FAULTED;
    if (sessionState_ != PT_SESSION_READY || !activeEpoch_) return PT_ERR_NOT_INITIALIZED;
    if (width == 0 || height == 0 || width > kMaxOutputDimension || height > kMaxOutputDimension) {
        return PT_ERR_INVALID_ARG;
    }

    pollReclaim();

    const VkFormat resolvedFormat =
        (format == VK_FORMAT_UNDEFINED) ? activeEpoch_->format : format;

    std::unique_ptr<Epoch> newEp;
    PtStatus st = createEpoch(nextEpochId_++, width, height, resolvedFormat, newEp);
    if (st != PT_OK) {
        return st;
    }

    // 将旧 Epoch 标记退休并移入延迟回收队列；绝不在此调用 vkDeviceWaitIdle 阻塞！
    activeEpoch_->retired = true;
    for (auto& s : activeEpoch_->slots) {
        s.state = PT_SLOT_RETIRED;
    }
    const uint64_t oldEpochId = activeEpoch_->epoch;
    retiredEpochs_.push_back(std::move(activeEpoch_));
    activeEpoch_ = std::move(newEp);

    if (outNewEpoch) *outNewEpoch = activeEpoch_->epoch;
    diagnostics::logInfo("present",
                         "重建输出 Epoch: old=%llu -> new=%llu size=%ux%u fmt=%d retiredPending=%zu",
                         static_cast<unsigned long long>(oldEpochId),
                         static_cast<unsigned long long>(activeEpoch_->epoch),
                         width, height, static_cast<int>(resolvedFormat),
                         retiredEpochs_.size());
    return PT_OK;
}

PtStatus SharedOutputPool::getSlotExportInfo(uint64_t epoch,
                                             uint32_t slotIndex,
                                             PtSlotExportInfo* outInfo) const {
    if (!outInfo) return PT_ERR_INVALID_ARG;
    if (sessionState_ == PT_SESSION_UNINIT) return PT_ERR_NOT_INITIALIZED;

    const Epoch* ep = findEpochConst(epoch);
    if (!ep) return PT_ERR_EPOCH_STALE;
    if (slotIndex >= ep->slots.size()) return PT_ERR_INVALID_ARG;

    const Slot& s = ep->slots[slotIndex];
    std::memset(outInfo, 0, sizeof(*outInfo));
    outInfo->epoch = ep->epoch;
    outInfo->slot_index = s.index;
    outInfo->width = ep->width;
    outInfo->height = ep->height;
    outInfo->vk_format = static_cast<uint32_t>(ep->format);
    outInfo->vk_usage = static_cast<uint32_t>(ep->usage);
    outInfo->vk_tiling = static_cast<uint32_t>(VK_IMAGE_TILING_OPTIMAL);
    outInfo->memory_type_index = s.memoryTypeIndex;
    outInfo->allocation_size = static_cast<uint64_t>(s.allocationSize);
    outInfo->dedicated_allocation = s.dedicatedAllocation ? 1u : 0u;
    outInfo->image_handle = reinterpret_cast<uint64_t>(s.imageHandle);
    outInfo->ready_semaphore_handle = reinterpret_cast<uint64_t>(s.readyHandle);
    outInfo->released_semaphore_handle = reinterpret_cast<uint64_t>(s.releasedHandle);
    return PT_OK;
}

PtStatus SharedOutputPool::acquireRtSlot(uint64_t frameSequence, RtSlotAcquire& outAcquire) {
    outAcquire = RtSlotAcquire{};
    if (sessionState_ == PT_SESSION_FAULTED) return PT_ERR_SESSION_FAULTED;
    if (sessionState_ != PT_SESSION_READY || !activeEpoch_) return PT_ERR_NOT_INITIALIZED;

    pollReclaim();

    // 优先选取尚未用过的 FREE_INITIAL 槽，其次选取最早归还的 UI_RELEASED_PENDING 槽
    Slot* chosen = nullptr;
    for (auto& s : activeEpoch_->slots) {
        if (s.state == PT_SLOT_FREE_INITIAL) {
            chosen = &s;
            break;
        }
    }
    if (!chosen) {
        for (auto& s : activeEpoch_->slots) {
            if (s.state == PT_SLOT_UI_RELEASED_PENDING) {
                if (!chosen || s.submitOrder < chosen->submitOrder) {
                    chosen = &s;
                }
            }
        }
    }
    if (!chosen) {
        return PT_ERR_NO_FREE_SLOT;
    }

    const auto& vk = device_->vk();

    // 若本 Slot 上一次 RT 提交仍在 GPU 上执行，先进行有限超时等待，防止覆写在途命令缓冲
    if (chosen->hasPendingRtFence) {
        VkResult vr = vk.WaitForFences(
            device_->handle(), 1, &chosen->rtSubmitFence, VK_TRUE, fenceTimeoutNs_);
        if (vr == VK_TIMEOUT) {
            char msg[192];
            std::snprintf(msg, sizeof(msg),
                          "RT Slot fence 限时等待超时 (epoch=%llu slot=%u timeout=%llums)",
                          static_cast<unsigned long long>(activeEpoch_->epoch),
                          chosen->index,
                          static_cast<unsigned long long>(fenceTimeoutNs_ / 1000000ull));
            enterFaulted(PT_ERR_GPU_TIMEOUT, vr, msg);
            return PT_ERR_GPU_TIMEOUT;
        }
        if (vr == VK_ERROR_DEVICE_LOST) {
            enterFaulted(PT_ERR_DEVICE_LOST, vr, "等待 RT Slot fence 时发生 VK_ERROR_DEVICE_LOST");
            return PT_ERR_DEVICE_LOST;
        }
        if (vr != VK_SUCCESS) {
            enterFaulted(PT_ERR_VULKAN_FAILED, vr, "vkWaitForFences 返回异常");
            return PT_ERR_VULKAN_FAILED;
        }
        vk.ResetFences(device_->handle(), 1, &chosen->rtSubmitFence);
        chosen->hasPendingRtFence = false;
    }

    VkResult vr = vk.ResetCommandPool(device_->handle(), chosen->cmdPool, 0);
    if (vr != VK_SUCCESS) {
        enterFaulted(PT_ERR_VULKAN_FAILED, vr, "vkResetCommandPool 失败");
        return PT_ERR_VULKAN_FAILED;
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vr = vk.BeginCommandBuffer(chosen->cmdBuffer, &bi);
    if (vr != VK_SUCCESS) {
        enterFaulted(PT_ERR_VULKAN_FAILED, vr, "vkBeginCommandBuffer 失败");
        return PT_ERR_VULKAN_FAILED;
    }

    chosen->preRecordState = chosen->state;
    const bool firstUse = (chosen->state == PT_SLOT_FREE_INITIAL);
    chosen->state = PT_SLOT_RT_RECORDING;
    chosen->lastFrameSequence = frameSequence;

    outAcquire.epoch = activeEpoch_->epoch;
    outAcquire.slotIndex = chosen->index;
    outAcquire.width = activeEpoch_->width;
    outAcquire.height = activeEpoch_->height;
    outAcquire.format = activeEpoch_->format;
    outAcquire.image = chosen->image;
    outAcquire.imageView = chosen->view;
    outAcquire.cmdBuffer = chosen->cmdBuffer;
    outAcquire.readySemaphore = chosen->readySemaphore;
    outAcquire.releasedSemaphore = chosen->releasedSemaphore;
    outAcquire.rtSubmitFence = chosen->rtSubmitFence;
    outAcquire.isFirstUse = firstUse;
    outAcquire.needsReleasedWait = !firstUse;
    return PT_OK;
}

void SharedOutputPool::cmdBarrierBeforeRtWrite(const RtSlotAcquire& acq) const {
    const auto& vk = device_->vk();
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = 0;
    bar.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.image = acq.image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    if (acq.isFirstUse) {
        // 首帧图像尚处于 UNDEFINED 布局，直接转入 GENERAL，不执行外部队列获取
        bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    } else {
        // 复用帧：从 VK_QUEUE_FAMILY_EXTERNAL 获取所有权，保持 GENERAL 交接布局
        bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        bar.dstQueueFamilyIndex = device_->rtQueueFamily();
    }

    vk.CmdPipelineBarrier(acq.cmdBuffer,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &bar);
}

void SharedOutputPool::cmdBarrierAfterRtWrite(const RtSlotAcquire& acq) const {
    const auto& vk = device_->vk();
    // RT 写入完成：释放队列族所有权给 VK_QUEUE_FAMILY_EXTERNAL，保持 GENERAL 交接布局
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    bar.dstAccessMask = 0;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = device_->rtQueueFamily();
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    bar.image = acq.image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vk.CmdPipelineBarrier(acq.cmdBuffer,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &bar);
}

PtStatus SharedOutputPool::submitRtSlot(const RtSlotAcquire& acq) {
    return submitRtSlotWithTimeline(acq, VK_NULL_HANDLE, 0);
}

PtStatus SharedOutputPool::submitRtSlotWithTimeline(const RtSlotAcquire& acq,
                                                    VkSemaphore timelineSemaphore,
                                                    uint64_t signalTimelineValue) {
    if (sessionState_ == PT_SESSION_FAULTED) return PT_ERR_SESSION_FAULTED;
    if (!activeEpoch_ || acq.epoch != activeEpoch_->epoch || acq.slotIndex >= activeEpoch_->slots.size()) {
        return PT_ERR_EPOCH_STALE;
    }

    Slot& s = activeEpoch_->slots[acq.slotIndex];
    if (s.state != PT_SLOT_RT_RECORDING) {
        return PT_ERR_INVALID_STATE;
    }

    const auto& vk = device_->vk();
    VkResult vr = vk.EndCommandBuffer(s.cmdBuffer);
    if (vr != VK_SUCCESS) {
        enterFaulted(PT_ERR_VULKAN_FAILED, vr, "vkEndCommandBuffer 失败");
        return PT_ERR_VULKAN_FAILED;
    }

    VkSemaphore signalSems[2] = {s.readySemaphore, timelineSemaphore};
    const uint32_t signalCount = (timelineSemaphore != VK_NULL_HANDLE) ? 2u : 1u;
    uint64_t signalValues[2] = {0ull, signalTimelineValue};
    uint64_t waitValues[1] = {0ull};

    VkTimelineSemaphoreSubmitInfo timelineInfo{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    timelineInfo.waitSemaphoreValueCount = acq.needsReleasedWait ? 1u : 0u;
    timelineInfo.pWaitSemaphoreValues = acq.needsReleasedWait ? waitValues : nullptr;
    timelineInfo.signalSemaphoreValueCount = signalCount;
    timelineInfo.pSignalSemaphoreValues = signalValues;

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = (timelineSemaphore != VK_NULL_HANDLE) ? &timelineInfo : nullptr;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s.cmdBuffer;
    si.signalSemaphoreCount = signalCount;
    si.pSignalSemaphores = signalSems;
    if (acq.needsReleasedWait) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &s.releasedSemaphore;
        si.pWaitDstStageMask = &waitStage;
    }

    vr = vk.QueueSubmit(device_->rtQueue(), 1, &si, s.rtSubmitFence);
    if (vr == VK_ERROR_DEVICE_LOST) {
        enterFaulted(PT_ERR_DEVICE_LOST, vr, "RT QueueSubmit 返回 VK_ERROR_DEVICE_LOST");
        return PT_ERR_DEVICE_LOST;
    }
    if (vr != VK_SUCCESS) {
        enterFaulted(PT_ERR_VULKAN_FAILED, vr, "RT QueueSubmit 失败");
        return PT_ERR_VULKAN_FAILED;
    }

    s.hasPendingRtFence = true;
    s.state = PT_SLOT_RT_IN_FLIGHT;
    s.submitOrder = ++submitOrderCounter_;
    ++submittedFrames_;
    return PT_OK;
}

void SharedOutputPool::abortRtSlot(const RtSlotAcquire& acq) {
    if (!activeEpoch_ || acq.epoch != activeEpoch_->epoch || acq.slotIndex >= activeEpoch_->slots.size()) {
        return;
    }
    Slot& s = activeEpoch_->slots[acq.slotIndex];
    if (s.state == PT_SLOT_RT_RECORDING) {
        s.state = s.preRecordState;
    }
}

PtStatus SharedOutputPool::acquireUiFrame(PtPresentedFrameInfo* outFrame) {
    if (!outFrame) return PT_ERR_INVALID_ARG;
    if (sessionState_ == PT_SESSION_FAULTED) return PT_ERR_SESSION_FAULTED;
    if (sessionState_ != PT_SESSION_READY || !activeEpoch_) return PT_ERR_NOT_INITIALIZED;

    // 严格按 FIFO 顺序认领最早提交的 RT_IN_FLIGHT 槽，保证每个 signaled ready 信号量被配对消费
    Slot* oldest = nullptr;
    for (auto& s : activeEpoch_->slots) {
        if (s.state == PT_SLOT_RT_IN_FLIGHT) {
            if (!oldest || s.submitOrder < oldest->submitOrder) {
                oldest = &s;
            }
        }
    }
    if (!oldest) {
        return PT_ERR_NO_READY_FRAME;
    }

    oldest->state = PT_SLOT_UI_ACQUIRED;
    outFrame->epoch = activeEpoch_->epoch;
    outFrame->frame_sequence = oldest->lastFrameSequence;
    outFrame->slot_index = oldest->index;
    outFrame->width = activeEpoch_->width;
    outFrame->height = activeEpoch_->height;
    return PT_OK;
}

PtStatus SharedOutputPool::markUiSubmitted(uint64_t epoch, uint32_t slotIndex) {
    if (sessionState_ == PT_SESSION_FAULTED) return PT_ERR_SESSION_FAULTED;
    if (sessionState_ != PT_SESSION_READY || !activeEpoch_) return PT_ERR_NOT_INITIALIZED;

    if (epoch != activeEpoch_->epoch) {
        // 允许 UI 端完成已在退休前认领的旧 Epoch 帧提交，不视作错误
        Epoch* oldEp = findEpochMutable(epoch);
        if (!oldEp || slotIndex >= oldEp->slots.size()) {
            return PT_ERR_EPOCH_STALE;
        }
        oldEp->slots[slotIndex].state = PT_SLOT_RETIRED;
        ++consumedFrames_;
        return PT_OK;
    }

    if (slotIndex >= activeEpoch_->slots.size()) return PT_ERR_INVALID_ARG;
    Slot& s = activeEpoch_->slots[slotIndex];
    if (s.state != PT_SLOT_UI_ACQUIRED) {
        return PT_ERR_INVALID_STATE;
    }

    s.state = PT_SLOT_UI_RELEASED_PENDING;
    ++consumedFrames_;
    return PT_OK;
}

PtStatus SharedOutputPool::releaseUiEpoch(uint64_t oldEpoch) {
    if (sessionState_ == PT_SESSION_UNINIT) return PT_ERR_NOT_INITIALIZED;
    if (activeEpoch_ && activeEpoch_->epoch == oldEpoch) {
        return PT_ERR_INVALID_STATE;  // 活跃 Epoch 不允许被提前归还
    }
    Epoch* ep = findEpochMutable(oldEpoch);
    if (!ep) {
        return PT_OK;  // 已回收，幂等返回
    }
    ep->uiReleased = true;
    pollReclaim();
    return PT_OK;
}

int32_t SharedOutputPool::pollReclaim() {
    int32_t reclaimed = 0;
    auto it = retiredEpochs_.begin();
    while (it != retiredEpochs_.end()) {
        Epoch* ep = it->get();
        if (ep && ep->uiReleased && allRtFencesComplete(*ep)) {
            const uint64_t id = ep->epoch;
            destroyEpoch(*ep);
            it = retiredEpochs_.erase(it);
            ++reclaimed;
            diagnostics::logInfo("present", "已安全回收旧 Epoch=%llu（双端 GPU 完成已确认）",
                                 static_cast<unsigned long long>(id));
        } else {
            ++it;
        }
    }
    return reclaimed;
}

void SharedOutputPool::fillDiagnostics(PtPresentDiagnostics* outDiag) const {
    if (!outDiag) return;
    std::memset(outDiag, 0, sizeof(*outDiag));
    outDiag->current_epoch = activeEpoch_ ? activeEpoch_->epoch : 0;
    outDiag->retired_epoch_count = static_cast<uint64_t>(retiredEpochs_.size());
    outDiag->submitted_frames = submittedFrames_;
    outDiag->consumed_frames = consumedFrames_;
    outDiag->session_state = static_cast<int32_t>(sessionState_);
    outDiag->last_vk_result = static_cast<int32_t>(lastVkResult_);

    if (device_ && device_->initialized()) {
        outDiag->validation_layer_active = device_->validationLayerActive() ? 1u : 0u;
        uint64_t usage = 0, budget = 0;
        if (device_->queryDeviceLocalMemoryBudget(usage, budget)) {
            outDiag->vram_usage_bytes = usage;
            outDiag->vram_budget_bytes = budget;
        }
    }

    if (activeEpoch_) {
        outDiag->slot_count = static_cast<uint32_t>(activeEpoch_->slots.size());
        for (uint32_t i = 0; i < activeEpoch_->slots.size() && i < PT_MAX_OUTPUT_SLOTS; ++i) {
            outDiag->slot_states[i] = static_cast<uint32_t>(activeEpoch_->slots[i].state);
        }
    }

    if (!lastError_.empty()) {
        std::snprintf(outDiag->last_error, PT_DIAG_ERROR_CAPACITY, "%s", lastError_.c_str());
    }
}

PtStatus SharedOutputPool::shutdown() {
    PtStatus result = PT_OK;
    if (device_ && device_->initialized()) {
        const auto& vk = device_->vk();
        // 限时等待所有活跃与退休 Epoch 上挂起的 RT fence，避免在途资源被销毁
        auto waitEpochFences = [&](Epoch& ep) {
            std::vector<VkFence> pending;
            for (const auto& s : ep.slots) {
                if (s.hasPendingRtFence && s.rtSubmitFence != VK_NULL_HANDLE) {
                    pending.push_back(s.rtSubmitFence);
                }
            }
            if (!pending.empty()) {
                VkResult vr = vk.WaitForFences(
                    device_->handle(),
                    static_cast<uint32_t>(pending.size()),
                    pending.data(),
                    VK_TRUE,
                    fenceTimeoutNs_);
                if (vr == VK_TIMEOUT) {
                    result = PT_ERR_GPU_TIMEOUT;
                    lastVkResult_ = vr;
                    lastError_ = "shutdown 等待 RT fence 超时";
                    diagnostics::logError("present", "%s (epoch=%llu)",
                                          lastError_.c_str(),
                                          static_cast<unsigned long long>(ep.epoch));
                } else if (vr == VK_ERROR_DEVICE_LOST) {
                    result = PT_ERR_DEVICE_LOST;
                    lastVkResult_ = vr;
                    lastError_ = "shutdown 检测到 VK_ERROR_DEVICE_LOST";
                }
            }
        };

        if (activeEpoch_) {
            waitEpochFences(*activeEpoch_);
            destroyEpoch(*activeEpoch_);
            activeEpoch_.reset();
        }
        for (auto& ep : retiredEpochs_) {
            if (ep) {
                waitEpochFences(*ep);
                destroyEpoch(*ep);
            }
        }
        retiredEpochs_.clear();
    } else {
        activeEpoch_.reset();
        retiredEpochs_.clear();
    }

    device_ = nullptr;
    sessionState_ = PT_SESSION_UNINIT;
    return result;
}

}  // namespace mcptracer::present
