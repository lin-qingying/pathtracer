#include "optical/optical_engine_pipeline.h"

#include "diagnostics/diagnostics.h"
#include "optical_compose_spv.h"
#include "optical_direct_gi_spv.h"
#include "optical_froxel_medium_spv.h"
#include "optical_light_solve_spv.h"
#include "optical_penumbra_spv.h"
#include "optical_prepare_indirect_spv.h"
#include "optical_primary_spv.h"
#include "optical_water_caustics_spv.h"
#include "optical_wavefront_spec_spv.h"
#include "render/path_tracer_pipeline.h"
#include "sky_clouds_spv.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mcptracer::optical {

namespace {

struct WaterPush {
    uint32_t mode;
    uint32_t parity;
    float defaultDepth;
    uint32_t forceSyntheticWave;
};
struct PrimaryPush {
    uint32_t waveParity;
    uint32_t pad0;
    uint32_t pad1;
    uint32_t pad2;
};
struct SolverPush {
    uint32_t mode;
    uint32_t sweepParity;
    uint32_t scanOffset;
    uint32_t scanCount;
};
struct PrepPush {
    uint32_t maxActivePatches;
    uint32_t maxScreenPixels;
};
static_assert(sizeof(WaterPush) == 16 && sizeof(PrimaryPush) == 16 && sizeof(SolverPush) == 16, "Push size mismatch");

// 与 optical_common.glsl SurfacePatch 严格对齐（48 B）
constexpr VkDeviceSize kSurfacePatchStride = 48ull;
// 与 optical_common.glsl WaterWaveBuffer 严格对齐（256x256 * (8 + 8 + 4 + 4) = 1.5 MiB）
constexpr VkDeviceSize kWaterWaveBytes = 65536ull * (8ull + 8ull + 4ull + 4ull);
// 与 optical_common.glsl LightGridBuffer 严格对齐（16 B header + 16,384 cells x 64 B = 1.0 MiB）
constexpr VkDeviceSize kLightGridBytes = 16ull + 16384ull * 64ull;

}  // namespace

OpticalEnginePipeline::~OpticalEnginePipeline() {
    shutdown();
}

bool OpticalEnginePipeline::createImage2D(uint32_t w, uint32_t h, VkFormat fmt,
                                          OpticalImage& outImg, std::string* outError) {
    outImg = OpticalImage{};
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {std::max(1u, w), std::max(1u, h), 1u};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(dev, &ici, nullptr, &outImg.handle) != VK_SUCCESS) {
        if (outError) *outError = "OpticalEnginePipeline: 创建 2D 图像失败";
        return false;
    }

    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(dev, outImg.handle, &req);
    const uint32_t mt = device_->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        outImg = OpticalImage{};
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(dev, &mai, nullptr, &outImg.memory) != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        outImg = OpticalImage{};
        return false;
    }
    if (vk.BindImageMemory(dev, outImg.handle, outImg.memory, 0) != VK_SUCCESS) {
        destroyImage(outImg);
        return false;
    }

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = outImg.handle;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.CreateImageView(dev, &vci, nullptr, &outImg.view) != VK_SUCCESS) {
        destroyImage(outImg);
        return false;
    }
    outImg.format = fmt;
    outImg.allocatedBytes = req.size;
    outImg.initializedLayout = false;
    device_->vramLedger().recordAlloc(diagnostics::VramCategory::TemporalHistory, req.size);
    return true;
}

bool OpticalEnginePipeline::createImage3D(uint32_t w, uint32_t h, uint32_t d, VkFormat fmt,
                                          OpticalImage& outImg, std::string* outError) {
    outImg = OpticalImage{};
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_3D;
    ici.format = fmt;
    ici.extent = {std::max(1u, w), std::max(1u, h), std::max(1u, d)};
    ici.mipLevels = 1u;
    ici.arrayLayers = 1u;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(dev, &ici, nullptr, &outImg.handle) != VK_SUCCESS) {
        if (outError) *outError = "OpticalEnginePipeline: 创建 3D Froxel 图像失败";
        return false;
    }

    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(dev, outImg.handle, &req);
    const uint32_t mt = device_->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        vk.DestroyImage(dev, outImg.handle, nullptr);
        outImg = OpticalImage{};
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(dev, &mai, nullptr, &outImg.memory) != VK_SUCCESS ||
        vk.BindImageMemory(dev, outImg.handle, outImg.memory, 0) != VK_SUCCESS) {
        destroyImage(outImg);
        return false;
    }

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = outImg.handle;
    vci.viewType = VK_IMAGE_VIEW_TYPE_3D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.CreateImageView(dev, &vci, nullptr, &outImg.view) != VK_SUCCESS) {
        destroyImage(outImg);
        return false;
    }
    outImg.format = fmt;
    outImg.allocatedBytes = req.size;
    outImg.initializedLayout = false;
    device_->vramLedger().recordAlloc(diagnostics::VramCategory::TemporalHistory, req.size);
    return true;
}

void OpticalEnginePipeline::destroyImage(OpticalImage& img) {
    if (!device_ || !device_->initialized()) {
        img = OpticalImage{};
        return;
    }
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    if (img.view) vk.DestroyImageView(dev, img.view, nullptr);
    if (img.handle) vk.DestroyImage(dev, img.handle, nullptr);
    if (img.memory) {
        vk.FreeMemory(dev, img.memory, nullptr);
        device_->vramLedger().recordFree(diagnostics::VramCategory::TemporalHistory, img.allocatedBytes);
    }
    img = OpticalImage{};
}

void OpticalEnginePipeline::deferDestroyImage(OpticalImage& img, uint64_t retireSerial) {
    if (!img.handle && !img.memory) return;
    OpticalImage moved = img;
    img = OpticalImage{};
    device::RtDevice* d = device_;
    reclaim_->enqueue(retireSerial, [d, moved]() {
        if (!d || !d->initialized()) return;
        const auto& vk = d->vk();
        VkDevice dev = d->handle();
        if (moved.view) vk.DestroyImageView(dev, moved.view, nullptr);
        if (moved.handle) vk.DestroyImage(dev, moved.handle, nullptr);
        if (moved.memory) {
            vk.FreeMemory(dev, moved.memory, nullptr);
            d->vramLedger().recordFree(diagnostics::VramCategory::TemporalHistory, moved.allocatedBytes);
        }
    });
}

