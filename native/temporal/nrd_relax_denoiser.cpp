#include "temporal/nrd_relax_denoiser.h"

#include "diagnostics/diagnostics.h"

#include "NRD.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace mcptracer::temporal {

namespace {

VkFormat nrdFormatToVk(nrd::Format f) {
    switch (f) {
        case nrd::Format::R8_UNORM: return VK_FORMAT_R8_UNORM;
        case nrd::Format::R8_SNORM: return VK_FORMAT_R8_SNORM;
        case nrd::Format::R8_UINT: return VK_FORMAT_R8_UINT;
        case nrd::Format::R8_SINT: return VK_FORMAT_R8_SINT;
        case nrd::Format::RG8_UNORM: return VK_FORMAT_R8G8_UNORM;
        case nrd::Format::RG8_SNORM: return VK_FORMAT_R8G8_SNORM;
        case nrd::Format::RG8_UINT: return VK_FORMAT_R8G8_UINT;
        case nrd::Format::RG8_SINT: return VK_FORMAT_R8G8_SINT;
        case nrd::Format::RGBA8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
        case nrd::Format::RGBA8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
        case nrd::Format::RGBA8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
        case nrd::Format::RGBA8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
        case nrd::Format::RGBA8_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
        case nrd::Format::R16_UNORM: return VK_FORMAT_R16_UNORM;
        case nrd::Format::R16_SNORM: return VK_FORMAT_R16_SNORM;
        case nrd::Format::R16_UINT: return VK_FORMAT_R16_UINT;
        case nrd::Format::R16_SINT: return VK_FORMAT_R16_SINT;
        case nrd::Format::R16_SFLOAT: return VK_FORMAT_R16_SFLOAT;
        case nrd::Format::RG16_UNORM: return VK_FORMAT_R16G16_UNORM;
        case nrd::Format::RG16_SNORM: return VK_FORMAT_R16G16_SNORM;
        case nrd::Format::RG16_UINT: return VK_FORMAT_R16G16_UINT;
        case nrd::Format::RG16_SINT: return VK_FORMAT_R16G16_SINT;
        case nrd::Format::RG16_SFLOAT: return VK_FORMAT_R16G16_SFLOAT;
        case nrd::Format::RGBA16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
        case nrd::Format::RGBA16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
        case nrd::Format::RGBA16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
        case nrd::Format::RGBA16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
        case nrd::Format::RGBA16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case nrd::Format::R32_UINT: return VK_FORMAT_R32_UINT;
        case nrd::Format::R32_SINT: return VK_FORMAT_R32_SINT;
        case nrd::Format::R32_SFLOAT: return VK_FORMAT_R32_SFLOAT;
        case nrd::Format::RG32_UINT: return VK_FORMAT_R32G32_UINT;
        case nrd::Format::RG32_SINT: return VK_FORMAT_R32G32_SINT;
        case nrd::Format::RG32_SFLOAT: return VK_FORMAT_R32G32_SFLOAT;
        case nrd::Format::RGB32_UINT: return VK_FORMAT_R32G32B32_UINT;
        case nrd::Format::RGB32_SINT: return VK_FORMAT_R32G32B32_SINT;
        case nrd::Format::RGB32_SFLOAT: return VK_FORMAT_R32G32B32_SFLOAT;
        case nrd::Format::RGBA32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
        case nrd::Format::RGBA32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
        case nrd::Format::RGBA32_SFLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case nrd::Format::R10_G10_B10_A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case nrd::Format::R10_G10_B10_A2_UINT: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
        case nrd::Format::R11_G11_B10_UFLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        case nrd::Format::R9_G9_B9_E5_UFLOAT: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
        default: return VK_FORMAT_UNDEFINED;
    }
}

uint32_t alignUp(uint32_t v, uint32_t a) {
    if (a <= 1u) return v;
    return (v + a - 1u) & ~(a - 1u);
}

struct PoolTexture {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkDeviceSize allocatedBytes = 0;
    bool initializedLayout = false;
};

struct NrdPipelineObj {
    VkDescriptorSetLayout resSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule module = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint32_t textureCount = 0;
    uint32_t storageCount = 0;
};

}  // namespace

struct NrdRelaxDenoiser::Impl {
    static constexpr uint32_t kFrameRing = 3;
    static constexpr uint32_t kMaxDispatchesPerFrame = 64;
    static constexpr nrd::Identifier kRelaxId = 0;

