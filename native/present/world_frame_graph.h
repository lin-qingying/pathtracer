// 完整统一渲染帧图（WorldFrameGraph）：
// 将 SceneDatabase(u32) -> TextureAtlas -> AccelerationStructureManager(分页 Arena + 共享 Scratch)
//   -> PathTracerPipeline(多弹射 NEE/MIS/RR + G-Buffer)
//   -> 官方 NVIDIA NRD v4.18.0 RELAX_DIFFUSE_SPECULAR (内部渲染分辨率降噪)
//   -> nrd_to_fsr_compose (天空合成 + 线性 viewZ -> NDC depth)
//   -> 官方 AMD FidelityFX FSR 2 v2.2.1 Vulkan (内部渲染分辨率 -> 输出显示分辨率超分)
//   -> final_tonemap (ACES 色调映射 + sRGB) -> SharedOutputPool 共享输出槽
// 在单次 RT 队列提交中闭环执行，零热路径回读，零 vkQueueWaitIdle。
#pragma once

#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "diagnostics/gpu_profiler.h"
#include "frame_generated.h"
#include "optical/optical_brick_world.h"
#include "optical/optical_engine_pipeline.h"
#include "present/shared_output_pool.h"
#include "render/path_tracer_pipeline.h"
#include "render/rtxdi_sampler.h"
#include "resource/gpu_timeline.h"
#include "resource/texture_atlas.h"
#include "scene/scene_database.h"
#include "temporal/fsr2_upscaler.h"
#include "temporal/nrd_relax_denoiser.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace mcptracer::present {

class WorldFrameGraph {
public:
    WorldFrameGraph() = default;
    ~WorldFrameGraph();

    WorldFrameGraph(const WorldFrameGraph&) = delete;
    WorldFrameGraph& operator=(const WorldFrameGraph&) = delete;

    bool init(device::RtDevice& device,
              uint32_t renderWidth,
              uint32_t renderHeight,
              uint32_t displayWidth,
              uint32_t displayHeight,
              std::string* outError = nullptr);

    void shutdown();

    bool resize(uint32_t renderWidth,
                uint32_t renderHeight,
                uint32_t displayWidth,
                uint32_t displayHeight,
                std::string* outError = nullptr);

    bool initialized() const { return initialized_; }

    // ---- 场景与资源事务写入（供 C ABI / JNI 调用） ----
    void setWorldEpoch(uint64_t newEpoch);
    void setResourceEpoch(uint64_t newEpoch);
    void setMaterial(const MaterialRecord& rec);
    void setBlockCube(uint32_t blockstateId,
                      const uint32_t faceMaterials[6],
                      uint32_t packedOccAndUv,
                      uint32_t modelKind,
                      float fluidHeight);
    bool setBlockCustomMesh(uint32_t blockstateId,
                            uint8_t occlusionMask,
                            const void* triData,
                            uint32_t triCount);
    bool syncEntities(const void* entityData, uint32_t entityCount);
    bool setAtlasSubImage(uint32_t texId, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h, const uint8_t* rgba8);
    // 请求在下一帧渲染完成后落盘一张诊断 BMP（仅单帧生效，正常热路径零回读）。
    void requestDiagnosticCapture(const char* outBmpPath);
    // 接收 IDL v3 的 4x1024 u32 分页，齐页后原子发布到 SceneDatabase
    bool submitSectionFullPage(const SectionFullPage& page);
    bool submitSectionDeltaPage(const SectionDeltaPage& page);
    bool submitSectionUnloadBatch(const SectionUnloadBatch& batch);
    void submitSectionDirect(int32_t sx, int32_t sy, int32_t sz, uint32_t flags, const uint32_t* blocks4096);
    void updateBiomeChunk(int32_t chunkX, int32_t chunkZ, const uint32_t* rgbTriplets48);

    // 执行完整世界帧：AS 增量更新 -> 路径追踪 -> NRD RELAX -> 合成 -> FSR 2 -> ToneMap -> 共享输出槽
    PtStatus renderAndSubmitWorldFrame(SharedOutputPool& outputPool,
                                       const FrameSnapshot& snapshot,
                                       uint32_t maxBounces,
                                       uint32_t spp,
                                       float sharpness,
                                       uint64_t* outEpoch,
                                       uint32_t* outSlotIndex,
                                       std::string* outError = nullptr);

    scene::SceneDatabase& sceneDb() { return db_; }
    const acceleration::AccelerationStructureManager& asManager() const { return asMgr_; }

private:
    struct InternalImage {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDeviceSize allocatedBytes = 0;
        bool initializedLayout = false;
    };

    struct PendingSectionTx {
        uint64_t worldEpoch = 0;
        uint64_t transactionId = 0;
        scene::SectionKey key{};
        uint32_t sectionFlags = 0;
        uint32_t receivedMask = 0;
        std::array<uint32_t, 4096> blocks{};
    };

    bool createInternalImage(uint32_t w, uint32_t h, VkFormat fmt, InternalImage& outImg, std::string* outError);
    void destroyInternalImage(InternalImage& img);
    bool createPostPipelines(std::string* outError);
    void destroyPostPipelines();
    bool rebuildResolutionResources(uint32_t renderW, uint32_t renderH,
                                    uint32_t displayW, uint32_t displayH,
                                    bool needLegacyMonteCarlo,
                                    std::string* outError);

