#include "scene/scene_database.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mcptracer::scene {

namespace {

constexpr int32_t kNeighborDirs[6][3] = {
    { 1,  0,  0}, {-1,  0,  0},
    { 0,  1,  0}, { 0, -1,  0},
    { 0,  0,  1}, { 0,  0, -1},
};

inline uint32_t packRgb8FromMcInt(uint32_t mcHexRgb) {
    const uint32_t r = (mcHexRgb >> 16u) & 0xFFu;
    const uint32_t g = (mcHexRgb >> 8u) & 0xFFu;
    const uint32_t b = mcHexRgb & 0xFFu;
    return r | (g << 8u) | (b << 16u);
}

// 精确检测并提取轴对齐矩形子面片模型（半砖/楼梯/门/活板门/栅栏/围墙/玻璃板/雪层/地毯/红石线/漏斗/铁砧等）：
// 仅当全部三角形严格等价于轴对齐矩形且仿射 UV 零误差还原时返回 true；斜向植物/倾斜讲台自动保留在微 BLAS。
bool tryExtractAxisSubQuads(const std::vector<ModelTriangle>& tris,
                            std::vector<AxisSubQuad>& outQuads) {
    outQuads.clear();
    if (tris.empty() || (tris.size() & 1u) != 0u || tris.size() > 64u) {
        return false;
    }
    const size_t quadCount = tris.size() / 2u;
    outQuads.reserve(quadCount);

    for (size_t q = 0; q < quadCount; ++q) {
        const ModelTriangle& t0 = tris[q * 2u + 0u];
        const ModelTriangle& t1 = tris[q * 2u + 1u];
        if (t0.materialId != t1.materialId || t0.tintRgba != t1.tintRgba) {
            return false;
        }
        const float nx = t0.normal[0], ny = t0.normal[1], nz = t0.normal[2];
        if (std::fabs(nx - t1.normal[0]) > 2e-3f ||
            std::fabs(ny - t1.normal[1]) > 2e-3f ||
            std::fabs(nz - t1.normal[2]) > 2e-3f) {
            return false;
        }
        int axis = -1;
        uint32_t faceDir = 0u;
        if (std::fabs(nx) > 0.998f && std::fabs(ny) < 0.02f && std::fabs(nz) < 0.02f) {
            axis = 0; faceDir = (nx > 0.0f) ? 0u : 1u;
        } else if (std::fabs(ny) > 0.998f && std::fabs(nx) < 0.02f && std::fabs(nz) < 0.02f) {
            axis = 1; faceDir = (ny > 0.0f) ? 2u : 3u;
        } else if (std::fabs(nz) > 0.998f && std::fabs(nx) < 0.02f && std::fabs(ny) < 0.02f) {
            axis = 2; faceDir = (nz > 0.0f) ? 4u : 5u;
        } else {
            return false;
        }

        const int axisA = (axis == 0) ? 1 : 0;
        const int axisB = (axis == 2) ? 1 : 2;

        const float* vp[6] = {t0.p0, t0.p1, t0.p2, t1.p0, t1.p1, t1.p2};
        const float* vuv[6] = {t0.uv0, t0.uv1, t0.uv2, t1.uv0, t1.uv1, t1.uv2};

        const float planeCoord = vp[0][axis];
        if (planeCoord < -0.03f || planeCoord > 1.03f) return false;

        float minA = 1e9f, maxA = -1e9f, minB = 1e9f, maxB = -1e9f;
        for (int i = 0; i < 6; ++i) {
            if (std::fabs(vp[i][axis] - planeCoord) > 1.5e-3f) return false;
            minA = std::min(minA, vp[i][axisA]);
            maxA = std::max(maxA, vp[i][axisA]);
            minB = std::min(minB, vp[i][axisB]);
            maxB = std::max(maxB, vp[i][axisB]);
        }
        const float spanA = maxA - minA;
        const float spanB = maxB - minB;
        if (spanA < 1e-4f || spanB < 1e-4f ||
            minA < -0.03f || maxA > 1.03f || minB < -0.03f || maxB > 1.03f) {
            return false;
        }

        // 验证 6 个顶点均落在矩形四角，且两三角形面积之和等于矩形面积
        auto triArea2D = [&](const float* p0, const float* p1, const float* p2) {
            const float da1 = p1[axisA] - p0[axisA], db1 = p1[axisB] - p0[axisB];
            const float da2 = p2[axisA] - p0[axisA], db2 = p2[axisB] - p0[axisB];
            return 0.5f * std::fabs(da1 * db2 - db1 * da2);
        };
        const float sumArea = triArea2D(t0.p0, t0.p1, t0.p2) + triArea2D(t1.p0, t1.p1, t1.p2);
        if (std::fabs(sumArea - spanA * spanB) > 2.5e-3f) return false;

        bool found00 = false, found10 = false, found01 = false;
        float uv00[2]{}, uv10[2]{}, uv01[2]{};
        for (int i = 0; i < 6; ++i) {
            const bool isMinA = std::fabs(vp[i][axisA] - minA) <= 1.5e-3f;
            const bool isMaxA = std::fabs(vp[i][axisA] - maxA) <= 1.5e-3f;
            const bool isMinB = std::fabs(vp[i][axisB] - minB) <= 1.5e-3f;
            const bool isMaxB = std::fabs(vp[i][axisB] - maxB) <= 1.5e-3f;
            if ((!isMinA && !isMaxA) || (!isMinB && !isMaxB)) return false;
            if (isMinA && isMinB) { uv00[0] = vuv[i][0]; uv00[1] = vuv[i][1]; found00 = true; }
            if (isMaxA && isMinB) { uv10[0] = vuv[i][0]; uv10[1] = vuv[i][1]; found10 = true; }
            if (isMinA && isMaxB) { uv01[0] = vuv[i][0]; uv01[1] = vuv[i][1]; found01 = true; }
        }
        if (!found00 || !found10 || !found01) return false;

        AxisSubQuad sq{};
        sq.faceDir = faceDir;
        sq.materialId = t0.materialId;
        sq.tintRgba = t0.tintRgba;
        sq.planeCoord = planeCoord;
        sq.minA = minA; sq.maxA = maxA;
        sq.minB = minB; sq.maxB = maxB;
        sq.uv00[0] = uv00[0]; sq.uv00[1] = uv00[1];
        sq.duDa[0] = (uv10[0] - uv00[0]) / spanA;
        sq.duDa[1] = (uv10[1] - uv00[1]) / spanA;
        sq.duDb[0] = (uv01[0] - uv00[0]) / spanB;
        sq.duDb[1] = (uv01[1] - uv00[1]) / spanB;

        for (int i = 0; i < 6; ++i) {
            const float da = vp[i][axisA] - minA;
            const float db = vp[i][axisB] - minB;
            const float predU = sq.uv00[0] + sq.duDa[0] * da + sq.duDb[0] * db;
            const float predV = sq.uv00[1] + sq.duDa[1] * da + sq.duDb[1] * db;
            if (std::fabs(predU - vuv[i][0]) > 3e-3f || std::fabs(predV - vuv[i][1]) > 3e-3f) {
                return false;
            }
        }
        outQuads.push_back(sq);
    }
    return !outQuads.empty();
}

}  // namespace

