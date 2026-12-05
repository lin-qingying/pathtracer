// 稀疏 64 位层次光学砖块世界与无栈层次光源树（OpticalBrickWorld + Stackless LightBVH）。
// 职责：
// 1. 将 Minecraft 标准满立方体（FullCube：不透明/镂空树叶/透明玻璃/冰/粘液/发光块）直接编译为：
//    - 1.0 MiB 环绕式 O(1) 区块目录（覆盖 ±32 区块 x 32 垂直层 = 1024 x 512 x 1024 方块视界）；
//    - 64-bit 二级（4x4x4 宏块 -> 1x1x1 体素）位掩码池（空区块与纯实心岩层 0 槽位占用，一步跨越 16m / 4m！）；
//    - 紧凑 u16 压缩方块模型索引池与 16 字节光学立方体模型表；
// 2. 将场景内任意数量自发光光源构建为 32B/节点无栈 Skip-Pointer 线性 BVH（零递归栈寄存器，有界立体角误差）；
// 3. 上传精确体素双向编辑事件（拆墙、砌墙、放灯、灭灯、移除反射面），驱动光场算子精确增量传播。
#pragma once

#include "acceleration/as_manager.h"
#include "device/rt_device.h"
#include "geometry/section_mesher.h"
#include "resource/gpu_timeline.h"
#include "resource/staging_ring.h"
#include "scene/scene_database.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace mcptracer::optical {

// 环绕目录尺寸：64 x 32 x 64 sections = 1024 x 512 x 1024 world blocks（完整覆盖 32 视距！）
inline constexpr uint32_t kBrickDirDimX = 64u;
inline constexpr uint32_t kBrickDirDimY = 32u;
inline constexpr uint32_t kBrickDirDimZ = 64u;
inline constexpr uint32_t kBrickDirTotal = kBrickDirDimX * kBrickDirDimY * kBrickDirDimZ;  // 131,072

// 非均匀活跃表面区块槽上限（12288 槽，纯空气与纯实心地下岩层占 0 槽，完整覆盖全视距群山+洞穴且绝不中途满槽丢山！）
inline constexpr uint32_t kMaxActiveBrickSlots = 12288u;
inline constexpr uint32_t kMaxCubeModels = 65536u;
inline constexpr uint32_t kMaxSubQuads = 32768u;
inline constexpr uint32_t kMaxLightBvhLeaves = 16384u;
inline constexpr uint32_t kMaxLightBvhNodes = kMaxLightBvhLeaves * 2u;
inline constexpr uint32_t kMaxGpuEditEvents = 512u;

// 与 GLSL SecDirEntry (uvec2 = 8 B) 严格对齐
struct GpuSecDirEntry {
    uint32_t tagAndMode = 0u;      // bits 0..25 = signed quotient tag, bits 30..31 = mode(0=Empty,1=Solid,2=Slot)
    uint32_t slotOrModel = 0u;     // mode==1: cubeModelId; mode==2: active slot index
};
static_assert(sizeof(GpuSecDirEntry) == 8, "GpuSecDirEntry must be 8 bytes");

// 与 GLSL SectionMaskSlot (132 x uint64_t = 1056 B) 严格对齐
struct GpuSectionMaskSlot {
    uint64_t macroActive = 0ull;       // 4x4x4 宏块活跃掩码
    uint64_t macroOpaque = 0ull;       // 4x4x4 宏块实心遮挡掩码
    uint64_t fineActive[64] = {};      // 每个 4x4x4 宏块内 64 体素活跃掩码
    uint64_t fineOpaque[64] = {};      // 每个 4x4x4 宏块内 64 体素实心遮挡掩码
    uint64_t macroEmissive = 0ull;     // 4x4x4 宏块发光掩码
    uint64_t flags = 0ull;             // bit0=hasCutout, bit1=hasTransmissive
};
static_assert(sizeof(GpuSectionMaskSlot) == 1056, "GpuSectionMaskSlot must be 1056 bytes");

