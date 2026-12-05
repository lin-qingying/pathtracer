#include "present/world_frame_graph.h"

#include "diagnostics/diagnostics.h"
#include "bloom_pass_spv.h"
#include "final_tonemap_spv.h"
#include "nrd_to_fsr_compose_spv.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

namespace mcptracer::present {

namespace {

struct ComposePush {
    uint32_t width;
    uint32_t height;
    float zNear;
    float zFar;
    float denoisingRange;
    float exposure;
    uint32_t useDenoised;
    uint32_t pad;
};
static_assert(sizeof(ComposePush) == 32, "ComposePush size mismatch");

struct ToneMapPush {
    uint32_t width;
    uint32_t height;
    float exposure;
    float gammaInv;
    float bloomScale;
};
static_assert(sizeof(ToneMapPush) == 20, "ToneMapPush size mismatch");

struct BloomPush {
    uint32_t srcW;
    uint32_t srcH;
    uint32_t dstW;
    uint32_t dstH;
    uint32_t mode;
    float threshold;
};
static_assert(sizeof(BloomPush) == 24, "BloomPush size mismatch");

void normalize3(float v[3]) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-6f) {
        v[0] /= len; v[1] /= len; v[2] /= len;
    }
}

// 从标准列主序（OpenGL/JOML）view 矩阵提取世界空间右/上/前单位轴
void extractBasisFromColumnMajorView(const float view[16],
                                     float outRight[3],
                                     float outUp[3],
                                     float outForward[3]) {
    // 列主序矩阵 M[col * 4 + row]：行 0 = right，行 1 = up，-行 2 = forward
    outRight[0] = view[0];   outRight[1] = view[4];   outRight[2] = view[8];
    outUp[0]    = view[1];   outUp[1]    = view[5];   outUp[2]    = view[9];
    outForward[0] = -view[2]; outForward[1] = -view[6]; outForward[2] = -view[10];
    normalize3(outRight);
    normalize3(outUp);
    normalize3(outForward);
}

// 构造 NRD 所需列主序 LH 视图与投影矩阵（+Z 前向，与 PathTracer viewZ 符号一致）
void buildNrdMatrices(const float pos[3],
                      const float right[3],
                      const float up[3],
                      const float fwd[3],
                      float aspect,
                      float tanHalfFovY,
                      float zNear,
                      float zFar,
                      float outView[16],
                      float outProj[16]) {
    std::memset(outView, 0, 64);
    outView[0] = right[0]; outView[4] = right[1]; outView[8]  = right[2];
    outView[1] = up[0];    outView[5] = up[1];    outView[9]  = up[2];
    outView[2] = fwd[0];   outView[6] = fwd[1];   outView[10] = fwd[2];
    outView[12] = -(right[0] * pos[0] + right[1] * pos[1] + right[2] * pos[2]);
    outView[13] = -(up[0] * pos[0]    + up[1] * pos[1]    + up[2] * pos[2]);
    outView[14] = -(fwd[0] * pos[0]   + fwd[1] * pos[1]   + fwd[2] * pos[2]);
    outView[15] = 1.0f;

    std::memset(outProj, 0, 64);
    const float f = 1.0f / std::max(tanHalfFovY, 0.05f);
    outProj[0] = f / std::max(aspect, 0.1f);
    outProj[5] = f;
    outProj[10] = zFar / std::max(zFar - zNear, 1e-3f);
    outProj[11] = 1.0f;
    outProj[14] = -(zNear * zFar) / std::max(zFar - zNear, 1e-3f);
}

}  // namespace

WorldFrameGraph::~WorldFrameGraph() {
    shutdown();
}

bool WorldFrameGraph::createInternalImage(uint32_t w,
                                          uint32_t h,
                                          VkFormat fmt,
                                          InternalImage& outImg,
                                          std::string* outError) {
    outImg = InternalImage{};
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {std::max(1u, w), std::max(1u, h), 1u};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk.CreateImage(dev, &ici, nullptr, &outImg.image) != VK_SUCCESS) {
        if (outError) *outError = "创建 WorldFrameGraph 内部图像失败";
        return false;
    }

    VkMemoryRequirements req{};
    vk.GetImageMemoryRequirements(dev, outImg.image, &req);
    const uint32_t mt = device_->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        vk.DestroyImage(dev, outImg.image, nullptr);
        outImg = InternalImage{};
        if (outError) *outError = "找不到内部图像 DEVICE_LOCAL 内存类型";
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk.AllocateMemory(dev, &mai, nullptr, &outImg.memory) != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.image, nullptr);
        outImg = InternalImage{};
        if (outError) *outError = "分配内部图像显存失败";
        return false;
    }
    if (vk.BindImageMemory(dev, outImg.image, outImg.memory, 0) != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.image, nullptr);
        vk.FreeMemory(dev, outImg.memory, nullptr);
        outImg = InternalImage{};
        return false;
    }

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = outImg.image;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk.CreateImageView(dev, &vci, nullptr, &outImg.view) != VK_SUCCESS) {
        vk.DestroyImage(dev, outImg.image, nullptr);
        vk.FreeMemory(dev, outImg.memory, nullptr);
        outImg = InternalImage{};
        return false;
    }
    outImg.allocatedBytes = req.size;
    outImg.initializedLayout = false;
    device_->vramLedger().recordAlloc(diagnostics::VramCategory::TemporalHistory, req.size);
    return true;
}

void WorldFrameGraph::destroyInternalImage(InternalImage& img) {
    if (!device_ || !device_->initialized()) {
        img = InternalImage{};
        return;
    }
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    if (img.view) vk.DestroyImageView(dev, img.view, nullptr);
    if (img.image) vk.DestroyImage(dev, img.image, nullptr);
    if (img.memory) {
        vk.FreeMemory(dev, img.memory, nullptr);
        device_->vramLedger().recordFree(diagnostics::VramCategory::TemporalHistory, img.allocatedBytes);
    }
    img = InternalImage{};
}

bool WorldFrameGraph::createPostPipelines(std::string* outError) {
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    // 1. NRD -> FSR 合成管线（9 storage images 含 PrimaryAlbedo 重乘、ReactiveMask 与后置锐利 3D 雨雪层）
    {
        VkDescriptorSetLayoutBinding binds[9] = {};
        for (uint32_t i = 0; i < 9; ++i) {
            binds[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        }
        VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dsl.bindingCount = 9;
        dsl.pBindings = binds;
        if (vk.CreateDescriptorSetLayout(dev, &dsl, nullptr, &composeDsl_) != VK_SUCCESS) return false;

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ComposePush)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &composeDsl_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pcr;
        if (vk.CreatePipelineLayout(dev, &pl, nullptr, &composePipeLayout_) != VK_SUCCESS) return false;

        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = shaders::kNrdToFsrComposeSpvWordCount * sizeof(uint32_t);
        sm.pCode = shaders::kNrdToFsrComposeSpv;
        if (vk.CreateShaderModule(dev, &sm, nullptr, &composeModule_) != VK_SUCCESS) return false;

        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        st.module = composeModule_;
        st.pName = "main";
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = st;
        cp.layout = composePipeLayout_;
        if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, nullptr, &composePipeline_) != VK_SUCCESS) {
            if (outError) *outError = "创建 nrd_to_fsr_compose 管线失败";
            return false;
        }

        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 9u * kFrameRing};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kFrameRing;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &ps;
        if (vk.CreateDescriptorPool(dev, &dp, nullptr, &composePool_) != VK_SUCCESS) return false;

        VkDescriptorSetLayout lays[kFrameRing];
        for (uint32_t i = 0; i < kFrameRing; ++i) lays[i] = composeDsl_;
        VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAi.descriptorPool = composePool_;
        dsAi.descriptorSetCount = kFrameRing;
        dsAi.pSetLayouts = lays;
        if (vk.AllocateDescriptorSets(dev, &dsAi, composeSets_) != VK_SUCCESS) return false;
    }

    // 2. Final ToneMap 管线（6 storage images: fsrHdr, outSrgb, bloom 1/2, 1/4, 1/8, 1/16 + ToneMapPush）
    {
        VkDescriptorSetLayoutBinding binds[6] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dsl.bindingCount = 6;
        dsl.pBindings = binds;
        if (vk.CreateDescriptorSetLayout(dev, &dsl, nullptr, &tonemapDsl_) != VK_SUCCESS) return false;

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ToneMapPush)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &tonemapDsl_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pcr;
        if (vk.CreatePipelineLayout(dev, &pl, nullptr, &tonemapPipeLayout_) != VK_SUCCESS) return false;

        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = shaders::kFinalTonemapSpvWordCount * sizeof(uint32_t);
        sm.pCode = shaders::kFinalTonemapSpv;
        if (vk.CreateShaderModule(dev, &sm, nullptr, &tonemapModule_) != VK_SUCCESS) return false;

        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        st.module = tonemapModule_;
        st.pName = "main";
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = st;
        cp.layout = tonemapPipeLayout_;
        if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, nullptr, &tonemapPipeline_) != VK_SUCCESS) {
            if (outError) *outError = "创建 final_tonemap 管线失败";
            return false;
        }

        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 6u * kFrameRing};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kFrameRing;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &ps;
        if (vk.CreateDescriptorPool(dev, &dp, nullptr, &tonemapPool_) != VK_SUCCESS) return false;

        VkDescriptorSetLayout lays[kFrameRing];
        for (uint32_t i = 0; i < kFrameRing; ++i) lays[i] = tonemapDsl_;
        VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAi.descriptorPool = tonemapPool_;
        dsAi.descriptorSetCount = kFrameRing;
        dsAi.pSetLayouts = lays;
        if (vk.AllocateDescriptorSets(dev, &dsAi, tonemapSets_) != VK_SUCCESS) return false;
    }

    // 3. 8-Pass 4 级可分离高斯光学辉光金字塔管线（每帧 8 个独立 DescriptorSet 防冲突）
    {
        VkDescriptorSetLayoutBinding binds[2] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo dsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dsl.bindingCount = 2;
        dsl.pBindings = binds;
        if (vk.CreateDescriptorSetLayout(dev, &dsl, nullptr, &bloomDsl_) != VK_SUCCESS) return false;

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(BloomPush)};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &bloomDsl_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pcr;
        if (vk.CreatePipelineLayout(dev, &pl, nullptr, &bloomPipeLayout_) != VK_SUCCESS) return false;

        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = shaders::kBloomPassSpvWordCount * sizeof(uint32_t);
        sm.pCode = shaders::kBloomPassSpv;
        if (vk.CreateShaderModule(dev, &sm, nullptr, &bloomModule_) != VK_SUCCESS) return false;

        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        st.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        st.module = bloomModule_;
        st.pName = "main";
        VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cp.stage = st;
        cp.layout = bloomPipeLayout_;
        if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, nullptr, &bloomPipeline_) != VK_SUCCESS) {
            if (outError) *outError = "创建 bloom_pass 管线失败";
            return false;
        }

        const uint32_t kBloomSets = kFrameRing * 8u;
        VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u * kBloomSets};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kBloomSets;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &ps;
        if (vk.CreateDescriptorPool(dev, &dp, nullptr, &bloomPool_) != VK_SUCCESS) return false;

        VkDescriptorSetLayout lays[kFrameRing * 8];
        for (uint32_t i = 0; i < kBloomSets; ++i) lays[i] = bloomDsl_;
        VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAi.descriptorPool = bloomPool_;
        dsAi.descriptorSetCount = kBloomSets;
        dsAi.pSetLayouts = lays;
        if (vk.AllocateDescriptorSets(dev, &dsAi, bloomSets_) != VK_SUCCESS) return false;
    }
    return true;
}