    device::RtDevice* device = nullptr;
    nrd::Instance* instance = nullptr;
    nrd::SPIRVBindingOffsets spirvOffsets{};
    uint32_t cbAndSamplersSetIndex = 0;
    uint32_t resourcesSetIndex = 1;
    uint32_t cbRegisterIndex = 0;
    uint32_t cbStrideBytes = 256;

    VkSampler samplers[2] = {};  // NEAREST_CLAMP, LINEAR_CLAMP
    VkDescriptorSetLayout cbSamplerSetLayout = VK_NULL_HANDLE;
    std::vector<NrdPipelineObj> pipelines;

    std::vector<PoolTexture> permanentPool;
    std::vector<PoolTexture> transientPool;

    // 每帧环形常量缓冲与描述符池，杜绝多帧在途覆写
    VkDescriptorPool frameDescPools[kFrameRing] = {};
    device::GpuBuffer frameConstantBufs[kFrameRing] = {};

    bool createPoolTexture(uint32_t w, uint32_t h, VkFormat fmt, PoolTexture& outTex) {
        outTex = PoolTexture{};
        const auto& vk = device->vk();
        VkDevice dev = device->handle();

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {std::max(1u, w), std::max(1u, h), 1u};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vk.CreateImage(dev, &ici, nullptr, &outTex.image) != VK_SUCCESS) return false;

        VkMemoryRequirements req{};
        vk.GetImageMemoryRequirements(dev, outTex.image, &req);
        uint32_t mt = device->findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) {
            vk.DestroyImage(dev, outTex.image, nullptr);
            outTex.image = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = mt;
        if (vk.AllocateMemory(dev, &mai, nullptr, &outTex.memory) != VK_SUCCESS) {
            vk.DestroyImage(dev, outTex.image, nullptr);
            outTex.image = VK_NULL_HANDLE;
            return false;
        }
        if (vk.BindImageMemory(dev, outTex.image, outTex.memory, 0) != VK_SUCCESS) {
            vk.DestroyImage(dev, outTex.image, nullptr);
            vk.FreeMemory(dev, outTex.memory, nullptr);
            outTex = PoolTexture{};
            return false;
        }
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = outTex.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = fmt;
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vk.CreateImageView(dev, &vci, nullptr, &outTex.view) != VK_SUCCESS) {
            vk.DestroyImage(dev, outTex.image, nullptr);
            vk.FreeMemory(dev, outTex.memory, nullptr);
            outTex = PoolTexture{};
            return false;
        }
        outTex.allocatedBytes = req.size;
        device->vramLedger().recordAlloc(diagnostics::VramCategory::TemporalHistory, req.size);
        return true;
    }

    void destroyPoolTexture(PoolTexture& t) {
        if (!device || !device->initialized()) { t = PoolTexture{}; return; }
        const auto& vk = device->vk();
        VkDevice dev = device->handle();
        if (t.view) vk.DestroyImageView(dev, t.view, nullptr);
        if (t.image) vk.DestroyImage(dev, t.image, nullptr);
        if (t.memory) {
            vk.FreeMemory(dev, t.memory, nullptr);
            device->vramLedger().recordFree(diagnostics::VramCategory::TemporalHistory, t.allocatedBytes);
        }
        t = PoolTexture{};
    }
};

NrdRelaxDenoiser::NrdRelaxDenoiser() : impl_(new Impl()) {}

NrdRelaxDenoiser::~NrdRelaxDenoiser() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

bool NrdRelaxDenoiser::initialized() const {
    return impl_ && impl_->instance != nullptr;
}