// 与 GLSL CubeGpuModel (uvec4 = 16 B) 严格对齐
// - 当 cubeKind in {1,2,3} (FullCube): faceMat01/23/45 存 6 面 u16 materialId，meta bits 14..31 存 6x3-bit UV 旋转翻转码
// - 当 cubeKind == 4 (SubQuadMesh): faceMat01 = subQuadOffset, faceMat23 = subQuadCount
struct GpuCubeModel {
    uint32_t faceMat01 = 0u;
    uint32_t faceMat23 = 0u;
    uint32_t faceMat45 = 0u;
    uint32_t meta = 0u;       // bits 0..5=occMask, bits 8..10=cubeKind(1..4), bit11=emissive, bit12=cutout, bit13=trans, bits 14..31=uvCodes18
};
static_assert(sizeof(GpuCubeModel) == 16, "GpuCubeModel must be 16 bytes");

// 与 GLSL SubQuadBuffer (2 x uvec4 = 32 B) 严格对齐（半砖/楼梯/门窗/栅栏/围墙/玻璃板/红石等精确轴对齐子面片）
struct GpuSubQuad {
    uint32_t planeAndMinA  = 0u;  // packHalf2x16(planeCoord, minA)
    uint32_t maxAAndMinB   = 0u;  // packHalf2x16(maxA, minB)
    uint32_t maxBAndUv0X   = 0u;  // packHalf2x16(maxB, uv00.x)
    uint32_t metaAndMat    = 0u;  // bits 0..2=faceDir, bits 3..4=alphaMode, bit5=doubleSided, bits 16..31=materialId
    uint32_t uv0YAndDuDaX  = 0u;  // packHalf2x16(uv00.y, duDa.x)
    uint32_t duDaYAndDuDbX = 0u;  // packHalf2x16(duDa.y, duDb.x)
    uint32_t duDbYAndPad   = 0u;  // packHalf2x16(duDb.y, 0.0)
    uint32_t tintRgba      = 0xFFFFFFFFu;
};
static_assert(sizeof(GpuSubQuad) == 32, "GpuSubQuad must be 32 bytes");

// 与 GLSL LightBvhNode (2 x vec4 = 32 B) 严格对齐（无栈前序 Skip-Pointer 布局）
struct GpuLightBvhNode {
    float bmin[3] = {0.0f, 0.0f, 0.0f};
    float totalPower = 0.0f;
    float bmax[3] = {0.0f, 0.0f, 0.0f};
    uint32_t packedMeta = 0u;  // bit31=isLeaf, bits 16..30=skipNodeIdx, bits 0..15=lightOrRepIdx
};
static_assert(sizeof(GpuLightBvhNode) == 32, "GpuLightBvhNode must be 32 bytes");

// 与 GLSL GpuEditEvent (ivec4 = 16 B) 严格对齐
struct GpuVoxelEdit {
    int32_t bx = 0;
    int32_t by = 0;
    int32_t bz = 0;
    uint32_t editFlags = 0u;  // bit0=geometryChanged, bit1=emissiveChanged
};
static_assert(sizeof(GpuVoxelEdit) == 16, "GpuVoxelEdit must be 16 bytes");

struct OpticalWorldUpdateStats {
    uint32_t sectionsUpdated = 0u;
    uint32_t sectionsUnloaded = 0u;
    uint32_t activeBrickSlots = 0u;
    uint32_t uniformSolidSections = 0u;
    uint32_t lightBvhNodes = 0u;
    uint32_t lightCount = 0u;
    uint32_t editEventCount = 0u;
    bool lightBvhRebuilt = false;
};

class OpticalBrickWorld {
public:
    OpticalBrickWorld() = default;
    ~OpticalBrickWorld();

    OpticalBrickWorld(const OpticalBrickWorld&) = delete;
    OpticalBrickWorld& operator=(const OpticalBrickWorld&) = delete;

    bool init(device::RtDevice& device,
              resource::DeferredReclaimQueue& reclaim,
              uint32_t stagingBytes = 16u * 1024u * 1024u,
              std::string* outError = nullptr);

    void shutdown();

    bool initialized() const { return device_ != nullptr; }

    // 世界切换时清空全部目录、砖块槽与模型映射
    void resetWorld();

    // 录制增量砖块世界、模型表、无栈光源 BVH 与编辑事件上传
    bool recordSync(VkCommandBuffer cmd,
                    scene::SceneDatabase& db,
                    const acceleration::AccelerationStructureManager& asMgr,
                    uint64_t submitSerial,
                    uint64_t completedSerial,
                    size_t maxSectionsPerFrame,
                    OpticalWorldUpdateStats& outStats,
                    std::string* outError = nullptr,
                    const float* cameraWorldPos = nullptr);