void WorldFrameGraph::destroyPostPipelines() {
    if (!device_ || !device_->initialized()) return;
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    if (composePool_) vk.DestroyDescriptorPool(dev, composePool_, nullptr);
    if (composePipeline_) vk.DestroyPipeline(dev, composePipeline_, nullptr);
    if (composeModule_) vk.DestroyShaderModule(dev, composeModule_, nullptr);
    if (composePipeLayout_) vk.DestroyPipelineLayout(dev, composePipeLayout_, nullptr);
    if (composeDsl_) vk.DestroyDescriptorSetLayout(dev, composeDsl_, nullptr);

    if (bloomPool_) vk.DestroyDescriptorPool(dev, bloomPool_, nullptr);
    if (bloomPipeline_) vk.DestroyPipeline(dev, bloomPipeline_, nullptr);
    if (bloomModule_) vk.DestroyShaderModule(dev, bloomModule_, nullptr);
    if (bloomPipeLayout_) vk.DestroyPipelineLayout(dev, bloomPipeLayout_, nullptr);
    if (bloomDsl_) vk.DestroyDescriptorSetLayout(dev, bloomDsl_, nullptr);

    if (tonemapPool_) vk.DestroyDescriptorPool(dev, tonemapPool_, nullptr);
    if (tonemapPipeline_) vk.DestroyPipeline(dev, tonemapPipeline_, nullptr);
    if (tonemapModule_) vk.DestroyShaderModule(dev, tonemapModule_, nullptr);
    if (tonemapPipeLayout_) vk.DestroyPipelineLayout(dev, tonemapPipeLayout_, nullptr);
    if (tonemapDsl_) vk.DestroyDescriptorSetLayout(dev, tonemapDsl_, nullptr);

    composePool_ = VK_NULL_HANDLE; composePipeline_ = VK_NULL_HANDLE;
    composeModule_ = VK_NULL_HANDLE; composePipeLayout_ = VK_NULL_HANDLE; composeDsl_ = VK_NULL_HANDLE;
    bloomPool_ = VK_NULL_HANDLE; bloomPipeline_ = VK_NULL_HANDLE;
    bloomModule_ = VK_NULL_HANDLE; bloomPipeLayout_ = VK_NULL_HANDLE; bloomDsl_ = VK_NULL_HANDLE;
    tonemapPool_ = VK_NULL_HANDLE; tonemapPipeline_ = VK_NULL_HANDLE;
    tonemapModule_ = VK_NULL_HANDLE; tonemapPipeLayout_ = VK_NULL_HANDLE; tonemapDsl_ = VK_NULL_HANDLE;
}

bool WorldFrameGraph::rebuildResolutionResources(uint32_t renderW,
                                                 uint32_t renderH,
                                                 uint32_t displayW,
                                                 uint32_t displayH,
                                                 bool needLegacyMonteCarlo,
                                                 std::string* outError) {
    // 有限超时等待当前在途帧完成后再重建历史上下文，绝不使用无界等待
    if (lastRenderSerial_ > 0) {
        PtStatus ws = timeline_.waitForSerial(lastRenderSerial_, 2000);
        if (ws != PT_OK) {
            if (outError) *outError = "缩放重建时等待上一帧 Timeline 超时";
            return false;
        }
        reclaim_.poll(timeline_);
    }

    for (uint32_t i = 0; i < kFrameRing; ++i) {
        profilerSlotSerial_[i] = 0;
    }
    fsr2_.shutdown();
    nrdRelax_.shutdown();
    rtxdiSampler_.shutdown();
    legacyMcReady_ = false;
    destroyInternalImage(bloomSixteenthB_);
    destroyInternalImage(bloomSixteenthA_);
    destroyInternalImage(bloomEighthB_);
    destroyInternalImage(bloomEighthA_);
    destroyInternalImage(bloomQuarterB_);
    destroyInternalImage(bloomQuarterA_);
    destroyInternalImage(bloomHalfB_);
    destroyInternalImage(bloomHalfA_);
    destroyInternalImage(fsrOutHdr_);
    destroyInternalImage(fsrInReactive_);
    destroyInternalImage(fsrInNdcDepth_);
    destroyInternalImage(fsrInHdr_);
    destroyInternalImage(nrdOutSpec_);
    destroyInternalImage(nrdOutDiff_);
    destroyInternalImage(ptScratchOutput_);

    // 1. 始终维护 100% 原生显示分辨率自研确定性光学物理引擎（displayW x displayH，0 降噪税、0 超分模糊！）
    if (!optPipe_.initialized()) {
        if (!optPipe_.init(*device_, reclaim_, displayW, displayH, outError)) return false;
    } else {
        if (!optPipe_.resize(displayW, displayH, lastRenderSerial_, outError)) return false;
    }

    const uint32_t halfW = std::max(1u, displayW / 2u);
    const uint32_t halfH = std::max(1u, displayH / 2u);
    const uint32_t qtrW  = std::max(1u, halfW / 2u);
    const uint32_t qtrH  = std::max(1u, halfH / 2u);
    const uint32_t e8W   = std::max(1u, qtrW / 2u);
    const uint32_t e8H   = std::max(1u, qtrH / 2u);
    const uint32_t s16W  = std::max(1u, e8W / 2u);
    const uint32_t s16H  = std::max(1u, e8H / 2u);
    if (!createInternalImage(halfW, halfH, VK_FORMAT_R16G16B16A16_SFLOAT, bloomHalfA_, outError) ||
        !createInternalImage(halfW, halfH, VK_FORMAT_R16G16B16A16_SFLOAT, bloomHalfB_, outError) ||
        !createInternalImage(qtrW, qtrH, VK_FORMAT_R16G16B16A16_SFLOAT, bloomQuarterA_, outError) ||
        !createInternalImage(qtrW, qtrH, VK_FORMAT_R16G16B16A16_SFLOAT, bloomQuarterB_, outError) ||
        !createInternalImage(e8W, e8H, VK_FORMAT_R16G16B16A16_SFLOAT, bloomEighthA_, outError) ||
        !createInternalImage(e8W, e8H, VK_FORMAT_R16G16B16A16_SFLOAT, bloomEighthB_, outError) ||
        !createInternalImage(s16W, s16H, VK_FORMAT_R16G16B16A16_SFLOAT, bloomSixteenthA_, outError) ||
        !createInternalImage(s16W, s16H, VK_FORMAT_R16G16B16A16_SFLOAT, bloomSixteenthB_, outError)) {
        return false;
    }

    // 2. 仅当用户显式切换至参考无偏蒙特卡洛模式时才按需初始化 PT + NRD RELAX + FSR 2（默认光学模式立省 ~170 MiB 显存！）
    if (needLegacyMonteCarlo) {
        if (!ptPipe_.initialized()) {
            if (!ptPipe_.init(*device_, reclaim_, renderW, renderH, outError)) return false;
        } else {
            if (!ptPipe_.resize(renderW, renderH, lastRenderSerial_, outError)) return false;
        }
        if (!createInternalImage(renderW, renderH, VK_FORMAT_R8G8B8A8_UNORM, ptScratchOutput_, outError) ||
            !createInternalImage(renderW, renderH, VK_FORMAT_R16G16B16A16_SFLOAT, nrdOutDiff_, outError) ||
            !createInternalImage(renderW, renderH, VK_FORMAT_R16G16B16A16_SFLOAT, nrdOutSpec_, outError) ||
            !createInternalImage(renderW, renderH, VK_FORMAT_R16G16B16A16_SFLOAT, fsrInHdr_, outError) ||
            !createInternalImage(renderW, renderH, VK_FORMAT_R32_SFLOAT, fsrInNdcDepth_, outError) ||
            !createInternalImage(renderW, renderH, VK_FORMAT_R8_UNORM, fsrInReactive_, outError) ||
            !createInternalImage(displayW, displayH, VK_FORMAT_R16G16B16A16_SFLOAT, fsrOutHdr_, outError)) {
            return false;
        }
        if (!nrdRelax_.init(*device_, renderW, renderH, outError)) return false;
        temporal::Fsr2InitConfig fCfg{};
        fCfg.maxRenderWidth = renderW;
        fCfg.maxRenderHeight = renderH;
        fCfg.displayWidth = displayW;
        fCfg.displayHeight = displayH;
        fCfg.hdrInput = true;
        fCfg.depthInverted = false;
        if (!fsr2_.init(*device_, fCfg, outError)) return false;
        legacyMcReady_ = true;
    }

    renderW_ = renderW;
    renderH_ = renderH;
    displayW_ = displayW;
    displayH_ = displayH;
    hasPrevFrame_ = false;
    return true;
}

