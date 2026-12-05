// 确定性光学介质与光传输物理引擎 Vulkan 计算管线编排器（OpticalEnginePipeline）。
// 架构特性（彻底摆脱 720p 超分 + 蒙特卡洛噪点 + NRD 降噪涂抹）：
// 1. 100% 原生显示分辨率（如 1920x1080）主可见性与材质 V-Buffer（0 抖动、0 超分模糊）；
// 2. 世界空间有向表面光元确定性求解器 L = E + T L（同步 Jacobi 乒乓 + 双向编辑变更传播 + 可检残差）；
// 3. 二维浅水波动方程 PDE + 精确矢量 Snell-Fresnel 能量守恒前向焦散；
// 4. 三维视锥体 Froxel 耦合介质散射（太阳丁达尔 + 云影 + 无栈 LightBVH 局地雾光）；
// 5. 全 GPU Indirect Dispatch 稀疏半影圆盘求积队列与镜面/折射/色散波前队列（0 CPU 回读）。
#pragma once

#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/gpu_profiler.h"
#include "optical/optical_brick_world.h"
#include "resource/gpu_timeline.h"
#include "resource/texture_atlas.h"
#include "scene/scene_database.h"

#include <cstdint>
#include <string>

namespace mcptracer::optical {

// 与 optical_common.glsl OpticalFrameUniforms 严格对齐（320 字节 = 20 x vec4）
struct OpticalFrameUniformsGpu {
    float camPos[3] = {0.0f, 3.0f, 8.0f};
    float tanHalfFovY = 0.57735027f;
    float camRight[3] = {1.0f, 0.0f, 0.0f};
    float aspect = 16.0f / 9.0f;
    float camUp[3] = {0.0f, 1.0f, 0.0f};
    float exposure = 1.0f;
    float camForward[3] = {0.0f, 0.0f, -1.0f};
    float tMax = 512.0f;

    float prevCamPos[3] = {0.0f, 3.0f, 8.0f};
    float prevTanHalfFovY = 0.57735027f;
    float prevCamRight[3] = {1.0f, 0.0f, 0.0f};
    float prevAspect = 16.0f / 9.0f;
    float prevCamUp[3] = {0.0f, 1.0f, 0.0f};
    float jitterX = 0.0f;
    float prevCamForward[3] = {0.0f, 0.0f, -1.0f};
    float jitterY = 0.0f;

    float sunDir[3] = {0.45f, 0.85f, 0.28f};
    float sunAngularRadius = 0.015f;
    float sunRadiance[3] = {3.2f, 2.95f, 2.65f};
    float timeSec = 0.0f;
    float skyZenith[3] = {0.16f, 0.36f, 0.82f};
    uint32_t featureFlags = 0u;
    float skyHorizon[3] = {0.58f, 0.74f, 0.95f};
    float bloomScale = 1.0f;

    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t frameIndex = 0u;
    uint32_t maxBounces = 6u;

    uint32_t materialCount = 1u;
    uint32_t lightBvhNodeCount = 0u;
    uint32_t orderedLightCount = 0u;
    uint32_t weatherFlags = 0u;