    VkBuffer secDirBuffer() const { return secDirBuf_.handle; }
    VkBuffer secMaskBuffer() const { return secMaskBuf_.handle; }
    VkBuffer secVoxelBuffer() const { return secVoxelBuf_.handle; }
    VkBuffer cubeModelBuffer() const { return cubeModelBuf_.handle; }
    VkBuffer subQuadBuffer() const { return subQuadBuf_.handle; }
    VkBuffer biomeTintBuffer() const { return biomeTintBuf_.handle; }
    VkBuffer lightBvhNodeBuffer() const { return lightNodeBufs_[activeLightRing_].handle; }
    VkBuffer orderedLightBuffer() const { return orderedLightBufs_[activeLightRing_].handle; }
    VkBuffer editEventBuffer() const { return editEventBufs_[activeEditRing_].handle; }

    uint32_t lightBvhNodeCount() const { return lightBvhNodeCount_; }
    uint32_t orderedLightCount() const { return orderedLightCount_; }
    uint64_t nearbyLightsRevision() const { return nearbyLightsRev_; }
    uint32_t activeEditEventCount() const { return activeEditCount_; }
    uint32_t activeBrickSlotCount() const {
        return kMaxActiveBrickSlots - static_cast<uint32_t>(freeSlots_.size());
    }
    uint64_t totalVramBytes() const;

private:
    uint16_t resolveOrMapCubeModel(uint32_t blockstateId, const scene::SceneDatabase& db);
    void syncCubeModelTable(const scene::SceneDatabase& db);
    void freeSectionEntry(scene::SectionKey key);
    void buildLightBvh(const std::vector<geometry::EmissiveLight>& srcLights,
                       const float* cameraWorldPos);

    static constexpr uint32_t kRingSize = 4u;

    device::RtDevice* device_ = nullptr;
    resource::DeferredReclaimQueue* reclaim_ = nullptr;
    resource::StagingUploadRing stagingRing_;

    device::GpuBuffer secDirBuf_{};
    device::GpuBuffer secMaskBuf_{};
    device::GpuBuffer secVoxelBuf_{};
    device::GpuBuffer cubeModelBuf_{};
    device::GpuBuffer subQuadBuf_{};
    device::GpuBuffer biomeTintBuf_{};

    device::GpuBuffer lightNodeBufs_[kRingSize]{};
    device::GpuBuffer orderedLightBufs_[kRingSize]{};
    uint32_t activeLightRing_ = 0u;
    uint32_t lightBvhNodeCount_ = 0u;
    uint32_t orderedLightCount_ = 0u;
    uint64_t uploadedLightsRev_ = 0ull;
    uint64_t nearbyLightsHash_ = 0ull;
    uint64_t nearbyLightsRev_ = 1ull;
    int32_t lightAnchorCell_[3] = {INT32_MIN, INT32_MIN, INT32_MIN};

    device::GpuBuffer editEventBufs_[kRingSize]{};
    uint32_t activeEditRing_ = 0u;
    uint32_t activeEditCount_ = 0u;

    // 宿主侧影子目录与槽位管理
    std::vector<GpuSecDirEntry> hostDir_;
    std::vector<scene::SectionKey> dirOwnerKey_;
    std::vector<uint8_t> dirOccupied_;

    std::unordered_map<scene::SectionKey, uint32_t, scene::SectionKeyHash> sectionToSlot_;
    std::unordered_map<scene::SectionKey, uint16_t, scene::SectionKeyHash> uniformSolidSections_;
    std::vector<uint32_t> freeSlots_;

    std::unordered_map<uint32_t, uint16_t> stateToCompactCube_;
    std::vector<uint8_t> stateCheckedLut_;
    std::vector<uint16_t> stateCompactLut_;
    std::vector<GpuCubeModel> hostCubeModels_;
    std::vector<GpuSubQuad> hostSubQuads_;
    uint16_t nextCompactCubeId_ = 1u;
    uint32_t uploadedSubQuadCount_ = 0u;
    uint64_t syncedModelsRev_ = 0ull;
    uint64_t syncedMaterialsRev_ = 0ull;
    uint64_t lastWorldEpoch_ = 0ull;
    bool cubeModelsDirty_ = true;
    bool subQuadsDirty_ = true;
    bool fullDirDirty_ = true;

    std::vector<GpuLightBvhNode> scratchBvhNodes_;
    std::vector<geometry::EmissiveLight> scratchOrderedLights_;
};

}  // namespace mcptracer::optical
