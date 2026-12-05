#include "mcptracer/post_fx.h"

#include <bit>
#include <cmath>
#include <cstring>

namespace vk = mcptracer::vk;
using mcptracer::rt::Buffer;
using mcptracer::rt::Context;
using mcptracer::rt::ExternalImage;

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

void imageBarrier(VkCommandBuffer cmd, VkImage img,
                  VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                  VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = srcAccess;
    b.dstAccessMask = dstAccess;
    b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::fpCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

// IEEE half -> float.
float halfToFloat(uint16_t h) {
    uint32_t sign = uint32_t(h >> 15) & 0x1u;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t man = h & 0x3FFu;
    uint32_t bits;
    if (exp == 0) {
        if (man == 0) {
            bits = sign << 31;
        } else {
            int e = -1;
            uint32_t m = man;
            do { m <<= 1; ++e; } while ((m & 0x400u) == 0);
            m &= 0x3FFu;
            bits = (sign << 31) | (uint32_t(127 - 15 - e + 1) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = (sign << 31) | 0x7F800000u | (man << 13);
    } else {
        bits = (sign << 31) | ((exp + 112u) << 23) | (man << 13);
    }
    return std::bit_cast<float>(bits);
}

}  // namespace

bool PostFX::allocPipeline(Context& ctx, const std::vector<uint32_t>& spv,
                           VkDescriptorSetLayout setLayout, uint32_t maxSets,
                           VkPipelineLayout& outPipeLayout, VkPipeline& outPipeline,
                           VkDescriptorPool& outPool) {
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &setLayout;
    if (vk::fpCreatePipelineLayout(ctx.device, &pli, nullptr, &outPipeLayout)
            != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = spv.size() * 4;
    smci.pCode = spv.data();
    VkShaderModule mod;
    if (vk::fpCreateShaderModule(ctx.device, &smci, nullptr, &mod) != VK_SUCCESS)
        return false;
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = mod;
    stage.pName = "main";
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = stage;
    cpi.layout = outPipeLayout;
    VkResult vr = vk::fpCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpi,
                                               nullptr, &outPipeline);
    vk::fpDestroyShaderModule(ctx.device, mod, nullptr);
    if (vr != VK_SUCCESS) return false;

    VkDescriptorPoolSize ps[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8 * maxSets},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * maxSets}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = maxSets;
    pci.poolSizeCount = 2;
    pci.pPoolSizes = ps;
    if (vk::fpCreateDescriptorPool(ctx.device, &pci, nullptr, &outPool) != VK_SUCCESS)
        return false;
    return true;
}

bool PostFX::init(Context& ctx, const std::vector<uint32_t>& accumSpv,
                  const std::vector<uint32_t>& denoiseSpv, const Renderer& renderer) {
    ctx_ = &ctx;
    width_ = renderer.width();
    height_ = renderer.height();

    VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT |
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!hist_.createExportable(ctx, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, usage))
        return false;
    if (!prevGbuf_.createExportable(ctx, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, usage))
        return false;
    if (!accumOut_.createExportable(ctx, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, usage))
        return false;
    if (!pingA_.createExportable(ctx, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, usage))
        return false;
    if (!pingB_.createExportable(ctx, width_, height_, VK_FORMAT_R16G16B16A16_SFLOAT, usage))
        return false;
    if (!reproUbo_.create(ctx, 9 * 16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!cfgA_.create(ctx, 16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!cfgB_.create(ctx, 16, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;
    if (!readback16f_.create(ctx, size_t(width_) * height_ * 8,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
        return false;

    // Accum pipeline.
    {
        VkDescriptorSetLayoutBinding binds[6] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dli.bindingCount = 6;
        dli.pBindings = binds;
        if (vk::fpCreateDescriptorSetLayout(ctx.device, &dli, nullptr, &accumLayout_)
                != VK_SUCCESS) return false;
        if (!allocPipeline(ctx, accumSpv, accumLayout_, 1, accumPipeLayout_,
                           accumPipeline_, accumPool_)) return false;
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = accumPool_;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &accumLayout_;
        if (vk::fpAllocateDescriptorSets(ctx.device, &dai, &accumSet_) != VK_SUCCESS)
            return false;

        VkDescriptorImageInfo i0{VK_NULL_HANDLE, renderer.image().view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i1{VK_NULL_HANDLE, renderer.gbufImage().view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i2{VK_NULL_HANDLE, prevGbuf_.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i3{VK_NULL_HANDLE, hist_.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorImageInfo i4{VK_NULL_HANDLE, accumOut_.view, VK_IMAGE_LAYOUT_GENERAL};
        VkDescriptorBufferInfo u5{reproUbo_.handle, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w[6] = {};
        for (int i = 0; i < 5; ++i) {
            w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, accumSet_,
                    uint32_t(i), 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, nullptr, nullptr, nullptr};
        }
        VkDescriptorImageInfo* imgs[5] = {&i0, &i1, &i2, &i3, &i4};
        for (int i = 0; i < 5; ++i) w[i].pImageInfo = imgs[i];
        w[5] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, accumSet_, 5, 0, 1,
                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &u5, nullptr};
        vk::fpUpdateDescriptorSets(ctx.device, 6, w, 0, nullptr);
    }

    // Denoise pipeline + two ping-pong sets.
    {
        VkDescriptorSetLayoutBinding binds[4] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
        VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dli.bindingCount = 4;
        dli.pBindings = binds;
        if (vk::fpCreateDescriptorSetLayout(ctx.device, &dli, nullptr, &denoiseLayout_)
                != VK_SUCCESS) return false;
        if (!allocPipeline(ctx, denoiseSpv, denoiseLayout_, 2, denoisePipeLayout_,
                           denoisePipeline_, denoisePool_)) return false;
        for (int s = 0; s < 2; ++s) {
            VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dai.descriptorPool = denoisePool_;
            dai.descriptorSetCount = 1;
            dai.pSetLayouts = &denoiseLayout_;
            if (vk::fpAllocateDescriptorSets(ctx.device, &dai, &denoiseSets_[s])
                    != VK_SUCCESS)
                return false;
        }

        for (int s = 0; s < 2; ++s) {
            VkDescriptorImageInfo iIn{VK_NULL_HANDLE, s == 0 ? pingA_.view : pingB_.view,
                                      VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo iOut{VK_NULL_HANDLE, s == 0 ? pingB_.view : pingA_.view,
                                       VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo iG{VK_NULL_HANDLE, renderer.gbufImage().view,
                                     VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorBufferInfo u3{(s == 0 ? cfgA_ : cfgB_).handle, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet w[4] = {};
            w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, denoiseSets_[s], 0, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iIn, nullptr, nullptr};
            w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, denoiseSets_[s], 1, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iOut, nullptr, nullptr};
            w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, denoiseSets_[s], 2, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iG, nullptr, nullptr};
            w[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, denoiseSets_[s], 3, 0, 1,
                    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &u3, nullptr};
            vk::fpUpdateDescriptorSets(ctx.device, 4, w, 0, nullptr);
        }
    }

    // Initial layout transition + clear history / prev G-buffer.
    VkCommandBuffer cmd = beginOneShot(ctx);
    if (!cmd) return false;
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    rt::ExternalImage* imgs[5] = {&hist_, &prevGbuf_, &accumOut_, &pingA_, &pingB_};
    for (auto* im : imgs) {
        b.image = im->handle;
        vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    }
    VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 1.0f}};
    VkClearColorValue sky{{0.0f, 0.0f, 0.0f, -1.0f}};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::fpCmdClearColorImage(cmd, hist_.handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    vk::fpCmdClearColorImage(cmd, prevGbuf_.handle, VK_IMAGE_LAYOUT_GENERAL, &sky, 1, &range);
    endSubmitWait(ctx, cmd);

    // Keep the renderer's G-buffer source for the per-frame history roll.
    gbufSrc_ = renderer.gbufImage().handle;
    return true;
}

void PostFX::destroy(Context& ctx) {
    if (accumSet_) vk::fpFreeDescriptorSets(ctx.device, accumPool_, 1, &accumSet_);
    if (denoiseSets_[0]) vk::fpFreeDescriptorSets(ctx.device, denoisePool_, 2, denoiseSets_);
    if (accumPipeline_) vk::fpDestroyPipeline(ctx.device, accumPipeline_, nullptr);
    if (denoisePipeline_) vk::fpDestroyPipeline(ctx.device, denoisePipeline_, nullptr);
    if (accumPipeLayout_) vk::fpDestroyPipelineLayout(ctx.device, accumPipeLayout_, nullptr);
    if (denoisePipeLayout_) vk::fpDestroyPipelineLayout(ctx.device, denoisePipeLayout_, nullptr);
    if (accumLayout_) vk::fpDestroyDescriptorSetLayout(ctx.device, accumLayout_, nullptr);
    if (denoiseLayout_) vk::fpDestroyDescriptorSetLayout(ctx.device, denoiseLayout_, nullptr);
    if (accumPool_) vk::fpDestroyDescriptorPool(ctx.device, accumPool_, nullptr);
    if (denoisePool_) vk::fpDestroyDescriptorPool(ctx.device, denoisePool_, nullptr);
    hist_.destroy(ctx);
    prevGbuf_.destroy(ctx);
    accumOut_.destroy(ctx);
    pingA_.destroy(ctx);
    pingB_.destroy(ctx);
    reproUbo_.destroy(ctx);
    cfgA_.destroy(ctx);
    cfgB_.destroy(ctx);
    readback16f_.destroy(ctx);
    ctx_ = nullptr;
}

void PostFX::resetHistory(Context& ctx) {
    VkCommandBuffer cmd = beginOneShot(ctx);
    if (!cmd) return;
    VkClearColorValue zero{{0.0f, 0.0f, 0.0f, 1.0f}};
    VkClearColorValue sky{{0.0f, 0.0f, 0.0f, -1.0f}};
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::fpCmdClearColorImage(cmd, hist_.handle, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &range);
    vk::fpCmdClearColorImage(cmd, prevGbuf_.handle, VK_IMAGE_LAYOUT_GENERAL, &sky, 1, &range);
    endSubmitWait(ctx, cmd);
    prevCamValid_ = false;
}

std::vector<uint8_t> PostFX::accumulateDenoise(Context& ctx, const CameraUbo& cam,
                                               float alpha, int denoiseIters) {
    // Repro UBO: cur cam (4 rows) + prev cam (4 rows) + cfg.
    float rows[9][4];
    std::memcpy(rows[0], cam.camPos, 16);
    std::memcpy(rows[1], cam.basisX, 16);
    std::memcpy(rows[2], cam.basisY, 16);
    std::memcpy(rows[3], cam.basisZ, 16);
    if (prevCamValid_) {
        std::memcpy(rows[4], prevCam_.camPos, 16);
        std::memcpy(rows[5], prevCam_.basisX, 16);
        std::memcpy(rows[6], prevCam_.basisY, 16);
        std::memcpy(rows[7], prevCam_.basisZ, 16);
    } else {
        std::memcpy(rows[4], cam.camPos, 16);
        std::memcpy(rows[5], cam.basisX, 16);
        std::memcpy(rows[6], cam.basisY, 16);
        std::memcpy(rows[7], cam.basisZ, 16);
    }
    rows[7][3] = prevCamValid_ ? prevCam_.camPos[3] : cam.camPos[3];  // tanHalf
    rows[8][0] = float(width_);
    rows[8][1] = float(height_);
    rows[8][2] = prevCamValid_ ? alpha : 1.0f;
    rows[8][3] = float(width_) / float(height_);
    reproUbo_.upload(ctx, rows, sizeof(rows));

    VkCommandBuffer cmd = beginOneShot(ctx);
    if (!cmd) return {};

    // 1. Accumulation pass (renderer images already in GENERAL).
    vk::fpCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, accumPipeline_);
    vk::fpCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                accumPipeLayout_, 0, 1, &accumSet_, 0, nullptr);
    vk::fpCmdDispatch(cmd, (width_ + 7) / 8, (height_ + 7) / 8, 1);
    imageBarrier(cmd, accumOut_.handle, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_READ_BIT);
    imageBarrier(cmd, hist_.handle, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT);
    imageBarrier(cmd, prevGbuf_.handle, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT);

    // 2. Roll history: accumOut -> hist; renderer gbuf -> prevGbuf.
    VkImageCopy reg{};
    reg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.extent = {width_, height_, 1};
    vk::fpCmdCopyImage(cmd, accumOut_.handle, VK_IMAGE_LAYOUT_GENERAL,
                       hist_.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
    vk::fpCmdCopyImage(cmd, gbufSrc_, VK_IMAGE_LAYOUT_GENERAL,
                       prevGbuf_.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
    prevCamValid_ = true;
    prevCam_ = cam;

    // 3. A-Trous iterations. Source = accumOut (copy to pingA first).
    imageBarrier(cmd, accumOut_.handle, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_READ_BIT);
    vk::fpCmdCopyImage(cmd, accumOut_.handle, VK_IMAGE_LAYOUT_GENERAL,
                       pingA_.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &reg);
    imageBarrier(cmd, pingA_.handle, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_READ_BIT);

    VkImageMemoryBarrier pingBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    pingBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    pingBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    pingBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    pingBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    pingBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    VkImage last = pingA_.handle;
    VkDescriptorSet lastSet = VK_NULL_HANDLE;
    for (int i = 0; i < denoiseIters; ++i) {
        int s = i % 2;  // set0: in=A out=B; set1: in=B out=A
        float step = float(1 << i);
        float cfgRow[4] = {step, 0.25f * (1 << i), 0.0f, 0.0f};
        Buffer& cfgBuf = s == 0 ? cfgA_ : cfgB_;
        vk::fpCmdUpdateBuffer(cmd, cfgBuf.handle, 0, sizeof(cfgRow), cfgRow);
        // Buffer update (transfer write) -> compute read barrier.
        VkBufferMemoryBarrier bb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT;
        bb.buffer = cfgBuf.handle;
        bb.size = VK_WHOLE_SIZE;
        vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 1, &bb, 0, nullptr);
        vk::fpCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, denoisePipeline_);
        vk::fpCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                    denoisePipeLayout_, 0, 1, &denoiseSets_[s], 0, nullptr);
        vk::fpCmdDispatch(cmd, (width_ + 7) / 8, (height_ + 7) / 8, 1);
        VkImage outImg = s == 0 ? pingB_.handle : pingA_.handle;
        pingBar.image = outImg;
        vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &pingBar);
        last = outImg;
        lastSet = denoiseSets_[s];
        (void)lastSet;
    }

    // 4. Readback the final image (GENERAL -> copy via GENERAL is allowed).
    VkBufferImageCopy cp{};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.imageExtent = {width_, height_, 1};
    imageBarrier(cmd, last, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    vk::fpCmdCopyImageToBuffer(cmd, last, VK_IMAGE_LAYOUT_GENERAL,
                               readback16f_.handle, 1, &cp);
    endSubmitWait(ctx, cmd);

    // Convert rgba16f -> rgba8.
    const uint16_t* src = static_cast<const uint16_t*>(readback16f_.mapped);
    std::vector<uint8_t> out(size_t(width_) * height_ * 4);
    size_t n = size_t(width_) * height_;
    for (size_t i = 0; i < n; ++i) {
        for (int c = 0; c < 3; ++c) {
            float v = halfToFloat(src[i * 4 + c]);
            v = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            out[i * 4 + c] = uint8_t(v * 255.0f + 0.5f);
        }
        out[i * 4 + 3] = 255;
    }
    return out;
}

}  // namespace mcptracer::render