bool WorldFrameGraph::init(device::RtDevice& device,
                           uint32_t renderWidth,
                           uint32_t renderHeight,
                           uint32_t displayWidth,
                           uint32_t displayHeight,
                           std::string* outError) {
    shutdown();
    if (!device.initialized() || renderWidth == 0 || renderHeight == 0 ||
        displayWidth == 0 || displayHeight == 0) {
        if (outError) *outError = "WorldFrameGraph::init 参数无效";
        return false;
    }
    device_ = &device;

    if (timeline_.init(device, 2000, outError) != PT_OK) {
        shutdown();
        return false;
    }
    if (!atlas_.init(device, 1024u, 1024u, outError)) {
        shutdown();
        return false;
    }
    acceleration::AsManagerConfig asCfg{};
    asCfg.vertexArenaPageBytes = 16u * 1024u * 1024u;
    asCfg.blasArenaPageBytes = 16u * 1024u * 1024u;
    asCfg.scratchBufferBytes = 16u * 1024u * 1024u;
    asCfg.stagingRingBytes = 32u * 1024u * 1024u;
    asCfg.maxArenaPages = 96u;
    if (!asMgr_.init(device, timeline_, reclaim_, asCfg, outError)) {
        shutdown();
        return false;
    }
    asMgr_.setSkipFullCubeTriangles(true);  // 默认激活纯微 BLAS + 稀疏 64 位光学砖块引擎！
    if (!brickWorld_.init(device, reclaim_, 16u * 1024u * 1024u, outError)) {
        shutdown();
        return false;
    }
    if (!createPostPipelines(outError)) {
        shutdown();
        return false;
    }
    if (!rebuildResolutionResources(displayWidth, displayHeight, displayWidth, displayHeight, false, outError)) {
        shutdown();
        return false;
    }
    for (uint32_t i = 0; i < kFrameRing; ++i) {
        gpuProfilers_[i].init(device, 8u);
        optStageProfilers_[i].init(device, 8u);
        profilerSlotSerial_[i] = 0;
    }

    activeOpticalMode_ = true;
    initialized_ = true;
    diagnostics::logInfo("present",
                         "WorldFrameGraph 初始化就绪: NATIVE %ux%u (自研确定性光学物理引擎: 64-bit OpticalBrick + LightBVH + SurfacePatch L=E+TL + 浅水波动焦散 + 稀疏波前队列, 0 NRD/FSR2)",
                         displayW_, displayH_);
    return true;
}

bool WorldFrameGraph::resize(uint32_t renderWidth,
                             uint32_t renderHeight,
                             uint32_t displayWidth,
                             uint32_t displayHeight,
                             std::string* outError) {
    if (!initialized_) return false;
    if (renderWidth == renderW_ && renderHeight == renderH_ &&
        displayWidth == displayW_ && displayHeight == displayH_) {
        return true;
    }
    return rebuildResolutionResources(renderWidth, renderHeight, displayWidth, displayHeight, legacyMcReady_, outError);
}

void WorldFrameGraph::setWorldEpoch(uint64_t newEpoch) {
    pendingSectionTxs_.clear();
    db_.setWorldEpoch(newEpoch);
    brickWorld_.resetWorld();
    optPipe_.requestResetLightField();
    hasPrevFrame_ = false;
}

void WorldFrameGraph::setResourceEpoch(uint64_t newEpoch) {
    db_.setResourceEpoch(newEpoch);
    hasPrevFrame_ = false;
}

void WorldFrameGraph::setMaterial(const MaterialRecord& rec) {
    scene::GpuMaterial m{};
    m.albedo[0] = rec.albedo_r;
    m.albedo[1] = rec.albedo_g;
    m.albedo[2] = rec.albedo_b;
    m.roughness = rec.roughness;
    m.emissive[0] = rec.emissive_r;
    m.emissive[1] = rec.emissive_g;
    m.emissive[2] = rec.emissive_b;
    m.metallic = rec.metallic;
    m.absorption[0] = rec.absorption_r;
    m.absorption[1] = rec.absorption_g;
    m.absorption[2] = rec.absorption_b;
    m.ior = rec.ior > 1.0f ? rec.ior : 1.5f;
    m.alphaMode = rec.alpha_mode;
    m.flags = rec.flags;
    m.albedoTexId = rec.albedo_tex_id;
    db_.setMaterial(rec.material_id, m);
}

void WorldFrameGraph::setBlockCube(uint32_t blockstateId,
                                   const uint32_t faceMaterials[6],
                                   uint32_t packedOccAndUv,
                                   uint32_t modelKind,
                                   float fluidHeight) {
    scene::BlockModelDef def{};
    def.blockstateId = blockstateId;
    def.kind = static_cast<scene::ModelKind>(modelKind);
    for (int f = 0; f < 6; ++f) def.faceMaterials[f] = faceMaterials[f];
    def.occlusionMask = static_cast<uint8_t>(packedOccAndUv & 0x3Fu);
    def.faceUvCodes = (packedOccAndUv >> 8u) & 0x3FFFFu;
    def.fluidHeight = (fluidHeight > 0.01f && fluidHeight <= 1.0f) ? fluidHeight : 0.875f;
    db_.setBlockModel(def);
}

bool WorldFrameGraph::setBlockCustomMesh(uint32_t blockstateId,
                                         uint8_t occlusionMask,
                                         const void* triData,
                                         uint32_t triCount) {
    if (blockstateId == 0u || (!triData && triCount > 0u) || triCount > 8192u) {
        return false;
    }
    static_assert(sizeof(scene::ModelTriangle) == 80, "ModelTriangle must match 80B wire layout");
    scene::BlockModelDef def{};
    def.blockstateId = blockstateId;
    def.kind = (triCount > 0u) ? scene::ModelKind::CustomMesh : scene::ModelKind::Air;
    def.occlusionMask = occlusionMask;
    def.customTriangles.resize(triCount);
    if (triCount > 0u) {
        std::memcpy(def.customTriangles.data(), triData,
                    static_cast<size_t>(triCount) * sizeof(scene::ModelTriangle));
    }
    db_.setBlockModel(def);
    return true;
}

bool WorldFrameGraph::syncEntities(const void* entityData, uint32_t entityCount) {
    struct WireEntity {
        uint32_t entityId;
        uint32_t modelId;
        uint32_t materialOverrideId;
        uint32_t flags;
        float currMat[12];
        float prevMat[12];
    };
    static_assert(sizeof(WireEntity) == 112, "WireEntity must be 112 bytes");
    if ((!entityData && entityCount > 0u) || entityCount > 4096u) {
        return false;
    }
    std::vector<scene::EntityRecord> snapshot;
    snapshot.reserve(entityCount);
    const auto* src = static_cast<const WireEntity*>(entityData);
    activeLightningPos_[0] = 0.0f;
    activeLightningPos_[1] = 0.0f;
    activeLightningPos_[2] = 0.0f;
    activeLightningPos_[3] = 0.0f;
    for (uint32_t i = 0; i < entityCount; ++i) {
        scene::EntityRecord rec{};
        rec.id = src[i].entityId;
        rec.modelId = src[i].modelId;
        rec.materialOverrideId = src[i].materialOverrideId;
        rec.flags = src[i].flags;
        std::memcpy(rec.currentTransform, src[i].currMat, 12 * sizeof(float));
        rec.currentTransform[12] = 0.0f; rec.currentTransform[13] = 0.0f;
        rec.currentTransform[14] = 0.0f; rec.currentTransform[15] = 1.0f;
        std::memcpy(rec.previousTransform, src[i].prevMat, 12 * sizeof(float));
        rec.previousTransform[12] = 0.0f; rec.previousTransform[13] = 0.0f;
        rec.previousTransform[14] = 0.0f; rec.previousTransform[15] = 1.0f;
        // 捕获最近活跃雷击实体的精确 3D 世界坐标（flags bit1=落地主雷, bit2=云内分散蜘蛛闪电），驱动 3D 体积云内紫电透光与局部亮度变化！
        if ((src[i].flags & 2u) != 0u && activeLightningPos_[3] < 0.95f) {
            activeLightningPos_[0] = src[i].currMat[3];
            activeLightningPos_[1] = src[i].currMat[7];
            activeLightningPos_[2] = src[i].currMat[11];
            activeLightningPos_[3] = 1.0f;
        } else if ((src[i].flags & 4u) != 0u && activeLightningPos_[3] < 0.5f) {
            activeLightningPos_[0] = src[i].currMat[3];
            activeLightningPos_[1] = src[i].currMat[7];
            activeLightningPos_[2] = src[i].currMat[11];
            activeLightningPos_[3] = 0.85f;
        }
        snapshot.push_back(rec);
    }
    db_.replaceAllEntities(snapshot);
    return true;
}

