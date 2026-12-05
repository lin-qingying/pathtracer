// 真实 2D GPU 纹理图集与 UV 区域表（支持贪心合并面片平铺采样与纹理 Alpha Cutout 候选命中测试）。
// 硬约束：
// 1. 通过 StagingUploadRing / 显式命令缓冲上传，绝不在热路径调用 vkQueueWaitIdle；
// 2. 纳入 VramLedger 显存账本管理，资源重载（resourceEpoch 变更）时按完成序号延迟替换；
// 3. texId = 0 保留为无纹理（使用材质纯色），任意 u32 texId > 0 映射到图集中的 (u0, v0, du, dv)。
#pragma once

#include "device/rt_device.h"
#include "resource/gpu_timeline.h"
#include "resource/staging_ring.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace mcptracer::resource {

// 与 path_tracer.comp TextureRectBuffer 对齐（16 字节 = vec4）
struct TextureUvRect {
    float u0 = 0.0f;
    float v0 = 0.0f;
    float du = 1.0f;
    float dv = 1.0f;
};
static_assert(sizeof(TextureUvRect) == 16, "TextureUvRect must be 16 bytes");

class TextureAtlas {
public:
    TextureAtlas() = default;
    ~TextureAtlas();

    TextureAtlas(const TextureAtlas&) = delete;
    TextureAtlas& operator=(const TextureAtlas&) = delete;

    // 创建 RGBA8 2D 纹理图集、视图与采样器（默认初始化 1x1 白色兜底纹素并注册 texId=0）。
    bool init(device::RtDevice& device,
              uint32_t atlasWidth,
              uint32_t atlasHeight,
              std::string* outError = nullptr);

    void shutdown();

    // 在 CPU 镜像中写入一块 RGBA8 子纹理并注册其 u32 texId -> (u0, v0, du, dv) 映射。
    bool setSubImage(uint32_t texId,
                     uint32_t dstX,
                     uint32_t dstY,
                     uint32_t subW,
                     uint32_t subH,
                     const uint8_t* rgba8Data);

    // 若图集像素或区域表已修改，向 cmd 录制 GPU 上传与布局转换（SHADER_READ_ONLY_OPTIMAL）。
    // 绝不调用 vkQueueWaitIdle；旧 rect 缓冲按 lastReadSerial 延迟回收。
    bool recordUploadIfDirty(VkCommandBuffer cmd,
                             DeferredReclaimQueue& reclaim,
                             uint64_t lastReadSerial,
                             std::string* outError = nullptr);

    VkImageView imageView() const { return view_; }
    VkSampler sampler() const { return sampler_; }
    VkBuffer rectBuffer() const { return rectBuf_.handle; }
    uint32_t rectCount() const { return static_cast<uint32_t>(rects_.size()); }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    bool initialized() const { return image_ != VK_NULL_HANDLE; }

    // 返回 texId 纹理块经 Alpha 加权的线性空间平均反照率（无纹理或越界返回 (1,1,1)）。
    void getTileMeanLinearRgb(uint32_t texId, float outRgb[3]) const {
        if (texId > 0u && texId < tileMeanLinearRgb_.size()) {
            outRgb[0] = tileMeanLinearRgb_[texId][0];
            outRgb[1] = tileMeanLinearRgb_[texId][1];
            outRgb[2] = tileMeanLinearRgb_[texId][2];
        } else {
            outRgb[0] = 1.0f; outRgb[1] = 1.0f; outRgb[2] = 1.0f;
        }
    }
    uint64_t pixelsRevision() const { return pixelsRevision_; }

private:
    device::RtDevice* device_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDeviceSize allocatedBytes_ = 0;
    VkImageLayout currentLayout_ = VK_IMAGE_LAYOUT_UNDEFINED;

    device::GpuBuffer uploadStaging_{};
    device::GpuBuffer rectBuf_{};
    device::GpuBuffer rectStagingBuf_{};
    std::vector<uint8_t> cpuPixels_;
    std::vector<TextureUvRect> rects_;
    std::vector<std::array<float, 3>> tileMeanLinearRgb_;
    uint32_t dirtyMinY_ = 0u;
    uint32_t dirtyMaxY_ = 0u;
    uint64_t pixelsRevision_ = 1ull;
    bool pixelsDirty_ = true;
    bool rectsDirty_ = true;
};

}  // namespace mcptracer::resource
