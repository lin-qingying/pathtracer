// M1 world spike: programmatic voxel world -> section meshes -> batch BLAS
// -> TLAS -> ray-query render. Verifies the "static world" pipeline end-to-end.
#include "mcptracer/rt_core.h"
#include "mcptracer/voxel_mesh.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <cmath>
#include <array>
#include <vector>

namespace vk = mcptracer::vk;
using namespace mcptracer::rt;
using namespace mcptracer::world;

namespace {

struct CameraUbo {
    float camPos[4];
    float basisX[4];
    float basisY[4];
    float basisZ[4];
    float viewport[4];
    float lightDir[4];
};

constexpr int kWorld = 32;       // world edge in blocks
constexpr int kSectionCount = 2; // sections per axis (2x2x2)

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

// Deterministic hash-based terrain.
uint32_t hash2(int x, int z) {
    uint32_t h = static_cast<uint32_t>(x * 374761393u + z * 668265263u);
    h = (h ^ (h >> 13)) * 1274126177u;
    return h ^ (h >> 16);
}

// Blocks: 0 air, 1 grass, 2 stone, 3 wood.
int8_t getBlock(int x, int y, int z) {
    if (x < 0 || x >= kWorld || y < 0 || y >= kWorld || z < 0 || z >= kWorld)
        return 0;
    if (y == 0) return 1;                       // grass floor
    if (y == 1 && (hash2(x, z) % 8 == 0)) return 2;  // scattered stone bumps
    // A small stone hut at (12..19, 1..4, 12..19) with wood roof at y=4.
    if (x >= 12 && x <= 19 && z >= 12 && z <= 19) {
        bool wall = (x == 12 || x == 19 || z == 12 || z == 19);
        if (y >= 1 && y <= 3 && wall && !(x >= 15 && x <= 16 && z == 12 && y <= 2))
            return 2;  // walls with a doorway
        if (y == 4) return 3;  // wood roof
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-world-spike")) {
        std::printf("[world-spike] FAIL: no RT device\n");
        return 1;
    }
    std::printf("[world-spike] device ready\n");

    // ---- Palette. ----
    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);  // grass
    pal.set(2, 0.55f, 0.55f, 0.58f);  // stone
    pal.set(3, 0.60f, 0.42f, 0.25f);  // wood

    // ---- Mesh sections, merge into one shared vertex buffer. ----
    std::vector<VoxelVertex> allVerts;
    struct SectionRef { size_t vertexOffset; size_t vertexCount; };
    std::vector<SectionRef> refs;
    GetBlock gb = getBlock;
    for (int cz = 0; cz < kSectionCount; ++cz)
    for (int cy = 0; cy < kSectionCount; ++cy)
    for (int cx = 0; cx < kSectionCount; ++cx) {
        int sx = cx * 16, sy = cy * 16, sz = cz * 16;
        int8_t blocks[16 * 16 * 16];
        for (int ly = 0; ly < 16; ++ly)
        for (int lz = 0; lz < 16; ++lz)
        for (int lx = 0; lx < 16; ++lx)
            blocks[lx + 16 * lz + 256 * ly] = gb(sx + lx, sy + ly, sz + lz);
        auto quads = buildSectionMesh(blocks, sx, sy, sz, pal, gb);
        if (quads.empty()) continue;
        // BLAS needs triangles; the terrain path keeps the quads.
        std::vector<VoxelVertex> tris;
        triangulateQuads(quads, tris);
        if (tris.empty()) continue;
        refs.push_back({allVerts.size(), tris.size()});
        allVerts.insert(allVerts.end(), tris.begin(), tris.end());
    }
    std::printf("[world-spike] %zu sections, %zu vertices (%zu bytes)\n",
                refs.size(), allVerts.size(), allVerts.size() * sizeof(VoxelVertex));