SceneDatabase::SceneDatabase() {
    // 槽 0 为未定义/错误显式标记材质（亮品红），绝不静默伪装成灰色立方体
    GpuMaterial invalidMat{};
    invalidMat.albedo[0] = 1.0f;
    invalidMat.albedo[1] = 0.0f;
    invalidMat.albedo[2] = 1.0f;
    invalidMat.roughness = 1.0f;
    materials_.push_back(invalidMat);

    BlockModelDef air{};
    air.blockstateId = 0;
    air.kind = ModelKind::Air;
    air.occlusionMask = 0;
    models_.emplace(0u, std::move(air));

    biomeGrid_.assign(kBiomeGridDim * kBiomeGridDim, GpuBiomeCell{});
    biomeDirtyMinRow_ = 0u;
    biomeDirtyMaxRow_ = kBiomeGridDim;
    biomeDirty_ = true;
}

void SceneDatabase::setWorldEpoch(uint64_t newWorldEpoch) {
    if (newWorldEpoch == worldEpoch_) return;
    worldEpoch_ = newWorldEpoch;
    for (const auto& kv : sections_) {
        pendingUnloads_.push_back(kv.first);
        pendingBrickUnloads_.push_back(kv.first);
    }
    sections_.clear();
    priorityQueue_.clear();
    prioritySet_.clear();
    dirtyQueue_.clear();
    dirtySet_.clear();
    brickPriorityQueue_.clear();
    brickPrioritySet_.clear();
    brickDirtyQueue_.clear();
    brickDirtySet_.clear();
    voxelEditEvents_.clear();
    entities_.clear();
    biomeGrid_.assign(kBiomeGridDim * kBiomeGridDim, GpuBiomeCell{});
    biomeDirtyMinRow_ = 0u;
    biomeDirtyMaxRow_ = kBiomeGridDim;
    biomeDirty_ = true;
}