bool OpticalEnginePipeline::createPipelines(std::string* outError) {
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    auto makeCompPipe = [&](const uint32_t* words, size_t wordCount, VkPipelineLayout layout,
                            VkShaderModule& outMod, VkPipeline& outPipe, const char* name) -> bool {
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = wordCount * sizeof(uint32_t);
        sm.pCode = words;
        if (vk.CreateShaderModule(dev, &sm, nullptr, &outMod) != VK_SUCCESS) {
            if (outError) *outError = std::string("创建 ShaderModule 失败: ") + name;
            return false;
        }
        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        st.module = outMod;
        st.pName = "main";
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = st;
        cp.layout = layout;
        if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, nullptr, &outPipe) != VK_SUCCESS) {
            if (outError) *outError = std::string("创建 ComputePipeline 失败: ") + name;
            return false;
        }
        return true;
    };

    // 1. 统一 27 绑定核心布局（新增 24=SubQuadBuffer, 25=BiomeTintBuffer, 26=SolarTileImg）
    VkDescriptorSetLayoutBinding binds[27] = {
        {0,  VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1,  VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4,  VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9,  VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {17, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {18, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {19, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {20, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {21, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {22, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {23, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {24, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {25, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {26, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslCi.bindingCount = 27u;
    dslCi.pBindings = binds;
    if (vk.CreateDescriptorSetLayout(dev, &dslCi, nullptr, &mainDsl_) != VK_SUCCESS) return false;

    VkPushConstantRange mainPcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, 16u};
    VkPipelineLayoutCreateInfo plCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plCi.setLayoutCount = 1u;
    plCi.pSetLayouts = &mainDsl_;
    plCi.pushConstantRangeCount = 1u;
    plCi.pPushConstantRanges = &mainPcr;
    if (vk.CreatePipelineLayout(dev, &plCi, nullptr, &mainPipeLayout_) != VK_SUCCESS) return false;

    if (!makeCompPipe(shaders::kOpticalWaterCausticsSpv, shaders::kOpticalWaterCausticsSpvWordCount, mainPipeLayout_, waterMod_, waterPipe_, "optical_water_caustics") ||
        !makeCompPipe(shaders::kOpticalFroxelMediumSpv, shaders::kOpticalFroxelMediumSpvWordCount, mainPipeLayout_, froxelMod_, froxelPipe_, "optical_froxel_medium") ||
        !makeCompPipe(shaders::kOpticalPrimarySpv, shaders::kOpticalPrimarySpvWordCount, mainPipeLayout_, primaryMod_, primaryPipe_, "optical_primary") ||
        !makeCompPipe(shaders::kOpticalLightSolveSpv, shaders::kOpticalLightSolveSpvWordCount, mainPipeLayout_, solverMod_, solverPipe_, "optical_light_solve") ||
        !makeCompPipe(shaders::kOpticalDirectGiSpv, shaders::kOpticalDirectGiSpvWordCount, mainPipeLayout_, directGiMod_, directGiPipe_, "optical_direct_gi") ||
        !makeCompPipe(shaders::kOpticalPenumbraSpv, shaders::kOpticalPenumbraSpvWordCount, mainPipeLayout_, penumbraMod_, penumbraPipe_, "optical_penumbra") ||
        !makeCompPipe(shaders::kOpticalWavefrontSpecSpv, shaders::kOpticalWavefrontSpecSpvWordCount, mainPipeLayout_, specMod_, specPipe_, "optical_wavefront_spec") ||
        !makeCompPipe(shaders::kOpticalComposeSpv, shaders::kOpticalComposeSpvWordCount, mainPipeLayout_, composeMod_, composePipe_, "optical_compose")) {
        return false;
    }

    // 2. 3D 体积云天空管线
    VkDescriptorSetLayoutBinding skyBinds[2] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,  1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo skyDslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    skyDslCi.bindingCount = 2u;
    skyDslCi.pBindings = skyBinds;
    if (vk.CreateDescriptorSetLayout(dev, &skyDslCi, nullptr, &skyDsl_) != VK_SUCCESS) return false;
    VkPipelineLayoutCreateInfo skyPlCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    skyPlCi.setLayoutCount = 1u;
    skyPlCi.pSetLayouts = &skyDsl_;
    if (vk.CreatePipelineLayout(dev, &skyPlCi, nullptr, &skyPipeLayout_) != VK_SUCCESS) return false;
    if (!makeCompPipe(shaders::kSkyCloudsSpv, shaders::kSkyCloudsSpvWordCount, skyPipeLayout_, skyMod_, skyPipe_, "sky_clouds")) {
        return false;
    }

    // 3. GPU Indirect Dispatch 命令准备管线
    VkDescriptorSetLayoutBinding prepBinds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo prepDslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    prepDslCi.bindingCount = 3u;
    prepDslCi.pBindings = prepBinds;
    if (vk.CreateDescriptorSetLayout(dev, &prepDslCi, nullptr, &prepDsl_) != VK_SUCCESS) return false;
    VkPushConstantRange prepPcr{VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(PrepPush)};
    VkPipelineLayoutCreateInfo prepPlCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    prepPlCi.setLayoutCount = 1u;
    prepPlCi.pSetLayouts = &prepDsl_;
    prepPlCi.pushConstantRangeCount = 1u;
    prepPlCi.pPushConstantRanges = &prepPcr;
    if (vk.CreatePipelineLayout(dev, &prepPlCi, nullptr, &prepPipeLayout_) != VK_SUCCESS) return false;
    if (!makeCompPipe(shaders::kOpticalPrepareIndirectSpv, shaders::kOpticalPrepareIndirectSpvWordCount, prepPipeLayout_, prepMod_, prepPipe_, "optical_prepare_indirect")) {
        return false;
    }

    // 4. 按帧环形隔离 DescriptorPool 与 DescriptorSets（0 VUID-03047）
    VkDescriptorPoolSize poolSizes[5] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2u * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1u * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 19u * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1u * kFrameRingSize},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 9u * kFrameRingSize},
    };
    VkDescriptorPoolCreateInfo dpCi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpCi.maxSets = 3u * kFrameRingSize;
    dpCi.poolSizeCount = 5u;
    dpCi.pPoolSizes = poolSizes;
    if (vk.CreateDescriptorPool(dev, &dpCi, nullptr, &descPool_) != VK_SUCCESS) return false;

    auto allocSets = [&](VkDescriptorSetLayout lay, VkDescriptorSet outSets[kFrameRingSize]) -> bool {
        VkDescriptorSetLayout lays[kFrameRingSize];
        for (uint32_t i = 0; i < kFrameRingSize; ++i) lays[i] = lay;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = descPool_;
        ai.descriptorSetCount = kFrameRingSize;
        ai.pSetLayouts = lays;
        return vk.AllocateDescriptorSets(dev, &ai, outSets) == VK_SUCCESS;
    };
    if (!allocSets(mainDsl_, mainDescSets_) ||
        !allocSets(skyDsl_, skyDescSets_) ||
        !allocSets(prepDsl_, prepDescSets_)) {
        return false;
    }
    return true;
}

void OpticalEnginePipeline::destroyPipelines() {
    if (!device_ || !device_->initialized()) return;
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    if (descPool_) vk.DestroyDescriptorPool(dev, descPool_, nullptr);
    auto dp = [&](VkPipeline& p, VkShaderModule& m) {
        if (p) vk.DestroyPipeline(dev, p, nullptr);
        if (m) vk.DestroyShaderModule(dev, m, nullptr);
        p = VK_NULL_HANDLE; m = VK_NULL_HANDLE;
    };
    dp(waterPipe_, waterMod_);
    dp(froxelPipe_, froxelMod_);
    dp(primaryPipe_, primaryMod_);
    dp(solverPipe_, solverMod_);
    dp(directGiPipe_, directGiMod_);
    dp(penumbraPipe_, penumbraMod_);
    dp(specPipe_, specMod_);
    dp(composePipe_, composeMod_);
    dp(skyPipe_, skyMod_);
    dp(prepPipe_, prepMod_);
    if (mainPipeLayout_) vk.DestroyPipelineLayout(dev, mainPipeLayout_, nullptr);
    if (mainDsl_) vk.DestroyDescriptorSetLayout(dev, mainDsl_, nullptr);
    if (skyPipeLayout_) vk.DestroyPipelineLayout(dev, skyPipeLayout_, nullptr);
    if (skyDsl_) vk.DestroyDescriptorSetLayout(dev, skyDsl_, nullptr);
    if (prepPipeLayout_) vk.DestroyPipelineLayout(dev, prepPipeLayout_, nullptr);
    if (prepDsl_) vk.DestroyDescriptorSetLayout(dev, prepDsl_, nullptr);
    descPool_ = VK_NULL_HANDLE;
    mainPipeLayout_ = VK_NULL_HANDLE; mainDsl_ = VK_NULL_HANDLE;
    skyPipeLayout_ = VK_NULL_HANDLE; skyDsl_ = VK_NULL_HANDLE;
    prepPipeLayout_ = VK_NULL_HANDLE; prepDsl_ = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        mainDescSets_[i] = VK_NULL_HANDLE;
        skyDescSets_[i] = VK_NULL_HANDLE;
        prepDescSets_[i] = VK_NULL_HANDLE;
    }
}

bool OpticalEnginePipeline::init(device::RtDevice& device,
                                 resource::DeferredReclaimQueue& reclaim,
                                 uint32_t width,
                                 uint32_t height,
                                 std::string* outError) {
    shutdown();
    if (!device.initialized() || width == 0u || height == 0u) {
        if (outError) *outError = "OpticalEnginePipeline::init 参数无效";
        return false;
    }
    device_ = &device;
    reclaim_ = &reclaim;
    width_ = width;
    height_ = height;

    if (!createPipelines(outError)) {
        shutdown();
        return false;
    }

    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        if (!device_->createBuffer(
                sizeof(OpticalFrameUniformsGpu),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::DiagnosticPipeline,
                uboBufs_[i], outError) ||
            !device_->createBuffer(
                sizeof(render::PathTracerCameraFrame),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::DiagnosticPipeline,
                skyUboBufs_[i], outError)) {
            shutdown();
            return false;
        }
    }

    const VkDeviceSize screenQueueBytes = 16ull + 2ull * VkDeviceSize(width) * height * sizeof(uint32_t);
    if (!device_->createBuffer(
            VkDeviceSize(kPatchCapacity) * kSurfacePatchStride,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            surfacePatchBuf_, outError) ||
        !device_->createBuffer(
            16ull + VkDeviceSize(kMaxActivePatches) * sizeof(uint32_t),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            activePatchQueueBuf_, outError) ||
        !device_->createBuffer(
            screenQueueBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            screenQueueBuf_, outError) ||
        !device_->createBuffer(
            48ull,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::DiagnosticPipeline,
            indirectCmdBuf_, outError) ||
        !device_->createBuffer(
            kWaterWaveBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            waterWaveBuf_, outError) ||
        !device_->createBuffer(
            kLightGridBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            lightGridBuf_, outError)) {
        shutdown();
        return false;
    }

    const uint32_t skyW = std::max(1u, (width + cloudDivisor_ - 1u) / cloudDivisor_);
    const uint32_t skyH = std::max(1u, (height + cloudDivisor_ - 1u) / cloudDivisor_);
    const uint32_t tileW = std::max(1u, (width + 3u) / 4u);
    const uint32_t tileH = std::max(1u, (height + 3u) / 4u);
    if (!createImage2D(width, height, VK_FORMAT_R32G32B32A32_SFLOAT, primaryHitA_, outError) ||
        !createImage2D(width, height, VK_FORMAT_R32G32B32A32_UINT,   primaryHitB_, outError) ||
        !createImage2D(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, primaryAlbedoRough_, outError) ||
        !createImage2D(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, primaryShadingN_, outError) ||
        !createImage2D(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, hdrColorImg_, outError) ||
        !createImage2D(skyW,  skyH,   VK_FORMAT_R16G16B16A16_SFLOAT, skyHalfImg_, outError) ||
        !createImage2D(tileW, tileH,  VK_FORMAT_R32_UINT,            solarTileImg_, outError) ||
        !createImage3D(kFroxelW, kFroxelH, kFroxelD, VK_FORMAT_R16G16B16A16_SFLOAT, froxelImg_, outError) ||
        !defaultAtlas_.init(*device_, 4u, 4u, outError)) {
        shutdown();
        return false;
    }

    materialCapacityCount_ = 0u;
    uploadedMaterialRev_ = 0ull;
    resetLightFieldPending_ = true;
    waveOriginInit_ = false;
    cachedLightGridOrg_[0] = INT32_MIN;
    cachedLightGridRev_ = UINT64_MAX;
    cachedLightGridCount_ = UINT32_MAX;
    return true;
}

bool OpticalEnginePipeline::resize(uint32_t width, uint32_t height, uint64_t lastReadSerial, std::string* outError) {
    if (!device_ || width == 0u || height == 0u) return false;
    if (width == width_ && height == height_) return true;

    const uint32_t skyW = std::max(1u, (width + cloudDivisor_ - 1u) / cloudDivisor_);
    const uint32_t skyH = std::max(1u, (height + cloudDivisor_ - 1u) / cloudDivisor_);
    const uint32_t tileW = std::max(1u, (width + 3u) / 4u);
    const uint32_t tileH = std::max(1u, (height + 3u) / 4u);
    OpticalImage nA{}, nB{}, nAlb{}, nShN{}, nHdr{}, nSky{}, nTile{};
    device::GpuBuffer nScreenQ{};
    const VkDeviceSize screenQueueBytes = 16ull + 2ull * VkDeviceSize(width) * height * sizeof(uint32_t);
    if (!createImage2D(width, height, VK_FORMAT_R32G32B32A32_SFLOAT, nA, outError) ||
        !createImage2D(width, height, VK_FORMAT_R32G32B32A32_UINT,   nB, outError) ||
        !createImage2D(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, nAlb, outError) ||
        !createImage2D(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, nShN, outError) ||
        !createImage2D(width, height, VK_FORMAT_R16G16B16A16_SFLOAT, nHdr, outError) ||
        !createImage2D(skyW,  skyH,   VK_FORMAT_R16G16B16A16_SFLOAT, nSky, outError) ||
        !createImage2D(tileW, tileH,  VK_FORMAT_R32_UINT,            nTile, outError) ||
        !device_->createBuffer(
            screenQueueBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            nScreenQ, outError)) {
        destroyImage(nA); destroyImage(nB); destroyImage(nAlb);
        destroyImage(nShN); destroyImage(nHdr); destroyImage(nSky); destroyImage(nTile);
        device_->destroyBuffer(nScreenQ);
        return false;
    }

    deferDestroyImage(primaryHitA_, lastReadSerial);
    deferDestroyImage(primaryHitB_, lastReadSerial);
    deferDestroyImage(primaryAlbedoRough_, lastReadSerial);
    deferDestroyImage(primaryShadingN_, lastReadSerial);
    deferDestroyImage(hdrColorImg_, lastReadSerial);
    deferDestroyImage(skyHalfImg_, lastReadSerial);
    deferDestroyImage(solarTileImg_, lastReadSerial);
    if (screenQueueBuf_.handle) {
        device::GpuBuffer oldQ = screenQueueBuf_;
        device::RtDevice* d = device_;
        reclaim_->enqueue(lastReadSerial, [d, oldQ]() mutable {
            if (d && d->initialized()) d->destroyBuffer(oldQ);
        });
    }

    primaryHitA_ = nA;
    primaryHitB_ = nB;
    primaryAlbedoRough_ = nAlb;
    primaryShadingN_ = nShN;
    hdrColorImg_ = nHdr;
    skyHalfImg_ = nSky;
    solarTileImg_ = nTile;
    screenQueueBuf_ = nScreenQ;
    width_ = width;
    height_ = height;
    return true;
}

bool OpticalEnginePipeline::syncMaterialBuffer(VkCommandBuffer cmd,
                                               uint32_t frameRingIndex,
                                               const scene::SceneDatabase& db,
                                               const resource::TextureAtlas* atlas,
                                               uint64_t lastReadSerial,
                                               std::string* outError) {
    if (materialBuf_.handle != VK_NULL_HANDLE &&
        uploadedMaterialRev_ == db.materialsRevision()) {
        return true;
    }
    const auto& srcMats = db.materials();
    std::vector<scene::GpuMaterial> mats = srcMats;
    for (auto& m : mats) {
        float tMean[3] = {1.0f, 1.0f, 1.0f};
        if (atlas && m.albedoTexId > 0u) {
            atlas->getTileMeanLinearRgb(m.albedoTexId, tMean);
        }
        const uint32_t mr = static_cast<uint32_t>(std::clamp(std::lround(m.albedo[0] * tMean[0] * 255.0f), 4l, 230l));
        const uint32_t mg = static_cast<uint32_t>(std::clamp(std::lround(m.albedo[1] * tMean[1] * 255.0f), 4l, 230l));
        const uint32_t mb = static_cast<uint32_t>(std::clamp(std::lround(m.albedo[2] * tMean[2] * 255.0f), 4l, 230l));
        m.reserved = mr | (mg << 8u) | (mb << 16u);
    }
    const VkDeviceSize bytes = mats.size() * sizeof(scene::GpuMaterial);

    auto retireBuf = [&](device::GpuBuffer& buf) {
        if (!buf.handle) return;
        device::GpuBuffer old = buf;
        buf = device::GpuBuffer{};
        device::RtDevice* d = device_;
        reclaim_->enqueue(lastReadSerial, [d, old]() mutable {
            if (d && d->initialized()) d->destroyBuffer(old);
        });
    };

    if (materialBuf_.handle == VK_NULL_HANDLE || mats.size() > materialCapacityCount_) {
        retireBuf(materialBuf_);
        for (uint32_t i = 0; i < kFrameRingSize; ++i) {
            retireBuf(materialStagingBufs_[i]);
        }
        const size_t newCap = std::max<size_t>(mats.size() * 2u, 1024u);
        const VkDeviceSize capBytes = newCap * sizeof(scene::GpuMaterial);
        if (!device_->createBuffer(
                capBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                diagnostics::VramCategory::GeometryArena, materialBuf_, outError)) {
            return false;
        }
        for (uint32_t i = 0; i < kFrameRingSize; ++i) {
            if (!device_->createBuffer(
                    capBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    diagnostics::VramCategory::GeometryArena, materialStagingBufs_[i], outError)) {
                return false;
            }
        }
        materialCapacityCount_ = newCap;
    }

    const uint32_t ring = frameRingIndex % kFrameRingSize;
    device_->uploadToBuffer(materialStagingBufs_[ring], mats.data(), bytes);
    VkBufferCopy reg{0, 0, bytes};
    device_->vk().CmdCopyBuffer(cmd, materialStagingBufs_[ring].handle, materialBuf_.handle, 1, &reg);

    VkBufferMemoryBarrier bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.buffer = materialBuf_.handle;
    bar.offset = 0;
    bar.size = bytes;
    device_->vk().CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0, 0, nullptr, 1, &bar, 0, nullptr);
    uploadedMaterialRev_ = db.materialsRevision();
    return true;
}

uint64_t OpticalEnginePipeline::totalVramBytes() const {
    uint64_t tot = surfacePatchBuf_.allocatedSize + activePatchQueueBuf_.allocatedSize +
                   screenQueueBuf_.allocatedSize + indirectCmdBuf_.allocatedSize +
                   waterWaveBuf_.allocatedSize + lightGridBuf_.allocatedSize + materialBuf_.allocatedSize +
                   primaryHitA_.allocatedBytes + primaryHitB_.allocatedBytes +
                   primaryAlbedoRough_.allocatedBytes + primaryShadingN_.allocatedBytes +
                   hdrColorImg_.allocatedBytes + skyHalfImg_.allocatedBytes +
                   froxelImg_.allocatedBytes + solarTileImg_.allocatedBytes;
    for (uint32_t i = 0; i < kFrameRingSize; ++i) {
        tot += uboBufs_[i].allocatedSize + skyUboBufs_[i].allocatedSize;
    }
    return tot;
}

bool OpticalEnginePipeline::recordDispatch(VkCommandBuffer cmd,
                                           uint32_t frameRingIndex,
                                           const scene::SceneDatabase& db,
                                           const acceleration::AccelerationStructureManager& asMgr,
                                           const OpticalBrickWorld& brickWorld,
                                           const OpticalDispatchConfig& cfg,
                                           uint64_t lastReadSerial,
                                           std::string* outError,
                                           resource::TextureAtlas* atlas,
                                           diagnostics::GpuTimestampProfiler* stageProfiler) {
    if (!device_ || !initialized() || asMgr.tlasHandle() == VK_NULL_HANDLE || !brickWorld.initialized()) {
        if (outError) *outError = "OpticalEnginePipeline / TLAS / OpticalBrickWorld 未就绪";
        return false;
    }
    resource::TextureAtlas* activeAtlas = (atlas && atlas->initialized()) ? atlas : &defaultAtlas_;
    if (!activeAtlas->recordUploadIfDirty(cmd, *reclaim_, lastReadSerial, outError)) return false;
    if (!syncMaterialBuffer(cmd, frameRingIndex, db, activeAtlas, lastReadSerial, outError)) return false;

    // 响应视频设置中“3D 体积云质量”分辨率切换
    const uint32_t cloudQ = ((cfg.uniforms.featureFlags & 1u) != 0u) ? ((cfg.uniforms.featureFlags >> 12u) & 3u) : 2u;
    const uint32_t desiredDiv = (cloudQ >= 3u) ? 2u : 3u;
    if (desiredDiv != cloudDivisor_) {
        const uint32_t newSkyW = std::max(1u, (width_ + desiredDiv - 1u) / desiredDiv);
        const uint32_t newSkyH = std::max(1u, (height_ + desiredDiv - 1u) / desiredDiv);
        OpticalImage newSky{};
        if (createImage2D(newSkyW, newSkyH, VK_FORMAT_R16G16B16A16_SFLOAT, newSky, outError)) {
            deferDestroyImage(skyHalfImg_, lastReadSerial);
            skyHalfImg_ = newSky;
            cloudDivisor_ = desiredDiv;
        }
    }

    const uint32_t ring = frameRingIndex % kFrameRingSize;
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    // 更新 64m x 64m 浅水波动域中心（按 8m 网格对齐，仅大幅移动时重置波动域防波纹漂移）
    const float snappedWaveX = std::floor(cfg.uniforms.camPos[0] / 8.0f) * 8.0f - 32.0f;
    const float snappedWaveZ = std::floor(cfg.uniforms.camPos[2] / 8.0f) * 8.0f - 32.0f;
    bool resetWaveGrid = (!waveOriginInit_) || (std::abs(snappedWaveX - waveOriginX_) > 16.0f) ||
                         (std::abs(snappedWaveZ - waveOriginZ_) > 16.0f);
    if (resetWaveGrid) {
        waveOriginX_ = snappedWaveX;
        waveOriginZ_ = snappedWaveZ;
        waveOriginInit_ = true;
    }

    OpticalFrameUniformsGpu ubo = cfg.uniforms;
    ubo.width = width_;
    ubo.height = height_;
    ubo.materialCount = static_cast<uint32_t>(db.materials().size());
    ubo.lightBvhNodeCount = brickWorld.lightBvhNodeCount();
    ubo.orderedLightCount = brickWorld.orderedLightCount();
    ubo.editEventCount = brickWorld.activeEditEventCount();
    ubo.waveOriginXZ[0] = cfg.forceSyntheticWave ? cfg.uniforms.waveOriginXZ[0] : waveOriginX_;
    ubo.waveOriginXZ[1] = cfg.forceSyntheticWave ? cfg.uniforms.waveOriginXZ[1] : waveOriginZ_;
    ubo.froxelW = kFroxelW;
    ubo.froxelH = kFroxelH;
    ubo.froxelD = kFroxelD;
    ubo.patchCapacity = kPatchCapacity;
    if (cfg.forceFullPatchScan || ubo.editEventCount > 0u) {
        ubo.solverFlags |= 1u;
    }
    device_->uploadToBuffer(uboBufs_[ring], &ubo, sizeof(ubo));

    // 同步 256B sky_clouds.comp 兼容 UBO（复刻 3D 雕塑云 + C2 Soft-Voronoi 雷暴云 + 末地星云！）
    render::PathTracerCameraFrame skyUbo{};
    std::memcpy(skyUbo.camPos, ubo.camPos, 12);
    skyUbo.tanHalfFovY = ubo.tanHalfFovY;
    std::memcpy(skyUbo.camRight, ubo.camRight, 12);
    skyUbo.aspect = ubo.aspect;
    std::memcpy(skyUbo.camUp, ubo.camUp, 12);
    skyUbo.exposure = ubo.exposure;
    std::memcpy(skyUbo.camForward, ubo.camForward, 12);
    skyUbo.tMax = ubo.tMax;
    std::memcpy(skyUbo.sunDir, ubo.sunDir, 12);
    skyUbo.sunAngularRadius = ubo.sunAngularRadius;
    std::memcpy(skyUbo.sunRadiance, ubo.sunRadiance, 12);
    skyUbo.pad0 = ubo.timeSec;
    std::memcpy(skyUbo.skyZenith, ubo.skyZenith, 12);
    std::memcpy(&skyUbo.pad1, &ubo.featureFlags, sizeof(uint32_t));
    std::memcpy(skyUbo.skyHorizon, ubo.skyHorizon, 12);
    skyUbo.pad2 = ubo.bloomScale;
    skyUbo.width = width_;
    skyUbo.height = height_;
    skyUbo.frameIndex = ubo.frameIndex;
    skyUbo.flags = ubo.weatherFlags;
    std::memcpy(skyUbo.lightningPos, ubo.lightningPos, 16);
    device_->uploadToBuffer(skyUboBufs_[ring], &skyUbo, sizeof(skyUbo));

    // 更新 24 绑定核心描述符集
    VkAccelerationStructureKHR tlas = asMgr.tlasHandle();
    VkWriteDescriptorSetAccelerationStructureKHR asWrite{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
    asWrite.accelerationStructureCount = 1u;
    asWrite.pAccelerationStructures = &tlas;

    VkDescriptorBufferInfo bUbo{uboBufs_[ring].handle, 0, sizeof(OpticalFrameUniformsGpu)};
    VkDescriptorBufferInfo bInst{asMgr.instanceMetaBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bMat{materialBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bRect{activeAtlas->rectBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bDir{brickWorld.secDirBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bMask{brickWorld.secMaskBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bVox{brickWorld.secVoxelBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bCube{brickWorld.cubeModelBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bLbvh{lightGridBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bLights{brickWorld.orderedLightBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bEdits{brickWorld.editEventBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bPatches{surfacePatchBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bActiveQ{activePatchQueueBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bScreenQ{screenQueueBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bWave{waterWaveBuf_.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bSubQ{brickWorld.subQuadBuffer(), 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo bBiome{brickWorld.biomeTintBuffer(), 0, VK_WHOLE_SIZE};

    VkDescriptorImageInfo iAtlas{activeAtlas->sampler(), activeAtlas->imageView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo iHitA{VK_NULL_HANDLE, primaryHitA_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iHitB{VK_NULL_HANDLE, primaryHitB_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iAlb{VK_NULL_HANDLE, primaryAlbedoRough_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iShN{VK_NULL_HANDLE, primaryShadingN_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iHdr{VK_NULL_HANDLE, hdrColorImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iSky{VK_NULL_HANDLE, skyHalfImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iFrox{VK_NULL_HANDLE, froxelImg_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo iTile{VK_NULL_HANDLE, solarTileImg_.view, VK_IMAGE_LAYOUT_GENERAL};

    VkDescriptorSet mainSet = mainDescSets_[ring];
    VkWriteDescriptorSet w[27]{};
    auto setB = [&](int i, uint32_t bind, VkDescriptorType ty, const VkDescriptorBufferInfo* bi) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mainSet, bind, 0, 1, ty, nullptr, bi, nullptr};
    };
    auto setI = [&](int i, uint32_t bind, VkDescriptorType ty, const VkDescriptorImageInfo* ii) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mainSet, bind, 0, 1, ty, ii, nullptr, nullptr};
    };
    setB(0, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, &bUbo);
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &asWrite, mainSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr, nullptr};
    setB(2, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bInst);
    setB(3, 3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bMat);
    setI(4, 4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &iAtlas);
    setB(5, 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bRect);
    setB(6, 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bDir);
    setB(7, 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bMask);
    setB(8, 8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bVox);
    setB(9, 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bCube);
    setB(10, 10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bLbvh);
    setB(11, 11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bLights);
    setB(12, 12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bEdits);
    setB(13, 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bPatches);
    setB(14, 14, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bActiveQ);
    setB(15, 15, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bScreenQ);
    setB(16, 16, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bWave);
    setI(17, 17, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iHitA);
    setI(18, 18, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iHitB);
    setI(19, 19, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iAlb);
    setI(20, 20, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iShN);
    setI(21, 21, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iHdr);
    setI(22, 22, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iSky);
    setI(23, 23, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iFrox);
    setB(24, 24, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bSubQ);
    setB(25, 25, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, &bBiome);
    setI(26, 26, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iTile);
    vk.UpdateDescriptorSets(dev, 27u, w, 0u, nullptr);

    // 更新 Sky 与 IndirectPrepare 描述符集
    VkDescriptorBufferInfo bSkyUbo{skyUboBufs_[ring].handle, 0, sizeof(render::PathTracerCameraFrame)};
    VkWriteDescriptorSet sw[2]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, skyDescSets_[ring], 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bSkyUbo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, skyDescSets_[ring], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &iSky, nullptr, nullptr},
    };
    vk.UpdateDescriptorSets(dev, 2u, sw, 0u, nullptr);

    VkDescriptorBufferInfo bInd{indirectCmdBuf_.handle, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet pw[3]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepDescSets_[ring], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bActiveQ, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepDescSets_[ring], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bScreenQ, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, prepDescSets_[ring], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bInd, nullptr},
    };
    vk.UpdateDescriptorSets(dev, 3u, pw, 0u, nullptr);

    auto memBarrier = [&](VkPipelineStageFlags srcS, VkAccessFlags srcA,
                          VkPipelineStageFlags dstS, VkAccessFlags dstA) {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = srcA;
        mb.dstAccessMask = dstA;
        vk.CmdPipelineBarrier(cmd, srcS, dstS, 0, 1, &mb, 0, nullptr, 0, nullptr);
    };

    // 首次转换全部内部图像至 GENERAL
    OpticalImage* allImgs[8] = {&primaryHitA_, &primaryHitB_, &primaryAlbedoRough_, &primaryShadingN_, &hdrColorImg_, &skyHalfImg_, &froxelImg_, &solarTileImg_};
    VkImageMemoryBarrier iBars[8]{};
    uint32_t barCount = 0u;
    for (OpticalImage* im : allImgs) {
        if (!im->initializedLayout) {
            iBars[barCount] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0,
                               VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                               im->handle, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            im->initializedLayout = true;
            ++barCount;
        }
    }
    if (barCount > 0u) {
        vk.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 0, nullptr, barCount, iBars);
    }

    const int32_t curLgOrgX = ((static_cast<int32_t>(std::floor(ubo.camPos[0])) >> 2) - 16) << 2;
    const int32_t curLgOrgY = ((static_cast<int32_t>(std::floor(ubo.camPos[1])) >> 2) - 8) << 2;
    const int32_t curLgOrgZ = ((static_cast<int32_t>(std::floor(ubo.camPos[2])) >> 2) - 16) << 2;
    const bool needRebuildLightGrid =
        resetLightFieldPending_ || (ubo.solverFlags & 2u) != 0u || (ubo.editEventCount > 0u) ||
        (curLgOrgX != cachedLightGridOrg_[0]) || (curLgOrgY != cachedLightGridOrg_[1]) || (curLgOrgZ != cachedLightGridOrg_[2]) ||
        (brickWorld.nearbyLightsRevision() != cachedLightGridRev_) ||
        (ubo.orderedLightCount != cachedLightGridCount_);

    // 重置表面光场/水波缓冲（世界切换或首帧初始化）
    if (resetLightFieldPending_ || (ubo.solverFlags & 2u) != 0u) {
        vk.CmdFillBuffer(cmd, surfacePatchBuf_.handle, 0, VK_WHOLE_SIZE, 0u);
        resetWaveGrid = true;
        resetLightFieldPending_ = false;
    }
    if (resetWaveGrid) {
        // waveStateA/B + caustic 清 0，waterLevelY 填 -1e6f (0xC9742400) 表示初始非水面
        vk.CmdFillBuffer(cmd, waterWaveBuf_.handle, 0, 65536ull * 20ull, 0u);
        vk.CmdFillBuffer(cmd, waterWaveBuf_.handle, 65536ull * 20ull, 65536ull * 4ull, 0xC9742400u);
    }
    // 清零本帧队列计数器（三维局部光源网格仅在玩家跨越 4m 边界或光源表变更时重建，稳态 98% 帧 0.00ms！）
    vk.CmdFillBuffer(cmd, activePatchQueueBuf_.handle, 0, 16u, 0u);
    vk.CmdFillBuffer(cmd, screenQueueBuf_.handle, 0, 16u, 0u);
    if (needRebuildLightGrid) {
        vk.CmdFillBuffer(cmd, lightGridBuf_.handle, 0, kLightGridBytes, 0u);
        cachedLightGridOrg_[0] = curLgOrgX;
        cachedLightGridOrg_[1] = curLgOrgY;
        cachedLightGridOrg_[2] = curLgOrgZ;
        cachedLightGridRev_ = brickWorld.nearbyLightsRevision();
        cachedLightGridCount_ = ubo.orderedLightCount;
    }
    memBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    auto markTs = [&](uint32_t q) {
        if (stageProfiler && stageProfiler->supported()) {
            stageProfiler->cmdWrite(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, q);
        }
    };
    markTs(0u);

    // ---- Stage 1.0: 按需更新三维局部光源网格 + 确定性重要度排序（零原子抢槽闪烁，稳态 0.00 ms！） ----
    if (needRebuildLightGrid && ubo.orderedLightCount > 0u) {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, solverPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        SolverPush sp4{4u, 0u, 0u, ubo.orderedLightCount};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp4), &sp4);
        vk.CmdDispatch(cmd, (ubo.orderedLightCount + 63u) / 64u, 1u, 1u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        // 确定性按索引/辐照度排序每个非空 4m 单元内的候选光源，彻底杜绝帧间抢槽闪烁！
        SolverPush sp5{5u, 0u, 0u, 16384u};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp5), &sp5);
        vk.CmdDispatch(cmd, 256u, 1u, 1u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    }

    // ---- Stage 1A: 3D 体积云天空穹顶预计算 ----
    {
        const uint32_t skyW = std::max(1u, (width_ + cloudDivisor_ - 1u) / cloudDivisor_);
        const uint32_t skyH = std::max(1u, (height_ + cloudDivisor_ - 1u) / cloudDivisor_);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, skyPipeLayout_, 0, 1, &skyDescSets_[ring], 0, nullptr);
        vk.CmdDispatch(cmd, (skyW + 7u) / 8u, (skyH + 7u) / 8u, 1u);
    }

    // ---- Stage 1B: 二维浅水波动方程 PDE + 精确矢量 Snell-Fresnel 前向焦散 ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, waterPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        WaterPush wp0{0u, waveParity_, cfg.syntheticWaterDepth, cfg.forceSyntheticWave ? 1u : 0u};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(wp0), &wp0);
        vk.CmdDispatch(cmd, 32u, 32u, 1u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        WaterPush wp1{1u, waveParity_, cfg.syntheticWaterDepth, cfg.forceSyntheticWave ? 1u : 0u};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(wp1), &wp1);
        vk.CmdDispatch(cmd, 32u, 32u, 1u);
        waveParity_ ^= 1u;
    }
    memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    markTs(1u);

    // ---- Stage 2: 原生 100% 全分辨率主可见性 + V-Buffer + 表面光元注册 + 镜面队列收集 ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, primaryPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        PrimaryPush pp{waveParity_, 0u, 0u, 0u};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pp), &pp);
        vk.CmdDispatch(cmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
    }
    memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    markTs(2u);

    // ---- Stage 3: 世界空间确定性表面光传输求解器 L = E + T L（双向编辑传播 + 同步 Jacobi 松弛） ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, solverPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);

        // 3A: 若存在双向体素编辑事件（拆墙/砌墙/放灯/灭灯/移除反射面），64 射线发现远近受影响面元！
        if (ubo.editEventCount > 0u) {
            SolverPush sp0{0u, 0u, 0u, 0u};
            vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp0), &sp0);
            vk.CmdDispatch(cmd, ubo.editEventCount, 1u, 1u);
            memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }

        // 3A.5: 视角无关的世界常驻光场预布种（围绕玩家全向 256 射线主动发现洞穴/室内/背后表面，转身零滞后！）
        {
            SolverPush sp6{6u, 0u, 0u, 256u};
            vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp6), &sp6);
            vk.CmdDispatch(cmd, 4u, 1u, 1u);
            memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }

        // 3B: 扫描活跃残差前沿与轮巡维护槽，构建活跃光元队列
        const uint32_t scanCount = (cfg.forceFullPatchScan || ubo.editEventCount > 0u) ? kPatchCapacity : 32768u;
        const uint32_t scanOffset = (scanCount == kPatchCapacity) ? 0u : rollingScanCursor_;
        rollingScanCursor_ = (rollingScanCursor_ + scanCount) & (kPatchCapacity - 1u);
        SolverPush sp1{1u, 0u, scanOffset, scanCount};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp1), &sp1);
        vk.CmdDispatch(cmd, (scanCount + 63u) / 64u, 1u, 1u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

        // 3C: 生成 GPU Indirect Dispatch 参数
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prepPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prepPipeLayout_, 0, 1, &prepDescSets_[ring], 0, nullptr);
        PrepPush prp{kMaxActivePatches, width_ * height_};
        vk.CmdPushConstants(cmd, prepPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(prp), &prp);
        vk.CmdDispatch(cmd, 1u, 1u, 1u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT);

        // 3D: 执行 K 轮确定性同步 Jacobi 算子松弛 + Commit（编辑帧自动增至至少 4 轮多弹射收缩！）
        const uint32_t sweeps = std::clamp(
            (ubo.editEventCount > 0u) ? std::max(cfg.solverSweeps, 4u) : cfg.solverSweeps, 1u, 32u);
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, solverPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        for (uint32_t s = 0u; s < sweeps; ++s) {
            // 每轮清零残差统计字段（offset=4, size=8），保证读取到的是最后一轮的精确算子残差！
            vk.CmdFillBuffer(cmd, activePatchQueueBuf_.handle, 4u, 8u, 0u);
            memBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

            SolverPush sp2{2u, 0u, 0u, 0u};
            vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp2), &sp2);
            vk.CmdDispatchIndirect(cmd, indirectCmdBuf_.handle, 0u);
            memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

            // 0.004ms 原子提交 Curr -> Prev，保证下轮/下帧 100% 同步无漂移！
            SolverPush sp3{3u, 0u, 0u, 0u};
            vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(sp3), &sp3);
            vk.CmdDispatchIndirect(cmd, indirectCmdBuf_.handle, 0u);
            memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        }
    }
    markTs(3u);

    // ---- Stage 4: 三维视锥体 Froxel 耦合介质散射 + 4x4 同平面边缘守卫太阳锥预分类（0.10 ms 砍掉 85% 冗余太阳阴影射线！） ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, froxelPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        uint32_t fPush0[4] = {0u, 0u, 0u, 0u};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fPush0), fPush0);
        vk.CmdDispatch(cmd, (kFroxelW + 7u) / 8u, (kFroxelH + 7u) / 8u, 1u);

        const uint32_t tileW = std::max(1u, (width_ + 3u) / 4u);
        const uint32_t tileH = std::max(1u, (height_ + 3u) / 4u);
        uint32_t fPush1[4] = {1u, tileW, tileH, 0u};
        vk.CmdPushConstants(cmd, mainPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(fPush1), fPush1);
        vk.CmdDispatch(cmd, (tileW + 7u) / 8u, (tileH + 7u) / 8u, 1u);
    }
    memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);

    // ---- Stage 5: 原生 100% 全分辨率直接光、太阳锥界分类、LightBVH 与空气视线守卫 GI ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, directGiPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        vk.CmdDispatch(cmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
    }
    memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    markTs(4u);

    // ---- Stage 6: 稀疏 Indirect 太阳 12 点圆盘半影队列 + 稀疏 Indirect 镜面/折射/色散波前队列 ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prepPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, prepPipeLayout_, 0, 1, &prepDescSets_[ring], 0, nullptr);
        PrepPush prp{kMaxActivePatches, width_ * height_};
        vk.CmdPushConstants(cmd, prepPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(prp), &prp);
        vk.CmdDispatch(cmd, 1u, 1u, 1u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT);

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, penumbraPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        vk.CmdDispatchIndirect(cmd, indirectCmdBuf_.handle, 16u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        markTs(5u);

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, specPipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        vk.CmdDispatchIndirect(cmd, indirectCmdBuf_.handle, 32u);
        memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        markTs(6u);
    }

    // ---- Stage 7: 原生 100% 全分辨率 Froxel 介质 + 3D 雨雪 + 大气透视合成 ----
    {
        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, composePipe_);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mainPipeLayout_, 0, 1, &mainSet, 0, nullptr);
        vk.CmdDispatch(cmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);
    }
    memBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    markTs(7u);

    return true;
}

