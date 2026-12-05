// Shared compute renderer: image + pipeline + descriptor management for the
// ray-query voxel path tracer. Used by spikes and the section_bridge DLL.
#pragma once

#include "mcptracer/rt_core.h"

#include <cstdint>
#include <vector>

namespace mcptracer::render {

// Matches world.comp's Camera UBO layout (vec4-aligned rows).
struct CameraUbo {
    float camPos[4];    // xyz + tanHalfFov
    float basisX[4];    // right
    float basisY[4];    // up
    float basisZ[4];    // forward
    float viewport[4];  // width, height, tMax, unused
    float lightDir[4];  // normalized direction TO the sun
    float sun[4];       // xyz = sun radiance RGB
    float skyZen[4];    // xyz = zenith sky color
    float skyHor[4];    // xyz = horizon sky color
    float opt[4];       // x = frame seed, y = bounce, z = jitter, w = unused
};

// Emissive block entry for the shader's 8-slot table (w carries blockId).
struct EmissiveEntry {
    float r, g, b;      // radiance
    uint32_t blockId;   // 0 = empty slot
};

// Point-light approximation for NEE (one per emissive block).
struct PointLight {
    float x, y, z;      // light position (typically above the block)
    float scale;        // intensity scale (0 = off)
    float r, g, b;      // radiance color
    float pad;
};

// Fills sun/skyZen/skyHor with daytime defaults consistent with lightDir.
// Call after setting camPos/basis/viewport/lightDir; keeps spikes concise.
void applyDaySky(CameraUbo& cam);

// Color + G-buffer output of one render pass.
struct RenderOutput {
    std::vector<uint8_t> color;    // rgba8, width*height*4
    std::vector<uint8_t> gbuffer;  // rgba16f: xyz = world normal, w = ray t
};

class Renderer {
public:
    // The internal target image always allocates exportable memory, so the
    // rendered frame can be handed to another VkDevice (game compose path).
    bool init(rt::Context& ctx, const std::vector<uint32_t>& spv,
              uint32_t width, uint32_t height);
    void destroy(rt::Context& ctx);

    // Renders with the current TLAS + vertex buffer; returns RGBA pixels.
    std::vector<uint8_t> render(rt::Context& ctx, const CameraUbo& cam,
                                VkAccelerationStructureKHR tlas,
                                const rt::Buffer& verts);

    // Same pass, also reads back the G-buffer. Both images are left in
    // GENERAL layout so PostFX / compose stages can consume them.
    RenderOutput renderEx(rt::Context& ctx, const CameraUbo& cam,
                          VkAccelerationStructureKHR tlas,
                          const rt::Buffer& verts);

    // Updates the 8-slot emissive block table (unused slots = 0).
    void setEmissive(rt::Context& ctx, const EmissiveEntry* entries, uint32_t count);

    // Updates the 8-slot point-light table (unused lights scale = 0).
    void setPointLights(rt::Context& ctx, const PointLight* lights, uint32_t count);

    // Export the internal image's memory as a Win32 HANDLE. Caller closes it.
    HANDLE exportImageHandle(rt::Context& ctx);
    const rt::ExternalImage& image() const { return image_; }
    const rt::ExternalImage& gbufImage() const { return gbuf_; }

    uint32_t width() const { return image_.width; }
    uint32_t height() const { return image_.height; }

private:
    rt::Context* ctx_ = nullptr;
    rt::ExternalImage image_;
    rt::ExternalImage gbuf_;       // rgba16f: normal + depth
    rt::Buffer readback;
    rt::Buffer gbufReadback;
    rt::Buffer camBuf;
    rt::Buffer emissiveBuf;
    rt::Buffer pointLightBuf;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;
};

// Pixel classification for spike verification (grass/stone/wood/sky counts).
struct Classes { int grass, stone, wood, sky; };
Classes classify(const std::vector<uint8_t>& rgba, uint32_t width, uint32_t height);

// Debug helper: write RGBA pixels to a BMP file. Returns false on IO failure.
bool saveBmp(const char* path, const std::vector<uint8_t>& rgba,
             uint32_t width, uint32_t height);

}  // namespace mcptracer::render
