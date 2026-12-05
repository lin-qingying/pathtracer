#include "render/rtxdi_sampler.h"

#include "diagnostics/diagnostics.h"
#include "rtxdi_di_resample_spv.h"

#include "Rtxdi/DI/ReSTIRDI.h"
#include "Rtxdi/GI/ReSTIRGI.h"

#include <cstring>
#include <memory>
#include <vector>

namespace mcptracer::render {

namespace {

// 与 rtxdi_di_resample.hlsl 中的 RtxdiPassUniforms 严格一致
struct RtxdiPassUniforms {
    RTXDI_ReservoirBufferParameters reservoirParams;
    uint32_t width;
    uint32_t height;
    uint32_t lightCount;
    uint32_t frameIndex;
    uint32_t prevBufferIndex;
    uint32_t currBufferIndex;
    uint32_t initialCandidates;
    uint32_t enableTemporalReuse;
};

}  // namespace

struct RtxdiSampler::Impl {
    static constexpr uint32_t kFrameRing = 3;

    device::RtDevice* device = nullptr;
    std::unique_ptr<rtxdi::ReSTIRDIContext> diCtx;
    std::unique_ptr<rtxdi::ReSTIRGIContext> giCtx;

    device::GpuBuffer diReservoirBuf{};
    device::GpuBuffer giReservoirBuf{};
    device::GpuBuffer neighborOffsetBuf{};
    device::GpuBuffer uboBufs[kFrameRing] = {};

    VkDescriptorSetLayout descSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkShaderModule shaderModule = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkDescriptorSet descSets[kFrameRing] = {};
    uint32_t prevOutputBufferIndex = 0;
};

RtxdiSampler::RtxdiSampler() : impl_(new Impl()) {}

RtxdiSampler::~RtxdiSampler() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool RtxdiSampler::initialized() const {
    return impl_ && impl_->pipeline != VK_NULL_HANDLE && impl_->diCtx && impl_->giCtx;
}

bool RtxdiSampler::init(device::RtDevice& device,
                        uint32_t width,
                        uint32_t height,
                        std::string* outError,
                        bool allocateGiBuffer) {
    shutdown();
    if (!device.initialized() || width == 0 || height == 0) {
        if (outError) *outError = "RtxdiSampler::init 参数无效";
        return false;
    }
    impl_->device = &device;
    width_ = width;
    height_ = height;

    // 1. 初始化官方 NVIDIA RTXDI ReSTIR DI 与 ReSTIR GI 上下文
    rtxdi::ReSTIRDIStaticParameters diStatic{};
    diStatic.RenderWidth = width;
    diStatic.RenderHeight = height;
    diStatic.NeighborOffsetCount = 8192;
    diStatic.CheckerboardSamplingMode = rtxdi::CheckerboardMode::Off;
    impl_->diCtx = std::make_unique<rtxdi::ReSTIRDIContext>(diStatic);
    impl_->diCtx->SetResamplingMode(rtxdi::ReSTIRDI_ResamplingMode::TemporalAndSpatial);

    rtxdi::ReSTIRGIStaticParameters giStatic{};
    giStatic.RenderWidth = width;
    giStatic.RenderHeight = height;
    giStatic.CheckerboardSamplingMode = rtxdi::CheckerboardMode::Off;
    impl_->giCtx = std::make_unique<rtxdi::ReSTIRGIContext>(giStatic);
    impl_->giCtx->SetResamplingMode(rtxdi::ReSTIRGI_ResamplingMode::TemporalAndSpatial);

    // 2. 分配官方 Packed DI & GI Reservoir GPU 缓冲 + 邻域偏移表
    const auto diBufParams = impl_->diCtx->GetReservoirBufferParameters();
    const VkDeviceSize diBytes =
        static_cast<VkDeviceSize>(diBufParams.reservoirArrayPitch) *
        rtxdi::c_NumReSTIRDIReservoirBuffers *
        sizeof(RTXDI_PackedDIReservoir);
    if (!device.createBuffer(
            diBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::TemporalHistory,
            impl_->diReservoirBuf,
            outError)) {
        shutdown();
        return false;
    }

    const auto giBufParams = impl_->giCtx->GetReservoirBufferParameters();
    const VkDeviceSize giBytes =
        static_cast<VkDeviceSize>(giBufParams.reservoirArrayPitch) *
        rtxdi::c_NumReSTIRGIReservoirBuffers *
        sizeof(RTXDI_PackedGIReservoir);
    if (allocateGiBuffer) {
        if (!device.createBuffer(
                giBytes,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                diagnostics::VramCategory::TemporalHistory,
                impl_->giReservoirBuf,
                outError)) {
            shutdown();
            return false;
        }
    }

    std::vector<uint8_t> offsets(diStatic.NeighborOffsetCount * 2u);
    rtxdi::FillNeighborOffsetBuffer(offsets.data(), diStatic.NeighborOffsetCount);
    if (!device.createBuffer(
            offsets.size(),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::TemporalHistory,
            impl_->neighborOffsetBuf,
            outError)) {
        shutdown();
        return false;
    }
    device.uploadToBuffer(impl_->neighborOffsetBuf, offsets.data(), offsets.size());

    // 3. 创建计算管线与环形 UBO/描述符集
    const auto& vk = device.vk();
    VkDevice dev = device.handle();

    VkDescriptorSetLayoutBinding binds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslCi.bindingCount = 3;
    dslCi.pBindings = binds;
    if (vk.CreateDescriptorSetLayout(dev, &dslCi, nullptr, &impl_->descSetLayout) != VK_SUCCESS) {
        if (outError) *outError = "创建 RTXDI DescriptorSetLayout 失败";
        shutdown();
        return false;
    }

    VkPipelineLayoutCreateInfo plCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plCi.setLayoutCount = 1;
    plCi.pSetLayouts = &impl_->descSetLayout;
    if (vk.CreatePipelineLayout(dev, &plCi, nullptr, &impl_->pipeLayout) != VK_SUCCESS) {
        if (outError) *outError = "创建 RTXDI PipelineLayout 失败";
        shutdown();
        return false;
    }

    VkShaderModuleCreateInfo smCi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smCi.codeSize = shaders::kRtxdiDiResampleSpvWordCount * sizeof(uint32_t);
    smCi.pCode = shaders::kRtxdiDiResampleSpv;
    if (vk.CreateShaderModule(dev, &smCi, nullptr, &impl_->shaderModule) != VK_SUCCESS) {
        if (outError) *outError = "创建 rtxdi_di_resample ShaderModule 失败";
        shutdown();
        return false;
    }

    VkPipelineShaderStageCreateInfo stCi{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stCi.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stCi.module = impl_->shaderModule;
    stCi.pName = "main";
    VkComputePipelineCreateInfo cpCi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpCi.stage = stCi;
    cpCi.layout = impl_->pipeLayout;
    if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpCi, nullptr, &impl_->pipeline) != VK_SUCCESS) {
        if (outError) *outError = "创建 RTXDI ComputePipeline 失败";
        shutdown();
        return false;
    }