bool NrdRelaxDenoiser::init(device::RtDevice& device,
                            uint32_t width,
                            uint32_t height,
                            std::string* outError) {
    shutdown();
    if (!device.initialized() || width == 0 || height == 0) {
        if (outError) *outError = "NrdRelaxDenoiser::init 参数无效";
        return false;
    }

    impl_->device = &device;
    width_ = width;
    height_ = height;

    const nrd::LibraryDesc* libDesc = nrd::GetLibraryDesc();
    if (!libDesc) {
        if (outError) *outError = "nrd::GetLibraryDesc 返回空";
        shutdown();
        return false;
    }
    impl_->spirvOffsets = libDesc->spirvBindingOffsets;

    nrd::DenoiserDesc denoiserDesc{};
    denoiserDesc.identifier = Impl::kRelaxId;
    denoiserDesc.denoiser = nrd::Denoiser::RELAX_DIFFUSE_SPECULAR;

    nrd::InstanceCreationDesc createDesc{};
    createDesc.denoisers = &denoiserDesc;
    createDesc.denoisersNum = 1;

    if (nrd::CreateInstance(createDesc, impl_->instance) != nrd::Result::SUCCESS || !impl_->instance) {
        if (outError) *outError = "nrd::CreateInstance(RELAX_DIFFUSE_SPECULAR) 失败";
        shutdown();
        return false;
    }

    const nrd::InstanceDesc* instDesc = nrd::GetInstanceDesc(*impl_->instance);
    if (!instDesc) {
        if (outError) *outError = "nrd::GetInstanceDesc 返回空";
        shutdown();
        return false;
    }

    impl_->cbAndSamplersSetIndex = instDesc->constantBufferAndSamplersSpaceIndex;
    impl_->resourcesSetIndex = instDesc->resourcesSpaceIndex;
    impl_->cbRegisterIndex = instDesc->constantBufferRegisterIndex;

    VkPhysicalDeviceProperties props{};
    device.inst().GetPhysicalDeviceProperties(device.physicalDevice(), &props);
    const uint32_t minUboAlign = std::max(
        256u, static_cast<uint32_t>(props.limits.minUniformBufferOffsetAlignment));
    impl_->cbStrideBytes = alignUp(std::max(256u, instDesc->constantBufferMaxDataSize), minUboAlign);

    const auto& vk = device.vk();
    VkDevice dev = device.handle();

    // 1. 创建 NRD 所需两个采样器（NEAREST_CLAMP / LINEAR_CLAMP）
    auto createSampler = reinterpret_cast<PFN_vkCreateSampler>(
        device.inst().GetDeviceProcAddr(dev, "vkCreateSampler"));
    if (!createSampler) {
        if (outError) *outError = "缺失 vkCreateSampler";
        shutdown();
        return false;
    }
    for (uint32_t i = 0; i < instDesc->samplersNum && i < 2u; ++i) {
        const VkFilter flt = (instDesc->samplers[i] == nrd::Sampler::NEAREST_CLAMP)
                                 ? VK_FILTER_NEAREST
                                 : VK_FILTER_LINEAR;
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = flt;
        sci.minFilter = flt;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (createSampler(dev, &sci, nullptr, &impl_->samplers[i]) != VK_SUCCESS) {
            if (outError) *outError = "创建 NRD 采样器失败";
            shutdown();
            return false;
        }
    }

    // 2. 创建 ConstantBuffer + Samplers 的公共 DescriptorSetLayout
    std::vector<VkDescriptorSetLayoutBinding> cbBindings;
    {
        VkDescriptorSetLayoutBinding b{};
        b.binding = impl_->spirvOffsets.constantBufferOffset + instDesc->constantBufferRegisterIndex;
        b.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        cbBindings.push_back(b);
    }
    for (uint32_t i = 0; i < instDesc->samplersNum && i < 2u; ++i) {
        VkDescriptorSetLayoutBinding s{};
        s.binding = impl_->spirvOffsets.samplerOffset + instDesc->samplersBaseRegisterIndex + i;
        s.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        s.descriptorCount = 1;
        s.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        s.pImmutableSamplers = &impl_->samplers[i];
        cbBindings.push_back(s);
    }
    VkDescriptorSetLayoutCreateInfo cbDslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    cbDslCi.bindingCount = static_cast<uint32_t>(cbBindings.size());
    cbDslCi.pBindings = cbBindings.data();
    if (vk.CreateDescriptorSetLayout(dev, &cbDslCi, nullptr, &impl_->cbSamplerSetLayout) != VK_SUCCESS) {
        if (outError) *outError = "创建 NRD CB/Sampler DescriptorSetLayout 失败";
        shutdown();
        return false;
    }

    // 3. 为官方 RELAX 每一条 SPIR-V 计算管线创建紧凑 DescriptorSetLayout + ComputePipeline
    impl_->pipelines.resize(instDesc->pipelinesNum);
    for (uint32_t p = 0; p < instDesc->pipelinesNum; ++p) {
        const nrd::PipelineDesc& pd = instDesc->pipelines[p];
        NrdPipelineObj& dst = impl_->pipelines[p];

        if (!pd.computeShaderSPIRV.bytecode || pd.computeShaderSPIRV.size == 0) {
            if (outError) *outError = "NRD 管线缺少嵌入 SPIR-V 字节码";
            shutdown();
            return false;
        }

        std::vector<VkDescriptorSetLayoutBinding> resBinds;
        for (uint32_t r = 0; r < pd.resourceRangesNum; ++r) {
            const nrd::ResourceRangeDesc& rr = pd.resourceRanges[r];
            const bool isTex = (rr.descriptorType == nrd::DescriptorType::TEXTURE);
            const uint32_t baseReg = (isTex ? impl_->spirvOffsets.textureOffset
                                            : impl_->spirvOffsets.storageTextureAndBufferOffset) +
                                     instDesc->resourcesBaseRegisterIndex;
            if (isTex) dst.textureCount = rr.descriptorsNum;
            else dst.storageCount = rr.descriptorsNum;

            for (uint32_t k = 0; k < rr.descriptorsNum; ++k) {
                VkDescriptorSetLayoutBinding b{};
                b.binding = baseReg + k;
                b.descriptorType = isTex ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                         : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                b.descriptorCount = 1;
                b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
                resBinds.push_back(b);
            }
        }

        VkDescriptorSetLayoutCreateInfo resDslCi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        resDslCi.bindingCount = static_cast<uint32_t>(resBinds.size());
        resDslCi.pBindings = resBinds.data();
        if (vk.CreateDescriptorSetLayout(dev, &resDslCi, nullptr, &dst.resSetLayout) != VK_SUCCESS) {
            if (outError) *outError = "创建 NRD 资源 DescriptorSetLayout 失败";
            shutdown();
            return false;
        }

        // 按 NRD 声明的 registerSpace 精确放置两个 SetLayout
        VkDescriptorSetLayout setLayouts[2] = {};
        const uint32_t maxSetIdx = std::max(impl_->cbAndSamplersSetIndex, impl_->resourcesSetIndex);
        if (maxSetIdx >= 2u || impl_->cbAndSamplersSetIndex == impl_->resourcesSetIndex) {
            if (outError) *outError = "NRD registerSpace 索引配置非预期";
            shutdown();
            return false;
        }
        setLayouts[impl_->cbAndSamplersSetIndex] = impl_->cbSamplerSetLayout;
        setLayouts[impl_->resourcesSetIndex] = dst.resSetLayout;

        VkPipelineLayoutCreateInfo plCi{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        plCi.setLayoutCount = 2;
        plCi.pSetLayouts = setLayouts;
        if (vk.CreatePipelineLayout(dev, &plCi, nullptr, &dst.layout) != VK_SUCCESS) {
            if (outError) *outError = "创建 NRD PipelineLayout 失败";
            shutdown();
            return false;
        }

        VkShaderModuleCreateInfo smCi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smCi.codeSize = static_cast<size_t>(pd.computeShaderSPIRV.size);
        smCi.pCode = reinterpret_cast<const uint32_t*>(pd.computeShaderSPIRV.bytecode);
        if (vk.CreateShaderModule(dev, &smCi, nullptr, &dst.module) != VK_SUCCESS) {
            if (outError) *outError = "创建 NRD SPIR-V ShaderModule 失败";
            shutdown();
            return false;
        }

        VkPipelineShaderStageCreateInfo stCi{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stCi.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        stCi.module = dst.module;
        stCi.pName = instDesc->shaderEntryPoint ? instDesc->shaderEntryPoint : "main";

        VkComputePipelineCreateInfo cpCi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpCi.stage = stCi;
        cpCi.layout = dst.layout;
        if (vk.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpCi, nullptr, &dst.pipeline) != VK_SUCCESS) {
            if (outError) *outError = std::string("创建 NRD RELAX 计算管线失败: ") + pd.shaderIdentifier;
            shutdown();
            return false;
        }
    }

    // 4. 创建 NRD 永久历史纹理池与临时工作纹理池
    impl_->permanentPool.resize(instDesc->permanentPoolSize);
    for (uint32_t i = 0; i < instDesc->permanentPoolSize; ++i) {
        const nrd::TextureDesc& td = instDesc->permanentPool[i];
        const uint32_t tw = std::max(1u, (width_ + td.downsampleFactor - 1u) / td.downsampleFactor);
        const uint32_t th = std::max(1u, (height_ + td.downsampleFactor - 1u) / td.downsampleFactor);
        if (!impl_->createPoolTexture(tw, th, nrdFormatToVk(td.format), impl_->permanentPool[i])) {
            if (outError) *outError = "创建 NRD permanentPool 纹理失败";
            shutdown();
            return false;
        }
    }
    impl_->transientPool.resize(instDesc->transientPoolSize);
    for (uint32_t i = 0; i < instDesc->transientPoolSize; ++i) {
        const nrd::TextureDesc& td = instDesc->transientPool[i];
        const uint32_t tw = std::max(1u, (width_ + td.downsampleFactor - 1u) / td.downsampleFactor);
        const uint32_t th = std::max(1u, (height_ + td.downsampleFactor - 1u) / td.downsampleFactor);
        if (!impl_->createPoolTexture(tw, th, nrdFormatToVk(td.format), impl_->transientPool[i])) {
            if (outError) *outError = "创建 NRD transientPool 纹理失败";
            shutdown();
            return false;
        }
    }

    // 5. 创建按帧环形描述符池与常量缓冲
    for (uint32_t f = 0; f < Impl::kFrameRing; ++f) {
        VkDescriptorPoolSize sizes[4] = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, Impl::kMaxDispatchesPerFrame},
            {VK_DESCRIPTOR_TYPE_SAMPLER, Impl::kMaxDispatchesPerFrame * 2u},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, Impl::kMaxDispatchesPerFrame * 16u},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, Impl::kMaxDispatchesPerFrame * 8u},
        };
        VkDescriptorPoolCreateInfo dpCi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dpCi.maxSets = Impl::kMaxDispatchesPerFrame * 2u;
        dpCi.poolSizeCount = 4;
        dpCi.pPoolSizes = sizes;
        if (vk.CreateDescriptorPool(dev, &dpCi, nullptr, &impl_->frameDescPools[f]) != VK_SUCCESS) {
            if (outError) *outError = "创建 NRD 帧描述符池失败";
            shutdown();
            return false;
        }

        if (!device.createBuffer(
                static_cast<VkDeviceSize>(impl_->cbStrideBytes) * Impl::kMaxDispatchesPerFrame,
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::TemporalHistory,
                impl_->frameConstantBufs[f],
                outError)) {
            shutdown();
            return false;
        }
    }

    diagnostics::logInfo(
        "temporal",
        "官方 NVIDIA NRD v%u.%u.%u RELAX_DIFFUSE_SPECULAR 初始化完成: %ux%u "
        "pipelines=%u permPool=%u transPool=%u normalEnc=%u",
        libDesc->versionMajor, libDesc->versionMinor, libDesc->versionBuild,
        width_, height_, instDesc->pipelinesNum,
        instDesc->permanentPoolSize, instDesc->transientPoolSize,
        static_cast<uint32_t>(libDesc->normalEncoding));
    return true;
}

