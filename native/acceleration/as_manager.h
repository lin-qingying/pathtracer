// 增量式加速结构管理器（分页顶点/BLAS Arena + 单一共享复用 Scratch + 多页 BDA 实例表 + Timeline 延迟回收）。
// 硬约束：
// 1. 绝不为每个 section 分配独立 blasScratch（全局仅持有一个可复用共享 Scratch 缓冲）；
// 2. 绝不在更新热路径调用 vkQueueWaitIdle；所有上传、BLAS、TLAS 与内存屏障录制到同一命令缓冲；
// 3. 被替换/卸载的顶点槽、BLAS 槽与旧 TLAS 严格按 GPU 完成序号入队 DeferredReclaimQueue；
// 4. 通过 InstanceGeoMeta 携带 64 位 vertexBufferAddress，支持跨多页 Arena 且彻底消除 24 位顶点偏移溢出。
#pragma once

#include "device/rt_device.h"
#include "geometry/section_mesher.h"
#include "resource/gpu_timeline.h"
#include "resource/paged_arena.h"
#include "resource/staging_ring.h"
#include "scene/scene_database.h"

#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcptracer::acceleration {

// 与 path_tracer.comp 严格对齐的实例几何元数据（64 字节 = 4 x vec4）
// 静态地形实例的 currToPrevRow 为单位矩阵；动态刚体实体携带 prevTransform * inv(currTransform)，
// 使路径追踪器在静止相机下也能为移动实体生成精确运动向量。
struct InstanceGeoMeta {
    uint64_t vertexDeviceAddress = 0;  // 本实例顶点区间在分页 Arena 中的 64 位 GPU 地址
    uint32_t vertexCount = 0;
    uint32_t flags = 0;                // bit0 = hasNonOpaque, bit1 = dynamicEntity
    float currToPrevRow0[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    float currToPrevRow1[4] = {0.0f, 1.0f, 0.0f, 0.0f};
    float currToPrevRow2[4] = {0.0f, 0.0f, 1.0f, 0.0f};
};
static_assert(sizeof(InstanceGeoMeta) == 64, "InstanceGeoMeta must be 64 bytes");

struct AsUpdateStats {
    uint32_t dirtyMeshed = 0;
    uint32_t unloadedSections = 0;
    uint32_t blasBuilt = 0;
    uint32_t blasKept = 0;
    uint32_t activeInstances = 0;
    uint32_t emissiveLights = 0;
    uint64_t uploadedVertexBytes = 0;
    bool tlasRebuilt = false;
};

struct AsManagerConfig {
    uint32_t vertexArenaPageBytes = 16u * 1024u * 1024u;  // 16 MiB / 页
    uint32_t blasArenaPageBytes   = 16u * 1024u * 1024u;  // 16 MiB / 页
    uint32_t scratchBufferBytes   = 16u * 1024u * 1024u;  // 单个共享复用 Scratch（16 MiB）
    uint32_t stagingRingBytes     = 16u * 1024u * 1024u;  // 单个环形 Staging（16 MiB）
    uint32_t maxArenaPages        = 32u;
};

class AccelerationStructureManager {
public:
    AccelerationStructureManager() = default;
    ~AccelerationStructureManager();

    AccelerationStructureManager(const AccelerationStructureManager&) = delete;
    AccelerationStructureManager& operator=(const AccelerationStructureManager&) = delete;

    bool init(device::RtDevice& device,
              resource::GpuTimeline& timeline,
              resource::DeferredReclaimQueue& reclaim,
              const AsManagerConfig& config = AsManagerConfig{},
              std::string* outError = nullptr);

    void shutdown();

    // 切换微 BLAS 模式（true = FullCube 交由稀疏 64 位光学砖块解析求交，BLAS 仅构建非立方体 CustomMesh / Fluid / 生物实体）
    void setSkipFullCubeTriangles(bool skip);
    bool skipFullCubeTriangles() const { return skipFullCubeTriangles_; }
    const std::vector<geometry::EmissiveLight>& activeStaticLights() const { return cachedStaticLights_; }
    uint64_t staticLightsRevision() const { return staticLightsRevision_; }

    // 录制一帧增量更新到调用方提供的 cmd 中（不调用 QueueSubmit，不调用 vkQueueWaitIdle）。
    // submitSerial: 本次命令缓冲提交将 signal 的 Timeline 序号；
    // lastReadSerial: 上一次光追可能读取旧资源的 Timeline 序号（被替换旧资源将绑定此序号延迟回收）；
    // maxDirtySections: 每帧网格化/重建预算（0 = 不限）；
    // cameraWorldPos: 可选相机世界坐标（用于居中更新 256x128x256 软硬混合体素遮挡 Clipmap）。
    bool recordIncrementalUpdate(VkCommandBuffer cmd,
                                 scene::SceneDatabase& db,
                                 uint64_t submitSerial,
                                 uint64_t lastReadSerial,
                                 size_t maxDirtySections,
                                 AsUpdateStats& outStats,
                                 std::string* outError = nullptr,
                                 const float* cameraWorldPos = nullptr);

