// M1 PT spike: trace the TLAS with a ray-query compute shader and verify
// output pixels. Proves: accel structure -> shader trace -> image readback.
#include "mcptracer/rt_core.h"

#include <cstdio>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <cmath>
#include <array>
#include <vector>

using namespace mcptracer::rt;
namespace vk = mcptracer::vk;

namespace {

struct CameraUbo {
    float camPos[4];      // xyz + tanHalfFov
    float basisX[4];
    float basisY[4];
    float basisZ[4];
    float viewport[4];    // w, h, tMax, unused
    float lightDir[4];
};

bool loadSpv(const char* path, std::vector<uint32_t>& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    std::streamsize size = f.tellg();
    if (size <= 0 || size % 4 != 0) return false;
    out.resize(static_cast<size_t>(size) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(out.data()), size);
    return f.good();
}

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

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/pt.comp.spv";

    using namespace mcptracer::rt;
    Context ctx;
    if (!ctx.init("mcptracer-pt-spike")) {
        std::printf("[pt-spike] FAIL: no RT device\n");
        return 1;
    }
    std::printf("[pt-spike] device ready\n");

    // ---- Scene: ground quad (instance 0) + wall quad (instance 1). ----
    std::vector<float> ground = {
        -6.0f, 0.0f, -6.0f,   6.0f, 0.0f, -6.0f,   6.0f, 0.0f,  6.0f,
        -6.0f, 0.0f, -6.0f,   6.0f, 0.0f,  6.0f,  -6.0f, 0.0f,  6.0f,
    };
    std::vector<float> wall = {
        -1.0f, 0.0f, -1.0f,   1.0f, 0.0f, -1.0f,   1.0f, 1.0f, -1.0f,
        -1.0f, 0.0f, -1.0f,   1.0f, 1.0f, -1.0f,  -1.0f, 1.0f, -1.0f,
    };
    Blas groundBlas, wallBlas;
    if (!groundBlas.build(ctx, ground, 12, 2) || !wallBlas.build(ctx, wall, 12, 2)) {
        std::printf("[pt-spike] FAIL: BLAS build\n");
        return 2;
    }
    Tlas tlas;
    if (!tlas.build(ctx, {groundBlas.address, wallBlas.address})) {
        std::printf("[pt-spike] FAIL: TLAS build\n");
        return 3;
    }
    std::printf("[pt-spike] TLAS built\n");

    // ---- Camera uniform. ----
    CameraUbo cam{};
    cam.camPos[0] = 0.0f; cam.camPos[1] = 0.6f; cam.camPos[2] = 3.5f;
    cam.camPos[3] = 0.5774f;  // tan(30 deg)
    float fwd[3] = {0.0f, -0.1104f, -0.9939f};
    float right[3] = {1.0f, 0.0f, 0.0f};
    // up = cross(right, fwd)
    float up[3] = {
        right[1]*fwd[2] - right[2]*fwd[1],
        right[2]*fwd[0] - right[0]*fwd[2],
        right[0]*fwd[1] - right[1]*fwd[0]};
    std::memcpy(cam.basisX, right, 12);
    std::memcpy(cam.basisY, up, 12);
    std::memcpy(cam.basisZ, fwd, 12);
    cam.viewport[0] = 64.0f; cam.viewport[1] = 64.0f; cam.viewport[2] = 100.0f;
    float l[3] = {0.5f, 0.9f, 0.3f};
    float ll = std::sqrt(l[0]*l[0] + l[1]*l[1] + l[2]*l[2]);
    cam.lightDir[0] = l[0]/ll; cam.lightDir[1] = l[1]/ll; cam.lightDir[2] = l[2]/ll;

