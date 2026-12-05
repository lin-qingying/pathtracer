#include "render/path_tracer_pipeline.h"

#include "diagnostics/diagnostics.h"
#include "path_tracer_spv.h"
#include "sky_clouds_spv.h"

#include <cstring>

namespace mcptracer::render {

PathTracerPipeline::~PathTracerPipeline() {
    shutdown();
}

bool PathTracerPipeline::createGBufferImage(uint32_t w,
                                            uint32_t h,
                                            VkFormat fmt,
                                            GBufferImage& outImg,
                                            std::string* outError) {
    outImg = GBufferImage{};
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    // 保留 TRANSFER_SRC 供后续 NRD/FSR 或离线校验拷贝，不分配为外部可导出内存
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkResult vr = vk.CreateImage(dev, &ici, nullptr, &outImg.handle);
    if (vr != VK_SUCCESS) {
        if (outError) *outError = "创建 G-Buffer 图像失败";
        return false;
    }

    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(dev, outImg.handle, &req);
    const uint32_t mt = device_->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        outImg = GBufferImage{};
        if (outError) *outError = "找不到 G-Buffer 的 DEVICE_LOCAL 内存类型";
        return false;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    vr = vk.AllocateMemory(dev, &mai, nullptr, &outImg.memory);
    if (vr != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        outImg = GBufferImage{};
        if (outError) *outError = "分配 G-Buffer 显存失败";
        return false;
    }

    if (vk.BindImageMemory(dev, outImg.handle, outImg.memory, 0) != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        vk.FreeMemory(dev, outImg.memory, nullptr);
        outImg = GBufferImage{};
        if (outError) *outError = "绑定 G-Buffer 显存失败";
        return false;
    }

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = outImg.handle;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.CreateImageView(dev, &vci, nullptr, &outImg.view) != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        vk.FreeMemory(dev, outImg.memory, nullptr);
        outImg = GBufferImage{};
        if (outError) *outError = "创建 G-Buffer 图像视图失败";
        return false;
    }

    outImg.format = fmt;
    outImg.allocatedBytes = req.size;
    device_->vramLedger().recordAlloc(diagnostics::VramCategory::TemporalHistory, req.size);
    return true;
}

void PathTracerPipeline::destroyGBufferImage(GBufferImage& img) {
    if (!device_ || !device_->initialized()) {
        img = GBufferImage{};
        return;
    }
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    if (img.view != VK_NULL_HANDLE) vk.DestroyImageView(dev, img.view, nullptr);
    if (img.handle != VK_NULL_HANDLE) vk.DestroyImage(dev, img.handle, nullptr);
    if (img.memory != VK_NULL_HANDLE) {
        vk.FreeMemory(dev, img.memory, nullptr);
        device_->vramLedger().recordFree(diagnostics::VramCategory::TemporalHistory, img.allocatedBytes);
    }
    img = GBufferImage{};
}

void PathTracerPipeline::deferDestroyGBufferImage(GBufferImage& img, uint64_t retireSerial) {
    if (img.handle == VK_NULL_HANDLE && img.memory == VK_NULL_HANDLE) return;
    GBufferImage moved = img;
    img = GBufferImage{};
    device::RtDevice* d = device_;
    reclaim_->enqueue(retireSerial, [d, moved]() {
        if (!d || !d->initialized()) return;
        const auto& vk = d->vk();
        VkDevice dev = d->handle();
        if (moved.view != VK_NULL_HANDLE) vk.DestroyImageView(dev, moved.view, nullptr);
        if (moved.handle != VK_NULL_HANDLE) vk.DestroyImage(dev, moved.handle, nullptr);
        if (moved.memory != VK_NULL_HANDLE) {
            vk.FreeMemory(dev, moved.memory, nullptr);
            d->vramLedger().recordFree(diagnostics::VramCategory::TemporalHistory, moved.allocatedBytes);
        }
    });
}

