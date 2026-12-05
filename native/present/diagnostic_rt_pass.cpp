#include "present/diagnostic_rt_pass.h"

#include "diagnostics/diagnostics.h"
#include "rt_diagnostic_spv.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace mcptracer::present {

namespace {

// 与 rt_diagnostic.comp 中的 DiagVertex 严格一致（32 字节）
struct DiagVertex {
    float pos[3];
    uint32_t materialId;
    float normal[3];
    float pad;
};
static_assert(sizeof(DiagVertex) == 32, "DiagVertex size mismatch");

// 与 rt_diagnostic.comp 中的 push_constant FrameParams 严格一致（96 字节）
struct FramePushConstants {
    float camPosAndTanHalfFov[4];
    float camRight[4];
    float camUp[4];
    float camForward[4];
    float sunDirAndTime[4];
    uint32_t dimsAndFrame[4];
};
static_assert(sizeof(FramePushConstants) == 96, "FramePushConstants size mismatch");

void appendBox(std::vector<DiagVertex>& out,
               float x0, float y0, float z0,
               float x1, float y1, float z1,
               uint32_t materialId) {
    auto emitQuad = [&](const float a[3], const float b[3],
                        const float c[3], const float d[3],
                        const float n[3]) {
        DiagVertex va{{a[0], a[1], a[2]}, materialId, {n[0], n[1], n[2]}, 0.0f};
        DiagVertex vb{{b[0], b[1], b[2]}, materialId, {n[0], n[1], n[2]}, 0.0f};
        DiagVertex vc{{c[0], c[1], c[2]}, materialId, {n[0], n[1], n[2]}, 0.0f};
        DiagVertex vd{{d[0], d[1], d[2]}, materialId, {n[0], n[1], n[2]}, 0.0f};
        out.push_back(va); out.push_back(vb); out.push_back(vc);
        out.push_back(va); out.push_back(vc); out.push_back(vd);
    };

    const float p000[3] = {x0, y0, z0};
    const float p100[3] = {x1, y0, z0};
    const float p010[3] = {x0, y1, z0};
    const float p110[3] = {x1, y1, z0};
    const float p001[3] = {x0, y0, z1};
    const float p101[3] = {x1, y0, z1};
    const float p011[3] = {x0, y1, z1};
    const float p111[3] = {x1, y1, z1};

    const float nPosX[3] = { 1,  0,  0};
    const float nNegX[3] = {-1,  0,  0};
    const float nPosY[3] = { 0,  1,  0};
    const float nNegY[3] = { 0, -1,  0};
    const float nPosZ[3] = { 0,  0,  1};
    const float nNegZ[3] = { 0,  0, -1};

    emitQuad(p101, p100, p110, p111, nPosX);
    emitQuad(p000, p001, p011, p010, nNegX);
    emitQuad(p011, p111, p110, p010, nPosY);
    emitQuad(p000, p100, p101, p001, nNegY);
    emitQuad(p001, p101, p111, p011, nPosZ);
    emitQuad(p100, p000, p010, p110, nNegZ);
}

}  // namespace

DiagnosticRtPass::~DiagnosticRtPass() {
    shutdown();
}