    VkDescriptorPoolSize sizes[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2u * Impl::kFrameRing},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u * Impl::kFrameRing},
    };
    VkDescriptorPoolCreateInfo dpCi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpCi.maxSets = Impl::kFrameRing;
    dpCi.poolSizeCount = 2;
    dpCi.pPoolSizes = sizes;
    if (vk.CreateDescriptorPool(dev, &dpCi, nullptr, &impl_->descPool) != VK_SUCCESS) {
        if (outError) *outError = "创建 RTXDI DescriptorPool 失败";
        shutdown();
        return false;
    }

    VkDescriptorSetLayout layouts[Impl::kFrameRing];
    for (uint32_t i = 0; i < Impl::kFrameRing; ++i) layouts[i] = impl_->descSetLayout;
    VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsAi.descriptorPool = impl_->descPool;
    dsAi.descriptorSetCount = Impl::kFrameRing;
    dsAi.pSetLayouts = layouts;
    if (vk.AllocateDescriptorSets(dev, &dsAi, impl_->descSets) != VK_SUCCESS) {
        if (outError) *outError = "分配 RTXDI DescriptorSets 失败";
        shutdown();
        return false;
    }

    for (uint32_t i = 0; i < Impl::kFrameRing; ++i) {
        if (!device.createBuffer(
                sizeof(RtxdiPassUniforms),
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::TemporalHistory,
                impl_->uboBufs[i],
                outError)) {
            shutdown();
            return false;
        }
    }

    diagnostics::logInfo(
        "render",
        "官方 NVIDIA RTXDI ReSTIR DI/GI 初始化完成: %ux%u DI_Buf=%.1fMiB GI_Buf=%.1fMiB",
        width_, height_,
        double(diBytes) / (1024.0 * 1024.0),
        double(giBytes) / (1024.0 * 1024.0));
    return true;
}

