#include "temporal/fsr2_upscaler.h"

#include "diagnostics/diagnostics.h"

// 注意：官方 ffx_fsr2_vk.h 包含 <vulkan/vulkan.h> 且不使用 VK_NO_PROTOTYPES
#include "ffx_fsr2.h"
#include "vk/ffx_fsr2_vk.h"

#include <vector>

namespace mcptracer::temporal {

struct Fsr2Upscaler::Impl {
    device::RtDevice* device = nullptr;
    FfxFsr2Context context{};
    std::vector<uint8_t> scratch;
    bool created = false;
};

Fsr2Upscaler::Fsr2Upscaler() : impl_(new Impl()) {}

Fsr2Upscaler::~Fsr2Upscaler() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool Fsr2Upscaler::initialized() const {
    return impl_ && impl_->created;
}

bool Fsr2Upscaler::init(device::RtDevice& device,
                        const Fsr2InitConfig& cfg,
                        std::string* outError) {
    shutdown();
    if (!device.initialized() ||
        cfg.maxRenderWidth == 0 || cfg.maxRenderHeight == 0 ||
        cfg.displayWidth == 0 || cfg.displayHeight == 0) {
        if (outError) *outError = "Fsr2Upscaler::init 参数无效";
        return false;
    }

    const size_t scratchSize = ffxFsr2GetScratchMemorySizeVK(device.physicalDevice());
    impl_->scratch.assign(scratchSize, 0u);

    FfxFsr2ContextDescription desc{};
    desc.flags = 0;
    if (cfg.hdrInput) desc.flags |= FFX_FSR2_ENABLE_HIGH_DYNAMIC_RANGE;
    if (cfg.depthInverted) desc.flags |= FFX_FSR2_ENABLE_DEPTH_INVERTED;
    if (cfg.enableAutoExposure) desc.flags |= FFX_FSR2_ENABLE_AUTO_EXPOSURE;

    desc.maxRenderSize.width = cfg.maxRenderWidth;
    desc.maxRenderSize.height = cfg.maxRenderHeight;
    desc.displaySize.width = cfg.displayWidth;
    desc.displaySize.height = cfg.displayHeight;
    desc.device = ffxGetDeviceVK(device.handle());

    FfxErrorCode rc = ffxFsr2GetInterfaceVK(
        &desc.callbacks,
        impl_->scratch.data(),
        impl_->scratch.size(),
        device.physicalDevice(),
        device.inst().GetDeviceProcAddr);
    if (rc != FFX_OK) {
        if (outError) *outError = "ffxFsr2GetInterfaceVK 失败 (code=" + std::to_string(rc) + ")";
        impl_->scratch.clear();
        return false;
    }

    rc = ffxFsr2ContextCreate(&impl_->context, &desc);
    if (rc != FFX_OK) {
        if (outError) *outError = "ffxFsr2ContextCreate 失败 (code=" + std::to_string(rc) + ")";
        impl_->scratch.clear();
        return false;
    }

    impl_->device = &device;
    impl_->created = true;
    cfg_ = cfg;
    diagnostics::logInfo("temporal",
                         "官方 FidelityFX FSR 2.2.1 Vulkan 后端初始化完成: render=%ux%u -> display=%ux%u",
                         cfg.maxRenderWidth, cfg.maxRenderHeight,
                         cfg.displayWidth, cfg.displayHeight);
    return true;
}

void Fsr2Upscaler::shutdown() {
    if (!impl_) return;
    if (impl_->created) {
        ffxFsr2ContextDestroy(&impl_->context);
        impl_->created = false;
    }
    impl_->scratch.clear();
    impl_->device = nullptr;
}

int32_t Fsr2Upscaler::getJitterPhaseCount(uint32_t renderWidth, uint32_t displayWidth) const {
    return ffxFsr2GetJitterPhaseCount(static_cast<int32_t>(renderWidth),
                                      static_cast<int32_t>(displayWidth));
}

void Fsr2Upscaler::getJitterOffset(uint32_t frameIndex,
                                   uint32_t renderWidth,
                                   uint32_t displayWidth,
                                   float& outJitterX,
                                   float& outJitterY) const {
    const int32_t phaseCount = getJitterPhaseCount(renderWidth, displayWidth);
    ffxFsr2GetJitterOffset(&outJitterX, &outJitterY,
                           static_cast<int32_t>(frameIndex % static_cast<uint32_t>(phaseCount)),
                           phaseCount);
}

bool Fsr2Upscaler::dispatch(const Fsr2DispatchParams& p, std::string* outError) {
    if (!initialized() || p.cmd == VK_NULL_HANDLE ||
        p.colorImage == VK_NULL_HANDLE || p.depthImage == VK_NULL_HANDLE ||
        p.motionImage == VK_NULL_HANDLE || p.outputImage == VK_NULL_HANDLE) {
        if (outError) *outError = "Fsr2Upscaler::dispatch 参数无效或未初始化";
        return false;
    }

    FfxFsr2DispatchDescription d{};
    d.commandList = ffxGetCommandListVK(p.cmd);
    d.color = ffxGetTextureResourceVK(&impl_->context, p.colorImage, p.colorView,
                                      p.renderWidth, p.renderHeight, p.colorFormat,
                                      L"PT_Color", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    d.depth = ffxGetTextureResourceVK(&impl_->context, p.depthImage, p.depthView,
                                      p.renderWidth, p.renderHeight, p.depthFormat,
                                      L"PT_Depth", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    d.motionVectors = ffxGetTextureResourceVK(&impl_->context, p.motionImage, p.motionView,
                                              p.renderWidth, p.renderHeight, p.motionFormat,
                                              L"PT_Motion", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    if (p.reactiveImage != VK_NULL_HANDLE && p.reactiveView != VK_NULL_HANDLE) {
        d.reactive = ffxGetTextureResourceVK(&impl_->context, p.reactiveImage, p.reactiveView,
                                             p.renderWidth, p.renderHeight, p.reactiveFormat,
                                             L"PT_Reactive", FFX_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    d.output = ffxGetTextureResourceVK(&impl_->context, p.outputImage, p.outputView,
                                       cfg_.displayWidth, cfg_.displayHeight, p.outputFormat,
                                       L"FSR2_Output", FFX_RESOURCE_STATE_UNORDERED_ACCESS);

    d.jitterOffset.x = p.jitterOffsetX;
    d.jitterOffset.y = p.jitterOffsetY;
    d.motionVectorScale.x = p.motionScaleX;
    d.motionVectorScale.y = p.motionScaleY;
    d.renderSize.width = p.renderWidth;
    d.renderSize.height = p.renderHeight;
    d.enableSharpening = p.enableSharpening;
    d.sharpness = p.sharpness;
    d.frameTimeDelta = p.frameTimeDeltaMs;
    d.preExposure = 1.0f;
    d.reset = p.resetHistory;
    d.cameraNear = p.cameraNear;
    d.cameraFar = p.cameraFar;
    d.cameraFovAngleVertical = p.cameraFovYRadians;
    d.viewSpaceToMetersFactor = 1.0f;

    FfxErrorCode rc = ffxFsr2ContextDispatch(&impl_->context, &d);
    if (rc != FFX_OK) {
        if (outError) *outError = "ffxFsr2ContextDispatch 失败 (code=" + std::to_string(rc) + ")";
        return false;
    }

    // FidelityFX FSR 2 内部会将只读输入图转入 SHADER_READ_ONLY_OPTIMAL；此处显式恢复为 GENERAL，
    // 确保下一帧路径追踪与合成计算着色器的 Storage Image 写入严格满足 VUID-09600。
    VkImage restoreImgs[4] = {p.colorImage, p.depthImage, p.motionImage, p.reactiveImage};
    const uint32_t restoreCount = (p.reactiveImage != VK_NULL_HANDLE && p.reactiveView != VK_NULL_HANDLE) ? 4u : 3u;
    VkImageMemoryBarrier bars[4] = {};
    for (uint32_t i = 0; i < restoreCount; ++i) {
        bars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bars[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        bars[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        bars[i].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[i].image = restoreImgs[i];
        bars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    impl_->device->vk().CmdPipelineBarrier(
        p.cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, restoreCount, bars);
    return true;
}

}  // namespace mcptracer::temporal