bool DiagnosticRtPass::buildAccelerationStructures(std::string* outError) {
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    // 构造多材质诊断场景：大面积棋盘地面（验证重心插值）+ 石柱（验证阴影）+ 自发光灯块（验证材质索引）
    std::vector<DiagVertex> verts;
    verts.reserve(108);
    appendBox(verts, -8.0f, -1.0f, -8.0f,  8.0f, 0.0f,  8.0f, 1u);  // 地面
    appendBox(verts, -1.0f,  0.0f, -1.0f,  1.0f, 3.2f,  1.0f, 2u);  // 中央石柱
    appendBox(verts,  2.2f,  0.8f,  1.0f,  3.2f, 1.8f,  2.0f, 3u);  // 悬浮自发光块

    const uint32_t vertCount = static_cast<uint32_t>(verts.size());
    const uint32_t triCount = vertCount / 3u;
    const VkDeviceSize vbBytes = verts.size() * sizeof(DiagVertex);

    if (!device_->createBuffer(
            vbBytes,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::DiagnosticPipeline,
            vertexBuffer_,
            outError)) {
        return false;
    }
    if (!device_->uploadToBuffer(vertexBuffer_, verts.data(), vbBytes)) {
        if (outError) *outError = "上传诊断几何顶点数据失败";
        return false;
    }

    // 1. 查询 BLAS 构建尺寸
    VkAccelerationStructureGeometryTrianglesDataKHR triData{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    triData.vertexData.deviceAddress = device_->bufferDeviceAddress(vertexBuffer_);
    triData.vertexStride = sizeof(DiagVertex);
    triData.maxVertex = vertCount - 1u;  // 规范：最高有效顶点索引
    triData.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureGeometryKHR blasGeom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    blasGeom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    blasGeom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    blasGeom.geometry.triangles = triData;

    VkAccelerationStructureBuildGeometryInfoKHR blasBgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    blasBgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blasBgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    blasBgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blasBgi.geometryCount = 1;
    blasBgi.pGeometries = &blasGeom;

    VkAccelerationStructureBuildSizesInfoKHR blasSizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk.GetAccelerationStructureBuildSizesKHR(
        dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &blasBgi, &triCount, &blasSizes);

    if (!device_->createBuffer(
            blasSizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            blasBacking_,
            outError)) {
        return false;
    }

    VkAccelerationStructureCreateInfoKHR blasCi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    blasCi.buffer = blasBacking_.handle;
    blasCi.offset = 0;
    blasCi.size = blasSizes.accelerationStructureSize;
    blasCi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    VkResult vr = vk.CreateAccelerationStructureKHR(dev, &blasCi, nullptr, &blas_);
    if (vr != VK_SUCCESS) {
        if (outError) *outError = "创建诊断 BLAS 失败";
        return false;
    }

    VkAccelerationStructureDeviceAddressInfoKHR blasAddrInfo{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    blasAddrInfo.accelerationStructure = blas_;
    const VkDeviceAddress blasAddr = vk.GetAccelerationStructureDeviceAddressKHR(dev, &blasAddrInfo);

    // 2. 准备规范 VkAccelerationStructureInstanceKHR 并查询 TLAS 尺寸
    VkAccelerationStructureInstanceKHR inst{};
    inst.transform.matrix[0][0] = 1.0f;
    inst.transform.matrix[1][1] = 1.0f;
    inst.transform.matrix[2][2] = 1.0f;
    inst.instanceCustomIndex = 0;
    inst.mask = 0xFF;
    inst.instanceShaderBindingTableRecordOffset = 0;
    inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
    inst.accelerationStructureReference = blasAddr;

    if (!device_->createBuffer(
            sizeof(inst),
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            instanceBuffer_,
            outError)) {
        return false;
    }
    if (!device_->uploadToBuffer(instanceBuffer_, &inst, sizeof(inst))) {
        if (outError) *outError = "上传诊断 TLAS 实例数据失败";
        return false;
    }

    VkAccelerationStructureGeometryInstancesDataKHR instData{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = device_->bufferDeviceAddress(instanceBuffer_);

    VkAccelerationStructureGeometryKHR tlasGeom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    tlasBgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlasBgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tlasBgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBgi.geometryCount = 1;
    tlasBgi.pGeometries = &tlasGeom;

    const uint32_t instCount = 1;
    VkAccelerationStructureBuildSizesInfoKHR tlasSizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk.GetAccelerationStructureBuildSizesKHR(
        dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBgi, &instCount, &tlasSizes);

    if (!device_->createBuffer(
            tlasSizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            tlasBacking_,
            outError)) {
        return false;
    }

    VkAccelerationStructureCreateInfoKHR tlasCi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    tlasCi.buffer = tlasBacking_.handle;
    tlasCi.offset = 0;
    tlasCi.size = tlasSizes.accelerationStructureSize;
    tlasCi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    vr = vk.CreateAccelerationStructureKHR(dev, &tlasCi, nullptr, &tlas_);
    if (vr != VK_SUCCESS) {
        if (outError) *outError = "创建诊断 TLAS 失败";
        return false;
    }

    // 3. 复用单个临时 Scratch 缓冲完成 BLAS -> Barrier -> TLAS 构建，结束后立即释放 Scratch
    const VkDeviceSize scratchSize = std::max(blasSizes.buildScratchSize, tlasSizes.buildScratchSize);
    device::GpuBuffer sharedScratch{};
    if (!device_->createBuffer(
            scratchSize,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::ScratchPool,
            sharedScratch,
            outError)) {
        return false;
    }

    VkCommandPool initPool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence buildFence = VK_NULL_HANDLE;

    auto cleanupInitSync = [&]() {
        if (buildFence != VK_NULL_HANDLE) vk.DestroyFence(dev, buildFence, nullptr);
        if (initPool != VK_NULL_HANDLE) vk.DestroyCommandPool(dev, initPool, nullptr);
        device_->destroyBuffer(sharedScratch);
    };

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = device_->rtQueueFamily();
    if (vk.CreateCommandPool(dev, &cpci, nullptr, &initPool) != VK_SUCCESS) {
        cleanupInitSync();
        if (outError) *outError = "创建初始化 AS 命令池失败";
        return false;
    }
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = initPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vk.AllocateCommandBuffers(dev, &cbai, &cmd) != VK_SUCCESS) {
        cleanupInitSync();
        if (outError) *outError = "分配初始化 AS 命令缓冲失败";
        return false;
    }
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.CreateFence(dev, &fci, nullptr, &buildFence) != VK_SUCCESS) {
        cleanupInitSync();
        if (outError) *outError = "创建初始化 AS Fence 失败";
        return false;
    }

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.BeginCommandBuffer(cmd, &bi);

    const VkDeviceAddress scratchAddr = device_->bufferDeviceAddress(sharedScratch);
    blasBgi.dstAccelerationStructure = blas_;
    blasBgi.scratchData.deviceAddress = scratchAddr;
    VkAccelerationStructureBuildRangeInfoKHR blasRange{};
    blasRange.primitiveCount = triCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pBlasRange = &blasRange;
    vk.CmdBuildAccelerationStructuresKHR(cmd, 1, &blasBgi, &pBlasRange);

    // 显式内存屏障：确保 BLAS 写与 Scratch 复用对 TLAS 构建可见
    VkMemoryBarrier asBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    asBarrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    asBarrier.dstAccessMask =
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
        VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    vk.CmdPipelineBarrier(cmd,
                          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                          0, 1, &asBarrier, 0, nullptr, 0, nullptr);

    tlasBgi.dstAccelerationStructure = tlas_;
    tlasBgi.scratchData.deviceAddress = scratchAddr;
    VkAccelerationStructureBuildRangeInfoKHR tlasRange{};
    tlasRange.primitiveCount = instCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pTlasRange = &tlasRange;
    vk.CmdBuildAccelerationStructuresKHR(cmd, 1, &tlasBgi, &pTlasRange);

    vk.EndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vr = vk.QueueSubmit(device_->rtQueue(), 1, &si, buildFence);
    if (vr != VK_SUCCESS) {
        cleanupInitSync();
        if (outError) *outError = "提交初始化 AS 构建失败";
        return false;
    }

    // 有限超时等待初始化 AS 构建完成（2000 ms）
    vr = vk.WaitForFences(dev, 1, &buildFence, VK_TRUE, 2000ull * 1000ull * 1000ull);
    cleanupInitSync();
    if (vr != VK_SUCCESS) {
        if (outError) {
            *outError = std::string("等待初始化 AS 构建完成失败: ") + diagnostics::vkResultToString(vr);
        }
        return false;
    }
    return true;
}

PtStatus DiagnosticRtPass::init(device::RtDevice& device, uint32_t maxSlots, std::string* outError) {
    shutdown();
    if (!device.initialized() || maxSlots == 0 || maxSlots > PT_MAX_OUTPUT_SLOTS) {
        if (outError) *outError = "DiagnosticRtPass::init 参数无效";
        return PT_ERR_INVALID_ARG;
    }
    device_ = &device;
    maxSlots_ = maxSlots;

    if (!buildAccelerationStructures(outError)) {
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkDescriptorSetLayoutBinding bindings[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslCi.bindingCount = 3;
    dslCi.pBindings = bindings;
    if (vk.CreateDescriptorSetLayout(dev, &dslCi, nullptr, &descSetLayout_) != VK_SUCCESS) {
        if (outError) *outError = "创建诊断管线 DescriptorSetLayout 失败";
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(FramePushConstants);

    VkPipelineLayoutCreateInfo plCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &descSetLayout_;
    plCi.pushConstantRangeCount = 1;
    plCi.pPushConstantRanges = &pcr;
    if (vk.CreatePipelineLayout(dev, &plCi, nullptr, &pipeLayout_) != VK_SUCCESS) {
        if (outError) *outError = "创建诊断管线 PipelineLayout 失败";
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    VkShaderModuleCreateInfo smCi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smCi.codeSize = shaders::kRtDiagnosticSpvWordCount * sizeof(uint32_t);
    smCi.pCode = shaders::kRtDiagnosticSpv;
    if (vk.CreateShaderModule(dev, &smCi, nullptr, &shaderModule_) != VK_SUCCESS) {
        if (outError) *outError = "创建 rt_diagnostic ShaderModule 失败";
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    VkPipelineShaderStageCreateInfo stageCi{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stageCi.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stageCi.module = shaderModule_;
    stageCi.pName = "main";

    VkComputePipelineCreateInfo cpCi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpCi.stage = stageCi;
    cpCi.layout = pipeLayout_;
    if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipeline_) != VK_SUCCESS) {
        if (outError) *outError = "创建硬件 ray-query 诊断计算管线失败";
        shutdown();
        return PT_ERR_VULKAN_FAILED;
    }

    return PT_OK;
}

DiagnosticRtPass::EpochDescriptors* DiagnosticRtPass::ensureEpochDescriptors(uint64_t epoch) {
    auto it = epochDescs_.find(epoch);
    if (it != epochDescs_.end()) return &it->second;

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    EpochDescriptors ed{};
    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, maxSlots_},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, maxSlots_},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, maxSlots_},
    };
    VkDescriptorPoolCreateInfo dpCi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpCi.maxSets = maxSlots_;
    dpCi.poolSizeCount = 3;
    dpCi.pPoolSizes = poolSizes;
    if (vk.CreateDescriptorPool(dev, &dpCi, nullptr, &ed.pool) != VK_SUCCESS) {
        return nullptr;
    }

    VkDescriptorSetLayout layouts[PT_MAX_OUTPUT_SLOTS] = {};
    for (uint32_t i = 0; i < maxSlots_; ++i) layouts[i] = descSetLayout_;

    VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAi.descriptorPool = ed.pool;
    dsAi.descriptorSetCount = maxSlots_;
    dsAi.pSetLayouts = layouts;
    if (vk.AllocateDescriptorSets(dev, &dsAi, ed.sets) != VK_SUCCESS) {
        vk.DestroyDescriptorPool(dev, ed.pool, nullptr);
        return nullptr;
    }

    for (uint32_t i = 0; i < maxSlots_; ++i) {
        VkWriteDescriptorSetAccelerationStructureKHR asWrite{
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        asWrite.accelerationStructureCount = 1;
        asWrite.pAccelerationStructures = &tlas_;

        VkDescriptorBufferInfo bufInfo{vertexBuffer_.handle, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet writes[2] = {};
        writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[0].pNext = &asWrite;
        writes[0].dstSet = ed.sets[i];
        writes[0].dstBinding = 1;
        writes[0].descriptorCount = 1;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

        writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[1].dstSet = ed.sets[i];
        writes[1].dstBinding = 2;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].pBufferInfo = &bufInfo;

        vk.UpdateDescriptorSets(dev, 2, writes, 0, nullptr);
    }

    auto [insIt, _] = epochDescs_.emplace(epoch, ed);
    return &insIt->second;
}

void DiagnosticRtPass::releaseEpoch(uint64_t epoch) {
    if (!device_ || !device_->initialized()) return;
    auto it = epochDescs_.find(epoch);
    if (it == epochDescs_.end()) return;
    if (it->second.pool != VK_NULL_HANDLE) {
        device_->vk().DestroyDescriptorPool(device_->handle(), it->second.pool, nullptr);
    }
    epochDescs_.erase(it);
}

PtStatus DiagnosticRtPass::record(const RtSlotAcquire& acq, uint64_t frameSequence) {
    if (!initialized() || acq.slotIndex >= maxSlots_ || acq.imageView == VK_NULL_HANDLE) {
        return PT_ERR_INVALID_STATE;
    }

    EpochDescriptors* ed = ensureEpochDescriptors(acq.epoch);
    if (!ed) return PT_ERR_VULKAN_FAILED;

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    // 每个 Epoch 的每个 Slot 仅在其首次录制前绑定一次，绝不在命令在途时覆写描述符
    if (!ed->bound[acq.slotIndex]) {
        VkDescriptorImageInfo imgInfo{VK_NULL_HANDLE, acq.imageView, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = ed->sets[acq.slotIndex];
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &imgInfo;
        vk.UpdateDescriptorSets(dev, 1, &write, 0, nullptr);
        ed->bound[acq.slotIndex] = true;
    }

    // 随 frameSequence 缓慢环绕观察场景，便于离线与游戏内验证帧推进正确性
    const float angle = static_cast<float>(frameSequence % 720ull) * (6.2831853f / 720.0f);
    const float camR = 7.2f;
    const float camX = std::sin(angle) * camR;
    const float camY = 3.2f;
    const float camZ = std::cos(angle) * camR;

    const float tx = 0.0f - camX;
    const float ty = 1.2f - camY;
    const float tz = 0.0f - camZ;
    const float flen = std::sqrt(tx * tx + ty * ty + tz * tz);
    const float fwd[3] = {tx / flen, ty / flen, tz / flen};

    const float worldUp[3] = {0.0f, 1.0f, 0.0f};
    float right[3] = {
        fwd[1] * worldUp[2] - fwd[2] * worldUp[1],
        fwd[2] * worldUp[0] - fwd[0] * worldUp[2],
        fwd[0] * worldUp[1] - fwd[1] * worldUp[0],
    };
    const float rlen = std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
    right[0] /= rlen; right[1] /= rlen; right[2] /= rlen;

    const float up[3] = {
        right[1] * fwd[2] - right[2] * fwd[1],
        right[2] * fwd[0] - right[0] * fwd[2],
        right[0] * fwd[1] - right[1] * fwd[0],
    };

    const float sunAngle = angle * 0.5f + 0.6f;
    float sunDir[3] = {std::cos(sunAngle) * 0.6f, 0.85f, std::sin(sunAngle) * 0.6f};
    const float slen = std::sqrt(sunDir[0] * sunDir[0] + sunDir[1] * sunDir[1] + sunDir[2] * sunDir[2]);
    sunDir[0] /= slen; sunDir[1] /= slen; sunDir[2] /= slen;

    FramePushConstants pc{};
    pc.camPosAndTanHalfFov[0] = camX;
    pc.camPosAndTanHalfFov[1] = camY;
    pc.camPosAndTanHalfFov[2] = camZ;
    pc.camPosAndTanHalfFov[3] = 0.57735027f;  // tan(30 deg)
    pc.camRight[0] = right[0]; pc.camRight[1] = right[1]; pc.camRight[2] = right[2];
    pc.camUp[0] = up[0]; pc.camUp[1] = up[1]; pc.camUp[2] = up[2];
    pc.camForward[0] = fwd[0]; pc.camForward[1] = fwd[1]; pc.camForward[2] = fwd[2];
    pc.sunDirAndTime[0] = sunDir[0]; pc.sunDirAndTime[1] = sunDir[1];
    pc.sunDirAndTime[2] = sunDir[2]; pc.sunDirAndTime[3] = angle;
    pc.dimsAndFrame[0] = acq.width;
    pc.dimsAndFrame[1] = acq.height;
    pc.dimsAndFrame[2] = static_cast<uint32_t>(frameSequence & 0xFFFFFFFFull);
    pc.dimsAndFrame[3] = static_cast<uint32_t>((frameSequence >> 32) & 0xFFFFFFFFull);

    vk.CmdBindPipeline(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vk.CmdBindDescriptorSets(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                             pipeLayout_, 0, 1, &ed->sets[acq.slotIndex], 0, nullptr);
    vk.CmdPushConstants(acq.cmdBuffer, pipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT,
                        0, sizeof(pc), &pc);
    vk.CmdDispatch(acq.cmdBuffer, (acq.width + 7u) / 8u, (acq.height + 7u) / 8u, 1u);
    return PT_OK;
}

void DiagnosticRtPass::shutdown() {
    if (!device_ || !device_->initialized()) {
        epochDescs_.clear();
        device_ = nullptr;
        pipeline_ = VK_NULL_HANDLE;
        return;
    }
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    for (auto& kv : epochDescs_) {
        if (kv.second.pool != VK_NULL_HANDLE) {
            vk.DestroyDescriptorPool(dev, kv.second.pool, nullptr);
        }
    }
    epochDescs_.clear();
    if (pipeline_ != VK_NULL_HANDLE) {
        vk.DestroyPipeline(dev, pipeline_, nullptr);
        pipeline_ = VK_NULL_HANDLE;
    }
    if (shaderModule_ != VK_NULL_HANDLE) {
        vk.DestroyShaderModule(dev, shaderModule_, nullptr);
        shaderModule_ = VK_NULL_HANDLE;
    }
    if (pipeLayout_ != VK_NULL_HANDLE) {
        vk.DestroyPipelineLayout(dev, pipeLayout_, nullptr);
        pipeLayout_ = VK_NULL_HANDLE;
    }
    if (descSetLayout_ != VK_NULL_HANDLE) {
        vk.DestroyDescriptorSetLayout(dev, descSetLayout_, nullptr);
        descSetLayout_ = VK_NULL_HANDLE;
    }
    if (tlas_ != VK_NULL_HANDLE) {
        vk.DestroyAccelerationStructureKHR(dev, tlas_, nullptr);
        tlas_ = VK_NULL_HANDLE;
    }
    if (blas_ != VK_NULL_HANDLE) {
        vk.DestroyAccelerationStructureKHR(dev, blas_, nullptr);
        blas_ = VK_NULL_HANDLE;
    }
    device_->destroyBuffer(instanceBuffer_);
    device_->destroyBuffer(tlasBacking_);
    device_->destroyBuffer(blasBacking_);
    device_->destroyBuffer(vertexBuffer_);
    device_ = nullptr;
    maxSlots_ = 0;
}

}  // namespace mcptracer::present