bool WorldFrameGraph::setAtlasSubImage(uint32_t texId, uint32_t x, uint32_t y,
                                       uint32_t w, uint32_t h, const uint8_t* rgba8) {
    return atlas_.setSubImage(texId, x, y, w, h, rgba8);
}

void WorldFrameGraph::requestDiagnosticCapture(const char* outBmpPath) {
    if (outBmpPath && outBmpPath[0] != '\0') {
        pendingCaptureBmpPath_ = outBmpPath;
    }
}

namespace {

bool writeRgba8BmpTopDown(const char* path, const uint8_t* rgba, uint32_t width, uint32_t height) {
    if (!path || !rgba || width == 0 || height == 0) return false;
    const uint32_t rowBytes = width * 4u;
    const uint32_t dataSize = rowBytes * height;
    const uint32_t headerSize = 54u;
    uint8_t hdr[54] = {};
    hdr[0] = 'B'; hdr[1] = 'M';
    const uint32_t fileSize = headerSize + dataSize;
    std::memcpy(hdr + 2, &fileSize, 4);
    std::memcpy(hdr + 10, &headerSize, 4);
    const uint32_t infoSize = 40u;
    std::memcpy(hdr + 14, &infoSize, 4);
    std::memcpy(hdr + 18, &width, 4);
    const int32_t negH = -static_cast<int32_t>(height);  // 负高度表示顶行优先，匹配 Vulkan 坐标
    std::memcpy(hdr + 22, &negH, 4);
    const uint16_t planes = 1u, bpp = 32u;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);

    std::vector<uint8_t> bgra(dataSize);
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
        bgra[i * 4 + 0] = rgba[i * 4 + 2];
        bgra[i * 4 + 1] = rgba[i * 4 + 1];
        bgra[i * 4 + 2] = rgba[i * 4 + 0];
        bgra[i * 4 + 3] = 255u;
    }
    FILE* f = nullptr;
    fopen_s(&f, path, "wb");
    if (!f) return false;
    const bool ok = (std::fwrite(hdr, 1, headerSize, f) == headerSize) &&
                    (std::fwrite(bgra.data(), 1, dataSize, f) == dataSize);
    std::fclose(f);
    return ok;
}

}  // namespace

bool WorldFrameGraph::submitSectionFullPage(const SectionFullPage& page) {
    if (page.header.magic != FRAME_MAGIC || page.header.version != FRAME_VERSION) return false;
    if (page.header.world_epoch != db_.worldEpoch()) return true;  // 静默忽略旧 epoch 过期页
    if (page.header.total_pages != 4u || page.header.page_index >= 4u) return false;
    if (page.offset + page.count > 4096u || page.count > 1024u) return false;

    const uint64_t txId = page.header.transaction_id;
    auto& tx = pendingSectionTxs_[txId];
    if (tx.receivedMask == 0u) {
        tx.worldEpoch = page.header.world_epoch;
        tx.transactionId = txId;
        tx.key = scene::SectionKey{page.coord.sec_x, page.coord.sec_y, page.coord.sec_z};
        tx.sectionFlags = page.coord.flags;
    }
    std::memcpy(tx.blocks.data() + page.offset, page.blockstate_ids,
                static_cast<size_t>(page.count) * sizeof(uint32_t));
    tx.receivedMask |= (1u << page.header.page_index);

    // 4 页收齐后原子发布至 SceneDatabase（sectionFlags bit0=1 表示玩家实时放置/挖掘/红石 tick，直入零延迟高优车道！）
    if (tx.receivedMask == 0xFu) {
        db_.setSectionFull(tx.key, tx.blocks.data(), (tx.sectionFlags & 1u) != 0u);
        pendingSectionTxs_.erase(txId);
    }
    return true;
}

bool WorldFrameGraph::submitSectionDeltaPage(const SectionDeltaPage& page) {
    if (page.header.magic != FRAME_MAGIC || page.header.version != FRAME_VERSION) return false;
    if (page.header.world_epoch != db_.worldEpoch()) return true;
    if (page.header.record_count > 256u) return false;

    scene::BlockDelta deltas[256];
    for (uint32_t i = 0; i < page.header.record_count; ++i) {
        deltas[i].localIndex = page.updates[i].local_index;
        deltas[i].blockstateId = page.updates[i].blockstate_id;
    }
    return db_.applySectionDelta(
        scene::SectionKey{page.coord.sec_x, page.coord.sec_y, page.coord.sec_z},
        deltas, page.header.record_count);
}

bool WorldFrameGraph::submitSectionUnloadBatch(const SectionUnloadBatch& batch) {
    if (batch.header.magic != FRAME_MAGIC || batch.header.version != FRAME_VERSION) return false;
    if (batch.header.world_epoch != db_.worldEpoch()) return true;
    if (batch.header.record_count > 128u) return false;

    for (uint32_t i = 0; i < batch.header.record_count; ++i) {
        db_.unloadSection(scene::SectionKey{
            batch.coords[i].sec_x, batch.coords[i].sec_y, batch.coords[i].sec_z});
    }
    return true;
}

void WorldFrameGraph::submitSectionDirect(int32_t sx, int32_t sy, int32_t sz,
                                          uint32_t flags, const uint32_t* blocks4096) {
    if (!blocks4096) return;
    db_.setSectionFull(scene::SectionKey{sx, sy, sz}, blocks4096, (flags & 1u) != 0u);
}

void WorldFrameGraph::updateBiomeChunk(int32_t chunkX, int32_t chunkZ, const uint32_t* rgbTriplets48) {
    db_.setBiomeChunkTints(chunkX, chunkZ, rgbTriplets48);
}

