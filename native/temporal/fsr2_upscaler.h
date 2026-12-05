// 官方 AMD FidelityFX FSR 2 v2.2.1 GPU/Vulkan 时域超分封装。
// 遵循方案 §9 与 ADR-006：
// 1. 直接链接锁定版本 native/third_party/fsr2 (v2.2.1, MIT) 的官方 Vulkan 后端与 SPIR-V 着色器；
// 2. 消费新渲染器帧图产出的内部线性 HDR 颜色、深度、Motion Vector 与 Halton 亚像素抖动；
// 3. 绝不以旧 CPU EASU spike 冒充正式超分；历史重置（瞬移/换维度/缩放）显式通过 reset 标志触发。
#pragma once

#include "device/rt_device.h"

#include <cstdint>
#include <string>
#include <vector>

// 隐藏第三方 FSR 2 头文件细节（避免污染全局宏/VK_NO_PROTOTYPES）
namespace mcptracer::temporal {

struct Fsr2InitConfig {
    uint32_t maxRenderWidth = 1280;
    uint32_t maxRenderHeight = 720;
    uint32_t displayWidth = 1920;
    uint32_t displayHeight = 1080;
    bool hdrInput = true;
    bool depthInverted = false;
    bool enableAutoExposure = false;
};

struct Fsr2DispatchParams {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkImage colorImage = VK_NULL_HANDLE;
    VkImageView colorView = VK_NULL_HANDLE;
    VkFormat colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

    VkImage depthImage = VK_NULL_HANDLE;
    VkImageView depthView = VK_NULL_HANDLE;
    VkFormat depthFormat = VK_FORMAT_R32_SFLOAT;

    VkImage motionImage = VK_NULL_HANDLE;
    VkImageView motionView = VK_NULL_HANDLE;
    VkFormat motionFormat = VK_FORMAT_R16G16_SFLOAT;

    VkImage reactiveImage = VK_NULL_HANDLE;  // 可选 R8_UNORM Reactive Mask（水面/动态实体/树叶防拖影）
    VkImageView reactiveView = VK_NULL_HANDLE;
    VkFormat reactiveFormat = VK_FORMAT_R8_UNORM;

    VkImage outputImage = VK_NULL_HANDLE;
    VkImageView outputView = VK_NULL_HANDLE;
    VkFormat outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

    uint32_t renderWidth = 1280;
    uint32_t renderHeight = 720;
    float jitterOffsetX = 0.0f;       // 像素空间抖动（来自 getJitterOffset）
    float jitterOffsetY = 0.0f;
    float motionScaleX = 1.0f;        // 将 UV 空间 motion 缩放到 FSR 2 像素空间（-renderWidth / +renderWidth）
    float motionScaleY = 1.0f;
    float frameTimeDeltaMs = 16.67f;
    float cameraNear = 0.05f;
    float cameraFar = 512.0f;
    float cameraFovYRadians = 1.04719755f;  // 60 deg
    bool enableSharpening = true;
    float sharpness = 0.2f;
    bool resetHistory = false;
};

class Fsr2Upscaler {
public:
    Fsr2Upscaler();
    ~Fsr2Upscaler();

    Fsr2Upscaler(const Fsr2Upscaler&) = delete;
    Fsr2Upscaler& operator=(const Fsr2Upscaler&) = delete;

    bool init(device::RtDevice& device, const Fsr2InitConfig& cfg, std::string* outError = nullptr);
    void shutdown();

    bool initialized() const;

    // 查询官方 Halton 抖动周期与当前帧像素空间亚像素抖动偏移。
    int32_t getJitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth) const;
    void getJitterOffset(uint32_t frameIndex,
                         uint32_t renderWidth,
                         uint32_t displayWidth,
                         float& outJitterX,
                         float& outJitterY) const;

    // 将官方 FSR 2 v2.2.1 全部 GPU 计算 pass 录制到 cmd 中。
    bool dispatch(const Fsr2DispatchParams& params, std::string* outError = nullptr);

    uint32_t displayWidth() const { return cfg_.displayWidth; }
    uint32_t displayHeight() const { return cfg_.displayHeight; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    Fsr2InitConfig cfg_{};
};

}  // namespace mcptracer::temporal