void SceneDatabase::setResourceEpoch(uint64_t newResourceEpoch) {
    if (newResourceEpoch == resourceEpoch_) return;
    resourceEpoch_ = newResourceEpoch;
    ++materialsRevision_;
    ++modelsRevision_;
    ++blockModelsRevision_;
    for (auto& kv : sections_) {
        markDirty(kv.first);
    }
}

void SceneDatabase::setMaterial(uint32_t materialId, const GpuMaterial& mat) {
    if (materialId >= materials_.size()) {
        const size_t oldSize = materials_.size();
        materials_.resize(static_cast<size_t>(materialId) + 1u);
        for (size_t i = oldSize; i < materials_.size(); ++i) {
            materials_[i] = materials_[0];  // 未初始化槽保持显式错误材质
        }
    }
    materials_[materialId] = mat;
    ++materialsRevision_;
}

const GpuMaterial& SceneDatabase::getMaterial(uint32_t materialId) const {
    if (materialId < materials_.size()) {
        return materials_[materialId];
    }
    return materials_[0];
}

void SceneDatabase::setBlockModel(const BlockModelDef& model) {
    uint64_t nextRev = 1u;
    auto it = models_.find(model.blockstateId);
    if (it != models_.end()) {
        nextRev = it->second.revision + 1u;
    }
    auto& dst = models_[model.blockstateId];
    dst = model;
    dst.revision = nextRev;
    dst.isSubQuadBrickModel = false;
    dst.subQuads.clear();
    ++modelsRevision_;

    // 静态世界方块（blockstateId < 0x10000000）单独维护版本号并自动编译轴对齐子面片模型，
    // 彻底避免每帧动态生物骨骼更新（>= 0x60000000）误触发全量方块表重上传！
    if (model.blockstateId < 0x10000000u) {
        ++blockModelsRevision_;
        if (dst.kind == ModelKind::CustomMesh && !dst.customTriangles.empty()) {
            dst.isSubQuadBrickModel = tryExtractAxisSubQuads(dst.customTriangles, dst.subQuads);
        }
    }
    if (model.blockstateId < 0x100000u) {
        if (model.blockstateId >= solidOccluderLut_.size()) {
            solidOccluderLut_.resize(static_cast<size_t>(model.blockstateId) + 256u, 0u);
        }
        solidOccluderLut_[model.blockstateId] = (model.occlusionMask == 0x3Fu) ? 1u : 0u;
    }
}

void SceneDatabase::setBiomeChunkTints(int32_t chunkX, int32_t chunkZ, const uint32_t* rgbTriplets48) {
    if (!rgbTriplets48 || biomeGrid_.size() < kBiomeGridDim * kBiomeGridDim) return;
    const uint32_t baseCellX = static_cast<uint32_t>(chunkX * 4) & (kBiomeGridDim - 1u);
    const uint32_t baseCellZ = static_cast<uint32_t>(chunkZ * 4) & (kBiomeGridDim - 1u);
    for (uint32_t sz = 0u; sz < 4u; ++sz) {
        const uint32_t gz = (baseCellZ + sz) & (kBiomeGridDim - 1u);
        for (uint32_t sx = 0u; sx < 4u; ++sx) {
            const uint32_t gx = (baseCellX + sx) & (kBiomeGridDim - 1u);
            const uint32_t* src = rgbTriplets48 + (sz * 4u + sx) * 3u;
            GpuBiomeCell& dst = biomeGrid_[gz * kBiomeGridDim + gx];
            dst.grassRgb   = packRgb8FromMcInt(src[0]);
            dst.foliageRgb = packRgb8FromMcInt(src[1]);
            dst.waterRgb   = packRgb8FromMcInt(src[2]);
            dst.meta = 1u;
        }
        if (!biomeDirty_) {
            biomeDirtyMinRow_ = gz;
            biomeDirtyMaxRow_ = gz + 1u;
            biomeDirty_ = true;
        } else {
            biomeDirtyMinRow_ = std::min(biomeDirtyMinRow_, gz);
            biomeDirtyMaxRow_ = std::max(biomeDirtyMaxRow_, gz + 1u);
        }
    }
}