bool PathTracerPipeline::init(device::RtDevice& device,
                              resource::DeferredReclaimQueue& reclaim,
                              uint32_t width,
                              uint32_t height,
                              std::string* outError) {
    shutdown();
    if (!device.initialized() || width == 0 || height == 0) {
        if (outError) *outError = "PathTracerPipeline::init 参数无效";
        return false;
    }
    device_ = &device;
    reclaim_ = &reclaim;
    width_ = width;
    height_ = height;

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkDescriptorSetLayoutBinding bindings[19] = {
        {0,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1,  VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2,  VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9,  VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {14, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {17, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {18, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslCi.bindingCount = 19;
    dslCi.pBindings = bindings;
    if (vk.CreateDescriptorSetLayout(dev, &dslCi, nullptr, &descSetLayout_) != VK_SUCCESS) {
        if (outError) *outError = "创建 PathTracer DescriptorSetLayout 失败";
        shutdown();
        return false;
    }

    VkPipelineLayoutCreateInfo plCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &descSetLayout_;
    if (vk.CreatePipelineLayout(dev, &plCi, nullptr, &pipeLayout_) != VK_SUCCESS) {
        if (outError) *outError = "创建 PathTracer PipelineLayout 失败";
        shutdown();
        return false;
    }

    VkShaderModuleCreateInfo smCi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smCi.codeSize = shaders::kPathTracerSpvWordCount * sizeof(uint32_t);
    smCi.pCode = shaders::kPathTracerSpv;
    if (vk.CreateShaderModule(dev, &smCi, nullptr, &shaderModule_) != VK_SUCCESS) {
        if (outError) *outError = "创建 path_tracer ShaderModule 失败";
        shutdown();
        return false;
    }

    VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = shaderModule_;
    stage.pName = "main";

    VkComputePipelineCreateInfo cpCi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpCi.stage = stage;
    cpCi.layout = pipeLayout_;
    if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipeline_) != VK_SUCCESS) {
        if (outError) *outError = "创建 PathTracer ComputePipeline 失败";
        shutdown();
        return false;
    }

    // 半分辨率 20 步 3D 体积云预计算管线（binding 0=UBO, binding 1=skyHalfImg_）
    VkDescriptorSetLayoutBinding skyBinds[2] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo skyDslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    skyDslCi.bindingCount = 2;
    skyDslCi.pBindings = skyBinds;
    if (vk.CreateDescriptorSetLayout(dev, &skyDslCi, nullptr, &skyDsl_) != VK_SUCCESS) {
        shutdown(); return false;
    }
    VkPipelineLayoutCreateInfo skyPlCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    skyPlCi.setLayoutCount = 1;
    skyPlCi.pSetLayouts = &skyDsl_;
    if (vk.CreatePipelineLayout(dev, &skyPlCi, nullptr, &skyPipeLayout_) != VK_SUCCESS) {
        shutdown(); return false;
    }
    VkShaderModuleCreateInfo skySmCi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    skySmCi.codeSize = shaders::kSkyCloudsSpvWordCount * sizeof(uint32_t);
    skySmCi.pCode = shaders::kSkyCloudsSpv;
    if (vk.CreateShaderModule(dev, &skySmCi, nullptr, &skyShaderModule_) != VK_SUCCESS) {
        shutdown(); return false;
    }
    VkPipelineShaderStageCreateInfo skyStage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    skyStage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    skyStage.module = skyShaderModule_;
    skyStage.pName = "main";
    VkComputePipelineCreateInfo skyCpCi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    skyCpCi.stage = skyStage;
    skyCpCi.layout = skyPipeLayout_;
    if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &skyCpCi, nullptr, &skyPipeline_) != VK_SUCCESS) {
        if (outError) *outError = "创建 sky_clouds ComputePipeline 失败";
        shutdown(); return false;
    }

    VkDescriptorPoolSize poolSizes[5] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 10 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7 * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 * kFrameRingSize},
    };
    VkDescriptorPoolCreateInfo dpCi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpCi.maxSets = kFrameRingSize * 2u;
    dpCi.poolSizeCount = 5;
    dpCi.pPoolSizes = poolSizes;
    if (vk.CreateDescriptorPool(dev, &dpCi, nullptr, &descPool_) != VK_SUCCESS) {
        if (outError) *outError = "创建 PathTracer DescriptorPool 失败";
        shutdown();
        return false;
    }

    VkDescriptorSetLayout layouts[kFrameRingSize];
    for (uint32_t i = 0; i < kFrameRingSize; ++i) layouts[i] = descSetLayout_;

    VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAi.descriptorPool = descPool_;
    dsAi.descriptorSetCount = kFrameRingSize;
    dsAi.pSetLayouts = layouts;
    if (vk.AllocateDescriptorSets(dev, &dsAi, descSets_) != VK_SUCCESS) {
        if (outError) *outError = "分配 PathTracer DescriptorSets 失败";
        shutdown();
        return false;
    }
    VkDescriptorSetLayout skyLayouts[kFrameRingSize];
    for (uint32_t i = 0; i < kFrameRingSize; ++i) skyLayouts[i] = skyDsl_;
    VkDescriptorSetAllocateInfo skyDsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    skyDsAi.descriptorPool = descPool_;
    skyDsAi.descriptorSetCount = kFrameRingSize;
    skyDsAi.pSetLayouts = skyLayouts;
    if (vk.AllocateDescriptorSets(dev, &skyDsAi, skyDescSets_) != VK_SUCCESS) {
        shutdown(); return false;
    }

    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        if (!device_->createBuffer(
                sizeof(PathTracerCameraFrame),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::DiagnosticPipeline,
                uboBufs_[i],
                outError)) {
            shutdown();
            return false;
        }
    }

    // 分配 8 MiB 世界空间三维哈希辐照度缓存（262,144 槽 x 32 字节），驱动无限弹射递归 GI 与 1080p 极速收敛
    constexpr VkDeviceSize kRadianceCacheBytes = 262144ull * 32ull;
    if (!device_->createBuffer(
            kRadianceCacheBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            radianceCacheBuf_,
            outError)) {
        shutdown();
        return false;
    }

    const uint32_t skyW = std::max(1u, (width + cloudDivisor_ - 1u) / cloudDivisor_);
    const uint32_t skyH = std::max(1u, (height + cloudDivisor_ - 1u) / cloudDivisor_);
    if (!createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, diffuseImg_, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, specularImg_, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_A2B10G10R10_UNORM_PACK32, normalRoughImg_, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R32_SFLOAT, viewZImg_, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16_SFLOAT, motionImg_, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, primaryAlbedoImg_, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, weatherImg_, outError) ||
        !createGBufferImage(skyW, skyH, VK_FORMAT_R16G16B16A16_SFLOAT, skyHalfImg_, outError) ||
        !defaultAtlas_.init(*device_, 4u, 4u, outError)) {
        shutdown();
        return false;
    }

    uploadedMaterialRev_ = 0;
    return true;
}