    float lightningPos[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float waveOriginXZ[2] = {0.0f, 0.0f};
    float waterIor = 1.3333f;
    float airIor = 1.0f;

    uint32_t editEventCount = 0u;
    uint32_t sweepParity = 0u;
    uint32_t sweepIdx = 0u;
    uint32_t solverFlags = 0u;  // bit0=forceFullRelax, bit1=reset, bit2=disableSkyFill(闭室验证)

    float waveImpulse0[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float waveImpulse1[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    uint32_t froxelW = 128u;
    uint32_t froxelH = 72u;
    uint32_t froxelD = 32u;
    uint32_t patchCapacity = 524288u;
};
static_assert(sizeof(OpticalFrameUniformsGpu) == 320, "OpticalFrameUniformsGpu must be 320 bytes");

struct OpticalDispatchConfig {
    OpticalFrameUniformsGpu uniforms{};
    uint32_t solverSweeps = 2u;          // 每帧 Jacobi 算子松弛轮数（稳态 1-2，编辑帧自动增至 4，基准可设为 1..16）
    bool forceFullPatchScan = false;     // true = 扫描全部 524,288 槽（离线收敛测试/世界编辑帧）
    bool forceSyntheticWave = false;     // 仅用于离线焦散折射率与通量守恒验证测试
    float syntheticWaterDepth = 2.5f;
};

struct OpticalImage {
    VkImage handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDeviceSize allocatedBytes = 0;
    bool initializedLayout = false;
};

class OpticalEnginePipeline {
public:
    static constexpr uint32_t kFrameRingSize = 4u;
    static constexpr uint32_t kPatchCapacity = 524288u;
    static constexpr uint32_t kMaxActivePatches = 65536u;
    static constexpr uint32_t kFroxelW = 64u;
    static constexpr uint32_t kFroxelH = 36u;
    static constexpr uint32_t kFroxelD = 16u;

    OpticalEnginePipeline() = default;
    ~OpticalEnginePipeline();

    OpticalEnginePipeline(const OpticalEnginePipeline&) = delete;
    OpticalEnginePipeline& operator=(const OpticalEnginePipeline&) = delete;

    bool init(device::RtDevice& device,
              resource::DeferredReclaimQueue& reclaim,
              uint32_t width,
              uint32_t height,
              std::string* outError = nullptr);

    void shutdown();

    bool resize(uint32_t width, uint32_t height, uint64_t lastReadSerial, std::string* outError = nullptr);

    void requestResetLightField() { resetLightFieldPending_ = true; }

    bool recordDispatch(VkCommandBuffer cmd,
                        uint32_t frameRingIndex,
                        const scene::SceneDatabase& db,
                        const acceleration::AccelerationStructureManager& asMgr,
                        const OpticalBrickWorld& brickWorld,
                        const OpticalDispatchConfig& cfg,
                        uint64_t lastReadSerial,
                        std::string* outError = nullptr,
                        resource::TextureAtlas* atlas = nullptr,
                        diagnostics::GpuTimestampProfiler* stageProfiler = nullptr);

    bool initialized() const { return primaryPipe_ != VK_NULL_HANDLE; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

    const OpticalImage& hdrColorImage() const { return hdrColorImg_; }
    VkBuffer activePatchQueueBuffer() const { return activePatchQueueBuf_.handle; }
    VkBuffer screenQueueBuffer() const { return screenQueueBuf_.handle; }
    VkBuffer waterWaveBuffer() const { return waterWaveBuf_.handle; }
    VkBuffer surfacePatchBuffer() const { return surfacePatchBuf_.handle; }
    uint64_t totalVramBytes() const;

private:
    bool createImage2D(uint32_t w, uint32_t h, VkFormat fmt, OpticalImage& outImg, std::string* outError);
    bool createImage3D(uint32_t w, uint32_t h, uint32_t d, VkFormat fmt, OpticalImage& outImg, std::string* outError);
    void destroyImage(OpticalImage& img);
    void deferDestroyImage(OpticalImage& img, uint64_t retireSerial);
    bool createPipelines(std::string* outError);
    void destroyPipelines();
    bool syncMaterialBuffer(VkCommandBuffer cmd,
                            uint32_t frameRingIndex,
                            const scene::SceneDatabase& db,
                            const resource::TextureAtlas* atlas,
                            uint64_t lastReadSerial,
                            std::string* outError);

    device::RtDevice* device_ = nullptr;
    resource::DeferredReclaimQueue* reclaim_ = nullptr;
    uint32_t width_ = 0u;
    uint32_t height_ = 0u;
    uint32_t cloudDivisor_ = 3u;

    // 统一 24 绑定核心管线布局 + 全部 6 个核心计算管线
    VkDescriptorSetLayout mainDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout mainPipeLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkDescriptorSet mainDescSets_[kFrameRingSize]{};

    VkShaderModule waterMod_ = VK_NULL_HANDLE;
    VkPipeline waterPipe_ = VK_NULL_HANDLE;
    VkShaderModule froxelMod_ = VK_NULL_HANDLE;
    VkPipeline froxelPipe_ = VK_NULL_HANDLE;
    VkShaderModule primaryMod_ = VK_NULL_HANDLE;
    VkPipeline primaryPipe_ = VK_NULL_HANDLE;
    VkShaderModule solverMod_ = VK_NULL_HANDLE;
    VkPipeline solverPipe_ = VK_NULL_HANDLE;
    VkShaderModule directGiMod_ = VK_NULL_HANDLE;
    VkPipeline directGiPipe_ = VK_NULL_HANDLE;
    VkShaderModule penumbraMod_ = VK_NULL_HANDLE;
    VkPipeline penumbraPipe_ = VK_NULL_HANDLE;
    VkShaderModule specMod_ = VK_NULL_HANDLE;
    VkPipeline specPipe_ = VK_NULL_HANDLE;
    VkShaderModule composeMod_ = VK_NULL_HANDLE;
    VkPipeline composePipe_ = VK_NULL_HANDLE;

    // 复用半/1/3 分辨率 3D 体积云管线
    VkDescriptorSetLayout skyDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout skyPipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule skyMod_ = VK_NULL_HANDLE;
    VkPipeline skyPipe_ = VK_NULL_HANDLE;
    VkDescriptorSet skyDescSets_[kFrameRingSize]{};

    // 轻量 1 线程 GPU Indirect Dispatch 准备管线
    VkDescriptorSetLayout prepDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout prepPipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule prepMod_ = VK_NULL_HANDLE;
    VkPipeline prepPipe_ = VK_NULL_HANDLE;
    VkDescriptorSet prepDescSets_[kFrameRingSize]{};

    // 持久 GPU 缓冲
    device::GpuBuffer uboBufs_[kFrameRingSize]{};
    device::GpuBuffer skyUboBufs_[kFrameRingSize]{};
    device::GpuBuffer materialBuf_{};
    device::GpuBuffer materialStagingBufs_[kFrameRingSize]{};
    size_t materialCapacityCount_ = 0u;
    uint64_t uploadedMaterialRev_ = 0ull;

    device::GpuBuffer surfacePatchBuf_{};       // 524,288 x 48 B = 24.0 MiB
    device::GpuBuffer activePatchQueueBuf_{};   // 16 B header + 65,536 x 4 B = 256 KiB
    device::GpuBuffer screenQueueBuf_{};        // 16 B header + 2 * W * H * 4 B
    device::GpuBuffer indirectCmdBuf_{};        // 3 x 16 B VkDispatchIndirectCommand
    device::GpuBuffer waterWaveBuf_{};          // 256x256 PDE A/B + caustic + waterLevelY = 1.5 MiB
    device::GpuBuffer lightGridBuf_{};          // 32x16x32 (4m) L2 常驻三维局部光源网格 = 1.0 MiB

    // 原生全分辨率 V-Buffer + HDR + Sky + 3D Froxel
    OpticalImage primaryHitA_{};
    OpticalImage primaryHitB_{};
    OpticalImage primaryAlbedoRough_{};
    OpticalImage primaryShadingN_{};
    OpticalImage hdrColorImg_{};
    OpticalImage skyHalfImg_{};
    OpticalImage froxelImg_{};
    OpticalImage solarTileImg_{};
    resource::TextureAtlas defaultAtlas_{};

    bool resetLightFieldPending_ = true;
    uint32_t waveParity_ = 0u;
    uint32_t rollingScanCursor_ = 0u;
    float waveOriginX_ = 0.0f;
    float waveOriginZ_ = 0.0f;
    bool waveOriginInit_ = false;

    int32_t cachedLightGridOrg_[3] = {INT32_MIN, INT32_MIN, INT32_MIN};
    uint64_t cachedLightGridRev_ = UINT64_MAX;
    uint32_t cachedLightGridCount_ = UINT32_MAX;
};

}  // namespace mcptracer::optical