bool SceneDatabase::consumeBiomeDirtyRange(uint32_t& outMinRow, uint32_t& outMaxRow) {
    if (!biomeDirty_) return false;
    outMinRow = std::min(biomeDirtyMinRow_, kBiomeGridDim - 1u);
    outMaxRow = std::clamp(biomeDirtyMaxRow_, outMinRow + 1u, kBiomeGridDim);
    biomeDirty_ = false;
    biomeDirtyMinRow_ = kBiomeGridDim;
    biomeDirtyMaxRow_ = 0u;
    return true;
}

const BlockModelDef* SceneDatabase::findBlockModel(uint32_t blockstateId) const {
    auto it = models_.find(blockstateId);
    return (it == models_.end()) ? nullptr : &it->second;
}

void SceneDatabase::markDirty(SectionKey key, bool highPriority) {
    auto it = sections_.find(key);
    if (it == sections_.end()) return;
    it->second.dirty = true;
    it->second.revision = ++revisionCounter_;
    if (highPriority) {
        // 玩家实时编辑/红石 tick 进入独立高优车道（按入队顺序 FIFO，保证被改区块本身排在邻区块之前！）
        dirtySet_.erase(key);
        if (prioritySet_.insert(key).second) {
            priorityQueue_.push_back(key);
        }
        brickDirtySet_.erase(key);
        if (brickPrioritySet_.insert(key).second) {
            brickPriorityQueue_.push_back(key);
        }
    } else if (prioritySet_.find(key) == prioritySet_.end()) {
        if (dirtySet_.insert(key).second) {
            dirtyQueue_.push_back(key);
        }
        if (brickPrioritySet_.find(key) == brickPrioritySet_.end() &&
            brickDirtySet_.insert(key).second) {
            brickDirtyQueue_.push_back(key);
        }
    } else {
        if (brickPrioritySet_.insert(key).second) {
            brickPriorityQueue_.push_back(key);
        }
    }
}

void SceneDatabase::markNeighborsDirty(SectionKey key, bool highPriority) {
    for (int f = 0; f < 6; ++f) {
        SectionKey nk{
            key.sx + kNeighborDirs[f][0],
            key.sy + kNeighborDirs[f][1],
            key.sz + kNeighborDirs[f][2],
        };
        auto nIt = sections_.find(nk);
        if (nIt == sections_.end()) continue;
        // 仅当邻接 section 的接触 16x16 边界面至少含 1 个非空气方块时才标脏（大幅减少流式加载冗余重网格化）
        const auto& nbBlocks = nIt->second.blocks;
        bool hasTouchBlock = false;
        const int opp = static_cast<int>(oppositeFace(static_cast<uint32_t>(f)));
        const int fixedAxis = opp / 2;
        const int fixedCoord = (opp % 2 == 0) ? 15 : 0;
        for (int a = 0; a < 16 && !hasTouchBlock; ++a) {
            for (int b = 0; b < 16; ++b) {
                int lx = (fixedAxis == 0) ? fixedCoord : a;
                int ly = (fixedAxis == 1) ? fixedCoord : ((fixedAxis == 0) ? a : b);
                int lz = (fixedAxis == 2) ? fixedCoord : b;
                if (nbBlocks[static_cast<size_t>(lx + 16 * lz + 256 * ly)] != 0u) {
                    hasTouchBlock = true;
                    break;
                }
            }
        }
        if (hasTouchBlock) {
            markDirty(nk, highPriority);
        }
    }
}