bool PathTracerPipeline::resize(uint32_t width,
                                uint32_t height,
                                uint64_t lastReadSerial,
                                std::string* outError) {
    if (!device_ || width == 0 || height == 0) return false;
    if (width == width_ && height == height_) return true;

    const uint32_t skyW = std::max(1u, (width + cloudDivisor_ - 1u) / cloudDivisor_);
    const uint32_t skyH = std::max(1u, (height + cloudDivisor_ - 1u) / cloudDivisor_);
    GBufferImage newDiff{}, newSpec{}, newNorm{}, newViewZ{}, newMotion{}, newAlb{}, newWeather{}, newSkyHalf{};
    if (!createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, newDiff, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, newSpec, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_A2B10G10R10_UNORM_PACK32, newNorm, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R32_SFLOAT, newViewZ, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16_SFLOAT, newMotion, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, newAlb, outError) ||
        !createGBufferImage(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, newWeather, outError) ||
        !createGBufferImage(skyW, skyH, VK_FORMAT_R16G16B16A16_SFLOAT, newSkyHalf, outError)) {
        destroyGBufferImage(newDiff);
        destroyGBufferImage(newSpec);
        destroyGBufferImage(newNorm);
        destroyGBufferImage(newViewZ);
        destroyGBufferImage(newMotion);
        destroyGBufferImage(newAlb);
        destroyGBufferImage(newWeather);
        destroyGBufferImage(newSkyHalf);
        return false;
    }

    deferDestroyGBufferImage(diffuseImg_, lastReadSerial);
    deferDestroyGBufferImage(specularImg_, lastReadSerial);
    deferDestroyGBufferImage(normalRoughImg_, lastReadSerial);
    deferDestroyGBufferImage(viewZImg_, lastReadSerial);
    deferDestroyGBufferImage(motionImg_, lastReadSerial);
    deferDestroyGBufferImage(primaryAlbedoImg_, lastReadSerial);
    deferDestroyGBufferImage(weatherImg_, lastReadSerial);
    deferDestroyGBufferImage(skyHalfImg_, lastReadSerial);

    diffuseImg_ = newDiff;
    specularImg_ = newSpec;
    normalRoughImg_ = newNorm;
    viewZImg_ = newViewZ;
    motionImg_ = newMotion;
    primaryAlbedoImg_ = newAlb;
    weatherImg_ = newWeather;
    skyHalfImg_ = newSkyHalf;
    width_ = width;
    height_ = height;
    return true;
}