bool RtxdiSampler::recordDiResample(VkCommandBuffer cmd,
                                    uint32_t frameIndex,
                                    VkBuffer emissiveLightBuf,
                                    uint32_t emissiveLightCount,
                                    uint32_t initialCandidates,
                                    bool enableTemporalReuse,
                                    uint32_t* outCurrBufferIndex,
                                    std::string* outError) {
    if (!initialized() || cmd == VK_NULL_HANDLE || emissiveLightBuf == VK_NULL_HANDLE) {
        if (outError) *outError = "RtxdiSampler::recordDiResample 参数无效或未初始化";
        return false;
    }

    impl_->diCtx->SetFrameIndex(frameIndex);
    impl_->giCtx->SetFrameIndex(frameIndex);

    const uint32_t prevBufIdx = impl_->prevOutputBufferIndex;
    const uint32_t currBufIdx = frameIndex % rtxdi::c_NumReSTIRDIReservoirBuffers;
    impl_->prevOutputBufferIndex = currBufIdx;

    const uint32_t ring = frameIndex % Impl::kFrameRing;
    RtxdiPassUniforms u{};
    u.reservoirParams = impl_->diCtx->GetReservoirBufferParameters();
    u.width = width_;
    u.height = height_;
    u.lightCount = emissiveLightCount;
    u.frameIndex = frameIndex;
    u.prevBufferIndex = prevBufIdx;
    u.currBufferIndex = currBufIdx;
    u.initialCandidates = initialCandidates;
    u.enableTemporalReuse = enableTemporalReuse ? 1u : 0u;
    impl_->device->uploadToBuffer(impl_->uboBufs[ring], &u, sizeof(u));

    const auto& vk = impl_->device->vk();
    VkDevice dev = impl_->device->handle();

    VkDescriptorBufferInfo b0{impl_->diReservoirBuf.handle, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo b1{emissiveLightBuf, 0, VK_WHOLE_SIZE};
    VkDescriptorBufferInfo b2{impl_->uboBufs[ring].handle, 0, sizeof(RtxdiPassUniforms)};
    VkWriteDescriptorSet w[3] = {};
    w[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, impl_->descSets[ring], 0, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b0, nullptr};
    w[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, impl_->descSets[ring], 1, 0, 1,
            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b1, nullptr};
    w[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, impl_->descSets[ring], 2, 0, 1,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &b2, nullptr};
    vk.UpdateDescriptorSets(dev, 3, w, 0, nullptr);

    vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, impl_->pipeline);
    vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                             impl_->pipeLayout, 0, 1, &impl_->descSets[ring], 0, nullptr);
    vk.CmdDispatch(cmd, (width_ + 7u) / 8u, (height_ + 7u) / 8u, 1u);

    if (outCurrBufferIndex) *outCurrBufferIndex = currBufIdx;
    return true;
}

VkBuffer RtxdiSampler::diReservoirBuffer() const {
    return impl_ ? impl_->diReservoirBuf.handle : VK_NULL_HANDLE;
}

VkDeviceSize RtxdiSampler::diReservoirBufferSize() const {
    return impl_ ? impl_->diReservoirBuf.size : 0;
}

VkBuffer RtxdiSampler::giReservoirBuffer() const {
    return impl_ ? impl_->giReservoirBuf.handle : VK_NULL_HANDLE;
}

VkBuffer RtxdiSampler::neighborOffsetBuffer() const {
    return impl_ ? impl_->neighborOffsetBuf.handle : VK_NULL_HANDLE;
}

uint32_t RtxdiSampler::reservoirArrayPitch() const {
    return (impl_ && impl_->diCtx) ? impl_->diCtx->GetReservoirBufferParameters().reservoirArrayPitch : 0u;
}

uint32_t RtxdiSampler::reservoirBlockRowPitch() const {
    return (impl_ && impl_->diCtx) ? impl_->diCtx->GetReservoirBufferParameters().reservoirBlockRowPitch : 0u;
}

void RtxdiSampler::shutdown() {
    if (!impl_) return;
    if (impl_->device && impl_->device->initialized()) {
        const auto& vk = impl_->device->vk();
        VkDevice dev = impl_->device->handle();
        if (impl_->descPool) vk.DestroyDescriptorPool(dev, impl_->descPool, nullptr);
        if (impl_->pipeline) vk.DestroyPipeline(dev, impl_->pipeline, nullptr);
        if (impl_->shaderModule) vk.DestroyShaderModule(dev, impl_->shaderModule, nullptr);
        if (impl_->pipeLayout) vk.DestroyPipelineLayout(dev, impl_->pipeLayout, nullptr);
        if (impl_->descSetLayout) vk.DestroyDescriptorSetLayout(dev, impl_->descSetLayout, nullptr);
        for (uint32_t i = 0; i < Impl::kFrameRing; ++i) {
            impl_->device->destroyBuffer(impl_->uboBufs[i]);
            impl_->descSets[i] = VK_NULL_HANDLE;
        }
        impl_->device->destroyBuffer(impl_->neighborOffsetBuf);
        impl_->device->destroyBuffer(impl_->giReservoirBuf);
        impl_->device->destroyBuffer(impl_->diReservoirBuf);
    }
    impl_->descPool = VK_NULL_HANDLE;
    impl_->pipeline = VK_NULL_HANDLE;
    impl_->shaderModule = VK_NULL_HANDLE;
    impl_->pipeLayout = VK_NULL_HANDLE;
    impl_->descSetLayout = VK_NULL_HANDLE;
    impl_->diCtx.reset();
    impl_->giCtx.reset();
    impl_->device = nullptr;
    width_ = 0;
    height_ = 0;
}

}  // namespace mcptracer::render
