// Temporal accumulation + A-Trous denoising (M3). Consumes the Renderer's
// color + G-buffer images on the same device, no copies on the hot path.
#pragma once

#include "mcptracer/pt_renderer.h"

#include <cstdint>
#include <vector>

namespace mcptracer::render {

class PostFX {
public:
    bool init(rt::Context& ctx, const std::vector<uint32_t>& accumSpv,
              const std::vector<uint32_t>& denoiseSpv, const Renderer& renderer);
    void destroy(rt::Context& ctx);

    // Runs one accumulation frame with camera reprojection, then applies
    // `denoiseIters` A-Trous passes (0 = accumulation only).
    // cam = CURRENT camera; alpha = history weight blend (1.0 = fresh frame).
    // Returns the final rgba8 pixels (converted from internal rgba16f).
    std::vector<uint8_t> accumulateDenoise(rt::Context& ctx, const CameraUbo& cam,
                                           float alpha, int denoiseIters);

    // Invalidates history + previous G-buffer (call after scene edits).
    void resetHistory(rt::Context& ctx);

private:
    bool allocPipeline(rt::Context& ctx, const std::vector<uint32_t>& spv,
                       VkDescriptorSetLayout setLayout, uint32_t maxSets,
                       VkPipelineLayout& outPipeLayout, VkPipeline& outPipeline,
                       VkDescriptorPool& outPool);

    rt::Context* ctx_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;

    rt::ExternalImage hist_;       // accumulated history (rgba16f)
    rt::ExternalImage prevGbuf_;   // previous frame G-buffer (rgba16f)
    rt::ExternalImage accumOut_;   // accumulation output (rgba16f)
    rt::ExternalImage pingA_;      // denoise scratch
    rt::ExternalImage pingB_;
    rt::Buffer reproUbo_;          // reprojection params (per frame)
    rt::Buffer cfgA_;              // denoise params per ping set
    rt::Buffer cfgB_;
    rt::Buffer readback16f_;       // final result readback (rgba16f)

    VkDescriptorPool accumPool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout accumLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout accumPipeLayout_ = VK_NULL_HANDLE;
    VkPipeline accumPipeline_ = VK_NULL_HANDLE;
    VkDescriptorSet accumSet_ = VK_NULL_HANDLE;

    VkDescriptorPool denoisePool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout denoiseLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout denoisePipeLayout_ = VK_NULL_HANDLE;
    VkPipeline denoisePipeline_ = VK_NULL_HANDLE;
    VkDescriptorSet denoiseSets_[2] = {};  // [0]: in=A out=B, [1]: in=B out=A

    bool prevCamValid_ = false;
    CameraUbo prevCam_{};
    VkImage gbufSrc_ = VK_NULL_HANDLE;  // renderer G-buffer (history roll src)
};

}  // namespace mcptracer::render