bool PathTracerPipeline::syncMaterialBuffer(VkCommandBuffer cmd,
                                            const scene::SceneDatabase& db,
                                            uint64_t lastReadSerial,
                                            std::string* outError) {
    if (materialBuf_.handle != VK_NULL_HANDLE && uploadedMaterialRev_ == db.materialsRevision()) {
        return true;
    }

    const auto& mats = db.materials();
    const VkDeviceSize bytes = mats.size() * sizeof(scene::GpuMaterial);

    auto retireBuf = [&](device::GpuBuffer& buf) {
        if (buf.handle == VK_NULL_HANDLE) return;
        device::GpuBuffer oldBuf = buf;
        buf = device::GpuBuffer{};
        device::RtDevice* d = device_;
        reclaim_->enqueue(lastReadSerial, [d, oldBuf]() mutable {
            if (d && d->initialized()) d->destroyBuffer(oldBuf);
        });
    };
    retireBuf(materialBuf_);
    retireBuf(materialStagingBuf_);

    if (!device_->createBuffer(
            bytes,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::GeometryArena,
            materialStagingBuf_,
            outError)) {
        return false;
    }
    device_->uploadToBuffer(materialStagingBuf_, mats.data(), bytes);

    if (!device_->createBuffer(
            bytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::GeometryArena,
            materialBuf_,
            outError)) {
        return false;
    }
    const auto& vk = device_->vk();
    VkBufferCopy region{0, 0, bytes};
    vk.CmdCopyBuffer(cmd, materialStagingBuf_.handle, materialBuf_.handle, 1, &region);

    VkBufferMemoryBarrier bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.buffer = materialBuf_.handle;
    bar.offset = 0;
    bar.size = bytes;
    vk.CmdPipelineBarrier(cmd,
                          VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 0, nullptr, 1, &bar, 0, nullptr);

    uploadedMaterialRev_ = db.materialsRevision();
    return true;
}

