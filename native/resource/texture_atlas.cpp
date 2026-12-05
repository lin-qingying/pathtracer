#include "resource/texture_atlas.h"

#include "diagnostics/diagnostics.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mcptracer::resource {

TextureAtlas::~TextureAtlas() {
    shutdown();
}

bool TextureAtlas::init(device::RtDevice& device,
                        uint32_t atlasWidth,
                        uint32_t atlasHeight,
                        std::string* outError) {
    shutdown();
    if (!device.initialized() || atlasWidth == 0 || atlasHeight == 0) {
        if (outError) *outError = "TextureAtlas::init 参数无效";
        return false;
    }

    device_ = &device;
    width_ = atlasWidth;
    height_ = atlasHeight;
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {width_, height_, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vk.CreateImage(dev, &ici, nullptr, &image_) != VK_SUCCESS) {
        if (outError) *outError = "创建纹理图集 VkImage 失败";
        shutdown();
        return false;
    }

    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(dev, image_, &req);
    const uint32_t mt = device_->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        if (outError) *outError = "找不到纹理图集 DEVICE_LOCAL 内存类型";
        shutdown();
        return false;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(dev, &mai, nullptr, &memory_) != VK_SUCCESS) {
        if (outError) *outError = "分配纹理图集显存失败";
        shutdown();
        return false;
    }
    allocatedBytes_ = req.size;
    device_->vramLedger().recordAlloc(diagnostics::VramCategory::GeometryArena, allocatedBytes_);

    if (vk.BindImageMemory(dev, image_, memory_, 0) != VK_SUCCESS) {
        if (outError) *outError = "绑定纹理图集显存失败";
        shutdown();
        return false;
    }

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image_;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.CreateImageView(dev, &vci, nullptr, &view_) != VK_SUCCESS) {
        if (outError) *outError = "创建纹理图集 VkImageView 失败";
        shutdown();
        return false;
    }

    // 体素像素风格默认使用 NEAREST 采样，保证方块纹素边缘锐利且 cutout alpha 边界精确
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;

    auto createSampler = reinterpret_cast<PFN_vkCreateSampler>(
        device_->inst().GetDeviceProcAddr(dev, "vkCreateSampler"));
    if (!createSampler || createSampler(dev, &sci, nullptr, &sampler_) != VK_SUCCESS) {
        if (outError) *outError = "创建纹理图集 VkSampler 失败";
        shutdown();
        return false;
    }

    const size_t totalBytes = static_cast<size_t>(width_) * height_ * 4u;
    cpuPixels_.assign(totalBytes, 255u);  // 默认纯白不透明，保证 texId=0 安全兜底
    if (!device_->createBuffer(
            totalBytes,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::GeometryArena,
            uploadStaging_,
            outError)) {
        shutdown();
        return false;
    }

    rects_.clear();
    rects_.push_back(TextureUvRect{0.0f, 0.0f, 1.0f, 1.0f});  // 槽 0 兜底
    tileMeanLinearRgb_.clear();
    tileMeanLinearRgb_.push_back({1.0f, 1.0f, 1.0f});
    currentLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    dirtyMinY_ = 0u;
    dirtyMaxY_ = height_;
    pixelsDirty_ = true;
    rectsDirty_ = true;
    return true;
}