bool NrdRelaxDenoiser::denoise(VkCommandBuffer cmd,
                               uint32_t frameRingIndex,
                               const NrdRelaxCameraParams& cam,
                               const NrdRelaxInputs& io,
                               std::string* outError) {
    if (!initialized() || cmd == VK_NULL_HANDLE) {
        if (outError) *outError = "NrdRelaxDenoiser 未初始化或 cmd 为空";
        return false;
    }

    // 1. 填充官方 NRD CommonSettings 与 RelaxSettings
    nrd::CommonSettings common{};
    std::memcpy(common.viewToClipMatrix, cam.viewToClip, sizeof(common.viewToClipMatrix));
    std::memcpy(common.viewToClipMatrixPrev, cam.viewToClipPrev, sizeof(common.viewToClipMatrixPrev));
    std::memcpy(common.worldToViewMatrix, cam.worldToView, sizeof(common.worldToViewMatrix));
    std::memcpy(common.worldToViewMatrixPrev, cam.worldToViewPrev, sizeof(common.worldToViewMatrixPrev));
    common.motionVectorScale[0] = cam.motionScaleX;
    common.motionVectorScale[1] = cam.motionScaleY;
    common.motionVectorScale[2] = 0.0f;
    common.cameraJitter[0] = cam.jitterX;
    common.cameraJitter[1] = cam.jitterY;
    common.cameraJitterPrev[0] = cam.jitterPrevX;
    common.cameraJitterPrev[1] = cam.jitterPrevY;
    common.resourceSize[0] = static_cast<uint16_t>(width_);
    common.resourceSize[1] = static_cast<uint16_t>(height_);
    common.resourceSizePrev[0] = static_cast<uint16_t>(width_);
    common.resourceSizePrev[1] = static_cast<uint16_t>(height_);
    common.rectSize[0] = static_cast<uint16_t>(width_);
    common.rectSize[1] = static_cast<uint16_t>(height_);
    common.rectSizePrev[0] = static_cast<uint16_t>(width_);
    common.rectSizePrev[1] = static_cast<uint16_t>(height_);
    common.timeDeltaBetweenFrames = cam.frameTimeMs;
    common.denoisingRange = cam.denoisingRange;
    common.frameIndex = cam.frameIndex;
    common.accumulationMode = cam.resetHistory
                                  ? nrd::AccumulationMode::CLEAR_AND_RESTART
                                  : nrd::AccumulationMode::CONTINUE;
    common.isMotionVectorInWorldSpace = false;

    if (nrd::SetCommonSettings(*impl_->instance, common) != nrd::Result::SUCCESS) {
        if (outError) *outError = "nrd::SetCommonSettings 失败";
        return false;
    }

    nrd::RelaxSettings relax{};
    // 响应优先的低滞后时域配置（彻底根治 30 帧盲目历史累积导致的光效残留、拖影与开关灯迟滞！）
    relax.diffuseMaxAccumulatedFrameNum = 12;
    relax.specularMaxAccumulatedFrameNum = 8;
    relax.diffuseMaxFastAccumulatedFrameNum = 3;
    relax.specularMaxFastAccumulatedFrameNum = 2;
    relax.diffusePhiLuminance = 1.6f;
    relax.specularPhiLuminance = 1.2f;
    relax.lobeAngleFraction = 0.45f;
    relax.roughnessFraction = 0.15f;
    // 根据视频设置页实时切换 NRD RELAX 降噪档位（0=极速 2 轮无 PrePass / 1=均衡 3 轮无 PrePass / 2=高质量 4 轮含 PrePass）
    if (cam.qualityLevel >= 2u) {
        relax.diffusePrepassBlurRadius = 24.0f;
        relax.specularPrepassBlurRadius = 36.0f;
        relax.historyFixFrameNum = 2;
        relax.spatialVarianceEstimationHistoryThreshold = 3;
        relax.atrousIterationNum = 4;
    } else if (cam.qualityLevel == 1u) {
        relax.diffusePrepassBlurRadius = 0.0f;
        relax.specularPrepassBlurRadius = 0.0f;
        relax.historyFixFrameNum = 2;
        relax.spatialVarianceEstimationHistoryThreshold = 2;
        relax.atrousIterationNum = 3;
    } else {
        relax.diffusePrepassBlurRadius = 0.0f;
        relax.specularPrepassBlurRadius = 0.0f;
        relax.historyFixFrameNum = 1;
        relax.spatialVarianceEstimationHistoryThreshold = 2;
        relax.atrousIterationNum = 2;
    }
    relax.enableAntiFirefly = true;
    if (nrd::SetDenoiserSettings(*impl_->instance, Impl::kRelaxId, &relax) != nrd::Result::SUCCESS) {
        if (outError) *outError = "nrd::SetDenoiserSettings(RELAX) 失败";
        return false;
    }

    const nrd::Identifier id = Impl::kRelaxId;
    const nrd::DispatchDesc* dispatches = nullptr;
    uint32_t dispatchCount = 0;
    if (nrd::GetComputeDispatches(*impl_->instance, &id, 1, dispatches, dispatchCount) !=
        nrd::Result::SUCCESS) {
        if (outError) *outError = "nrd::GetComputeDispatches 失败";
        return false;
    }
    if (dispatchCount > Impl::kMaxDispatchesPerFrame) {
        if (outError) *outError = "NRD dispatch 数量超出每帧预留上限";
        return false;
    }

    const auto& vk = impl_->device->vk();
    VkDevice dev = impl_->device->handle();

    // 2. 首次执行时将永久/临时池纹理从 UNDEFINED 转为 GENERAL
    std::vector<VkImageMemoryBarrier> initBars;
    auto ensurePoolGeneral = [&](std::vector<PoolTexture>& poolVec) {
        for (auto& pt : poolVec) {
            if (!pt.initializedLayout) {
                VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                b.srcAccessMask = 0;
                b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.image = pt.image;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                initBars.push_back(b);
                pt.initializedLayout = true;
            }
        }
    };
    ensurePoolGeneral(impl_->permanentPool);
    ensurePoolGeneral(impl_->transientPool);
    if (!initBars.empty()) {
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 0, nullptr, 0, nullptr,
                              static_cast<uint32_t>(initBars.size()), initBars.data());
    }

    // 3. 重置当前帧槽描述符池并逐个执行 NRD RELAX 计算 Dispatch
    const uint32_t ring = frameRingIndex % Impl::kFrameRing;
    auto resetDescPool = reinterpret_cast<PFN_vkResetDescriptorPool>(
        impl_->device->inst().GetDeviceProcAddr(dev, "vkResetDescriptorPool"));
    if (!resetDescPool || resetDescPool(dev, impl_->frameDescPools[ring], 0) != VK_SUCCESS) {
        if (outError) *outError = "vkResetDescriptorPool 失败";
        return false;
    }

    auto resolveResourceView = [&](const nrd::ResourceDesc& rd) -> VkImageView {
        switch (rd.type) {
            case nrd::ResourceType::IN_MV: return io.inMotionView;
            case nrd::ResourceType::IN_NORMAL_ROUGHNESS: return io.inNormalRoughnessView;
            case nrd::ResourceType::IN_VIEWZ: return io.inViewZView;
            case nrd::ResourceType::IN_DIFF_RADIANCE_HITDIST: return io.inDiffView;
            case nrd::ResourceType::IN_SPEC_RADIANCE_HITDIST: return io.inSpecView;
            case nrd::ResourceType::OUT_DIFF_RADIANCE_HITDIST: return io.outDiffView;
            case nrd::ResourceType::OUT_SPEC_RADIANCE_HITDIST: return io.outSpecView;
            case nrd::ResourceType::TRANSIENT_POOL:
                return (rd.indexInPool < impl_->transientPool.size())
                           ? impl_->transientPool[rd.indexInPool].view
                           : VK_NULL_HANDLE;
            case nrd::ResourceType::PERMANENT_POOL:
                return (rd.indexInPool < impl_->permanentPool.size())
                           ? impl_->permanentPool[rd.indexInPool].view
                           : VK_NULL_HANDLE;
            default:
                return VK_NULL_HANDLE;
        }
    };

    uint8_t* cbMapped = static_cast<uint8_t*>(impl_->frameConstantBufs[ring].mapped);

    for (uint32_t d = 0; d < dispatchCount; ++d) {
        const nrd::DispatchDesc& dd = dispatches[d];
        if (dd.pipelineIndex >= impl_->pipelines.size()) {
            if (outError) *outError = "NRD Dispatch pipelineIndex 越界";
            return false;
        }
        const NrdPipelineObj& pObj = impl_->pipelines[dd.pipelineIndex];

        // 拷贝本 dispatch 常量数据至环形 UBO 槽
        const uint32_t cbOff = d * impl_->cbStrideBytes;
        if (dd.constantBufferData && dd.constantBufferDataSize > 0) {
            std::memcpy(cbMapped + cbOff, dd.constantBufferData, dd.constantBufferDataSize);
        }

        VkDescriptorSetLayout allocLayouts[2] = {impl_->cbSamplerSetLayout, pObj.resSetLayout};
        VkDescriptorSet sets[2] = {};
        VkDescriptorSetAllocateInfo dsAi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dsAi.descriptorPool = impl_->frameDescPools[ring];
        dsAi.descriptorSetCount = 2;
        dsAi.pSetLayouts = allocLayouts;
        if (vk.AllocateDescriptorSets(dev, &dsAi, sets) != VK_SUCCESS) {
            if (outError) *outError = "分配 NRD Dispatch DescriptorSets 失败";
            return false;
        }

        VkDescriptorBufferInfo cbInfo{
            impl_->frameConstantBufs[ring].handle, cbOff,
            std::max(16u, dd.constantBufferDataSize)};

        std::vector<VkDescriptorImageInfo> imgInfos(dd.resourcesNum);
        std::vector<VkWriteDescriptorSet> writes;
        writes.reserve(1u + dd.resourcesNum);

        {
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = sets[0];
            w.dstBinding = impl_->spirvOffsets.constantBufferOffset + impl_->cbRegisterIndex;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            w.pBufferInfo = &cbInfo;
            writes.push_back(w);
        }

        uint32_t texSlot = 0;
        uint32_t uavSlot = 0;
        for (uint32_t r = 0; r < dd.resourcesNum; ++r) {
            const nrd::ResourceDesc& rd = dd.resources[r];
            const bool isTex = (rd.descriptorType == nrd::DescriptorType::TEXTURE);
            VkImageView view = resolveResourceView(rd);
            if (view == VK_NULL_HANDLE) {
                if (outError) {
                    *outError = std::string("NRD 缺少必需资源绑定: ") + nrd::GetResourceTypeString(rd.type);
                }
                return false;
            }
            imgInfos[r] = VkDescriptorImageInfo{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};

            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = sets[1];
            w.dstBinding = isTex ? (impl_->spirvOffsets.textureOffset + texSlot++)
                                 : (impl_->spirvOffsets.storageTextureAndBufferOffset + uavSlot++);
            w.descriptorCount = 1;
            w.descriptorType = isTex ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                     : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w.pImageInfo = &imgInfos[r];
            writes.push_back(w);
        }
        vk.UpdateDescriptorSets(dev, static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

        VkDescriptorSet orderedSets[2] = {};
        orderedSets[impl_->cbAndSamplersSetIndex] = sets[0];
        orderedSets[impl_->resourcesSetIndex] = sets[1];

        vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pObj.pipeline);
        vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                 pObj.layout, 0, 2, orderedSets, 0, nullptr);
        vk.CmdDispatch(cmd, dd.gridWidth, dd.gridHeight, 1u);

        // Pass 间全局计算着色器写->读屏障，确保多阶段 RELAX 依赖严格可见
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              0, 1, &mb, 0, nullptr, 0, nullptr);
    }

    return true;
}

