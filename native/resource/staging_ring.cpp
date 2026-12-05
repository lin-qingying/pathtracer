#include "resource/staging_ring.h"

#include <algorithm>
#include <cstring>

namespace mcptracer::resource {

namespace {

uint32_t alignUp(uint32_t v, uint32_t a) {
    if (a <= 1) return v;
    return (v + a - 1u) & ~(a - 1u);
}

}  // namespace

StagingUploadRing::~StagingUploadRing() {
    shutdown();
}

bool StagingUploadRing::init(device::RtDevice& device,
                             uint32_t capacityBytes,
                             std::string* outError) {
    shutdown();
    if (!device.initialized() || capacityBytes < 4096u) {
        if (outError) *outError = "StagingUploadRing::init 参数无效";
        return false;
    }

    if (!device.createBuffer(
            capacityBytes,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::GeometryArena,
            buffer_,
            outError)) {
        return false;
    }

    device_ = &device;
    capacity_ = capacityBytes;
    head_ = 0;
    tail_ = 0;
    usedBytes_ = 0;
    totalUploadedBytes_ = 0;
    spans_.clear();
    return true;
}

void StagingUploadRing::shutdown() {
    if (device_ && device_->initialized()) {
        device_->destroyBuffer(buffer_);
    }
    device_ = nullptr;
    capacity_ = 0;
    head_ = 0;
    tail_ = 0;
    usedBytes_ = 0;
    spans_.clear();
}

void StagingUploadRing::reclaimCompleted(uint64_t completedSerial) {
    while (!spans_.empty() && spans_.front().serial <= completedSerial) {
        const auto s = spans_.front();
        spans_.pop_front();
        tail_ = s.endOffset;
        usedBytes_ = (usedBytes_ >= s.spanBytes) ? (usedBytes_ - s.spanBytes) : 0;
    }
    if (spans_.empty()) {
        head_ = 0;
        tail_ = 0;
        usedBytes_ = 0;
    }
}

bool StagingUploadRing::stageAndCopy(VkCommandBuffer cmd,
                                     VkBuffer dstBuffer,
                                     VkDeviceSize dstOffset,
                                     const void* srcData,
                                     uint32_t byteSize,
                                     uint64_t submitSerial,
                                     uint32_t alignment) {
    if (!device_ || !buffer_.mapped || !srcData || byteSize == 0 || byteSize > capacity_) {
        return false;
    }

    const uint32_t align = std::max(alignment, 16u);
    uint32_t allocOffset = alignUp(head_, align);
    uint32_t consumed = 0;

    if (head_ >= tail_) {
        // 情况 A：head 在 tail 右侧（或环形为空）
        if (allocOffset + byteSize <= capacity_) {
            consumed = (allocOffset - head_) + byteSize;
        } else {
            // 尾部剩余空间不足，尝试绕回到偏移 0
            const uint32_t tailWaste = capacity_ - head_;
            if (byteSize > tail_) {
                return false;  // 环形已满，触发显式背压
            }
            allocOffset = 0;
            consumed = tailWaste + byteSize;
        }
    } else {
        // 情况 B：head 已绕回，位于 tail 左侧
        if (allocOffset + byteSize > tail_) {
            return false;  // 追上 tail，触发显式背压
        }
        consumed = (allocOffset - head_) + byteSize;
    }

    std::memcpy(static_cast<uint8_t*>(buffer_.mapped) + allocOffset, srcData, byteSize);

    VkBufferCopy region{};
    region.srcOffset = allocOffset;
    region.dstOffset = dstOffset;
    region.size = byteSize;
    device_->vk().CmdCopyBuffer(cmd, buffer_.handle, dstBuffer, 1, &region);

    head_ = (allocOffset + byteSize) % capacity_;
    usedBytes_ += consumed;
    totalUploadedBytes_ += byteSize;
    spans_.push_back(InFlightSpan{submitSerial, head_, consumed});
    return true;
}

void StagingUploadRing::cmdBarrierTransfersToUse(VkCommandBuffer cmd,
                                                 VkPipelineStageFlags dstStage,
                                                 VkAccessFlags dstAccess) const {
    if (!device_ || !device_->initialized()) return;
    VkMemoryBarrier bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = dstAccess;
    device_->vk().CmdPipelineBarrier(cmd,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     dstStage,
                                     0, 1, &bar, 0, nullptr, 0, nullptr);
}

}  // namespace mcptracer::resource