    VkAccelerationStructureKHR tlasHandle() const { return tlasRing_[activeTlasRing_].tlas; }
    VkBuffer instanceMetaBuffer() const { return tlasRing_[activeTlasRing_].instanceMetaBuf.handle; }
    VkBuffer emissiveLightBuffer() const { return tlasRing_[activeTlasRing_].emissiveLightBuf.handle; }
    VkBuffer voxelClipmapBuffer() const { return voxelClipmapBuf_.handle; }
    uint32_t emissiveLightCount() const { return emissiveLightCount_; }
    uint32_t activeSectionGpuCount() const { return static_cast<uint32_t>(sectionGpu_.size()); }
    uint32_t vertexArenaPages() const { return vertexArena_.pageCount(); }
    uint32_t blasArenaPages() const { return blasArena_.pageCount(); }
    uint64_t vertexArenaLiveBytes() const { return vertexArena_.liveSlotBytes(); }
    uint64_t blasArenaLiveBytes() const { return blasArena_.liveSlotBytes(); }
    uint32_t scratchAlignment() const { return scratchAlignment_; }

private:
    struct SectionGpuEntry {
        resource::StableSlotHandle vertexSlot{};
        resource::StableSlotHandle blasSlot{};
        VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
        VkDeviceAddress blasAddress = 0;
        uint32_t vertexCount = 0;
        uint32_t opaqueTriCount = 0;
        bool hasNonOpaque = false;
        bool hasFluid = false;
        uint64_t cachedModelRevision = 0;
        std::vector<geometry::EmissiveLight> emissives;
    };

    // 256x128x256 二级层次软件体素遮挡 Clipmap（1.016 MiB 常驻 GPU L2 缓存，驱动软硬混合体积光束与次级阴影 DDA）
    struct VoxelClipmapGpu {
        int32_t originAndValid[4] = {0, 0, 0, 0};  // xyz = 世界方块原点（16 格对齐），w = 1 有效
        uint32_t coarseBits[4096] = {};            // 64x32x64 (4x4x4 宏块位掩码，16 KiB)
        uint32_t fineBits[262144] = {};            // 256x128x256 (1x1x1 实心遮挡位掩码，1 MiB)
    };
    static_assert(sizeof(VoxelClipmapGpu) == 16 + 16384 + 1048576, "VoxelClipmapGpu layout mismatch");

    void startMeshWorkerPool();
    void stopMeshWorkerPool();
    void runParallelMeshing(const scene::SceneDatabase& db,
                            const std::vector<scene::SectionKey>& dirtyKeys,
                            std::vector<geometry::SectionMeshResult>& outMeshes,
                            std::vector<uint8_t>& outOk);

    void updateVoxelClipmap(VkCommandBuffer cmd,
                            const scene::SceneDatabase& db,
                            const float* cameraWorldPos,
                            const std::vector<scene::SectionKey>& touchedSections,
                            const std::vector<scene::SectionKey>& unloadedSections,
                            uint64_t submitSerial,
                            bool forceUploadNow = false);

    bool rebuildDynamicSkinnedBlas(VkCommandBuffer cmd,
                                   const scene::SceneDatabase& db,
                                   uint64_t submitSerial,
                                   uint64_t lastReadSerial,
                                   std::string* outError);

    void retireSectionGpu(SectionGpuEntry& entry, uint64_t retireSerial);
    bool ensureEntityModelBlases(VkCommandBuffer cmd,
                                 const scene::SceneDatabase& db,
                                 uint64_t submitSerial,
                                 uint64_t lastReadSerial,
                                 std::string* outError);
    bool rebuildTlasInCmd(VkCommandBuffer cmd,
                          const scene::SceneDatabase& db,
                          uint64_t submitSerial,
                          uint64_t lastReadSerial,
                          AsUpdateStats& stats,
                          std::string* outError);

    device::RtDevice* device_ = nullptr;
    resource::GpuTimeline* timeline_ = nullptr;
    resource::DeferredReclaimQueue* reclaim_ = nullptr;

    resource::PagedGpuArena vertexArena_;
    resource::PagedGpuArena blasArena_;
    resource::StagingUploadRing stagingRing_;
    device::GpuBuffer sharedScratch_{};
    uint32_t scratchAlignment_ = 256u;

    std::unordered_map<scene::SectionKey, SectionGpuEntry, scene::SectionKeyHash> sectionGpu_;
    // 按 modelId 复用的静态实体/模型 BLAS 缓存（多实例仅更新 TLAS 变换，不重复构建 BLAS）
    std::unordered_map<uint32_t, SectionGpuEntry> modelBlasCache_;
    uint64_t lastEntityHash_ = 0;

