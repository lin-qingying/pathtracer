// 新一代 Native 场景数据库（u32 稳定身份 + 双 Epoch + 6 邻接边界脏扩散 + 完整卸载生命周期）。
// 硬约束：
// 1. 所有 blockstateId / modelId / materialId / textureId 均为 u32，彻底消除旧 128 槽 u8 上限；
// 2. 所有 section 坐标严格使用有符号 section 单位，方块原点转换仅在单一显式边界执行；
// 3. 脏队列存储 SectionKey（值语义），绝不存裸指针，彻底消除卸载时的悬空指针 UB；
// 4. 不引用任何 MC Java 类型，不感知 MC 版本。
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mcptracer::scene {

inline constexpr int32_t kSectionSize = 16;
inline constexpr size_t kBlocksPerSection = 4096;

// 六面方向顺序：+X, -X, +Y, -Y, +Z, -Z
enum FaceDir : uint32_t {
    kFacePosX = 0,
    kFaceNegX = 1,
    kFacePosY = 2,
    kFaceNegY = 3,
    kFacePosZ = 4,
    kFaceNegZ = 5
};

inline constexpr uint32_t oppositeFace(uint32_t face) {
    return face ^ 1u;
}

// 有符号 Section 单位坐标（非方块坐标）
struct SectionKey {
    int32_t sx = 0;
    int32_t sy = 0;
    int32_t sz = 0;

    bool operator==(const SectionKey& o) const {
        return sx == o.sx && sy == o.sy && sz == o.sz;
    }
};

struct SectionKeyHash {
    size_t operator()(const SectionKey& k) const noexcept {
        uint64_t h = (static_cast<uint64_t>(static_cast<uint32_t>(k.sx) & 0x1FFFFFu) << 42) |
                     (static_cast<uint64_t>(static_cast<uint32_t>(k.sy) & 0x1FFFFFu) << 21) |
                      static_cast<uint64_t>(static_cast<uint32_t>(k.sz) & 0x1FFFFFu);
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }
};

// 单一坐标转换边界：世界方块坐标 -> Section 单位坐标（严格向下取整，正确处理负坐标）
inline int32_t floorDiv16(int32_t v) {
    return (v >= 0) ? (v / kSectionSize) : -((-v + kSectionSize - 1) / kSectionSize);
}

inline SectionKey worldBlockToSection(int32_t bx, int32_t by, int32_t bz) {
    return SectionKey{floorDiv16(bx), floorDiv16(by), floorDiv16(bz)};
}

// Alpha 模式（用于光追候选命中与透明介质追踪）
enum class AlphaMode : uint32_t {
    Opaque       = 0,
    Cutout       = 1,
    Transmissive = 2
};

// GPU 材质表标准定长布局（64 字节 = 4 x vec4，直接映射至着色器 SSBO）
struct GpuMaterial {
    float albedo[3] = {0.8f, 0.8f, 0.8f};
    float roughness = 0.85f;
    float emissive[3] = {0.0f, 0.0f, 0.0f};
    float metallic = 0.0f;
    float absorption[3] = {0.0f, 0.0f, 0.0f};  // Beer-Lambert 体积吸收系数（用于水/染色玻璃）
    float ior = 1.5f;                           // 介质折射率（空气=1.0, 水=1.333, 玻璃=1.5）
    uint32_t alphaMode = 0;                     // AlphaMode
    uint32_t flags = 0;                         // bit0=doubleSided, bit1=proceduralChecker
    uint32_t albedoTexId = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(GpuMaterial) == 64, "GpuMaterial must be 64 bytes");

// 非立方体真实模型三角形（局部方块空间 [0, 1]^3）
struct ModelTriangle {
    float p0[3];
    float p1[3];
    float p2[3];
    float normal[3];
    float uv0[2];
    float uv1[2];
    float uv2[2];
    uint32_t materialId = 0;
    uint32_t tintRgba = 0xFFFFFFFFu;
};

enum class ModelKind : uint32_t {
    Air        = 0,
    FullCube   = 1,  // 完整实体或透明立方体（支持属性等价贪心合并）
    CustomMesh = 2,  // 台阶、楼梯、栅栏、植物等真实非立方体网格
    Fluid      = 3   // 流体表面（水/熔岩，按液面高度与邻接生成真实表面）
};

struct AxisSubQuad {
    uint32_t faceDir = 0;        // 0..5 (+X, -X, +Y, -Y, +Z, -Z)
    uint32_t materialId = 0;
    uint32_t tintRgba = 0xFFFFFFFFu;
    float planeCoord = 0.0f;     // 法线轴局部坐标 [0..1]
    float minA = 0.0f;           // 切轴 A 最小坐标 (X面->Y, Y面->X, Z面->X)
    float maxA = 1.0f;
    float minB = 0.0f;           // 切轴 B 最小坐标 (X面->Z, Y面->Z, Z面->Y)
    float maxB = 1.0f;
    float uv00[2] = {0.0f, 0.0f};
    float duDa[2] = {1.0f, 0.0f};
    float duDb[2] = {0.0f, 1.0f};
};

struct BlockModelDef {
    uint32_t blockstateId = 0;
    ModelKind kind = ModelKind::Air;
    uint32_t faceMaterials[6] = {};
    // 6 位不透明遮挡掩码（bit f 对应 FaceDir f）。
    // 只有真正不透明且完整铺满该面的立方体才置位；玻璃/水/cutout/台阶/楼梯不得置位！
    uint8_t occlusionMask = 0;
    uint32_t faceUvCodes = 0;    // 6 面 x 3-bit 二面体 UV 旋转/翻转码 (bits 0..17)
    float fluidHeight = 0.875f;  // 仅 Fluid 生效
    bool isSubQuadBrickModel = false;  // 轴对齐非满块（半砖/楼梯/门窗/围墙/栅栏等），由 OpticalBrickWorld 原生精确求交与遮挡
    uint64_t revision = 1;       // 每次 setBlockModel 更新递增（驱动动态骨骼实体 BLAS 增量重建）
    std::vector<ModelTriangle> customTriangles;
    std::vector<AxisSubQuad> subQuads;
};

// 环绕式 256 x 256 柱状生物群系色彩表（每格对应 4x4 世界方块 = 覆盖 1024 x 1024 = 32 区块半径！）
inline constexpr uint32_t kBiomeGridDim = 256u;
struct GpuBiomeCell {
    uint32_t grassRgb = 0x005AC079u;    // R | (G << 8) | (B << 16) sRGB8
    uint32_t foliageRgb = 0x0030AE59u;
    uint32_t waterRgb = 0x00E4763Fu;
    uint32_t meta = 0u;
};
static_assert(sizeof(GpuBiomeCell) == 16, "GpuBiomeCell must be 16 bytes");

struct BlockDelta {
    uint32_t localIndex = 0;     // [0, 4095], x + 16*z + 256*y
    uint32_t blockstateId = 0;
};

// 精确世界体素变更事件（覆盖拆墙、砌墙、放灯、灭灯、移走反射物等全部双向动态事件）
struct VoxelEditEvent {
    int32_t bx = 0;
    int32_t by = 0;
    int32_t bz = 0;
    uint32_t oldBlockId = 0;
    uint32_t newBlockId = 0;
};

struct SectionRecord {
    SectionKey key{};
    std::array<uint32_t, kBlocksPerSection> blocks{};
    uint64_t revision = 0;
    bool dirty = false;
};

// 动态实体记录（携带 generation 与当前/上一帧变换，直通时域 motion vector）
struct EntityRecord {
    uint32_t id = 0;
    uint32_t generation = 0;
    uint32_t modelId = 0;
    uint32_t materialOverrideId = 0;
    float currentTransform[16] = {};
    float previousTransform[16] = {};
    uint32_t flags = 0;
};

class SceneDatabase {
public:
    SceneDatabase();

    // 世界会话 / 维度切换：清空全部已加载 section 与实体，并将所有旧 section 加入待卸载列表供 GPU 回收。
    void setWorldEpoch(uint64_t newWorldEpoch);

    // 资源包重载：清空模型与材质定义，递增 resourceEpoch，并标脏全部在场 section。
    void setResourceEpoch(uint64_t newResourceEpoch);

    uint64_t worldEpoch() const { return worldEpoch_; }
    uint64_t resourceEpoch() const { return resourceEpoch_; }

    // 注册或更新材质（支持任意 u32 materialId，自动扩容）。
    void setMaterial(uint32_t materialId, const GpuMaterial& mat);
    const GpuMaterial& getMaterial(uint32_t materialId) const;
    const std::vector<GpuMaterial>& materials() const { return materials_; }
    uint64_t materialsRevision() const { return materialsRevision_; }

    // 注册或更新方块模型定义（支持任意 u32 blockstateId）。
    void setBlockModel(const BlockModelDef& model);
    const BlockModelDef* findBlockModel(uint32_t blockstateId) const;
    const std::unordered_map<uint32_t, BlockModelDef>& blockModels() const { return models_; }
    uint64_t modelsRevision() const { return modelsRevision_; }
    uint64_t blockModelsRevision() const { return blockModelsRevision_; }

    // 更新单个 16x16 区块的 4x4 柱状群系染色数据（48 个 uint32：按 z=0..3, x=0..3 排列的 [grass, foliage, water] 0xRRGGBB）
    void setBiomeChunkTints(int32_t chunkX, int32_t chunkZ, const uint32_t* rgbTriplets48);
    const std::vector<GpuBiomeCell>& biomeGrid() const { return biomeGrid_; }
    bool consumeBiomeDirtyRange(uint32_t& outMinRow, uint32_t& outMaxRow);

    // 提交完整 16^3 u32 section（forceHighPriority=true 用于玩家放置/挖掘/红石 tick 变更，直入高优零延迟车道！）
    void setSectionFull(SectionKey key, const uint32_t* blockstateIds4096, bool forceHighPriority = false);

    // 增量更新方块（自动标脏自身，并在修改触及 0/15 边界时自动标脏对应邻接 section）。
    bool applySectionDelta(SectionKey key, const BlockDelta* updates, size_t count);

    // 显式卸载 section（标脏 6 邻接 section，并记录入 pendingUnloads 供 GPU/AS 延迟回收）。
    bool unloadSection(SectionKey key);

    // 世界方块查询（正确处理负坐标；未知 section 返回 0 = Air）。
    uint32_t getBlockAtWorld(int32_t bx, int32_t by, int32_t bz) const;

    // 判断某世界位置方块在指定朝向 face 上是否对相邻方块构成完整不透明遮挡。
    bool occludesFaceAtWorld(int32_t bx, int32_t by, int32_t bz, uint32_t face) const;

    const SectionRecord* findSection(SectionKey key) const;
    const std::unordered_map<SectionKey, SectionRecord, SectionKeyHash>& sections() const { return sections_; }
    bool isSolidOccluderBlock(uint32_t blockstateId) const {
        return (blockstateId < solidOccluderLut_.size()) ? (solidOccluderLut_[blockstateId] != 0u) : false;
    }
    size_t sectionCount() const { return sections_.size(); }

    // 优先取出玩家实时编辑/红石 tick 产生的高优脏 section（每帧无条件立刻消费，零延迟！）
    std::vector<SectionKey> consumePriorityDirtySections(size_t maxCount = 16);
    bool hasPriorityDirty() const { return !prioritySet_.empty(); }

    // 取出待重建的常规流式脏 section 队列（最多 maxCount 个；0 表示全部取出）。
    std::vector<SectionKey> consumeDirtySections(size_t maxCount = 0);
    // 流式上传背压时将本帧未及上传的脏 section 安全放回脏队列，供后续帧继续构建。
    void requeueDirtySection(SectionKey key) { markDirty(key); }
    size_t dirtyQueueSize() const { return dirtySet_.size() + prioritySet_.size(); }

    // 取出自上次同步以来被卸载/清空的 section 键（用于 GPU 槽与 BLAS 延迟回收）。
    std::vector<SectionKey> consumeUnloadedSections();

    // 独立供稀疏光学砖块引擎（OpticalBrickWorld）消费的增量队列与体素级双向变更事件
    std::vector<SectionKey> consumeBrickPrioritySections(size_t maxCount = 32);
    std::vector<SectionKey> consumeBrickDirtySections(size_t maxCount = 0);
    std::vector<SectionKey> consumeBrickUnloadedSections();
    std::vector<VoxelEditEvent> consumeVoxelEditEvents(size_t maxCount = 512);
    void requeueBrickDirtySection(SectionKey key, bool highPriority = false);

    // 动态实体增删改
    void upsertEntity(const EntityRecord& entity);
    bool deleteEntity(uint32_t entityId);
    // 按当帧可见实体快照整体同步（自动移除已离场/卸载实体，保留持续在场实体运动状态）。
    void replaceAllEntities(const std::vector<EntityRecord>& snapshot) {
        entities_.clear();
        for (const auto& e : snapshot) {
            entities_[e.id] = e;
        }
    }
    const std::unordered_map<uint32_t, EntityRecord>& entities() const { return entities_; }

private:
    void markDirty(SectionKey key, bool highPriority = false);
    void markNeighborsDirty(SectionKey key, bool highPriority = false);

    uint64_t worldEpoch_ = 1;
    uint64_t resourceEpoch_ = 1;
    uint64_t materialsRevision_ = 1;
    uint64_t modelsRevision_ = 1;
    uint64_t blockModelsRevision_ = 1;
    uint64_t revisionCounter_ = 0;

    std::vector<GpuMaterial> materials_;
    std::unordered_map<uint32_t, BlockModelDef> models_;
    std::vector<uint8_t> solidOccluderLut_;  // O(1) blockstateId -> (occlusionMask == 0x3F) 查找表
    std::unordered_map<SectionKey, SectionRecord, SectionKeyHash> sections_;

    std::vector<GpuBiomeCell> biomeGrid_;
    uint32_t biomeDirtyMinRow_ = 0u;
    uint32_t biomeDirtyMaxRow_ = kBiomeGridDim;
    bool biomeDirty_ = true;

    // 独立双车道脏队列：priorityQueue_ 专供玩家放置/挖掘/红石 tick 零延迟即时重建，绝不被远景流式队列阻塞！
    std::deque<SectionKey> priorityQueue_;
    std::unordered_set<SectionKey, SectionKeyHash> prioritySet_;
    std::deque<SectionKey> dirtyQueue_;
    std::unordered_set<SectionKey, SectionKeyHash> dirtySet_;
    std::vector<SectionKey> pendingUnloads_;

    std::deque<SectionKey> brickPriorityQueue_;
    std::unordered_set<SectionKey, SectionKeyHash> brickPrioritySet_;
    std::deque<SectionKey> brickDirtyQueue_;
    std::unordered_set<SectionKey, SectionKeyHash> brickDirtySet_;
    std::vector<SectionKey> pendingBrickUnloads_;
    std::deque<VoxelEditEvent> voxelEditEvents_;

    std::unordered_map<uint32_t, EntityRecord> entities_;
};

}  // namespace mcptracer::scene
