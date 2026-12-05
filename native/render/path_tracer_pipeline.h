// 正式硬件光线追踪多弹射路径积分管线与 NRD/FSR G-Buffer 管理。
// 职责：
// 1. 维护正式路径积分 Compute Pipeline、材质 SSBO、按帧隔离的描述符环形池（杜绝 VUID-03047）；
// 2. 维护与分辨率同步的 NRD RELAX / FSR 2 G-Buffer 图像（Diffuse/Specular Radiance+HitDist、
//    WorldNormal+Roughness、线性 ViewZ、Screen-Space Motion Vectors）；
// 3. 将多弹射路径追踪与屏障直接录制至 SharedOutputPool 的输出槽，零 GPU->CPU 热路径回读。
#pragma once

#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "present/shared_output_pool.h"
#include "resource/gpu_timeline.h"
#include "resource/texture_atlas.h"
#include "scene/scene_database.h"

#include <cstdint>
#include <string>

namespace mcptracer::render {

// 与 path_tracer.comp FrameUniforms 严格对齐的相机与环境参数（224 字节 = 14 x vec4）
struct PathTracerCameraFrame {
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
    float pad0 = 0.0f;
    float skyZenith[3] = {0.16f, 0.36f, 0.82f};
    float pad1 = 0.0f;
    float skyHorizon[3] = {0.58f, 0.74f, 0.95f};
    float pad2 = 0.0f;

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t frameIndex = 0;
    uint32_t maxBounces = 6;

    uint32_t materialCount = 1;
    uint32_t emissiveLightCount = 0;
    uint32_t spp = 1;
    uint32_t flags = 0;

    // 官方 NVIDIA RTXDI ReSTIR DI Reservoir 寻址参数（x=currBufIdx, y=arrayPitch, z=blockRowPitch, w=enabled）
    uint32_t rtxdiBufferIndex = 0;
    uint32_t rtxdiArrayPitch = 0;
    uint32_t rtxdiBlockRowPitch = 0;
    uint32_t rtxdiEnabled = 0;

    // 最近活跃 3D 雷击落点世界坐标与强度（xyz=strikePos, w=intensity 0..1，驱动 3D 紫电云层透光与大气散射！）
    float lightningPos[4] = {0.0f, 0.0f, 0.0f, 0.0f};
};
static_assert(sizeof(PathTracerCameraFrame) == 256, "PathTracerCameraFrame layout mismatch");

struct GBufferImage {
    VkImage handle = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkDeviceSize allocatedBytes = 0;
};

class PathTracerPipeline {
public:
    static constexpr uint32_t kFrameRingSize = 4;

    PathTracerPipeline() = default;
    ~PathTracerPipeline();

    PathTracerPipeline(const PathTracerPipeline&) = delete;
    PathTracerPipeline& operator=(const PathTracerPipeline&) = delete;

    bool init(device::RtDevice& device,
              resource::DeferredReclaimQueue& reclaim,
              uint32_t width,
              uint32_t height,
              std::string* outError = nullptr);

    void shutdown();

    // 分辨率变更时重建内部 NRD/FSR G-Buffer 图像（旧图像按 lastReadSerial 延迟回收）。
    bool resize(uint32_t width, uint32_t height, uint64_t lastReadSerial, std::string* outError = nullptr);

    // 将路径追踪计算着色器录制至调用方命令缓冲（直接输出至共享槽 acq.imageView，零热路径回读）。
    // atlas 可为空（使用内部默认 1x1 白色兜底图集）。
    bool recordDispatch(VkCommandBuffer cmd,
                        uint32_t frameRingIndex,
                        const present::RtSlotAcquire& acq,
                        const scene::SceneDatabase& db,
                        const acceleration::AccelerationStructureManager& asMgr,
                        const PathTracerCameraFrame& camera,
                        uint64_t lastReadSerial,
                        std::string* outError = nullptr,
                        resource::TextureAtlas* atlas = nullptr,
                        VkBuffer rtxdiReservoirBuf = VK_NULL_HANDLE);

    // 暴露内部 G-Buffer 图像句柄（供后续 P5 NRD/FSR 管线及离线物理正确性校验使用）
    const GBufferImage& diffuseImage() const { return diffuseImg_; }
    const GBufferImage& specularImage() const { return specularImg_; }
    const GBufferImage& normalRoughnessImage() const { return normalRoughImg_; }
    const GBufferImage& viewZImage() const { return viewZImg_; }
    const GBufferImage& motionImage() const { return motionImg_; }
    const GBufferImage& primaryAlbedoImage() const { return primaryAlbedoImg_; }
    const GBufferImage& weatherImage() const { return weatherImg_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    bool initialized() const { return pipeline_ != VK_NULL_HANDLE; }

private:
    bool createGBufferImage(uint32_t w, uint32_t h, VkFormat fmt, GBufferImage& outImg, std::string* outError);
    void destroyGBufferImage(GBufferImage& img);
    void deferDestroyGBufferImage(GBufferImage& img, uint64_t retireSerial);
    bool syncMaterialBuffer(VkCommandBuffer cmd, const scene::SceneDatabase& db, uint64_t lastReadSerial, std::string* outError);

    device::RtDevice* device_ = nullptr;
    resource::DeferredReclaimQueue* reclaim_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    uint32_t cloudDivisor_ = 3u;  // 体积云分辨率分母：2=高(1/2 渲染分辨率), 3=低/中(1/3 渲染分辨率)

    VkDescriptorSetLayout descSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule shaderModule_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descSets_[kFrameRingSize] = {};

    // 半分辨率 20 步 3D 体积云与大气穹顶预计算管线（renderW/2 x renderH/2，4x 提速同时云质更高！）
    VkDescriptorSetLayout skyDsl_ = VK_NULL_HANDLE;
    VkPipelineLayout skyPipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule skyShaderModule_ = VK_NULL_HANDLE;
    VkPipeline skyPipeline_ = VK_NULL_HANDLE;
    VkDescriptorSet skyDescSets_[kFrameRingSize] = {};

    device::GpuBuffer uboBufs_[kFrameRingSize] = {};

    device::GpuBuffer materialBuf_{};
    device::GpuBuffer materialStagingBuf_{};
    device::GpuBuffer radianceCacheBuf_{};  // 8 MiB 世界空间三维哈希辐照度缓存（无限弹射 GI + 2x 提速）
    bool radianceCacheInitialized_ = false;
    uint64_t uploadedMaterialRev_ = 0;

    GBufferImage diffuseImg_{};
    GBufferImage specularImg_{};
    GBufferImage normalRoughImg_{};
    GBufferImage viewZImg_{};
    GBufferImage motionImg_{};
    GBufferImage primaryAlbedoImg_{};
    GBufferImage weatherImg_{};  // 独立后置 3D 世界空间雨雪层（绕过 NRD 防雨丝糊成竖条，经 compose 锐利合成）
    GBufferImage skyHalfImg_{};  // 半分辨率 20 步 3D 体积云 + 大气天空（rgba16f: rgb=天空云, a=云透射率）
    resource::TextureAtlas defaultAtlas_{};
};

}  // namespace mcptracer::render