PtStatus WorldFrameGraph::renderAndSubmitWorldFrame(SharedOutputPool& outputPool,
                                                    const FrameSnapshot& snap,
                                                    uint32_t maxBounces,
                                                    uint32_t spp,
                                                    float sharpness,
                                                    uint64_t* outEpoch,
                                                    uint32_t* outSlotIndex,
                                                    std::string* outError) {
    if (!initialized_) return PT_ERR_NOT_INITIALIZED;
    if (snap.header.magic != FRAME_MAGIC || snap.header.version != FRAME_VERSION) {
        if (outError) *outError = "FrameSnapshot magic/version 不匹配";
        return PT_ERR_INVALID_ARG;
    }

    constexpr uint32_t kDefaultFeatureFlags =
        0x000007FFu | (2u << 12u) | (0u << 14u) | (170u << 16u);
    const uint32_t featureFlags = ((snap.reserved & 1u) != 0u) ? snap.reserved : kDefaultFeatureFlags;
    const bool useOpticalEngine = ((featureFlags & 2u) != 0u) && (spp < 8u && maxBounces < 12u);

    const uint32_t targetDisplayW = (snap.output_width > 0) ? snap.output_width : outputPool.activeWidth();
    const uint32_t targetDisplayH = (snap.output_height > 0) ? snap.output_height : outputPool.activeHeight();
    // 自研确定性光学物理引擎始终以 100% 原生显示分辨率渲染，彻底淘汰低分超分糊边！
    const uint32_t targetRenderW = useOpticalEngine
        ? targetDisplayW
        : std::clamp((snap.render_width > 0) ? snap.render_width : targetDisplayW, 64u, targetDisplayW);
    const uint32_t targetRenderH = useOpticalEngine
        ? targetDisplayH
        : std::clamp((snap.render_height > 0) ? snap.render_height : targetDisplayH, 64u, targetDisplayH);

    const bool needLegacyMc = !useOpticalEngine;
    if (targetRenderW != renderW_ || targetRenderH != renderH_ ||
        targetDisplayW != displayW_ || targetDisplayH != displayH_ ||
        (needLegacyMc && !legacyMcReady_)) {
        if (!rebuildResolutionResources(targetRenderW, targetRenderH, targetDisplayW, targetDisplayH, needLegacyMc, outError)) {
            return PT_ERR_VULKAN_FAILED;
        }
    }
    if (useOpticalEngine != activeOpticalMode_) {
        activeOpticalMode_ = useOpticalEngine;
        asMgr_.setSkipFullCubeTriangles(useOpticalEngine);
        if (useOpticalEngine) optPipe_.requestResetLightField();
    }

    RtSlotAcquire acq{};
    PtStatus st = outputPool.acquireRtSlot(snap.frame_sequence, acq);
    if (st != PT_OK) return st;

    const uint64_t serial = timeline_.allocateSerial();
    const uint32_t fIdx = frameCounter_++;
    const uint32_t ring = fIdx % kFrameRing;
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    // 0. 非阻塞回收并读取该 ring 槽上一轮已完成的真实 GPU 硬件时间戳（零等待）
    const uint64_t completedSerial = timeline_.queryCompletedSerial();
    if (gpuProfilers_[ring].supported() && profilerSlotSerial_[ring] > 0 &&
        completedSerial >= profilerSlotSerial_[ring]) {
        double gAs = 0.0, gPt = 0.0, gNrd = 0.0, gFsr = 0.0, gTot = 0.0;
        if (gpuProfilers_[ring].readDurationMs(0, 1, gAs) &&
            gpuProfilers_[ring].readDurationMs(1, 2, gPt) &&
            gpuProfilers_[ring].readDurationMs(2, 3, gNrd) &&
            gpuProfilers_[ring].readDurationMs(3, 4, gFsr) &&
            gpuProfilers_[ring].readDurationMs(0, 5, gTot)) {
            accumGpuAsMs_ += gAs;
            accumGpuPtMs_ += gPt;
            accumGpuNrdMs_ += gNrd;
            accumGpuFsrMs_ += gFsr;
            accumGpuTotalMs_ += gTot;
            ++accumGpuSamples_;
        }
        if (activeOpticalMode_ && optStageProfilers_[ring].supported()) {
            double sMs[7]{};
            bool allOk = true;
            for (int k = 0; k < 7; ++k) {
                if (!optStageProfilers_[ring].readDurationMs(k, k + 1, sMs[k])) {
                    allOk = false;
                    break;
                }
            }
            if (allOk) {
                for (int k = 0; k < 7; ++k) accumOptStageMs_[k] += sMs[k];
                ++accumOptSamples_;
            }
        }
        profilerSlotSerial_[ring] = 0;
    }
    const bool writeTs = gpuProfilers_[ring].supported();
    if (writeTs) {
        gpuProfilers_[ring].cmdReset(acq.cmdBuffer);
        if (useOpticalEngine && optStageProfilers_[ring].supported()) {
            optStageProfilers_[ring].cmdReset(acq.cmdBuffer);
        }
        gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0);
    }

    // 1. 增量场景更新：
    // - 确定性光学物理引擎模式：初载快速铺满 24 视距（32/帧），稳态加载后收紧至 4/帧（< 0.6ms CPU 零拖帧），玩家编辑始终 0 延迟优先车道！
    const auto cpuAsT0 = std::chrono::steady_clock::now();
    const uint32_t loadedSecs = asMgr_.activeSectionGpuCount();
    const uint32_t loadedBricks = brickWorld_.activeBrickSlotCount();
    const size_t dirtyBudget = useOpticalEngine
        ? ((loadedBricks >= 280u) ? 2u : 18u)
        : ((loadedSecs >= 512u) ? (((fIdx & 1u) == 0u) ? 1u : SIZE_MAX) : ((loadedSecs >= 220u) ? 4u : 16u));
    const float camPosArr[3] = {
        snap.current_camera.position.x,
        snap.current_camera.position.y,
        snap.current_camera.position.z,
    };
    acceleration::AsUpdateStats asStats{};
    if (!asMgr_.recordIncrementalUpdate(acq.cmdBuffer, db_, serial, lastRenderSerial_,
                                        dirtyBudget, asStats, outError, camPosArr)) {
        outputPool.abortRtSlot(acq);
        return PT_ERR_VULKAN_FAILED;
    }
    optical::OpticalWorldUpdateStats brickStats{};
    if (useOpticalEngine) {
        const size_t brickBudget = (loadedBricks >= 600u) ? 12u : 40u;
        if (!brickWorld_.recordSync(acq.cmdBuffer, db_, asMgr_, serial, completedSerial,
                                    brickBudget, brickStats, outError, camPosArr)) {
            outputPool.abortRtSlot(acq);
            return PT_ERR_VULKAN_FAILED;
        }
    }
    const auto cpuAsT1 = std::chrono::steady_clock::now();
    accumCpuAsMs_ += std::chrono::duration<double, std::milli>(cpuAsT1 - cpuAsT0).count();
    ++accumCpuSamples_;
    if (writeTs) {
        gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 1);
    }

    // 1.5 仅在传统参考路径追踪模式下调度 RTXDI ReSTIR DI（自研确定性光学引擎使用 O(1) 确定性光源网格，立省每帧冗余计算！）
    const bool resetHistory = (!hasPrevFrame_) || (snap.history_reset_flags != 0u);
    uint32_t rtxdiCurrSlot = 0u;
    bool rtxdiActive = false;
    if (!useOpticalEngine && rtxdiSampler_.initialized() && asMgr_.emissiveLightCount() > 0u &&
        asMgr_.emissiveLightBuffer() != VK_NULL_HANDLE) {
        if (!rtxdiSampler_.recordDiResample(
                acq.cmdBuffer, fIdx, asMgr_.emissiveLightBuffer(), asMgr_.emissiveLightCount(),
                8u, !resetHistory, &rtxdiCurrSlot, outError)) {
            outputPool.abortRtSlot(acq);
            return PT_ERR_VULKAN_FAILED;
        }
        rtxdiActive = true;
        VkMemoryBarrier rtxdiBar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        rtxdiBar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        rtxdiBar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk.CmdPipelineBarrier(acq.cmdBuffer,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 1, &rtxdiBar, 0, nullptr, 0, nullptr);
    }

    // 2. 首次使用内部中间图时转入 GENERAL（光学引擎仅需 Bloom 图像，跳过 7 张 NRD/FSR2 缓冲！）
    InternalImage* internals[15] = {
        &ptScratchOutput_, &nrdOutDiff_, &nrdOutSpec_,
        &fsrInHdr_, &fsrInNdcDepth_, &fsrInReactive_, &fsrOutHdr_,
        &bloomHalfA_, &bloomHalfB_, &bloomQuarterA_, &bloomQuarterB_,
        &bloomEighthA_, &bloomEighthB_, &bloomSixteenthA_, &bloomSixteenthB_,
    };
    std::vector<VkImageMemoryBarrier> initBars;
    for (auto* im : internals) {
        if (im->image != VK_NULL_HANDLE && !im->initializedLayout) {
            VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            b.srcAccessMask = 0;
            b.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = im->image;
            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            initBars.push_back(b);
            im->initializedLayout = true;
        }
    }
    if (!initBars.empty()) {
        vk.CmdPipelineBarrier(acq.cmdBuffer,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 0, nullptr,
                              static_cast<uint32_t>(initBars.size()), initBars.data());
    }

    // 3. 准备当前/上一帧相机（原生光学引擎零抖动，仅参考/传统 FSR2 模式使用 Halton 抖动）
    float jx = 0.0f, jy = 0.0f;
    if (!useOpticalEngine && legacyMcReady_) {
        fsr2_.getJitterOffset(fIdx, renderW_, displayW_, jx, jy);
    }

    render::PathTracerCameraFrame ptCam{};
    ptCam.camPos[0] = snap.current_camera.position.x;
    ptCam.camPos[1] = snap.current_camera.position.y;
    ptCam.camPos[2] = snap.current_camera.position.z;
    ptCam.tanHalfFovY = std::clamp(snap.current_camera.tan_half_fov_y, 0.1f, 3.0f);
    ptCam.aspect = float(renderW_) / float(renderH_);
    ptCam.exposure = 1.0f;  // 线性 HDR 保持未曝光，统一在最终 ToneMap 应用曝光
    ptCam.tMax = useOpticalEngine
        ? std::clamp(snap.current_camera.far_plane, 64.0f, 384.0f)
        : std::clamp(snap.current_camera.far_plane, 64.0f, 1024.0f);
    extractBasisFromColumnMajorView(snap.current_camera.view.m, ptCam.camRight, ptCam.camUp, ptCam.camForward);

    ptCam.prevCamPos[0] = snap.previous_camera.position.x;
    ptCam.prevCamPos[1] = snap.previous_camera.position.y;
    ptCam.prevCamPos[2] = snap.previous_camera.position.z;
    ptCam.prevTanHalfFovY = std::clamp(snap.previous_camera.tan_half_fov_y, 0.1f, 3.0f);
    ptCam.prevAspect = ptCam.aspect;
    extractBasisFromColumnMajorView(snap.previous_camera.view.m, ptCam.prevCamRight, ptCam.prevCamUp, ptCam.prevCamForward);

    ptCam.jitterX = jx;
    ptCam.jitterY = jy;
    ptCam.sunDir[0] = snap.sun_direction.x;
    ptCam.sunDir[1] = snap.sun_direction.y;
    ptCam.sunDir[2] = snap.sun_direction.z;
    normalize3(ptCam.sunDir);
    // 按物理 Lambert (1/PI) + 高动态对比度标定真实日光/雨天阴云/日落/月光辐射（日光与天光约 7:1 立体明暗比，杜绝白沙/白天空过曝！）
    const float sunElev = ptCam.sunDir[1];
    const float rainAmt = float((snap.weather_flags >> 8u) & 0xFFu) / 255.0f;
    const float thunderAmt = float((snap.weather_flags >> 16u) & 0xFFu) / 255.0f;
    const bool lightningFlash = ((snap.weather_flags & 64u) != 0u);
    const float weatherSunAtten = (1.0f - rainAmt * 0.86f) * (1.0f - thunderAmt * 0.45f);
    if ((snap.weather_flags & 8u) != 0u) {
        if ((snap.weather_flags & 128u) != 0u) {
            // 末地专属天顶淡紫宇宙柔光（为浮空末地石岛屿与黑曜石柱赋予立体阴影层次，彻底告别死灰平板！）
            ptCam.sunDir[0] = 0.25f; ptCam.sunDir[1] = 0.92f; ptCam.sunDir[2] = -0.28f;
            normalize3(ptCam.sunDir);
            ptCam.sunRadiance[0] = 0.42f;
            ptCam.sunRadiance[1] = 0.30f;
            ptCam.sunRadiance[2] = 0.66f;
        } else {
            ptCam.sunRadiance[0] = 0.0f; ptCam.sunRadiance[1] = 0.0f; ptCam.sunRadiance[2] = 0.0f;
        }
    } else if (lightningFlash) {
        // 雷电劈落瞬间：暴风云与雨地积水被紫蓝电光瞬间照亮（配合 3D 局部点光打造层次感，不过曝泛白）
        ptCam.sunRadiance[0] = 1.55f;
        ptCam.sunRadiance[1] = 1.48f;
        ptCam.sunRadiance[2] = 3.10f;
    } else if ((snap.weather_flags & 16u) != 0u) {
        // 夜晚清冷银蓝月光（清晰地形与月影，雨夜柔和压暗）
        ptCam.sunRadiance[0] = 0.40f * weatherSunAtten;
        ptCam.sunRadiance[1] = 0.54f * weatherSunAtten;
        ptCam.sunRadiance[2] = 0.88f * weatherSunAtten;
    } else {
        const float dayT = std::clamp((sunElev - 0.06f) / 0.38f, 0.0f, 1.0f);
        ptCam.sunRadiance[0] = 4.35f * (0.82f + 0.18f * dayT) * weatherSunAtten;
        ptCam.sunRadiance[1] = 3.78f * (0.48f + 0.52f * dayT) * weatherSunAtten;
        ptCam.sunRadiance[2] = 3.05f * (0.24f + 0.76f * dayT) * weatherSunAtten;
    }
    const uint32_t denoiserQuality = (featureFlags >> 14u) & 3u;
    const float bloomScale = float((featureFlags >> 16u) & 0xFFu) * (1.5f / 255.0f);

    ptCam.pad0 = snap.game_time * 0.05f;  // 传递连续世界时间（秒）驱动水面波纹与云层漂移
    ptCam.skyZenith[0] = snap.sky_zenith.x;
    ptCam.skyZenith[1] = snap.sky_zenith.y;
    ptCam.skyZenith[2] = snap.sky_zenith.z;
    std::memcpy(&ptCam.pad1, &featureFlags, sizeof(uint32_t));  // ubo.skyZenith.w = 32 位渲染特性位域
    ptCam.skyHorizon[0] = snap.sky_horizon.x;
    ptCam.skyHorizon[1] = snap.sky_horizon.y;
    ptCam.skyHorizon[2] = snap.sky_horizon.z;
    ptCam.pad2 = bloomScale;
    ptCam.frameIndex = fIdx + 1u;
    ptCam.maxBounces = std::clamp(maxBounces, 1u, 16u);
    ptCam.spp = std::clamp(spp, 1u, 32u);
    ptCam.flags = snap.weather_flags | 4u;  // bit2 = 启用 NRD Primary Albedo 解调/重乘，保留 16x16 纹理锐度
    ptCam.rtxdiBufferIndex = rtxdiCurrSlot;
    ptCam.rtxdiArrayPitch = rtxdiActive ? rtxdiSampler_.reservoirArrayPitch() : 0u;
    ptCam.rtxdiBlockRowPitch = rtxdiActive ? rtxdiSampler_.reservoirBlockRowPitch() : 0u;
    ptCam.rtxdiEnabled = rtxdiActive ? 1u : 0u;
    ptCam.lightningPos[0] = activeLightningPos_[0];
    ptCam.lightningPos[1] = activeLightningPos_[1];
    ptCam.lightningPos[2] = activeLightningPos_[2];
    ptCam.lightningPos[3] = activeLightningPos_[3];

    auto computeBarrier = [&]() {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk.CmdPipelineBarrier(acq.cmdBuffer,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 1, &mb, 0, nullptr, 0, nullptr);
    };

    const float zNear = std::max(snap.current_camera.near_plane, 0.05f);
    const float zFar = std::max(ptCam.tMax, 64.0f);
    temporal::NrdRelaxCameraParams nrdCam{};
    buildNrdMatrices(ptCam.camPos, ptCam.camRight, ptCam.camUp, ptCam.camForward,
                     ptCam.aspect, ptCam.tanHalfFovY, zNear, zFar,
                     nrdCam.worldToView, nrdCam.viewToClip);

    VkImageView finalHdrView = VK_NULL_HANDLE;

    if (useOpticalEngine) {
        // =========================================================================
        // 路线 A（默认主力）：原生 100% 全分辨率自研确定性光学介质与光传输物理引擎！
        // 0 降噪涂抹（绕过 NRD RELAX）、0 低分超分模糊（绕过 FSR 2），直接原生 1080p 出图！
        // =========================================================================
        optical::OpticalDispatchConfig oCfg{};
        std::memcpy(oCfg.uniforms.camPos, ptCam.camPos, 12);
        oCfg.uniforms.tanHalfFovY = ptCam.tanHalfFovY;
        std::memcpy(oCfg.uniforms.camRight, ptCam.camRight, 12);
        oCfg.uniforms.aspect = float(displayW_) / float(displayH_);
        std::memcpy(oCfg.uniforms.camUp, ptCam.camUp, 12);
        oCfg.uniforms.exposure = 1.0f;
        std::memcpy(oCfg.uniforms.camForward, ptCam.camForward, 12);
        oCfg.uniforms.tMax = ptCam.tMax;
        std::memcpy(oCfg.uniforms.prevCamPos, ptCam.prevCamPos, 12);
        oCfg.uniforms.prevTanHalfFovY = ptCam.prevTanHalfFovY;
        std::memcpy(oCfg.uniforms.prevCamRight, ptCam.prevCamRight, 12);
        oCfg.uniforms.prevAspect = oCfg.uniforms.aspect;
        std::memcpy(oCfg.uniforms.prevCamUp, ptCam.prevCamUp, 12);
        std::memcpy(oCfg.uniforms.prevCamForward, ptCam.prevCamForward, 12);
        std::memcpy(oCfg.uniforms.sunDir, ptCam.sunDir, 12);
        oCfg.uniforms.sunAngularRadius = ptCam.sunAngularRadius;
        std::memcpy(oCfg.uniforms.sunRadiance, ptCam.sunRadiance, 12);
        oCfg.uniforms.timeSec = ptCam.pad0;
        std::memcpy(oCfg.uniforms.skyZenith, ptCam.skyZenith, 12);
        oCfg.uniforms.featureFlags = featureFlags;
        std::memcpy(oCfg.uniforms.skyHorizon, ptCam.skyHorizon, 12);
        oCfg.uniforms.bloomScale = bloomScale;
        oCfg.uniforms.frameIndex = ptCam.frameIndex;
        oCfg.uniforms.maxBounces = ptCam.maxBounces;
        oCfg.uniforms.weatherFlags = snap.weather_flags;
        std::memcpy(oCfg.uniforms.lightningPos, ptCam.lightningPos, 16);
        oCfg.uniforms.airIor = 1.0f;
        oCfg.uniforms.waterIor = 1.3333f;
        // 玩家移动速度直接驱动二维浅水波动 PDE 真实涉水尾波！
        const float mdx = ptCam.camPos[0] - ptCam.prevCamPos[0];
        const float mdz = ptCam.camPos[2] - ptCam.prevCamPos[2];
        const float moveSpd = std::sqrt(mdx * mdx + mdz * mdz) * 60.0f;
        oCfg.uniforms.waveImpulse0[0] = ptCam.camPos[0];
        oCfg.uniforms.waveImpulse0[1] = ptCam.camPos[1] - 1.5f;
        oCfg.uniforms.waveImpulse0[2] = ptCam.camPos[2];
        oCfg.uniforms.waveImpulse0[3] = std::min(moveSpd * 0.25f, 1.5f);

        oCfg.solverSweeps = (maxBounces >= 8u || spp >= 2u || denoiserQuality >= 2u) ? 2u : 1u;
        oCfg.forceFullPatchScan = (resetHistory || brickStats.editEventCount > 0u);

        if (!optPipe_.recordDispatch(acq.cmdBuffer, ring, db_, asMgr_, brickWorld_, oCfg,
                                     lastRenderSerial_, outError, &atlas_,
                                     (writeTs && optStageProfilers_[ring].supported()) ? &optStageProfilers_[ring] : nullptr)) {
            outputPool.abortRtSlot(acq);
            return PT_ERR_VULKAN_FAILED;
        }
        finalHdrView = optPipe_.hdrColorImage().view;
        if (writeTs) {
            gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 2);
            gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 3);
            gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 4);
        }
    } else {
        // =========================================================================
        // 路线 B（参考无偏/经典对比）：多弹射蒙特卡洛路径追踪 + NRD RELAX + FSR 2
        // =========================================================================
        RtSlotAcquire internalAcq = acq;
        internalAcq.width = renderW_;
        internalAcq.height = renderH_;
        internalAcq.image = ptScratchOutput_.image;
        internalAcq.imageView = ptScratchOutput_.view;

        if (!ptPipe_.recordDispatch(acq.cmdBuffer, ring, internalAcq, db_, asMgr_, ptCam,
                                    lastRenderSerial_, outError, &atlas_,
                                    rtxdiActive ? rtxdiSampler_.diReservoirBuffer() : VK_NULL_HANDLE)) {
            outputPool.abortRtSlot(acq);
            return PT_ERR_VULKAN_FAILED;
        }
        computeBarrier();
        if (writeTs) {
            gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 2);
        }

        if (hasPrevFrame_) {
            std::memcpy(nrdCam.worldToViewPrev, prevViewMat_, 64);
            std::memcpy(nrdCam.viewToClipPrev, prevProjMat_, 64);
        } else {
            std::memcpy(nrdCam.worldToViewPrev, nrdCam.worldToView, 64);
            std::memcpy(nrdCam.viewToClipPrev, nrdCam.viewToClip, 64);
        }
        nrdCam.jitterX = -jx;
        nrdCam.jitterY = -jy;
        nrdCam.jitterPrevX = hasPrevFrame_ ? -prevJitterX_ : -jx;
        nrdCam.jitterPrevY = hasPrevFrame_ ? -prevJitterY_ : -jy;
        nrdCam.denoisingRange = zFar;
        nrdCam.frameIndex = fIdx;
        nrdCam.qualityLevel = denoiserQuality;
        nrdCam.resetHistory = resetHistory;

        temporal::NrdRelaxInputs nrdIo{};
        nrdIo.inDiffRadianceHitDist = ptPipe_.diffuseImage().handle;
        nrdIo.inDiffView = ptPipe_.diffuseImage().view;
        nrdIo.inSpecRadianceHitDist = ptPipe_.specularImage().handle;
        nrdIo.inSpecView = ptPipe_.specularImage().view;
        nrdIo.inNormalRoughness = ptPipe_.normalRoughnessImage().handle;
        nrdIo.inNormalRoughnessView = ptPipe_.normalRoughnessImage().view;
        nrdIo.inViewZ = ptPipe_.viewZImage().handle;
        nrdIo.inViewZView = ptPipe_.viewZImage().view;
        nrdIo.inMotionVectors = ptPipe_.motionImage().handle;
        nrdIo.inMotionView = ptPipe_.motionImage().view;
        nrdIo.outDiffRadianceHitDist = nrdOutDiff_.image;
        nrdIo.outDiffView = nrdOutDiff_.view;
        nrdIo.outSpecRadianceHitDist = nrdOutSpec_.image;
        nrdIo.outSpecView = nrdOutSpec_.view;

        if (!nrdRelax_.denoise(acq.cmdBuffer, ring, nrdCam, nrdIo, outError)) {
            outputPool.abortRtSlot(acq);
            return PT_ERR_VULKAN_FAILED;
        }

        {
            VkDescriptorImageInfo imgs[9] = {
                {VK_NULL_HANDLE, nrdOutDiff_.view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, nrdOutSpec_.view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, ptPipe_.diffuseImage().view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, ptPipe_.viewZImage().view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, fsrInHdr_.view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, fsrInNdcDepth_.view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, ptPipe_.primaryAlbedoImage().view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, fsrInReactive_.view, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, ptPipe_.weatherImage().view, VK_IMAGE_LAYOUT_GENERAL},
            };
            VkWriteDescriptorSet w[9] = {};
            for (uint32_t i = 0; i < 9; ++i) {
                w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, composeSets_[ring], i, 0, 1,
                        VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &imgs[i], nullptr, nullptr};
            }
            vk.UpdateDescriptorSets(dev, 9, w, 0, nullptr);

            ComposePush cp{renderW_, renderH_, zNear, zFar, zFar, 1.0f, 1u, 0u};
            vk.CmdBindPipeline(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, composePipeline_);
            vk.CmdBindDescriptorSets(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                     composePipeLayout_, 0, 1, &composeSets_[ring], 0, nullptr);
            vk.CmdPushConstants(acq.cmdBuffer, composePipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                0, sizeof(cp), &cp);
            vk.CmdDispatch(acq.cmdBuffer, (renderW_ + 7u) / 8u, (renderH_ + 7u) / 8u, 1u);
        }
        computeBarrier();
        if (writeTs) {
            gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 3);
        }

        temporal::Fsr2DispatchParams fdp{};
        fdp.cmd = acq.cmdBuffer;
        fdp.colorImage = fsrInHdr_.image;
        fdp.colorView = fsrInHdr_.view;
        fdp.colorFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        fdp.depthImage = fsrInNdcDepth_.image;
        fdp.depthView = fsrInNdcDepth_.view;
        fdp.depthFormat = VK_FORMAT_R32_SFLOAT;
        fdp.motionImage = ptPipe_.motionImage().handle;
        fdp.motionView = ptPipe_.motionImage().view;
        fdp.motionFormat = VK_FORMAT_R16G16_SFLOAT;
        fdp.reactiveImage = fsrInReactive_.image;
        fdp.reactiveView = fsrInReactive_.view;
        fdp.reactiveFormat = VK_FORMAT_R8_UNORM;
        fdp.outputImage = fsrOutHdr_.image;
        fdp.outputView = fsrOutHdr_.view;
        fdp.outputFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        fdp.renderWidth = renderW_;
        fdp.renderHeight = renderH_;
        fdp.jitterOffsetX = jx;
        fdp.jitterOffsetY = jy;
        fdp.motionScaleX = float(renderW_);
        fdp.motionScaleY = float(renderH_);
        fdp.cameraNear = zNear;
        fdp.cameraFar = zFar;
        fdp.cameraFovYRadians = 2.0f * std::atan(ptCam.tanHalfFovY);
        fdp.enableSharpening = (sharpness > 0.001f);
        fdp.sharpness = std::clamp(sharpness, 0.0f, 1.0f);
        fdp.resetHistory = resetHistory;
        if (!fsr2_.dispatch(fdp, outError)) {
            outputPool.abortRtSlot(acq);
            return PT_ERR_VULKAN_FAILED;
        }
        computeBarrier();
        if (writeTs) {
            gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 4);
        }
        finalHdrView = fsrOutHdr_.view;
    }

    // 7.5 6-Pass 3 级可分离高斯光学辉光金字塔（直连原生 1080p HDR 缓冲，0% 时直接跳过）
    if (bloomScale > 0.005f) {
        const uint32_t halfW = std::max(1u, displayW_ / 2u);
        const uint32_t halfH = std::max(1u, displayH_ / 2u);
        const uint32_t qtrW  = std::max(1u, halfW / 2u);
        const uint32_t qtrH  = std::max(1u, halfH / 2u);
        const uint32_t e8W   = std::max(1u, qtrW / 2u);
        const uint32_t e8H   = std::max(1u, qtrH / 2u);
        const uint32_t s16W  = std::max(1u, e8W / 2u);
        const uint32_t s16H  = std::max(1u, e8H / 2u);
        struct BloomStep {
            VkImageView srcV;
            VkImageView dstV;
            BloomPush push;
        };
        const BloomStep steps[6] = {
            {finalHdrView,          bloomQuarterA_.view,   {displayW_, displayH_, qtrW,  qtrH,  0u, 2.0f}},
            {bloomQuarterA_.view,   bloomQuarterB_.view,   {qtrW,      qtrH,      qtrW,  qtrH,  1u, 2.0f}},
            {bloomQuarterB_.view,   bloomEighthA_.view,    {qtrW,      qtrH,      e8W,   e8H,   2u, 2.0f}},
            {bloomEighthA_.view,    bloomEighthB_.view,    {e8W,       e8H,       e8W,   e8H,   3u, 2.0f}},
            {bloomEighthB_.view,    bloomSixteenthA_.view, {e8W,       e8H,       s16W,  s16H,  2u, 2.0f}},
            {bloomSixteenthA_.view, bloomSixteenthB_.view, {s16W,      s16H,      s16W,  s16H,  3u, 2.0f}},
        };
        vk.CmdBindPipeline(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipeline_);
        for (uint32_t s = 0u; s < 6u; ++s) {
            VkDescriptorSet ds = bloomSets_[ring * 8u + s];
            VkDescriptorImageInfo bImgs[2] = {
                {VK_NULL_HANDLE, steps[s].srcV, VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, steps[s].dstV, VK_IMAGE_LAYOUT_GENERAL},
            };
            VkWriteDescriptorSet bw[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 0, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bImgs[0], nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 1, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &bImgs[1], nullptr, nullptr},
            };
            vk.UpdateDescriptorSets(dev, 2, bw, 0, nullptr);
            vk.CmdBindDescriptorSets(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                     bloomPipeLayout_, 0, 1, &ds, 0, nullptr);
            vk.CmdPushConstants(acq.cmdBuffer, bloomPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT,
                                0, sizeof(BloomPush), &steps[s].push);
            vk.CmdDispatch(acq.cmdBuffer, (steps[s].push.dstW + 7u) / 8u, (steps[s].push.dstH + 7u) / 8u, 1u);
            computeBarrier();
        }
    }

    // 8. 最终 ACES 色调映射 + 光学辉光 + sRGB 编码直接写入跨设备共享输出槽
    outputPool.cmdBarrierBeforeRtWrite(acq);
    {
        VkDescriptorImageInfo imgs[6] = {
            {VK_NULL_HANDLE, finalHdrView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, acq.imageView, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, bloomHalfB_.view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, bloomQuarterB_.view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, bloomEighthB_.view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, bloomSixteenthB_.view, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet w[6] = {};
        for (uint32_t i = 0; i < 6; ++i) {
            w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, tonemapSets_[ring], i, 0, 1,
                    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &imgs[i], nullptr, nullptr};
        }
        vk.UpdateDescriptorSets(dev, 6, w, 0, nullptr);

        const float expVal = (snap.exposure > 0.01f) ? snap.exposure : 1.0f;
        ToneMapPush tp{displayW_, displayH_, expVal, 1.0f / 2.2f, bloomScale};
        vk.CmdBindPipeline(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, tonemapPipeline_);
        vk.CmdBindDescriptorSets(acq.cmdBuffer, VK_PIPELINE_BIND_POINT_COMPUTE,
                                 tonemapPipeLayout_, 0, 1, &tonemapSets_[ring], 0, nullptr);
        vk.CmdPushConstants(acq.cmdBuffer, tonemapPipeLayout_, VK_SHADER_STAGE_COMPUTE_BIT,
                            0, sizeof(tp), &tp);
        vk.CmdDispatch(acq.cmdBuffer, (displayW_ + 7u) / 8u, (displayH_ + 7u) / 8u, 1u);
    }

    // 仅当显式请求单帧诊断截屏时录制拷贝至临时缓冲（正常热路径零回读）
    std::string capturePath;
    device::GpuBuffer captureBuf{};
    if (!pendingCaptureBmpPath_.empty()) {
        capturePath = std::move(pendingCaptureBmpPath_);
        pendingCaptureBmpPath_.clear();
        const VkDeviceSize capBytes = static_cast<VkDeviceSize>(displayW_) * displayH_ * 4ull;
        if (device_->createBuffer(
                capBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::DiagnosticPipeline, captureBuf)) {
            VkImageMemoryBarrier toCopy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            toCopy.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            toCopy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            toCopy.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            toCopy.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            toCopy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toCopy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toCopy.image = acq.image;
            toCopy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vk.CmdPipelineBarrier(acq.cmdBuffer,
                                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  VK_PIPELINE_STAGE_TRANSFER_BIT,
                                  0, 0, nullptr, 0, nullptr, 1, &toCopy);
            VkBufferImageCopy reg{};
            reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            reg.imageExtent = {displayW_, displayH_, 1};
            vk.CmdCopyImageToBuffer(acq.cmdBuffer, acq.image, VK_IMAGE_LAYOUT_GENERAL,
                                    captureBuf.handle, 1, &reg);
        }
    }

    if (writeTs) {
        gpuProfilers_[ring].cmdWrite(acq.cmdBuffer, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 5);
    }
    outputPool.cmdBarrierAfterRtWrite(acq);

    // 9. 单次提交同时 signal 外部 readySemaphore 与内部 Timeline Semaphore
    st = outputPool.submitRtSlotWithTimeline(acq, timeline_.handle(), serial);
    if (st != PT_OK) {
        device_->destroyBuffer(captureBuf);
        return st;
    }
    if (writeTs) {
        profilerSlotSerial_[ring] = serial;
    }
    if ((fIdx + 1u) % 60u == 0u && accumGpuSamples_ > 0u) {
        const double invG = 1.0 / double(accumGpuSamples_);
        const double invC = (accumCpuSamples_ > 0u) ? (1.0 / double(accumCpuSamples_)) : 0.0;
        diagnostics::logInfo(
            "present",
            "[perf.breakdown] [%s] render=%ux%u->%ux%u bricks=%u microBlas=%u lights=%u | cpuSync=%.2fms | "
            "gpuAS=%.2fms gpuCore=%.2fms gpuNRD=%.2fms gpuFSR2=%.2fms gpuTotal=%.2fms",
            useOpticalEngine ? "OPTICAL-NATIVE" : "MC-REF",
            renderW_, renderH_, displayW_, displayH_,
            brickWorld_.activeBrickSlotCount(), asMgr_.activeSectionGpuCount(), brickWorld_.orderedLightCount(),
            accumCpuAsMs_ * invC, accumGpuAsMs_ * invG, accumGpuPtMs_ * invG,
            accumGpuNrdMs_ * invG, accumGpuFsrMs_ * invG, accumGpuTotalMs_ * invG);
        if (useOpticalEngine && accumOptSamples_ > 0u) {
            const double invO = 1.0 / double(accumOptSamples_);
            diagnostics::logInfo(
                "present",
                "[perf.stages] skyWater=%.2fms primary=%.2fms solve=%.2fms directGI=%.2fms penumbra=%.2fms spec=%.2fms compose=%.2fms",
                accumOptStageMs_[0] * invO, accumOptStageMs_[1] * invO, accumOptStageMs_[2] * invO,
                accumOptStageMs_[3] * invO, accumOptStageMs_[4] * invO, accumOptStageMs_[5] * invO,
                accumOptStageMs_[6] * invO);
        }
        // 每 60 帧清零窗口累加器，汇报真实当前稳态窗口耗时而非开局历史均值！
        accumCpuAsMs_ = accumGpuAsMs_ = accumGpuPtMs_ = accumGpuNrdMs_ = accumGpuFsrMs_ = accumGpuTotalMs_ = 0.0;
        for (int k = 0; k < 7; ++k) accumOptStageMs_[k] = 0.0;
        accumGpuSamples_ = accumCpuSamples_ = accumOptSamples_ = 0;
    }

    if (captureBuf.handle != VK_NULL_HANDLE) {
        if (timeline_.waitForSerial(serial, 2000) == PT_OK && captureBuf.mapped) {
            const bool saved = writeRgba8BmpTopDown(
                capturePath.c_str(), static_cast<const uint8_t*>(captureBuf.mapped),
                displayW_, displayH_);
            diagnostics::logInfo("present", "诊断截屏落盘 %s: %s (%ux%u)",
                                 saved ? "成功" : "失败", capturePath.c_str(), displayW_, displayH_);
        }
        device_->destroyBuffer(captureBuf);
    }

    lastRenderSerial_ = serial;
    std::memcpy(prevViewMat_, nrdCam.worldToView, 64);
    std::memcpy(prevProjMat_, nrdCam.viewToClip, 64);
    prevJitterX_ = jx;
    prevJitterY_ = jy;
    hasPrevFrame_ = true;

    if (outEpoch) *outEpoch = acq.epoch;
    if (outSlotIndex) *outSlotIndex = acq.slotIndex;
    return PT_OK;
}

