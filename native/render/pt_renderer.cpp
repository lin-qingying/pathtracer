#include "mcptracer/pt_renderer.h"

#include <cstdio>
#include <cstring>
#include <cmath>

namespace vk = mcptracer::vk;
using mcptracer::rt::Buffer;
using mcptracer::rt::Context;
using mcptracer::rt::findMemoryType;

namespace mcptracer::render {

namespace {

VkCommandBuffer beginOneShot(Context& ctx) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = ctx.commandPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    if (vk::fpAllocateCommandBuffers(ctx.device, &ai, &cmd) != VK_SUCCESS) return nullptr;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk::fpBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return nullptr;
    return cmd;
}

void endSubmitWait(Context& ctx, VkCommandBuffer cmd) {
    vk::fpEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vk::fpQueueSubmit(ctx.computeQueue, 1, &si, VK_NULL_HANDLE);
    vk::fpQueueWaitIdle(ctx.computeQueue);
    vk::fpFreeCommandBuffers(ctx.device, ctx.commandPool, 1, &cmd);
}

}  // namespace

bool Renderer::init(Context& ctx, const std::vector<uint32_t>& spv,
                    uint32_t width, uint32_t height) {
    ctx_ = &ctx;

    if (!image_.createExportable(ctx, width, height, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return false;
    if (!gbuf_.createExportable(ctx, width, height, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        return false;
    if (!readback.create(ctx, size_t(width) * height * 4,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!gbufReadback.create(ctx, size_t(width) * height * 8,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!camBuf.create(ctx, sizeof(CameraUbo), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!emissiveBuf.create(ctx, 8 * sizeof(float) * 4,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!pointLightBuf.create(ctx, 8 * sizeof(float) * 4 * 2,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;

    VkDescriptorPoolSize ps[5] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pci.maxSets = 1;
    pci.poolSizeCount = 5;
    pci.pPoolSizes = ps;
    if (vk::fpCreateDescriptorPool(ctx.device, &pci, nullptr, &pool) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding binds[7] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 7;
    dli.pBindings = binds;
    if (vk::fpCreateDescriptorSetLayout(ctx.device, &dli, nullptr, &layout) != VK_SUCCESS)
        return false;
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &layout;
    if (vk::fpCreatePipelineLayout(ctx.device, &pli, nullptr, &pipeLayout) != VK_SUCCESS)
        return false;

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = spv.size() * 4;
    smci.pCode = spv.data();
    if (vk::fpCreateShaderModule(ctx.device, &smci, nullptr, &module) != VK_SUCCESS) return false;
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = stage;
    cpi.layout = pipeLayout;
    if (vk::fpCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipeline)
            != VK_SUCCESS) return false;
    return true;
}

void Renderer::destroy(Context& ctx) {
    if (set) vk::fpFreeDescriptorSets(ctx.device, pool, 1, &set);
    vk::fpDestroyPipeline(ctx.device, pipeline, nullptr);
    vk::fpDestroyShaderModule(ctx.device, module, nullptr);
    vk::fpDestroyPipelineLayout(ctx.device, pipeLayout, nullptr);
    vk::fpDestroyDescriptorSetLayout(ctx.device, layout, nullptr);
    vk::fpDestroyDescriptorPool(ctx.device, pool, nullptr);
    image_.destroy(ctx);
    gbuf_.destroy(ctx);
    readback.destroy(ctx);
    gbufReadback.destroy(ctx);
    camBuf.destroy(ctx);
    emissiveBuf.destroy(ctx);
    pointLightBuf.destroy(ctx);
    ctx_ = nullptr;
}

HANDLE Renderer::exportImageHandle(rt::Context& ctx) {
    return image_.exportWin32(ctx);
}

std::vector<uint8_t> Renderer::render(Context& ctx, const CameraUbo& cam,
                                      VkAccelerationStructureKHR tlas,
                                      const Buffer& verts) {
    return renderEx(ctx, cam, tlas, verts).color;
}

RenderOutput Renderer::renderEx(Context& ctx, const CameraUbo& cam,
                                VkAccelerationStructureKHR tlas,
                                const Buffer& verts) {
    RenderOutput out;
    std::memcpy(camBuf.mapped, &cam, sizeof(CameraUbo));

    // Rewrite descriptor set (TLAS may have been rebuilt).
    if (set) {
        vk::fpFreeDescriptorSets(ctx.device, pool, 1, &set);
        set = VK_NULL_HANDLE;
    }
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &layout;
    if (vk::fpAllocateDescriptorSets(ctx.device, &dai, &set) != VK_SUCCESS) return out;

    VkDescriptorImageInfo dii{VK_NULL_HANDLE, image_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo gdii{VK_NULL_HANDLE, gbuf_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSetAccelerationStructureKHR wdas{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    wdas.accelerationStructureCount = 1;
    wdas.pAccelerationStructures = &tlas;
    VkDescriptorBufferInfo camInfo{camBuf.handle, 0, sizeof(CameraUbo)};
    VkDescriptorBufferInfo vertInfo{verts.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo emInfo{emissiveBuf.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo plInfo{pointLightBuf.handle, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[7] = {};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii, nullptr, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &wdas, set, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr, nullptr};
    writes[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
    writes[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &vertInfo, nullptr};
    writes[4] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 4, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &emInfo, nullptr};
    writes[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &plInfo, nullptr};
    writes[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &gdii, nullptr, nullptr};
    vk::fpUpdateDescriptorSets(ctx.device, 7, writes, 0, nullptr);

    VkCommandBuffer cmd = beginOneShot(ctx);
    if (!cmd) return out;

    // UNDEFINED -> GENERAL for both targets (full rewrite each frame).
    VkImageMemoryBarrier bars[2] = {};
    for (int i = 0; i < 2; ++i) {
        bars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bars[i].srcAccessMask = 0;
        bars[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bars[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bars[i].image = i == 0 ? image_.handle : gbuf_.handle;
        bars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 2, bars);

    vk::fpCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vk::fpCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout,
        0, 1, &set, 0, nullptr);
    vk::fpCmdDispatch(cmd, (image_.width + 7) / 8, (image_.height + 7) / 8, 1);

    // GENERAL -> TRANSFER_SRC for both readbacks.
    for (int i = 0; i < 2; ++i) {
        bars[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bars[i].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bars[i].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        bars[i].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    }
    vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, bars);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {image_.width, image_.height, 1};
    vk::fpCmdCopyImageToBuffer(cmd, image_.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        readback.handle, 1, &region);
    vk::fpCmdCopyImageToBuffer(cmd, gbuf_.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        gbufReadback.handle, 1, &region);

    // TRANSFER_SRC -> GENERAL: leave both consumable by PostFX / compose.
    for (int i = 0; i < 2; ++i) {
        bars[i].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        bars[i].dstAccessMask = 0;
        bars[i].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
    vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 2, bars);
    endSubmitWait(ctx, cmd);

    size_t cb = size_t(image_.width) * image_.height * 4;
    size_t gb = size_t(image_.width) * image_.height * 8;
    out.color.assign(static_cast<const uint8_t*>(readback.mapped),
                     static_cast<const uint8_t*>(readback.mapped) + cb);
    out.gbuffer.assign(static_cast<const uint8_t*>(gbufReadback.mapped),
                       static_cast<const uint8_t*>(gbufReadback.mapped) + gb);
    return out;
}

void Renderer::setEmissive(Context& ctx, const EmissiveEntry* entries,
                           uint32_t count) {
    float slots[8][4] = {};
    if (count > 8) count = 8;
    for (uint32_t i = 0; i < count; ++i) {
        slots[i][0] = entries[i].r;
        slots[i][1] = entries[i].g;
        slots[i][2] = entries[i].b;
        slots[i][3] = static_cast<float>(entries[i].blockId);
    }
    emissiveBuf.upload(ctx, slots, sizeof(slots));
}

void Renderer::setPointLights(Context& ctx, const PointLight* lights,
                              uint32_t count) {
    float pos[8][4] = {};
    float col[8][4] = {};
    if (count > 8) count = 8;
    for (uint32_t i = 0; i < count; ++i) {
        pos[i][0] = lights[i].x;
        pos[i][1] = lights[i].y;
        pos[i][2] = lights[i].z;
        pos[i][3] = lights[i].scale;
        col[i][0] = lights[i].r;
        col[i][1] = lights[i].g;
        col[i][2] = lights[i].b;
    }
    // plPos[8] then plColor[8] -- contiguous in one UBO.
    float all[16][4];
    std::memcpy(all, pos, sizeof(pos));
    std::memcpy(all + 8, col, sizeof(col));
    pointLightBuf.upload(ctx, all, sizeof(all));
}

void applyDaySky(CameraUbo& cam) {
    cam.sun[0] = 1.0f; cam.sun[1] = 0.95f; cam.sun[2] = 0.85f;  // warm white
    cam.skyZen[0] = 0.20f; cam.skyZen[1] = 0.38f; cam.skyZen[2] = 0.85f;
    cam.skyHor[0] = 0.55f; cam.skyHor[1] = 0.72f; cam.skyHor[2] = 1.00f;
}

Classes classify(const std::vector<uint8_t>& rgba, uint32_t width, uint32_t height) {
    (void)width;
    (void)height;
    Classes c{0, 0, 0, 0};
    for (size_t i = 0; i < rgba.size() / 4; ++i) {
        float r = rgba[i*4] / 255.0f, g = rgba[i*4+1] / 255.0f, b = rgba[i*4+2] / 255.0f;
        if (b > r && b > g && b > 0.4f) { c.sky++; continue; }
        if (g > r * 1.3f && g > b * 1.3f && g > 0.2f) { c.grass++; continue; }
        if (r > g * 1.2f && g > b * 1.2f && r > 0.25f) { c.wood++; continue; }
        // Stone: low-saturation gray within a usable brightness range
        // (blue sky lighting tints shadows; classify by saturation, not hue).
        float mx = fmaxf(r, fmaxf(g, b));
        float mn = fminf(r, fminf(g, b));
        if (mx > 0.14f && mx < 0.75f && (mx - mn) < mx * 0.25f) c.stone++;
    }
    return c;
}

bool saveBmp(const char* path, const std::vector<uint8_t>& rgba,
             uint32_t width, uint32_t height) {
    const uint32_t rowBytes = width * 4;
    const uint32_t dataSize = rowBytes * height;
    const uint32_t headerSize = 54;
    uint8_t hdr[headerSize] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fileSize = headerSize + dataSize;
    std::memcpy(hdr + 2, &fileSize, 4);
    uint32_t pixOffset = headerSize;
    std::memcpy(hdr + 10, &pixOffset, 4);
    uint32_t infoSize = 40;
    std::memcpy(hdr + 14, &infoSize, 4);
    std::memcpy(hdr + 18, &width, 4);
    std::memcpy(hdr + 22, &height, 4);
    uint16_t planes = 1, bpp = 32;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);

    // BMP stores rows bottom-up (BGRX). Shader row 0 points DOWN (ndc.y=-1),
    // so it belongs at the bottom of the displayed image: write rows in order.
    std::vector<uint8_t> bottomUp(dataSize);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* src = rgba.data() + size_t(y) * rowBytes;
        uint8_t* dst = bottomUp.data() + size_t(y) * rowBytes;
        for (uint32_t x = 0; x < width; ++x) {
            dst[x*4 + 0] = src[x*4 + 2];  // B
            dst[x*4 + 1] = src[x*4 + 1];  // G
            dst[x*4 + 2] = src[x*4 + 0];  // R
            dst[x*4 + 3] = 255;
        }
    }

    FILE* f = nullptr;
    fopen_s(&f, path, "wb");
    if (!f) return false;
    bool ok = fwrite(hdr, 1, headerSize, f) == headerSize &&
              fwrite(bottomUp.data(), 1, dataSize, f) == dataSize;
    fclose(f);
    return ok;
}

}  // namespace mcptracer::render