void OpticalEnginePipeline::shutdown() {
    if (device_ && device_->initialized()) {
        destroyPipelines();
        for (uint32_t i = 0; i < kFrameRingSize; ++i) {
            device_->destroyBuffer(uboBufs_[i]);
            device_->destroyBuffer(skyUboBufs_[i]);
            device_->destroyBuffer(materialStagingBufs_[i]);
        }
        device_->destroyBuffer(materialBuf_);
        materialCapacityCount_ = 0u;
        uploadedMaterialRev_ = 0ull;
        device_->destroyBuffer(surfacePatchBuf_);
        device_->destroyBuffer(activePatchQueueBuf_);
        device_->destroyBuffer(screenQueueBuf_);
        device_->destroyBuffer(indirectCmdBuf_);
        device_->destroyBuffer(waterWaveBuf_);
        device_->destroyBuffer(lightGridBuf_);
        destroyImage(primaryHitA_);
        destroyImage(primaryHitB_);
        destroyImage(primaryAlbedoRough_);
        destroyImage(primaryShadingN_);
        destroyImage(hdrColorImg_);
        destroyImage(skyHalfImg_);
        destroyImage(froxelImg_);
        destroyImage(solarTileImg_);
        defaultAtlas_.shutdown();
    }
    device_ = nullptr;
    reclaim_ = nullptr;
    width_ = 0u;
    height_ = 0u;
    materialCapacityCount_ = 0u;
    uploadedMaterialRev_ = 0ull;
    resetLightFieldPending_ = true;
    waveOriginInit_ = false;
    cachedLightGridOrg_[0] = INT32_MIN;
    cachedLightGridRev_ = UINT64_MAX;
    cachedLightGridCount_ = UINT32_MAX;
}

}  // namespace mcptracer::optical