void NrdRelaxDenoiser::shutdown() {
    if (!impl_) return;
    if (impl_->device && impl_->device->initialized()) {
        const auto& vk = impl_->device->vk();
        VkDevice dev = impl_->device->handle();

        for (uint32_t f = 0; f < Impl::kFrameRing; ++f) {
            if (impl_->frameDescPools[f]) {
                vk.DestroyDescriptorPool(dev, impl_->frameDescPools[f], nullptr);
                impl_->frameDescPools[f] = VK_NULL_HANDLE;
            }
            impl_->device->destroyBuffer(impl_->frameConstantBufs[f]);
        }
        for (auto& pt : impl_->permanentPool) impl_->destroyPoolTexture(pt);
        for (auto& tt : impl_->transientPool) impl_->destroyPoolTexture(tt);
        impl_->permanentPool.clear();
        impl_->transientPool.clear();

        for (auto& p : impl_->pipelines) {
            if (p.pipeline) vk.DestroyPipeline(dev, p.pipeline, nullptr);
            if (p.module) vk.DestroyShaderModule(dev, p.module, nullptr);
            if (p.layout) vk.DestroyPipelineLayout(dev, p.layout, nullptr);
            if (p.resSetLayout) vk.DestroyDescriptorSetLayout(dev, p.resSetLayout, nullptr);
        }
        impl_->pipelines.clear();

        if (impl_->cbSamplerSetLayout) {
            vk.DestroyDescriptorSetLayout(dev, impl_->cbSamplerSetLayout, nullptr);
            impl_->cbSamplerSetLayout = VK_NULL_HANDLE;
        }
        auto destroySampler = reinterpret_cast<PFN_vkDestroySampler>(
            impl_->device->inst().GetDeviceProcAddr(dev, "vkDestroySampler"));
        for (uint32_t i = 0; i < 2u; ++i) {
            if (impl_->samplers[i] && destroySampler) {
                destroySampler(dev, impl_->samplers[i], nullptr);
            }
            impl_->samplers[i] = VK_NULL_HANDLE;
        }
    }
    if (impl_->instance) {
        nrd::DestroyInstance(*impl_->instance);
        impl_->instance = nullptr;
    }
    impl_->device = nullptr;
    width_ = 0;
    height_ = 0;
}

}  // namespace mcptracer::temporal