    static constexpr uint32_t kFrameRing = 3;

    device::RtDevice* device_ = nullptr;
    resource::GpuTimeline timeline_;
    resource::DeferredReclaimQueue reclaim_;
    scene::SceneDatabase db_;
    resource::TextureAtlas atlas_;
    acceleration::AccelerationStructureManager asMgr_;
    optical::OpticalBrickWorld brickWorld_;
    optical::OpticalEnginePipeline optPipe_;
    render::PathTracerPipeline ptPipe_;
    render::RtxdiSampler rtxdiSampler_;
    temporal::NrdRelaxDenoiser nrdRelax_;
    temporal::Fsr2Upscaler fsr2_;
    bool legacyMcReady_ = false;
    bool activeOpticalMode_ = true;

    // 内部渲染/显示分辨率图像
    uint32_t renderW_ = 0;
    uint32_t renderH_ = 0;
    uint32_t displayW_ = 0;
    uint32_t displayH_ = 0;

    InternalImage ptScratchOutput_{};   // PT 内部占位 output（供 PathTracerPipeline binding 0）
    InternalImage nrdOutDiff_{};        // 720p NRD RELAX 降噪 Diffuse
    InternalImage nrdOutSpec_{};        // 720p NRD RELAX 降噪 Specular
    InternalImage fsrInHdr_{};          // 720p 合成后线性 HDR（含天空）
    InternalImage fsrInNdcDepth_{};     // 720p NDC Depth [0..1]
    InternalImage fsrInReactive_{};     // 720p R8_UNORM FSR 2 Reactive Mask（水面/实体/植被防拖影）
    InternalImage fsrOutHdr_{};         // 1080p FSR 2 重建后线性 HDR
    InternalImage bloomHalfA_{};        // 1/2 displayW x displayH 可分离高斯辉光 H 中间图
    InternalImage bloomHalfB_{};        // 1/2 displayW x displayH 可分离高斯辉光 V 输出图
    InternalImage bloomQuarterA_{};     // 1/4 displayW x displayH 高斯辉光 H 中间图
    InternalImage bloomQuarterB_{};     // 1/4 displayW x displayH 高斯辉光 V 输出图
    InternalImage bloomEighthA_{};      // 1/8 displayW x displayH 广域高斯辉光 H 中间图
    InternalImage bloomEighthB_{};      // 1/8 displayW x displayH 广域高斯辉光 V 输出图
    InternalImage bloomSixteenthA_{};   // 1/16 displayW x displayH 300px 大气散射辉光 H 中间图
    InternalImage bloomSixteenthB_{};   // 1/16 displayW x displayH 300px 大气散射辉光 V 输出图

    // Compose + 8-Pass 4-Octave Separable Bloom + Final ToneMap 计算管线
    VkDescriptorSetLayout composeDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout composePipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule composeModule_ = VK_NULL_HANDLE;
    VkPipeline composePipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool composePool_ = VK_NULL_HANDLE;
    VkDescriptorSet composeSets_[kFrameRing] = {};

    VkDescriptorSetLayout bloomDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout bloomPipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule bloomModule_ = VK_NULL_HANDLE;
    VkPipeline bloomPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool bloomPool_ = VK_NULL_HANDLE;
    VkDescriptorSet bloomSets_[kFrameRing * 8] = {};

    VkDescriptorSetLayout tonemapDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout tonemapPipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule tonemapModule_ = VK_NULL_HANDLE;
    VkPipeline tonemapPipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool tonemapPool_ = VK_NULL_HANDLE;
    VkDescriptorSet tonemapSets_[kFrameRing] = {};

    // 分页事务暂存表（按 transactionId 聚合 4 页 SectionFullPage 后原子提交）
    std::unordered_map<uint64_t, PendingSectionTx> pendingSectionTxs_;

    uint64_t lastRenderSerial_ = 0;
    uint32_t frameCounter_ = 0;
    float prevJitterX_ = 0.0f;
    float prevJitterY_ = 0.0f;
    float prevViewMat_[16] = {};
    float prevProjMat_[16] = {};
    bool hasPrevFrame_ = false;
    bool initialized_ = false;
    std::string pendingCaptureBmpPath_;
    float activeLightningPos_[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    // 真实硬件 GPU Timestamp 与 CPU 阶段耗时统计（按帧环形隔离，读历史槽零卡顿）
    diagnostics::GpuTimestampProfiler gpuProfilers_[kFrameRing];
    diagnostics::GpuTimestampProfiler optStageProfilers_[kFrameRing];
    uint64_t profilerSlotSerial_[kFrameRing] = {};
    double accumCpuAsMs_ = 0.0;
    double accumGpuAsMs_ = 0.0;
    double accumGpuPtMs_ = 0.0;
    double accumGpuNrdMs_ = 0.0;
    double accumGpuFsrMs_ = 0.0;
    double accumGpuTotalMs_ = 0.0;
    double accumOptStageMs_[7] = {};
    uint32_t accumGpuSamples_ = 0;
    uint32_t accumCpuSamples_ = 0;
    uint32_t accumOptSamples_ = 0;
};

}  // namespace mcptracer::present