void TextureAtlas::shutdown() {
    if (device_ && device_->initialized()) {
        const auto& vk = device_->vk();
        VkDevice dev = device_->handle();
        if (sampler_ != VK_NULL_HANDLE) {
            auto destroySampler = reinterpret_cast<PFN_vkDestroySampler>(
                device_->inst().GetDeviceProcAddr(dev, "vkDestroySampler"));
            if (destroySampler) destroySampler(dev, sampler_, nullptr);
            sampler_ = VK_NULL_HANDLE;
        }
        if (view_ != VK_NULL_HANDLE) {
            vk.DestroyImageView(dev, view_, nullptr);
            view_ = VK_NULL_HANDLE;
        }
        if (image_ != VK_NULL_HANDLE) {
            vk.DestroyImage(dev, image_, nullptr);
            image_ = VK_NULL_HANDLE;
        }
        if (memory_ != VK_NULL_HANDLE) {
            vk.FreeMemory(dev, memory_, nullptr);
            memory_ = VK_NULL_HANDLE;
            device_->vramLedger().recordFree(diagnostics::VramCategory::GeometryArena, allocatedBytes_);
            allocatedBytes_ = 0;
        }
        device_->destroyBuffer(uploadStaging_);
        device_->destroyBuffer(rectBuf_);
        device_->destroyBuffer(rectStagingBuf_);
    }
    cpuPixels_.clear();
    rects_.clear();
    tileMeanLinearRgb_.clear();
    device_ = nullptr;
    width_ = 0;
    height_ = 0;
    currentLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool TextureAtlas::setSubImage(uint32_t texId,
                               uint32_t dstX,
                               uint32_t dstY,
                               uint32_t subW,
                               uint32_t subH,
                               const uint8_t* rgba8Data) {
    if (!initialized() || !rgba8Data || subW == 0 || subH == 0 ||
        dstX + subW > width_ || dstY + subH > height_) {
        return false;
    }

    double sumR = 0.0, sumG = 0.0, sumB = 0.0, sumW = 0.0;
    for (uint32_t y = 0; y < subH; ++y) {
        uint8_t* dstRow = cpuPixels_.data() + (static_cast<size_t>(dstY + y) * width_ + dstX) * 4u;
        const uint8_t* srcRow = rgba8Data + static_cast<size_t>(y) * subW * 4u;
        std::memcpy(dstRow, srcRow, static_cast<size_t>(subW) * 4u);
        for (uint32_t x = 0; x < subW; ++x) {
            const uint8_t r8 = srcRow[x * 4u + 0u];
            const uint8_t g8 = srcRow[x * 4u + 1u];
            const uint8_t b8 = srcRow[x * 4u + 2u];
            const uint8_t a8 = srcRow[x * 4u + 3u];
            const double w = (a8 > 16u) ? (static_cast<double>(a8) / 255.0) : 0.0;
            if (w > 0.0) {
                sumR += std::pow(static_cast<double>(r8) / 255.0, 2.2) * w;
                sumG += std::pow(static_cast<double>(g8) / 255.0, 2.2) * w;
                sumB += std::pow(static_cast<double>(b8) / 255.0, 2.2) * w;
                sumW += w;
            }
        }
    }
    if (!pixelsDirty_) {
        dirtyMinY_ = dstY;
        dirtyMaxY_ = dstY + subH;
        pixelsDirty_ = true;
    } else {
        dirtyMinY_ = std::min(dirtyMinY_, dstY);
        dirtyMaxY_ = std::max(dirtyMaxY_, dstY + subH);
    }
    ++pixelsRevision_;

    if (texId >= rects_.size()) {
        rects_.resize(static_cast<size_t>(texId) + 1u);
    }
    if (texId >= tileMeanLinearRgb_.size()) {
        tileMeanLinearRgb_.resize(static_cast<size_t>(texId) + 1u, {1.0f, 1.0f, 1.0f});
    }
    if (sumW > 1e-5) {
        tileMeanLinearRgb_[texId] = {
            static_cast<float>(std::clamp(sumR / sumW, 0.02, 1.0)),
            static_cast<float>(std::clamp(sumG / sumW, 0.02, 1.0)),
            static_cast<float>(std::clamp(sumB / sumW, 0.02, 1.0)),
        };
    } else {
        tileMeanLinearRgb_[texId] = {0.5f, 0.5f, 0.5f};
    }
    const TextureUvRect newRect{
        static_cast<float>(dstX) / static_cast<float>(width_),
        static_cast<float>(dstY) / static_cast<float>(height_),
        static_cast<float>(subW) / static_cast<float>(width_),
        static_cast<float>(subH) / static_cast<float>(height_),
    };
    if (std::memcmp(&rects_[texId], &newRect, sizeof(TextureUvRect)) != 0) {
        rects_[texId] = newRect;
        rectsDirty_ = true;
    }
    return true;
}

bool TextureAtlas::recordUploadIfDirty(VkCommandBuffer cmd,
                                       DeferredReclaimQueue& reclaim,
                                       uint64_t lastReadSerial,
                                       std::string* outError) {
    if (!initialized()) {
        if (outError) *outError = "TextureAtlas 未初始化";
        return false;
    }

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    if (rectsDirty_ || rectBuf_.handle == VK_NULL_HANDLE) {
        auto retireBuf = [&](device::GpuBuffer& buf) {
            if (buf.handle == VK_NULL_HANDLE) return;
            device::GpuBuffer oldBuf = buf;
            buf = device::GpuBuffer{};
            device::RtDevice* d = device_;
            reclaim.enqueue(lastReadSerial, [d, oldBuf]() mutable {
                if (d && d->initialized()) d->destroyBuffer(oldBuf);
            });
        };
        retireBuf(rectBuf_);
        retireBuf(rectStagingBuf_);

        const VkDeviceSize bytes = rects_.size() * sizeof(TextureUvRect);
        if (!device_->createBuffer(
                bytes,
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::GeometryArena,
                rectStagingBuf_,
                outError)) {
            return false;
        }
        device_->uploadToBuffer(rectStagingBuf_, rects_.data(), bytes);

        if (!device_->createBuffer(
                bytes,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                diagnostics::VramCategory::GeometryArena,
                rectBuf_,
                outError)) {
            return false;
        }
        VkBufferCopy region{0, 0, bytes};
        vk.CmdCopyBuffer(cmd, rectStagingBuf_.handle, rectBuf_.handle, 1, &region);

        VkBufferMemoryBarrier bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.buffer = rectBuf_.handle;
        bar.offset = 0;
        bar.size = bytes;
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 1, &bar, 0, nullptr);
        rectsDirty_ = false;
    }

    if (pixelsDirty_) {
        const uint32_t copyY0 = (currentLayout_ == VK_IMAGE_LAYOUT_UNDEFINED) ? 0u : std::min(dirtyMinY_, height_ - 1u);
        const uint32_t copyY1 = (currentLayout_ == VK_IMAGE_LAYOUT_UNDEFINED) ? height_ : std::clamp(dirtyMaxY_, copyY0 + 1u, height_);
        const uint32_t copyH = copyY1 - copyY0;
        const VkDeviceSize byteOffset = static_cast<VkDeviceSize>(copyY0) * width_ * 4ull;
        const VkDeviceSize byteSize = static_cast<VkDeviceSize>(copyH) * width_ * 4ull;

        if (uploadStaging_.mapped != nullptr) {
            std::memcpy(static_cast<uint8_t*>(uploadStaging_.mapped) + byteOffset,
                        cpuPixels_.data() + byteOffset,
                        static_cast<size_t>(byteSize));
        } else {
            device_->uploadToBuffer(uploadStaging_, cpuPixels_.data(), cpuPixels_.size());
        }

        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.srcAccessMask = (currentLayout_ == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                                  ? VK_ACCESS_SHADER_READ_BIT
                                  : 0;
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = currentLayout_;
        toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = image_;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdPipelineBarrier(
            cmd,
            (currentLayout_ == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &toDst);

        auto copyBufToImg = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(
            device_->inst().GetDeviceProcAddr(dev, "vkCmdCopyBufferToImage"));
        if (!copyBufToImg) {
            if (outError) *outError = "缺失 vkCmdCopyBufferToImage";
            return false;
        }
        VkBufferImageCopy reg{};
        reg.bufferOffset = byteOffset;
        reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        reg.imageOffset = {0, static_cast<int32_t>(copyY0), 0};
        reg.imageExtent = {width_, copyH, 1};
        copyBufToImg(cmd, uploadStaging_.handle, image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);

        VkImageMemoryBarrier toRead{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toRead.image = image_;
        toRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 0, nullptr, 1, &toRead);

        currentLayout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pixelsDirty_ = false;
        dirtyMinY_ = height_;
        dirtyMaxY_ = 0u;
    }

    return true;
}

}  // namespace mcptracer::resource