void SceneDatabase::setSectionFull(SectionKey key, const uint32_t* blockstateIds4096, bool forceHighPriority) {
    if (!blockstateIds4096) return;
    auto it = sections_.find(key);
    if (it != sections_.end()) {
        const uint32_t* oldB = it->second.blocks.data();
        if (std::memcmp(oldB, blockstateIds4096, kBlocksPerSection * sizeof(uint32_t)) == 0) {
            return;
        }
        // 仅比对 6 个 16x16 边界面，只有真正触及边界的变更才标脏对应邻区块（内部改动 7x 减负且绝不抢占被改区块本身！）
        uint8_t touchedFaceMask = 0u;
        for (int y = 0; y < 16; ++y) {
            for (int z = 0; z < 16; ++z) {
                const int row = 16 * z + 256 * y;
                if (oldB[row + 15] != blockstateIds4096[row + 15]) touchedFaceMask |= (1u << kFacePosX);
                if (oldB[row + 0]  != blockstateIds4096[row + 0])  touchedFaceMask |= (1u << kFaceNegX);
            }
        }
        for (int z = 0; z < 16; ++z) {
            for (int x = 0; x < 16; ++x) {
                if (oldB[x + 16 * z + 256 * 15] != blockstateIds4096[x + 16 * z + 256 * 15]) touchedFaceMask |= (1u << kFacePosY);
                if (oldB[x + 16 * z]            != blockstateIds4096[x + 16 * z])            touchedFaceMask |= (1u << kFaceNegY);
            }
        }
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                if (oldB[x + 16 * 15 + 256 * y] != blockstateIds4096[x + 16 * 15 + 256 * y]) touchedFaceMask |= (1u << kFacePosZ);
                if (oldB[x + 256 * y]           != blockstateIds4096[x + 256 * y])           touchedFaceMask |= (1u << kFaceNegZ);
            }
        }
        // 记录精确体素级差异事件（供确定性光传输算子执行双向增量传播：拆墙/砌墙/开关灯/移除反射面）
        const int32_t baseBx = key.sx * kSectionSize;
        const int32_t baseBy = key.sy * kSectionSize;
        const int32_t baseBz = key.sz * kSectionSize;
        uint32_t recordedEdits = 0u;
        for (uint32_t idx = 0u; idx < kBlocksPerSection; ++idx) {
            if (oldB[idx] != blockstateIds4096[idx]) {
                if (recordedEdits < 64u && voxelEditEvents_.size() < 2048u) {
                    const int32_t lx = static_cast<int32_t>(idx & 15u);
                    const int32_t lz = static_cast<int32_t>((idx >> 4u) & 15u);
                    const int32_t ly = static_cast<int32_t>((idx >> 8u) & 15u);
                    voxelEditEvents_.push_back(VoxelEditEvent{
                        baseBx + lx, baseBy + ly, baseBz + lz, oldB[idx], blockstateIds4096[idx]});
                }
                ++recordedEdits;
            }
        }
        std::memcpy(it->second.blocks.data(), blockstateIds4096,
                    kBlocksPerSection * sizeof(uint32_t));
        // 先标脏自身，再仅标脏边界实际发生变化的邻区块！
        markDirty(key, true);
        for (uint32_t f = 0; f < 6u; ++f) {
            if ((touchedFaceMask & (1u << f)) != 0u) {
                SectionKey nk{
                    key.sx + kNeighborDirs[f][0],
                    key.sy + kNeighborDirs[f][1],
                    key.sz + kNeighborDirs[f][2],
                };
                markDirty(nk, true);
            }
        }
        return;
    }
    SectionRecord& rec = sections_[key];
    rec.key = key;
    std::memcpy(rec.blocks.data(), blockstateIds4096, kBlocksPerSection * sizeof(uint32_t));
    markDirty(key, forceHighPriority);
    markNeighborsDirty(key, forceHighPriority);
}