    Buffer camBuf;
    if (!camBuf.create(ctx, sizeof(CameraUbo),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        std::printf("[pt-spike] FAIL: camera buffer\n");
        return 4;
    }
    std::memcpy(camBuf.mapped, &cam, sizeof(CameraUbo));

    // ---- Storage image + readback buffer. ----
    const uint32_t W = 64, H = 64;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {W, H, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image;
    if (vk::fpCreateImage(ctx.device, &ici, nullptr, &image) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: image create\n");
        return 5;
    }
    VkMemoryRequirements imgReq;
    vk::fpGetImageMemoryRequirements(ctx.device, image, &imgReq);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = imgReq.size;
    mai.memoryTypeIndex = findMemoryType(ctx, imgReq.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory imgMem;
    if (vk::fpAllocateMemory(ctx.device, &mai, nullptr, &imgMem) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: image memory\n");
        return 5;
    }
    vk::fpBindImageMemory(ctx.device, image, imgMem, 0);
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view;
    if (vk::fpCreateImageView(ctx.device, &vci, nullptr, &view) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: image view\n");
        return 5;
    }

    Buffer readback;
    if (!readback.create(ctx, W * H * 4,
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        std::printf("[pt-spike] FAIL: readback buffer\n");
        return 6;
    }

    // ---- Descriptor set: image, TLAS, camera. ----
    VkDescriptorPoolSize sizes[3] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 1;
    pci.poolSizeCount = 3;
    pci.pPoolSizes = sizes;
    VkDescriptorPool pool;
    if (vk::fpCreateDescriptorPool(ctx.device, &pci, nullptr, &pool) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: descriptor pool\n");
        return 7;
    }

    VkDescriptorSetLayoutBinding b0{};
    b0.binding = 0; b0.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b0.descriptorCount = 1; b0.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutBinding b1{};
    b1.binding = 1; b1.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    b1.descriptorCount = 1; b1.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutBinding b2{};
    b2.binding = 2; b2.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    b2.descriptorCount = 1; b2.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkDescriptorSetLayoutBinding binds[3] = {b0, b1, b2};
    dli.bindingCount = 3;
    dli.pBindings = binds;
    VkDescriptorSetLayout layout;
    if (vk::fpCreateDescriptorSetLayout(ctx.device, &dli, nullptr, &layout) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: set layout\n");
        return 7;
    }

    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &layout;
    VkPipelineLayout pipeLayout;
    if (vk::fpCreatePipelineLayout(ctx.device, &pli, nullptr, &pipeLayout) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: pipeline layout\n");
        return 7;
    }

    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) {
        std::printf("[pt-spike] FAIL: cannot load %s\n", spvPath);
        return 8;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = spv.size() * 4;
    smci.pCode = spv.data();
    VkShaderModule module;
    if (vk::fpCreateShaderModule(ctx.device, &smci, nullptr, &module) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: shader module\n");
        return 8;
    }
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = stage;
    cpi.layout = pipeLayout;
    VkPipeline pipeline;
    if (vk::fpCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipeline)
            != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: compute pipeline\n");
        return 8;
    }

    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &layout;
    VkDescriptorSet set;
    if (vk::fpAllocateDescriptorSets(ctx.device, &dai, &set) != VK_SUCCESS) {
        std::printf("[pt-spike] FAIL: alloc set\n");
        return 9;
    }
    VkDescriptorImageInfo dii{};
    dii.imageView = view;
    dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkWriteDescriptorSetAccelerationStructureKHR wdas{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    wdas.accelerationStructureCount = 1;
    wdas.pAccelerationStructures = &tlas.handle;
    VkDescriptorBufferInfo dbi{};
    dbi.buffer = camBuf.handle;
    dbi.range = sizeof(CameraUbo);
    VkWriteDescriptorSet writes[3] = {};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = set; writes[0].dstBinding = 0;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[0].descriptorCount = 1;
    writes[0].pImageInfo = &dii;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = set; writes[1].dstBinding = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[1].descriptorCount = 1;
    writes[1].pNext = &wdas;
    writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[2].dstSet = set; writes[2].dstBinding = 2;
    writes[2].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[2].descriptorCount = 1;
    writes[2].pBufferInfo = &dbi;
    vk::fpUpdateDescriptorSets(ctx.device, 3, writes, 0, nullptr);

    // ---- Record and run. ----
    VkCommandBuffer cmd = beginOneShot(ctx);
    if (!cmd) {
        std::printf("[pt-spike] FAIL: command buffer\n");
        return 10;
    }

    VkImageMemoryBarrier toGeneral{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toGeneral.srcAccessMask = 0;
    toGeneral.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toGeneral.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toGeneral.image = image;
    toGeneral.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toGeneral);

    vk::fpCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vk::fpCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout,
        0, 1, &set, 0, nullptr);
    vk::fpCmdDispatch(cmd, (W + 7) / 8, (H + 7) / 8, 1);

    VkImageMemoryBarrier toTransfer{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toTransfer.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    toTransfer.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    toTransfer.image = image;
    toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toTransfer);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {W, H, 1};
    vk::fpCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        readback.handle, 1, &region);

    endSubmitWait(ctx, cmd);
    std::printf("[pt-spike] dispatched and copied back\n");

    // ---- Verify pixels. ----
    const uint8_t* px = static_cast<const uint8_t*>(readback.mapped);
    auto at = [&](uint32_t x, uint32_t y) {
        const uint8_t* p = px + (y * W + x) * 4;
        return std::array<float, 3>{p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
    };
    auto c = at(32, 16);  // ndc.y ~ -0.48 -> ground (green)
    bool groundOk = c[1] > 0.45f && c[1] > c[0] && c[1] > c[2];
    auto w = at(32, 32);  // center -> wall (red)
    bool wallOk = w[0] > 0.15f && w[0] > w[1] && w[0] > w[2];
    auto s = at(32, 48);  // ndc.y ~ +0.52 -> sky (blue)
    bool skyOk = s[2] > s[0] && s[2] > s[1];

    std::printf("[pt-spike] ground px = (%.3f, %.3f, %.3f) %s\n",
        c[0], c[1], c[2], groundOk ? "OK" : "BAD");
    std::printf("[pt-spike] wall   px = (%.3f, %.3f, %.3f) %s\n",
        w[0], w[1], w[2], wallOk ? "OK" : "BAD");
    std::printf("[pt-spike] sky    px = (%.3f, %.3f, %.3f) %s\n",
        s[0], s[1], s[2], skyOk ? "OK" : "BAD");

    bool pass = groundOk && wallOk && skyOk;
    std::printf("[pt-spike] RESULT: %s\n", pass ? "PASS - ray query trace + render verified"
                                                        : "FAIL - pixel mismatch");

    // Cleanup (process exit reclaims the rest).
    vk::fpDestroyPipeline(ctx.device, pipeline, nullptr);
    vk::fpDestroyShaderModule(ctx.device, module, nullptr);
    vk::fpDestroyPipelineLayout(ctx.device, pipeLayout, nullptr);
    vk::fpDestroyDescriptorSetLayout(ctx.device, layout, nullptr);
    vk::fpDestroyDescriptorPool(ctx.device, pool, nullptr);
    vk::fpDestroyImageView(ctx.device, view, nullptr);
    vk::fpDestroyImage(ctx.device, image, nullptr);
    vk::fpFreeMemory(ctx.device, imgMem, nullptr);
    readback.destroy(ctx);
    camBuf.destroy(ctx);
    tlas.destroy(ctx);
    groundBlas.destroy(ctx);
    wallBlas.destroy(ctx);
    ctx.shutdown();
    return pass ? 0 : 1;
}