    // Shared vertex buffer: BLAS reads positions (stride 28), shader reads
    // the same data as floats via the storage buffer.
    Buffer vertBuf;
    if (!vertBuf.create(ctx, allVerts.size() * sizeof(VoxelVertex),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        std::printf("[world-spike] FAIL: vertex buffer\n");
        return 2;
    }
    vertBuf.upload(ctx, allVerts.data(), allVerts.size() * sizeof(VoxelVertex));

    // ---- One BLAS per section, sharing the vertex buffer via address+offset. ----
    // Blas::build owns its own buffer, so instead build BLAS geometries
    // manually here against vertBuf (address arithmetic per section).
    std::vector<Blas> blasUnused;
    (void)blasUnused;

    std::vector<VkAccelerationStructureKHR> asHandles;
    std::vector<Buffer> asBackings;
    std::vector<Buffer> scratches;
    std::vector<uint32_t> customIdx;
    auto addrOf = [&](size_t vertexOffset) {
        return vertBuf.deviceAddress(ctx) + vertexOffset * sizeof(VoxelVertex);
    };

    VkCommandBuffer cmd = beginOneShot(ctx);
    if (!cmd) return 3;

    for (size_t i = 0; i < refs.size(); ++i) {
        const auto& r = refs[i];
        uint32_t triCount = static_cast<uint32_t>(r.vertexCount / 3);

        VkAccelerationStructureGeometryTrianglesDataKHR tri{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        tri.vertexData.deviceAddress = addrOf(r.vertexOffset);
        tri.vertexStride = sizeof(VoxelVertex);
        tri.maxVertex = static_cast<uint32_t>(r.vertexCount);
        tri.indexType = VK_INDEX_TYPE_NONE_KHR;

        VkAccelerationStructureGeometryKHR geom{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geom.geometry.triangles = tri;

        VkAccelerationStructureBuildGeometryInfoKHR bgi{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        bgi.geometryCount = 1;
        bgi.pGeometries = &geom;
        bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

        VkAccelerationStructureBuildSizesInfoKHR sizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vk::fpGetAccelerationStructureBuildSizesKHR(
            ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi,
            &triCount, &sizes);

        Buffer backing, scratch;
        if (!backing.create(ctx, sizes.accelerationStructureSize,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return 4;
        if (!scratch.create(ctx, sizes.buildScratchSize,
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return 4;

        VkAccelerationStructureCreateInfoKHR asci{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        asci.buffer = backing.handle;
        asci.size = sizes.accelerationStructureSize;
        VkAccelerationStructureKHR as;
        if (vk::fpCreateAccelerationStructureKHR(ctx.device, &asci, nullptr, &as)
                != VK_SUCCESS) return 4;

        bgi.scratchData.deviceAddress = scratch.deviceAddress(ctx);
        bgi.dstAccelerationStructure = as;
        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount = triCount;
        const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;
        vk::fpCmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pRange);

        asHandles.push_back(as);
        asBackings.push_back(std::move(backing));
        scratches.push_back(std::move(scratch));
        // customIndex = vertex offset (in vertices) so the shader can find
        // this section's slice of the shared buffer.
        customIdx.push_back(static_cast<uint32_t>(r.vertexOffset));
    }

    std::vector<VkDeviceAddress> asAddrs;
    for (auto as : asHandles) {
        VkAccelerationStructureDeviceAddressInfoKHR ai{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        ai.accelerationStructure = as;
        asAddrs.push_back(vk::fpGetAccelerationStructureDeviceAddressKHR(ctx.device, &ai));
    }
    endSubmitWait(ctx, cmd);
    std::printf("[world-spike] %zu BLAS built\n", asHandles.size());

    Tlas tlas;
    if (!tlas.build(ctx, asAddrs, customIdx)) {
        std::printf("[world-spike] FAIL: TLAS build\n");
        return 5;
    }
    std::printf("[world-spike] TLAS built\n");

    // ---- Camera: overhead view of the hut. ----
    const uint32_t W = 128, H = 128;
    CameraUbo cam{};
    cam.camPos[0] = 16.0f; cam.camPos[1] = 14.0f; cam.camPos[2] = 30.0f;
    cam.camPos[3] = 0.5774f;
    float fwd[3];
    {
        float tx = 16.0f - cam.camPos[0], ty = 2.0f - cam.camPos[1], tz = 10.0f - cam.camPos[2];
        float l = std::sqrt(tx*tx + ty*ty + tz*tz);
        fwd[0] = tx/l; fwd[1] = ty/l; fwd[2] = tz/l;
    }
    float right[3] = {1.0f, 0.0f, 0.0f};
    float up[3] = {
        right[1]*fwd[2] - right[2]*fwd[1],
        right[2]*fwd[0] - right[0]*fwd[2],
        right[0]*fwd[1] - right[1]*fwd[0]};
    std::memcpy(cam.basisX, right, 12);
    std::memcpy(cam.basisY, up, 12);
    std::memcpy(cam.basisZ, fwd, 12);
    cam.viewport[0] = float(W); cam.viewport[1] = float(H); cam.viewport[2] = 500.0f;
    float ldir[3] = {0.5f, 0.9f, 0.3f};
    float ll = std::sqrt(ldir[0]*ldir[0] + ldir[1]*ldir[1] + ldir[2]*ldir[2]);
    cam.lightDir[0] = ldir[0]/ll; cam.lightDir[1] = ldir[1]/ll; cam.lightDir[2] = ldir[2]/ll;

    Buffer camBuf;
    if (!camBuf.create(ctx, sizeof(CameraUbo),
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        std::printf("[world-spike] FAIL: camera buffer\n");
        return 6;
    }
    std::memcpy(camBuf.mapped, &cam, sizeof(CameraUbo));

    // ---- Storage image + readback. ----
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
    if (vk::fpCreateImage(ctx.device, &ici, nullptr, &image) != VK_SUCCESS) return 7;
    VkMemoryRequirements imgReq;
    vk::fpGetImageMemoryRequirements(ctx.device, image, &imgReq);
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = imgReq.size;
    mai.memoryTypeIndex = findMemoryType(ctx, imgReq.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory imgMem;
    if (vk::fpAllocateMemory(ctx.device, &mai, nullptr, &imgMem) != VK_SUCCESS) return 7;
    vk::fpBindImageMemory(ctx.device, image, imgMem, 0);
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view;
    if (vk::fpCreateImageView(ctx.device, &vci, nullptr, &view) != VK_SUCCESS) return 7;

    Buffer readback;
    if (!readback.create(ctx, W * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        std::printf("[world-spike] FAIL: readback buffer\n");
        return 8;
    }

    // ---- Descriptors / pipeline. ----
    VkDescriptorPoolSize poolSizes[4] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pci.maxSets = 1;
    pci.poolSizeCount = 4;
    pci.pPoolSizes = poolSizes;
    VkDescriptorPool pool;
    if (vk::fpCreateDescriptorPool(ctx.device, &pci, nullptr, &pool) != VK_SUCCESS) return 9;

    VkDescriptorSetLayoutBinding binds[4] = {};
    binds[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    binds[1] = {1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    binds[2] = {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    binds[3] = {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 4;
    dli.pBindings = binds;
    VkDescriptorSetLayout layout;
    if (vk::fpCreateDescriptorSetLayout(ctx.device, &dli, nullptr, &layout) != VK_SUCCESS) return 9;

    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &layout;
    VkPipelineLayout pipeLayout;
    if (vk::fpCreatePipelineLayout(ctx.device, &pli, nullptr, &pipeLayout) != VK_SUCCESS) return 9;

    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) {
        std::printf("[world-spike] FAIL: cannot load %s\n", spvPath);
        return 10;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = spv.size() * 4;
    smci.pCode = spv.data();
    VkShaderModule module;
    if (vk::fpCreateShaderModule(ctx.device, &smci, nullptr, &module) != VK_SUCCESS) return 10;
    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = module;
    stage.pName = "main";
    VkComputePipelineCreateInfo cpi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpi.stage = stage;
    cpi.layout = pipeLayout;
    VkPipeline pipeline;
    if (vk::fpCreateComputePipelines(ctx.device, VK_NULL_HANDLE, 1, &cpi, nullptr, &pipeline)
            != VK_SUCCESS) return 10;

    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = pool;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &layout;
    VkDescriptorSet set;
    if (vk::fpAllocateDescriptorSets(ctx.device, &dai, &set) != VK_SUCCESS) return 11;

    VkDescriptorImageInfo dii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSetAccelerationStructureKHR wdas{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    wdas.accelerationStructureCount = 1;
    wdas.pAccelerationStructures = &tlas.handle;
    VkDescriptorBufferInfo camInfo{camBuf.handle, 0, sizeof(CameraUbo)};
    VkDescriptorBufferInfo vertInfo{vertBuf.handle, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet writes[4] = {};
    VkWriteDescriptorSet* w = writes;
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii, nullptr, nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &wdas, set, 1, 0, 1,
            VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr, nullptr};
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &camInfo, nullptr};
    w[3] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &vertInfo, nullptr};
    vk::fpUpdateDescriptorSets(ctx.device, 4, writes, 0, nullptr);

    // ---- Dispatch + copy back. ----
    cmd = beginOneShot(ctx);
    if (!cmd) return 12;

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
    std::printf("[world-spike] dispatched, %ux%u\n", W, H);

    // ---- Classify pixels. ----
    const uint8_t* px = static_cast<const uint8_t*>(readback.mapped);
    int grass = 0, stone = 0, wood = 0, sky = 0;
    for (uint32_t i = 0; i < W * H; ++i) {
        float r = px[i*4] / 255.0f, g = px[i*4+1] / 255.0f, b = px[i*4+2] / 255.0f;
        if (b > r && b > g && b > 0.4f) { sky++; continue; }
        if (g > r * 1.3f && g > b * 1.3f && g > 0.2f) { grass++; continue; }
        if (r > g * 1.2f && g > b * 1.2f && r > 0.25f) { wood++; continue; }
        if (std::fabs(r - g) < 0.12f && std::fabs(g - b) < 0.12f && r > 0.25f) stone++;
    }
    std::printf("[world-spike] pixel classes: grass=%d stone=%d wood=%d sky=%d (total=%u)\n",
                grass, stone, wood, sky, W * H);
    {
        uint32_t c = (H / 2) * W + W / 2;
        std::printf("[world-spike] center px = (%.3f, %.3f, %.3f)\n",
            px[c*4]/255.0f, px[c*4+1]/255.0f, px[c*4+2]/255.0f);
    }

    bool pass = grass > 2000 && stone > 150 && wood > 150 && sky > 2000;
    std::printf("[world-spike] RESULT: %s\n",
        pass ? "PASS - voxel world traced with per-block colors"
             : "FAIL - pixel classification mismatch");

    vk::fpDestroyPipeline(ctx.device, pipeline, nullptr);
    vk::fpDestroyShaderModule(ctx.device, module, nullptr);
    vk::fpDestroyPipelineLayout(ctx.device, pipeLayout, nullptr);
    vk::fpDestroyDescriptorSetLayout(ctx.device, layout, nullptr);
    vk::fpDestroyDescriptorPool(ctx.device, pool, nullptr);
    vk::fpDestroyImageView(ctx.device, view, nullptr);
    vk::fpDestroyImage(ctx.device, image, nullptr);
    vk::fpFreeMemory(ctx.device, imgMem, nullptr);
    for (auto as : asHandles) vk::fpDestroyAccelerationStructureKHR(ctx.device, as, nullptr);
    for (auto& b : asBackings) b.destroy(ctx);
    for (auto& b : scratches) b.destroy(ctx);
    readback.destroy(ctx);
    camBuf.destroy(ctx);
    vertBuf.destroy(ctx);
    tlas.destroy(ctx);
    ctx.shutdown();
    return pass ? 0 : 1;
}