void WorldFrameGraph::shutdown() {
    if (device_ && device_->initialized() && lastRenderSerial_ > 0) {
        timeline_.waitForSerial(lastRenderSerial_, 2000);
    }
    for (uint32_t i = 0; i < kFrameRing; ++i) {
        gpuProfilers_[i].shutdown();
        optStageProfilers_[i].shutdown();
        profilerSlotSerial_[i] = 0;
    }
    fsr2_.shutdown();
    nrdRelax_.shutdown();
    rtxdiSampler_.shutdown();
    destroyPostPipelines();
    destroyInternalImage(bloomSixteenthB_);
    destroyInternalImage(bloomSixteenthA_);
    destroyInternalImage(bloomEighthB_);
    destroyInternalImage(bloomEighthA_);
    destroyInternalImage(bloomQuarterB_);
    destroyInternalImage(bloomQuarterA_);
    destroyInternalImage(bloomHalfB_);
    destroyInternalImage(bloomHalfA_);
    destroyInternalImage(fsrOutHdr_);
    destroyInternalImage(fsrInReactive_);
    destroyInternalImage(fsrInNdcDepth_);
    destroyInternalImage(fsrInHdr_);
    destroyInternalImage(nrdOutSpec_);
    destroyInternalImage(nrdOutDiff_);
    destroyInternalImage(ptScratchOutput_);
    optPipe_.shutdown();
    brickWorld_.shutdown();
    ptPipe_.shutdown();
    asMgr_.shutdown();
    reclaim_.flushAll();
    atlas_.shutdown();
    timeline_.shutdown();
    pendingSectionTxs_.clear();
    legacyMcReady_ = false;
    activeOpticalMode_ = true;
    device_ = nullptr;
    renderW_ = 0; renderH_ = 0; displayW_ = 0; displayH_ = 0;
    lastRenderSerial_ = 0;
    hasPrevFrame_ = false;
    initialized_ = false;
}

}  // namespace mcptracer::present
