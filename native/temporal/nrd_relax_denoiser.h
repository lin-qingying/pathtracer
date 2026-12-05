// 官方 NVIDIA NRD v4.18.0 RELAX（RELAX_DIFFUSE_SPECULAR）纯 Vulkan 后端集成。
// 遵循方案 §9 与 ADR-006：
// 1. 直接链接锁定版本 native/third_party/nrd (v4.18.0) 与其嵌入 SPIR-V 着色器，不引入 NRI 替换设备层；
// 2. 消费新渲染器帧图产出的 5 张正式 G-Buffer：
//    IN_DIFF_RADIANCE_HITDIST / IN_SPEC_RADIANCE_HITDIST / IN_NORMAL_ROUGHNESS / IN_VIEWZ / IN_MV；
// 3. 输出降噪后的 OUT_DIFF_RADIANCE_HITDIST 与 OUT_SPEC_RADIANCE_HITDIST；
// 4. 按帧环形管理常量缓冲与描述符池（杜绝在途更新），支持相机瞬移 CLEAR_AND_RESTART 历史重置。
#pragma once

#include "device/rt_device.h"

#include <cstdint>
#include <string>

namespace mcptracer::temporal {

struct NrdRelaxCameraParams {
    // 列主序（column-major）非抖动投影与视图矩阵（与 NRD CommonSettings 约定一致）
    float viewToClip[16] = {};
    float viewToClipPrev[16] = {};
    float worldToView[16] = {};
    float worldToViewPrev[16] = {};
    float jitterX = 0.0f;         // [-0.5, 0.5] 像素偏移
    float jitterY = 0.0f;
    float jitterPrevX = 0.0f;
    float jitterPrevY = 0.0f;
    float motionScaleX = 1.0f;    // uvPrev = uvCurr + IN_MV.xy * motionScale
    float motionScaleY = 1.0f;
    float frameTimeMs = 16.67f;
    float denoisingRange = 512.0f;
    uint32_t frameIndex = 0;
    uint32_t qualityLevel = 0;    // 0=FAST(2 A-Trous无PrePass), 1=BALANCED(3 A-Trous无PrePass), 2=HIGH(4 A-Trous+PrePass)
    bool resetHistory = false;
};

struct NrdRelaxInputs {
    VkImage inDiffRadianceHitDist = VK_NULL_HANDLE;
    VkImageView inDiffView = VK_NULL_HANDLE;

    VkImage inSpecRadianceHitDist = VK_NULL_HANDLE;
    VkImageView inSpecView = VK_NULL_HANDLE;

    VkImage inNormalRoughness = VK_NULL_HANDLE;
    VkImageView inNormalRoughnessView = VK_NULL_HANDLE;

    VkImage inViewZ = VK_NULL_HANDLE;
    VkImageView inViewZView = VK_NULL_HANDLE;

    VkImage inMotionVectors = VK_NULL_HANDLE;
    VkImageView inMotionView = VK_NULL_HANDLE;

    VkImage outDiffRadianceHitDist = VK_NULL_HANDLE;
    VkImageView outDiffView = VK_NULL_HANDLE;

    VkImage outSpecRadianceHitDist = VK_NULL_HANDLE;
    VkImageView outSpecView = VK_NULL_HANDLE;
};

class NrdRelaxDenoiser {
public:
    NrdRelaxDenoiser();
    ~NrdRelaxDenoiser();

    NrdRelaxDenoiser(const NrdRelaxDenoiser&) = delete;
    NrdRelaxDenoiser& operator=(const NrdRelaxDenoiser&) = delete;

    bool init(device::RtDevice& device,
              uint32_t width,
              uint32_t height,
              std::string* outError = nullptr);

    void shutdown();

    bool initialized() const;
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

    // 录制官方 NRD RELAX_DIFFUSE_SPECULAR 全部计算 pass 至 cmd（调用前确保输入图像在 GENERAL 布局）。
    bool denoise(VkCommandBuffer cmd,
                 uint32_t frameRingIndex,
                 const NrdRelaxCameraParams& cam,
                 const NrdRelaxInputs& io,
                 std::string* outError = nullptr);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
};

}  // namespace mcptracer::temporal