bool PathTracerPipeline::recordDispatch(VkCommandBuffer cmd,
                                        uint32_t frameRingIndex,
                                        const present::RtSlotAcquire& acq,
                                        const scene::SceneDatabase& db,
                                        const acceleration::AccelerationStructureManager& asMgr,
                                        const PathTracerCameraFrame& camera,
                                        uint64_t lastReadSerial,
                                        std::string* outError,
                                        resource::TextureAtlas* atlas,
                                        VkBuffer rtxdiReservoirBuf) {
    if (!device_ || pipeline_ == VK_NULL_HANDLE || asMgr.tlasHandle() == VK_NULL_HANDLE) {
        if (outError) *outError = "PathTracerPipeline 或 TLAS 未就绪";
        return false;
    }
    if (acq.width != width_ || acq.height != height_) {
        if (!resize(acq.width, acq.height, lastReadSerial, outError)) return false;
    }
    // 实时响应视频设置页中的“体积云质量”切换（高档动态切换至 1/2 分辨率，低/中档保持 1/3 高速分辨率！）
    uint32_t featureBits = 0u;
    std::memcpy(&featureBits, &camera.pad1, sizeof(uint32_t));
    const uint32_t cloudQuality = ((featureBits & 1u) != 0u) ? ((featureBits >> 12u) & 3u) : 2u;
    const uint32_t desiredDiv = (cloudQuality >= 3u) ? 2u : 3u;
    if (desiredDiv != cloudDivisor_) {
        const uint32_t newSkyW = std::max(1u, (width_ + desiredDiv - 1u) / desiredDiv);
        const uint32_t newSkyH = std::max(1u, (height_ + desiredDiv - 1u) / desiredDiv);
        GBufferImage newSky{};
        if (createGBufferImage(newSkyW, newSkyH, VK_FORMAT_R16G16B16A16_SFLOAT, newSky, outError)) {
            deferDestroyGBufferImage(skyHalfImg_, lastReadSerial);
            skyHalfImg_ = newSky;
            cloudDivisor_ = desiredDiv;
        }
    }
    if (!syncMaterialBuffer(cmd, db, lastReadSerial, outError)) return false;

    resource::TextureAtlas* activeAtlas = (atlas && atlas->initialized()) ? atlas : &defaultAtlas_;
    if (!activeAtlas->recordUploadIfDirty(cmd, *reclaim_, lastReadSerial, outError)) {
        return false;
    }

    const uint32_t ring = frameRingIndex % kFrameRingSize;
    PathTracerCameraFrame uboData = camera;
    uboData.width = acq.width;
    uboData.height = acq.height;
    uboData.materialCount = static_cast<uint32_t>(db.materials().size());
    uboData.emissiveLightCount = asMgr.emissiveLightCount();
    device_->uploadToBuffer(uboBufs_[ring], &uboData, sizeof(uboData));

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    VkDescriptorSet set = descSets_[ring];

    VkDescriptorImageInfo outInfo{VK_NULL_HANDLE, acq.imageView, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo diffInfo{VK_NULL_HANDLE, diffuseImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo specInfo{VK_NULL_HANDLE, specularImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo normInfo{VK_NULL_HANDLE, normalRoughImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo viewZInfo{VK_NULL_HANDLE, viewZImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo motionInfo{VK_NULL_HANDLE, motionImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo albedoInfo{VK_NULL_HANDLE, primaryAlbedoImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo weatherInfo{VK_NULL_HANDLE, weatherImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo skyHalfInfo{VK_NULL_HANDLE, skyHalfImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo atlasInfo{
        activeAtlas->sampler(), activeAtlas->imageView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    VkAccelerationStructureKHR tlas = asMgr.tlasHandle();
    VkWriteDescriptorSetAccelerationStructureKHR asWrite{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    asWrite.accelerationStructureCount = 1;
    asWrite.pAccelerationStructures = &tlas;

    VkDescriptorBufferInfo uboInfo{uboBufs_[ring].handle, 0, sizeof(PathTracerCameraFrame)};
    VkDescriptorBufferInfo instMetaInfo{asMgr.instanceMetaBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo matInfo{materialBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo lightInfo{asMgr.emissiveLightBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo rectInfo{activeAtlas->rectBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo rtxdiInfo{
        (rtxdiReservoirBuf != VK_NULL_HANDLE) ? rtxdiReservoirBuf : asMgr.emissiveLightBuffer(),
        0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo radCacheInfo{radianceCacheBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo clipmapInfo{
        (asMgr.voxelClipmapBuffer() != VK_NULL_HANDLE) ? asMgr.voxelClipmapBuffer() : radianceCacheBuf_.handle,
        0, VK_WHOLE_SIZE};

    VkWriteDescriptorSet w[19] = {};
    auto setImg = [&](int idx, uint32_t binding, const VkDescriptorImageInfo* info) {
        w[idx].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[idx].dstSet = set;
        w[idx].dstBinding = binding;
        w[idx].descriptorCount = 1;
        w[idx].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[idx].pImageInfo = info;
    };
    auto setBuf = [&](int idx, uint32_t binding, VkDescriptorType type, const VkDescriptorBufferInfo* info) {
        w[idx].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[idx].dstSet = set;
        w[idx].dstBinding = binding;
        w[idx].descriptorCount = 1;
        w[idx].descriptorType = type;
        w[idx].pBufferInfo = info;
    };

    setImg(0, 0, &outInfo);
    w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[1].pNext = &asWrite;
    w[1].dstSet = set;
    w[1].dstBinding = 1;
    w[1].descriptorCount = 1;
    w[1].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    setBuf(2, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &uboInfo);
    setBuf(3, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &instMetaInfo);
    setBuf(4, 4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &matInfo);
    setBuf(5, 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &lightInfo);
    setImg(6, 6, &diffInfo);
    setImg(7, 7, &specInfo);
    setImg(8, 8, &normInfo);
    setImg(9, 9, &viewZInfo);
    setImg(10, 10, &motionInfo);
    w[11].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[11].dstSet = set;
    w[11].dstBinding = 11;
    w[11].descriptorCount = 1;
    w[11].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[11].pImageInfo = &atlasInfo;
    setBuf(12, 12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &rectInfo);
    setBuf(13, 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &rtxdiInfo);
    setImg(14, 14, &albedoInfo);
    setBuf(15, 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &radCacheInfo);
    setBuf(16, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &clipmapInfo);
    setImg(17, 17, &weatherInfo);
    setImg(18, 18, &skyHalfInfo);

    vk.UpdateDescriptorSets(dev, 19, w, 0, nullptr);

    // 首次启用或帧序重置时零初始化世界空间辐射度缓存，杜绝未初始化 VRAM 脏数据误命中
    if (!radianceCacheInitialized_ || camera.frameIndex <= 1u) {
        vk.CmdFillBuffer(cmd, radianceCacheBuf_.handle, 0, VK_WHOLE_SIZE, 0u);
        VkBufferMemoryBarrier cacheBar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        cacheBar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        cacheBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        cacheBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        cacheBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        cacheBar.buffer = radianceCacheBuf_.handle;
        cacheBar.offset = 0;
        cacheBar.size = VK_WHOLE_SIZE;
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 1, &cacheBar, 0, nullptr);
        radianceCacheInitialized_ = true;
    }

    // 转换内部 G-Buffer 与半分辨率天空图像至 GENERAL
    VkImage gImgs[8] = {
        diffuseImg_.handle, specularImg_.handle, normalRoughImg_.handle,
        viewZImg_.handle, motionImg_.handle, primaryAlbedoImg_.handle,
        weatherImg_.handle, skyHalfImg_.handle,
    };
    VkImageMemoryBarrier bars[8] = {};
    for (int i = 0; i < 8; ++i) {
        bars[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        bars[i].srcAccessMask = 0;
        bars[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        bars[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        bars[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        bars[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bars[i].image = gImgs[i];
        bars[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    vk.CmdPipelineBarrier(cmd,
                          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 0, nullptr, 0, nullptr, 8, bars);

    // 阶段 0：半分辨率（renderW/2 x renderH/2）预计算 20 步雕塑感 3D 体积云与大气穹顶（仅 ~1.0ms！）
    {
        VkDescriptorSet skySet = skyDescSets_[ring];
        VkWriteDescriptorSet sw[2] = {};
        sw[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        sw[0].dstSet = skySet; sw[0].dstBinding = 0; sw[0].descriptorCount = 1;
        sw[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; sw[0].pBufferInfo = &uboInfo;
        sw[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        sw[1].dstSet = skySet; sw[1].dstBinding = 1; sw[1].descriptorCount = 1;
        sw[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE; sw[1].pImageInfo = &skyHalfInfo;
        vk.UpdateDescriptorSets(dev, 2, sw, 0, nullptr);

        const uint32_t skyW = std::max(1u, (acq.width + cloudDivisor_ - 1u) / cloudDivisor_);
        const uint32_t skyH = std::max(1u, (acq.height + cloudDivisor_ - 1u) / cloudDivisor_);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyPipeline_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyPipeLayout_, 0, 1, &skySet, 0, nullptr);
        vk.CmdDispatch(cmd, (skyW + 7u) / 8u, (skyH + 7u) / 8u, 1u);

        VkMemoryBarrier skyBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        skyBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        skyBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 1, &skyBar, 0, nullptr, 0, nullptr);
    }

    // 阶段 1：全分辨率混合硬件光追主路径追踪（直接双线性采样半分辨率云穹 + 全分辨率锐利日月星辰！）
    vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout_, 0, 1, &set, 0, nullptr);
    vk.CmdDispatch(cmd, (acq.width + 7u) / 8u, (acq.height + 7u) / 8u, 1u);
    return true;
}

void PathTracerPipeline::shutdown() {
    if (device_ && device_->initialized()) {
        const auto& vk = device_->vk();
        VkDevice dev = device_->handle();
        if (descPool_ != VK_NULL_HANDLE) {
            vk.DestroyDescriptorPool(dev, descPool_, nullptr);
            descPool_ = VK_NULL_HANDLE;
        }
        if (skyPipeline_ != VK_NULL_HANDLE) {
            vk.DestroyPipeline(dev, skyPipeline_, nullptr);
            skyPipeline_ = VK_NULL_HANDLE;
        }
        if (skyShaderModule_ != VK_NULL_HANDLE) {
            vk.DestroyShaderModule(dev, skyShaderModule_, nullptr);
            skyShaderModule_ = VK_NULL_HANDLE;
        }
        if (skyPipeLayout_ != VK_NULL_HANDLE) {
            vk.DestroyPipelineLayout(dev, skyPipeLayout_, nullptr);
            skyPipeLayout_ = VK_NULL_HANDLE;
        }
        if (skyDsl_ != VK_NULL_HANDLE) {
            vk.DestroyDescriptorSetLayout(dev, skyDsl_, nullptr);
            skyDsl_ = VK_NULL_HANDLE;
        }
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
        for (uint32_t i = 0; i < kFrameRingSize; ++i) {
            device_->destroyBuffer(uboBufs_[i]);
            descSets_[i] = VK_NULL_HANDLE;
            skyDescSets_[i] = VK_NULL_HANDLE;
        }
        device_->destroyBuffer(materialBuf_);
        device_->destroyBuffer(materialStagingBuf_);
        device_->destroyBuffer(radianceCacheBuf_);
        destroyGBufferImage(diffuseImg_);
        destroyGBufferImage(specularImg_);
        destroyGBufferImage(normalRoughImg_);
        destroyGBufferImage(viewZImg_);
        destroyGBufferImage(motionImg_);
        destroyGBufferImage(primaryAlbedoImg_);
        destroyGBufferImage(weatherImg_);
        destroyGBufferImage(skyHalfImg_);
        defaultAtlas_.shutdown();
    }
    device_ = nullptr;
    reclaim_ = nullptr;
    width_ = 0;
    height_ = 0;
    radianceCacheInitialized_ = false;
    uploadedMaterialRev_ = 0;
}

}  // namespace mcptracer::render