bool SceneDatabase::applySectionDelta(SectionKey key, const BlockDelta* updates, size_t count) {
    auto it = sections_.find(key);
    if (it == sections_.end() || (!updates && count > 0)) return false;

    SectionRecord& rec = it->second;
    uint8_t touchedBoundaryMask = 0;
    const int32_t baseBx = key.sx * kSectionSize;
    const int32_t baseBy = key.sy * kSectionSize;
    const int32_t baseBz = key.sz * kSectionSize;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t idx = updates[i].localIndex;
        if (idx >= kBlocksPerSection) continue;
        const uint32_t oldId = rec.blocks[idx];
        const uint32_t newId = updates[i].blockstateId;
        if (oldId != newId && voxelEditEvents_.size() < 2048u) {
            voxelEditEvents_.push_back(VoxelEditEvent{
                baseBx + static_cast<int32_t>(idx & 15u),
                baseBy + static_cast<int32_t>((idx >> 8u) & 15u),
                baseBz + static_cast<int32_t>((idx >> 4u) & 15u),
                oldId,
                newId});
        }
        rec.blocks[idx] = newId;

        const uint32_t lx = idx & 15u;
        const uint32_t lz = (idx >> 4) & 15u;
        const uint32_t ly = (idx >> 8) & 15u;
        if (lx == 15u) touchedBoundaryMask |= (1u << kFacePosX);
        if (lx == 0u)  touchedBoundaryMask |= (1u << kFaceNegX);
        if (ly == 15u) touchedBoundaryMask |= (1u << kFacePosY);
        if (ly == 0u)  touchedBoundaryMask |= (1u << kFaceNegY);
        if (lz == 15u) touchedBoundaryMask |= (1u << kFacePosZ);
        if (lz == 0u)  touchedBoundaryMask |= (1u << kFaceNegZ);
    }

    markDirty(key, true);
    for (uint32_t f = 0; f < 6; ++f) {
        if (touchedBoundaryMask & (1u << f)) {
            SectionKey nk{
                key.sx + kNeighborDirs[f][0],
                key.sy + kNeighborDirs[f][1],
                key.sz + kNeighborDirs[f][2],
            };
            markDirty(nk, true);
        }
    }
    return true;
}

bool SceneDatabase::unloadSection(SectionKey key) {
    auto it = sections_.find(key);
    if (it == sections_.end()) return false;
    sections_.erase(it);
    dirtySet_.erase(key);
    prioritySet_.erase(key);
    brickDirtySet_.erase(key);
    pendingUnloads_.push_back(key);
    pendingBrickUnloads_.push_back(key);
    markNeighborsDirty(key);
    return true;
}

uint32_t SceneDatabase::getBlockAtWorld(int32_t bx, int32_t by, int32_t bz) const {
    const SectionKey sk = worldBlockToSection(bx, by, bz);
    auto it = sections_.find(sk);
    if (it == sections_.end()) return 0u;
    const int32_t lx = bx - sk.sx * kSectionSize;
    const int32_t ly = by - sk.sy * kSectionSize;
    const int32_t lz = bz - sk.sz * kSectionSize;
    if (lx < 0 || lx >= kSectionSize || ly < 0 || ly >= kSectionSize ||
        lz < 0 || lz >= kSectionSize) {
        return 0u;
    }
    return it->second.blocks[static_cast<size_t>(lx + kSectionSize * lz + kSectionSize * kSectionSize * ly)];
}

bool SceneDatabase::occludesFaceAtWorld(int32_t bx, int32_t by, int32_t bz, uint32_t face) const {
    if (face >= 6u) return false;
    const uint32_t blockId = getBlockAtWorld(bx, by, bz);
    if (blockId == 0u) return false;
    const BlockModelDef* def = findBlockModel(blockId);
    if (!def) return false;
    return (def->occlusionMask & (1u << face)) != 0;
}

const SectionRecord* SceneDatabase::findSection(SectionKey key) const {
    auto it = sections_.find(key);
    return (it == sections_.end()) ? nullptr : &it->second;
}

std::vector<SectionKey> SceneDatabase::consumePriorityDirtySections(size_t maxCount) {
    std::vector<SectionKey> out;
    if (priorityQueue_.empty()) return out;
    const size_t limit = (maxCount == 0) ? priorityQueue_.size() : maxCount;
    out.reserve(limit < priorityQueue_.size() ? limit : priorityQueue_.size());
    while (!priorityQueue_.empty() && out.size() < limit) {
        const SectionKey k = priorityQueue_.front();
        priorityQueue_.pop_front();
        if (prioritySet_.erase(k) == 0) continue;
        auto it = sections_.find(k);
        if (it == sections_.end()) continue;
        it->second.dirty = false;
        out.push_back(k);
    }
    return out;
}