    // 4 槽常驻扩容环形 TLAS / 实例元数据 / 自发光灯光缓冲（完整覆盖 3 帧三缓冲在途，热路径零 vkAllocateMemory 核态停顿！）
    static constexpr uint32_t kTlasRing = 4;
    struct TlasRingSlot {
        VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
        VkDeviceSize tlasCapacityBytes = 0;
        device::GpuBuffer tlasBacking{};
        device::GpuBuffer tlasInstancesBuf{};
        device::GpuBuffer instanceMetaBuf{};
        device::GpuBuffer emissiveLightBuf{};
        uint64_t lastSubmitSerial = 0;
    };
    TlasRingSlot tlasRing_[kTlasRing]{};
    uint32_t activeTlasRing_ = 0;
    uint32_t emissiveLightCount_ = 0;
    bool tlasDirty_ = true;

    // 静态地形实例/元数据/自发光灯光缓存：仅在 section 拓扑变更时重建，动态实体帧 O(entities) 极速追加
    bool skipFullCubeTriangles_ = false;
    bool pendingModeSwitchRebuild_ = false;
    uint64_t staticLightsRevision_ = 1;
    bool staticTopologyDirty_ = true;
    bool hasCamAnchor_ = false;
    int32_t tlasAnchorCell_[3] = {INT32_MIN, INT32_MIN, INT32_MIN};
    float lastCamWorldPos_[3] = {0.0f, 64.0f, 0.0f};
    std::vector<VkAccelerationStructureInstanceKHR> cachedStaticInstances_;
    std::vector<InstanceGeoMeta> cachedStaticMetas_;
    std::vector<geometry::EmissiveLight> cachedStaticLights_;
    std::vector<VkAccelerationStructureInstanceKHR> scratchInstances_;
    std::vector<InstanceGeoMeta> scratchMetas_;

    // 常驻后台多线程网格池（零每帧 OS 线程创建开销，2+ 脏区块即可并行工作窃取）
    std::vector<std::thread> meshWorkers_;
    std::mutex meshPoolMtx_;
    std::condition_variable meshPoolCv_;
    std::condition_variable meshPoolDoneCv_;
    bool meshPoolStop_ = false;
    uint64_t meshJobEpoch_ = 0;
    std::atomic<size_t> meshNextIdx_{0};
    size_t meshJobCount_ = 0;
    std::atomic<size_t> meshDoneCount_{0};
    const scene::SceneDatabase* meshJobDb_ = nullptr;
    const std::vector<scene::SectionKey>* meshJobKeys_ = nullptr;
    std::vector<geometry::SectionMeshResult>* meshJobOut_ = nullptr;
    std::vector<uint8_t>* meshJobOk_ = nullptr;

    // 软硬混合 256x128x256 软件体素遮挡 Clipmap 缓冲与宿主镜像
    device::GpuBuffer voxelClipmapBuf_{};
    std::vector<uint32_t> voxelClipmapHost_;  // sizeof(VoxelClipmapGpu) / 4
    int32_t clipOriginSecX_ = INT32_MIN;
    int32_t clipOriginSecY_ = INT32_MIN;
    int32_t clipOriginSecZ_ = INT32_MIN;
    bool clipmapValid_ = false;
    bool clipmapPendingUpload_ = false;
    uint32_t clipmapFrameCounter_ = 0;

    // 统一 3 槽常驻扩容动态骨骼实体合并 BLAS（全部活跃骨骼实体合并为 1 次上传 + 1 次 BLAS 构建，零每帧创建开销！）
    struct DynamicSkinnedSlot {
        VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
        VkDeviceAddress blasAddress = 0;
        VkDeviceSize blasCapacityBytes = 0;
        device::GpuBuffer blasBacking{};
        device::GpuBuffer vertexBuf{};
        uint32_t vertexCount = 0;
        uint32_t opaqueTriCount = 0;
        bool hasNonOpaque = false;
        uint64_t lastSubmitSerial = 0;
    };
    DynamicSkinnedSlot dynSkinnedRing_[kTlasRing]{};
    uint32_t activeDynSkinnedRing_ = 0;
    bool hasDynSkinnedBlas_ = false;
    uint64_t lastDynSkinnedHash_ = 0;

    // 独立 3 槽常驻第一人称手部/武器 ViewModel BLAS（mask=0xFE 防近景投怪影，meta.flags bit2 置位输出零运动向量彻底消除行走抖动！）
    DynamicSkinnedSlot fpViewModelRing_[kTlasRing]{};
    uint32_t activeFpViewModelRing_ = 0;
    bool hasFpViewModelBlas_ = false;
    uint64_t lastFpViewModelHash_ = 0;

    bool rebuildSingleDynamicBlas(VkCommandBuffer cmd,
                                  const scene::SceneDatabase& db,
                                  bool onlyViewModel,
                                  DynamicSkinnedSlot ringSlots[kTlasRing],
                                  uint32_t& activeRing,
                                  bool& hasBlas,
                                  uint64_t& lastHash,
                                  uint64_t submitSerial,
                                  uint64_t lastReadSerial,
                                  std::string* outError);
};

}  // namespace mcptracer::acceleration