std::vector<SectionKey> SceneDatabase::consumeDirtySections(size_t maxCount) {
    std::vector<SectionKey> out;
    if (dirtyQueue_.empty()) return out;

    const size_t limit = (maxCount == 0) ? dirtyQueue_.size() : maxCount;
    out.reserve(limit < dirtyQueue_.size() ? limit : dirtyQueue_.size());

    while (!dirtyQueue_.empty() && out.size() < limit) {
        const SectionKey k = dirtyQueue_.front();
        dirtyQueue_.pop_front();
        if (dirtySet_.erase(k) == 0) continue;  // 已被卸载、已被插队优先处理或重复项
        auto it = sections_.find(k);
        if (it == sections_.end()) continue;
        it->second.dirty = false;
        out.push_back(k);
    }
    return out;
}

std::vector<SectionKey> SceneDatabase::consumeUnloadedSections() {
    std::vector<SectionKey> out;
    out.swap(pendingUnloads_);
    return out;
}

std::vector<SectionKey> SceneDatabase::consumeBrickPrioritySections(size_t maxCount) {
    std::vector<SectionKey> out;
    if (brickPriorityQueue_.empty()) return out;
    const size_t limit = (maxCount == 0) ? brickPriorityQueue_.size() : maxCount;
    out.reserve(limit < brickPriorityQueue_.size() ? limit : brickPriorityQueue_.size());
    while (!brickPriorityQueue_.empty() && out.size() < limit) {
        const SectionKey k = brickPriorityQueue_.front();
        brickPriorityQueue_.pop_front();
        if (brickPrioritySet_.erase(k) == 0) continue;
        if (sections_.find(k) == sections_.end()) continue;
        out.push_back(k);
    }
    return out;
}

std::vector<SectionKey> SceneDatabase::consumeBrickDirtySections(size_t maxCount) {
    std::vector<SectionKey> out;
    if (brickDirtyQueue_.empty()) return out;
    const size_t limit = (maxCount == 0) ? brickDirtyQueue_.size() : maxCount;
    out.reserve(limit < brickDirtyQueue_.size() ? limit : brickDirtyQueue_.size());
    while (!brickDirtyQueue_.empty() && out.size() < limit) {
        const SectionKey k = brickDirtyQueue_.front();
        brickDirtyQueue_.pop_front();
        if (brickDirtySet_.erase(k) == 0) continue;
        if (sections_.find(k) == sections_.end()) continue;
        out.push_back(k);
    }
    return out;
}

std::vector<SectionKey> SceneDatabase::consumeBrickUnloadedSections() {
    std::vector<SectionKey> out;
    out.swap(pendingBrickUnloads_);
    return out;
}

std::vector<VoxelEditEvent> SceneDatabase::consumeVoxelEditEvents(size_t maxCount) {
    std::vector<VoxelEditEvent> out;
    if (voxelEditEvents_.empty()) return out;
    const size_t limit = (maxCount == 0) ? voxelEditEvents_.size() : maxCount;
    out.reserve(limit < voxelEditEvents_.size() ? limit : voxelEditEvents_.size());
    while (!voxelEditEvents_.empty() && out.size() < limit) {
        out.push_back(voxelEditEvents_.front());
        voxelEditEvents_.pop_front();
    }
    return out;
}

void SceneDatabase::requeueBrickDirtySection(SectionKey key, bool highPriority) {
    if (sections_.find(key) == sections_.end()) return;
    if (highPriority) {
        if (brickPrioritySet_.insert(key).second) {
            brickPriorityQueue_.push_front(key);
        }
    } else if (brickPrioritySet_.find(key) == brickPrioritySet_.end() &&
               brickDirtySet_.insert(key).second) {
        brickDirtyQueue_.push_front(key);
    }
}

void SceneDatabase::upsertEntity(const EntityRecord& entity) {
    entities_[entity.id] = entity;
}

bool SceneDatabase::deleteEntity(uint32_t entityId) {
    return entities_.erase(entityId) > 0;
}

}  // namespace mcptracer::scene
