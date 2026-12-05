#include "optical/optical_brick_world.h"

#include "diagnostics/diagnostics.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace mcptracer::optical {

namespace {

inline uint32_t computeDirIndex(scene::SectionKey k) {
    const uint32_t tx = static_cast<uint32_t>(k.sx) & (kBrickDirDimX - 1u);
    const uint32_t ty = static_cast<uint32_t>(k.sy) & (kBrickDirDimY - 1u);
    const uint32_t tz = static_cast<uint32_t>(k.sz) & (kBrickDirDimZ - 1u);
    return (ty * kBrickDirDimZ + tz) * kBrickDirDimX + tx;
}

inline uint32_t packSecTagAndMode(scene::SectionKey k, uint32_t mode) {
    const uint32_t qx = static_cast<uint32_t>(k.sx >> 6) & 0x3FFu;
    const uint32_t qy = static_cast<uint32_t>(k.sy >> 5) & 0x3Fu;
    const uint32_t qz = static_cast<uint32_t>(k.sz >> 6) & 0x3FFu;
    return qx | (qy << 10u) | (qz << 16u) | ((mode & 3u) << 30u);
}

inline uint16_t floatToHalfBits(float val) {
    uint32_t bits = 0u;
    std::memcpy(&bits, &val, sizeof(uint32_t));
    const uint32_t sign = (bits >> 16u) & 0x8000u;
    int32_t exp = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant = (mant | 0x800000u) >> (1 - exp);
        return static_cast<uint16_t>(sign | ((mant + 0x1000u) >> 13u));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }
    return static_cast<uint16_t>(sign + ((static_cast<uint32_t>(exp) << 10u) + ((mant + 0x1000u) >> 13u)));
}

inline uint32_t packHalf2(float a, float b) {
    return static_cast<uint32_t>(floatToHalfBits(a)) |
           (static_cast<uint32_t>(floatToHalfBits(b)) << 16u);
}

bool isBlockEmissive(uint32_t blockId, const scene::SceneDatabase& db) {
    if (blockId == 0u) return false;
    const scene::BlockModelDef* def = db.findBlockModel(blockId);
    if (!def) return false;
    if (def->kind == scene::ModelKind::FullCube || def->kind == scene::ModelKind::Fluid) {
        for (int f = 0; f < 6; ++f) {
            const auto& m = db.getMaterial(def->faceMaterials[f]);
            if (m.emissive[0] + m.emissive[1] + m.emissive[2] > 1e-3f) return true;
        }
    } else if (def->kind == scene::ModelKind::CustomMesh) {
        for (const auto& t : def->customTriangles) {
            const auto& m = db.getMaterial(t.materialId);
            if (m.emissive[0] + m.emissive[1] + m.emissive[2] > 1e-3f) return true;
        }
    }
    return false;
}

}  // namespace

OpticalBrickWorld::~OpticalBrickWorld() {
    shutdown();
}

bool OpticalBrickWorld::init(device::RtDevice& device,
                             resource::DeferredReclaimQueue& reclaim,
                             uint32_t stagingBytes,
                             std::string* outError) {
    shutdown();
    if (!device.initialized()) {
        if (outError) *outError = "OpticalBrickWorld::init: RtDevice 未初始化";
        return false;
    }

    if (!stagingRing_.init(device, stagingBytes, outError)) {
        return false;
    }

    const VkBufferUsageFlags ssboUsage =
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    if (!device.createBuffer(
            static_cast<VkDeviceSize>(kBrickDirTotal) * sizeof(GpuSecDirEntry),
            ssboUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            secDirBuf_,
            outError) ||
        !device.createBuffer(
            static_cast<VkDeviceSize>(kMaxActiveBrickSlots) * sizeof(GpuSectionMaskSlot),
            ssboUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            secMaskBuf_,
            outError) ||
        !device.createBuffer(
            static_cast<VkDeviceSize>(kMaxActiveBrickSlots) * 4096ull * sizeof(uint16_t),
            ssboUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::GeometryArena,
            secVoxelBuf_,
            outError) ||
        !device.createBuffer(
            static_cast<VkDeviceSize>(kMaxCubeModels) * sizeof(GpuCubeModel),
            ssboUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::GeometryArena,
            cubeModelBuf_,
            outError) ||
        !device.createBuffer(
            static_cast<VkDeviceSize>(kMaxSubQuads) * sizeof(GpuSubQuad),
            ssboUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::GeometryArena,
            subQuadBuf_,
            outError) ||
        !device.createBuffer(
            static_cast<VkDeviceSize>(scene::kBiomeGridDim) * scene::kBiomeGridDim * sizeof(scene::GpuBiomeCell),
            ssboUsage,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::GeometryArena,
            biomeTintBuf_,
            outError)) {
        shutdown();
        return false;
    }

    for (uint32_t i = 0; i < kRingSize; ++i) {
        if (!device.createBuffer(
                static_cast<VkDeviceSize>(kMaxLightBvhNodes) * sizeof(GpuLightBvhNode),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::AccelerationStructure,
                lightNodeBufs_[i],
                outError) ||
            !device.createBuffer(
                static_cast<VkDeviceSize>(kMaxLightBvhLeaves) * sizeof(geometry::EmissiveLight),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::AccelerationStructure,
                orderedLightBufs_[i],
                outError) ||
            !device.createBuffer(
                static_cast<VkDeviceSize>(kMaxGpuEditEvents) * sizeof(GpuVoxelEdit),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                diagnostics::VramCategory::DiagnosticPipeline,
                editEventBufs_[i],
                outError)) {
            shutdown();
            return false;
        }
        GpuLightBvhNode dummyNode{};
        geometry::EmissiveLight dummyLight{};
        GpuVoxelEdit dummyEdit{};
        device.uploadToBuffer(lightNodeBufs_[i], &dummyNode, sizeof(dummyNode));
        device.uploadToBuffer(orderedLightBufs_[i], &dummyLight, sizeof(dummyLight));
        device.uploadToBuffer(editEventBufs_[i], &dummyEdit, sizeof(dummyEdit));
    }

    device_ = &device;
    reclaim_ = &reclaim;
    resetWorld();
    return true;
}

void OpticalBrickWorld::shutdown() {
    if (device_ && device_->initialized()) {
        device_->destroyBuffer(secDirBuf_);
        device_->destroyBuffer(secMaskBuf_);
        device_->destroyBuffer(secVoxelBuf_);
        device_->destroyBuffer(cubeModelBuf_);
        device_->destroyBuffer(subQuadBuf_);
        device_->destroyBuffer(biomeTintBuf_);
        for (uint32_t i = 0; i < kRingSize; ++i) {
            device_->destroyBuffer(lightNodeBufs_[i]);
            device_->destroyBuffer(orderedLightBufs_[i]);
            device_->destroyBuffer(editEventBufs_[i]);
        }
    }
    stagingRing_.shutdown();
    hostDir_.clear();
    dirOwnerKey_.clear();
    dirOccupied_.clear();
    sectionToSlot_.clear();
    uniformSolidSections_.clear();
    freeSlots_.clear();
    stateToCompactCube_.clear();
    stateCheckedLut_.clear();
    stateCompactLut_.clear();
    hostCubeModels_.clear();
    hostSubQuads_.clear();
    device_ = nullptr;
    reclaim_ = nullptr;
}

void OpticalBrickWorld::resetWorld() {
    hostDir_.assign(kBrickDirTotal, GpuSecDirEntry{});
    dirOwnerKey_.assign(kBrickDirTotal, scene::SectionKey{});
    dirOccupied_.assign(kBrickDirTotal, 0u);
    sectionToSlot_.clear();
    uniformSolidSections_.clear();

    freeSlots_.clear();
    freeSlots_.reserve(kMaxActiveBrickSlots);
    for (uint32_t i = kMaxActiveBrickSlots; i > 0u; --i) {
        freeSlots_.push_back(i - 1u);
    }

    stateToCompactCube_.clear();
    stateCheckedLut_.assign(8192u, 0u);
    stateCompactLut_.assign(8192u, 0u);
    hostCubeModels_.assign(kMaxCubeModels, GpuCubeModel{});
    hostSubQuads_.clear();
    hostSubQuads_.push_back(GpuSubQuad{});  // 槽 0 哨兵
    nextCompactCubeId_ = 1u;
    uploadedSubQuadCount_ = 0u;
    syncedModelsRev_ = 0ull;
    syncedMaterialsRev_ = 0ull;
    uploadedLightsRev_ = 0ull;
    nearbyLightsHash_ = 0ull;
    ++nearbyLightsRev_;
    lightAnchorCell_[0] = INT32_MIN;
    lightBvhNodeCount_ = 0u;
    orderedLightCount_ = 0u;
    activeEditCount_ = 0u;
    cubeModelsDirty_ = true;
    subQuadsDirty_ = true;
    fullDirDirty_ = true;
}

uint64_t OpticalBrickWorld::totalVramBytes() const {
    uint64_t total = secDirBuf_.allocatedSize + secMaskBuf_.allocatedSize +
                     secVoxelBuf_.allocatedSize + cubeModelBuf_.allocatedSize +
                     subQuadBuf_.allocatedSize + biomeTintBuf_.allocatedSize;
    for (uint32_t i = 0; i < kRingSize; ++i) {
        total += lightNodeBufs_[i].allocatedSize +
                 orderedLightBufs_[i].allocatedSize +
                 editEventBufs_[i].allocatedSize;
    }
    return total;
}

uint16_t OpticalBrickWorld::resolveOrMapCubeModel(uint32_t blockstateId,
                                                  const scene::SceneDatabase& db) {
    if (blockstateId == 0u) return 0u;
    if (blockstateId < stateCheckedLut_.size() && stateCheckedLut_[blockstateId] != 0u) {
        return stateCompactLut_[blockstateId];
    }
    if (blockstateId < 0x40000u && blockstateId >= stateCheckedLut_.size()) {
        const size_t newSz = std::min<size_t>(0x40000u, static_cast<size_t>(blockstateId) + 1024u);
        stateCheckedLut_.resize(newSz, 0u);
        stateCompactLut_.resize(newSz, 0u);
    }

    auto cacheResult = [&](uint16_t res) -> uint16_t {
        if (blockstateId < stateCheckedLut_.size()) {
            stateCheckedLut_[blockstateId] = 1u;
            stateCompactLut_[blockstateId] = res;
        }
        return res;
    };

    auto it = stateToCompactCube_.find(blockstateId);
    if (it != stateToCompactCube_.end()) {
        return cacheResult(it->second);
    }
    const scene::BlockModelDef* def = db.findBlockModel(blockstateId);
    if (!def) {
        return 0u;  // 模型尚未注册时不锁定 negative cache
    }
    if (def->kind != scene::ModelKind::FullCube && !def->isSubQuadBrickModel) {
        return cacheResult(0u);
    }
    if (nextCompactCubeId_ >= kMaxCubeModels) {
        return 0u;
    }

    if (def->kind == scene::ModelKind::FullCube) {
        const uint16_t cid = nextCompactCubeId_++;
        stateToCompactCube_[blockstateId] = cid;

        GpuCubeModel cm{};
        cm.faceMat01 = (def->faceMaterials[0] & 0xFFFFu) | ((def->faceMaterials[1] & 0xFFFFu) << 16u);
        cm.faceMat23 = (def->faceMaterials[2] & 0xFFFFu) | ((def->faceMaterials[3] & 0xFFFFu) << 16u);
        cm.faceMat45 = (def->faceMaterials[4] & 0xFFFFu) | ((def->faceMaterials[5] & 0xFFFFu) << 16u);

        uint32_t cubeKind = 1u;  // 1=Opaque, 2=Cutout, 3=Transmissive
        bool anyEmissive = false;
        for (int f = 0; f < 6; ++f) {
            const auto& mat = db.getMaterial(def->faceMaterials[f]);
            if (mat.alphaMode == static_cast<uint32_t>(scene::AlphaMode::Transmissive)) {
                cubeKind = 3u;
            } else if (mat.alphaMode == static_cast<uint32_t>(scene::AlphaMode::Cutout) && cubeKind != 3u) {
                cubeKind = 2u;
            }
            if (mat.emissive[0] + mat.emissive[1] + mat.emissive[2] > 1e-3f) {
                anyEmissive = true;
            }
        }
        cm.meta = (uint32_t(def->occlusionMask) & 0x3Fu) |
                  (cubeKind << 8u) |
                  (anyEmissive ? (1u << 11u) : 0u) |
                  (cubeKind == 2u ? (1u << 12u) : 0u) |
                  (cubeKind == 3u ? (1u << 13u) : 0u) |
                  ((def->faceUvCodes & 0x3FFFFu) << 14u);
        hostCubeModels_[cid] = cm;
        cubeModelsDirty_ = true;
        return cacheResult(cid);
    }

    // SubQuadMesh (cKind == 4): 半砖/楼梯/门/活板门/栅栏/围墙/玻璃板/雪层/地毯/红石等
    if (hostSubQuads_.size() + def->subQuads.size() > kMaxSubQuads) {
        return cacheResult(0u);
    }
    const uint16_t cid = nextCompactCubeId_++;
    stateToCompactCube_[blockstateId] = cid;
    const uint32_t qOffset = static_cast<uint32_t>(hostSubQuads_.size());
    const uint32_t qCount = static_cast<uint32_t>(def->subQuads.size());

    bool anyEmissive = false;
    bool hasCutout = false;
    bool hasTrans = false;
    for (const auto& sq : def->subQuads) {
        const auto& mat = db.getMaterial(sq.materialId);
        const uint32_t aMode = mat.alphaMode & 3u;
        if (aMode == static_cast<uint32_t>(scene::AlphaMode::Cutout)) hasCutout = true;
        if (aMode == static_cast<uint32_t>(scene::AlphaMode::Transmissive)) hasTrans = true;
        if (mat.emissive[0] + mat.emissive[1] + mat.emissive[2] > 1e-3f) anyEmissive = true;
        const bool dblSided = ((mat.flags & 1u) != 0u) || (aMode != 0u);

        GpuSubQuad gsq{};
        gsq.planeAndMinA  = packHalf2(sq.planeCoord, sq.minA);
        gsq.maxAAndMinB   = packHalf2(sq.maxA, sq.minB);
        gsq.maxBAndUv0X   = packHalf2(sq.maxB, sq.uv00[0]);
        gsq.metaAndMat    = (sq.faceDir & 7u) | (aMode << 3u) | (dblSided ? 32u : 0u) |
                            ((sq.materialId & 0xFFFFu) << 16u);
        gsq.uv0YAndDuDaX  = packHalf2(sq.uv00[1], sq.duDa[0]);
        gsq.duDaYAndDuDbX = packHalf2(sq.duDa[1], sq.duDb[0]);
        gsq.duDbYAndPad   = packHalf2(sq.duDb[1], 0.0f);
        gsq.tintRgba      = sq.tintRgba;
        hostSubQuads_.push_back(gsq);
    }

    GpuCubeModel cm{};
    cm.faceMat01 = qOffset;
    cm.faceMat23 = qCount;
    cm.faceMat45 = 0u;
    cm.meta = (4u << 8u) |
              (anyEmissive ? (1u << 11u) : 0u) |
              (hasCutout ? (1u << 12u) : 0u) |
              (hasTrans ? (1u << 13u) : 0u);
    hostCubeModels_[cid] = cm;
    cubeModelsDirty_ = true;
    subQuadsDirty_ = true;
    return cacheResult(cid);
}

void OpticalBrickWorld::syncCubeModelTable(const scene::SceneDatabase& db) {
    if (syncedModelsRev_ == db.blockModelsRevision() && syncedMaterialsRev_ == db.materialsRevision()) {
        return;
    }
    std::fill(stateCheckedLut_.begin(), stateCheckedLut_.end(), static_cast<uint8_t>(0u));
    hostSubQuads_.clear();
    hostSubQuads_.push_back(GpuSubQuad{});  // 槽 0 哨兵
    uploadedSubQuadCount_ = 0u;

    for (auto it = stateToCompactCube_.begin(); it != stateToCompactCube_.end(); ) {
        const uint32_t bId = it->first;
        const uint16_t cid = it->second;
        const scene::BlockModelDef* def = db.findBlockModel(bId);
        if (!def || (def->kind != scene::ModelKind::FullCube && !def->isSubQuadBrickModel)) {
            hostCubeModels_[cid] = GpuCubeModel{};
            it = stateToCompactCube_.erase(it);
            continue;
        }
        if (bId < stateCheckedLut_.size()) {
            stateCheckedLut_[bId] = 1u;
            stateCompactLut_[bId] = cid;
        }
        if (def->kind == scene::ModelKind::FullCube) {
            GpuCubeModel cm{};
            cm.faceMat01 = (def->faceMaterials[0] & 0xFFFFu) | ((def->faceMaterials[1] & 0xFFFFu) << 16u);
            cm.faceMat23 = (def->faceMaterials[2] & 0xFFFFu) | ((def->faceMaterials[3] & 0xFFFFu) << 16u);
            cm.faceMat45 = (def->faceMaterials[4] & 0xFFFFu) | ((def->faceMaterials[5] & 0xFFFFu) << 16u);
            uint32_t cubeKind = 1u;
            bool anyEmissive = false;
            for (int f = 0; f < 6; ++f) {
                const auto& mat = db.getMaterial(def->faceMaterials[f]);
                if (mat.alphaMode == static_cast<uint32_t>(scene::AlphaMode::Transmissive)) {
                    cubeKind = 3u;
                } else if (mat.alphaMode == static_cast<uint32_t>(scene::AlphaMode::Cutout) && cubeKind != 3u) {
                    cubeKind = 2u;
                }
                if (mat.emissive[0] + mat.emissive[1] + mat.emissive[2] > 1e-3f) {
                    anyEmissive = true;
                }
            }
            cm.meta = (uint32_t(def->occlusionMask) & 0x3Fu) |
                      (cubeKind << 8u) |
                      (anyEmissive ? (1u << 11u) : 0u) |
                      (cubeKind == 2u ? (1u << 12u) : 0u) |
                      (cubeKind == 3u ? (1u << 13u) : 0u) |
                      ((def->faceUvCodes & 0x3FFFFu) << 14u);
            hostCubeModels_[cid] = cm;
        } else if (hostSubQuads_.size() + def->subQuads.size() <= kMaxSubQuads) {
            const uint32_t qOffset = static_cast<uint32_t>(hostSubQuads_.size());
            const uint32_t qCount = static_cast<uint32_t>(def->subQuads.size());
            bool anyEmissive = false, hasCutout = false, hasTrans = false;
            for (const auto& sq : def->subQuads) {
                const auto& mat = db.getMaterial(sq.materialId);
                const uint32_t aMode = mat.alphaMode & 3u;
                if (aMode == static_cast<uint32_t>(scene::AlphaMode::Cutout)) hasCutout = true;
                if (aMode == static_cast<uint32_t>(scene::AlphaMode::Transmissive)) hasTrans = true;
                if (mat.emissive[0] + mat.emissive[1] + mat.emissive[2] > 1e-3f) anyEmissive = true;
                const bool dblSided = ((mat.flags & 1u) != 0u) || (aMode != 0u);
                GpuSubQuad gsq{};
                gsq.planeAndMinA  = packHalf2(sq.planeCoord, sq.minA);
                gsq.maxAAndMinB   = packHalf2(sq.maxA, sq.minB);
                gsq.maxBAndUv0X   = packHalf2(sq.maxB, sq.uv00[0]);
                gsq.metaAndMat    = (sq.faceDir & 7u) | (aMode << 3u) | (dblSided ? 32u : 0u) |
                                    ((sq.materialId & 0xFFFFu) << 16u);
                gsq.uv0YAndDuDaX  = packHalf2(sq.uv00[1], sq.duDa[0]);
                gsq.duDaYAndDuDbX = packHalf2(sq.duDa[1], sq.duDb[0]);
                gsq.duDbYAndPad   = packHalf2(sq.duDb[1], 0.0f);
                gsq.tintRgba      = sq.tintRgba;
                hostSubQuads_.push_back(gsq);
            }
            GpuCubeModel cm{};
            cm.faceMat01 = qOffset;
            cm.faceMat23 = qCount;
            cm.faceMat45 = 0u;
            cm.meta = (4u << 8u) |
                      (anyEmissive ? (1u << 11u) : 0u) |
                      (hasCutout ? (1u << 12u) : 0u) |
                      (hasTrans ? (1u << 13u) : 0u);
            hostCubeModels_[cid] = cm;
        }
        ++it;
    }
    syncedModelsRev_ = db.blockModelsRevision();
    syncedMaterialsRev_ = db.materialsRevision();
    cubeModelsDirty_ = true;
    subQuadsDirty_ = true;
}

void OpticalBrickWorld::freeSectionEntry(scene::SectionKey key) {
    auto sIt = sectionToSlot_.find(key);
    if (sIt != sectionToSlot_.end()) {
        freeSlots_.push_back(sIt->second);
        sectionToSlot_.erase(sIt);
    }
    uniformSolidSections_.erase(key);

    const uint32_t dIdx = computeDirIndex(key);
    if (dirOccupied_[dIdx] && dirOwnerKey_[dIdx] == key) {
        hostDir_[dIdx] = GpuSecDirEntry{};
        dirOccupied_[dIdx] = 0u;
    }
}

void OpticalBrickWorld::buildLightBvh(const std::vector<geometry::EmissiveLight>& srcLights,
                                      const float* cameraWorldPos) {
    scratchBvhNodes_.clear();
    scratchOrderedLights_.clear();
    if (srcLights.empty()) {
        lightBvhNodeCount_ = 0u;
        orderedLightCount_ = 0u;
        return;
    }

    struct LightRef {
        uint32_t srcIdx;
        float power;
    };
    std::vector<LightRef> refs;
    refs.reserve(std::min<size_t>(srcLights.size(), 512u));
    for (uint32_t i = 0; i < static_cast<uint32_t>(srcLights.size()); ++i) {
        if (srcLights[i].power <= 1e-5f) continue;
        if (cameraWorldPos) {
            const float dx = srcLights[i].position[0] - cameraWorldPos[0];
            const float dy = srcLights[i].position[1] - cameraWorldPos[1];
            const float dz = srcLights[i].position[2] - cameraWorldPos[2];
            if ((dx * dx + dz * dz) > (88.0f * 88.0f) || std::fabs(dy) > 56.0f) {
                continue;
            }
        }
        refs.push_back({i, srcLights[i].power});
    }
    if (refs.empty()) {
        lightBvhNodeCount_ = 0u;
        orderedLightCount_ = 0u;
        return;
    }
    if (refs.size() > kMaxLightBvhLeaves) {
        std::nth_element(refs.begin(),
                         refs.begin() + static_cast<ptrdiff_t>(kMaxLightBvhLeaves),
                         refs.end(),
                         [](const LightRef& a, const LightRef& b) { return a.power > b.power; });
        refs.resize(kMaxLightBvhLeaves);
    }

    scratchBvhNodes_.reserve(refs.size() * 2u);
    scratchOrderedLights_.reserve(refs.size());

    auto buildRec = [&](auto& self, size_t begin, size_t end) -> void {
        const uint32_t nodeIdx = static_cast<uint32_t>(scratchBvhNodes_.size());
        scratchBvhNodes_.push_back(GpuLightBvhNode{});

        if (end - begin == 1u) {
            const auto& L = srcLights[refs[begin].srcIdx];
            const uint32_t leafLightIdx = static_cast<uint32_t>(scratchOrderedLights_.size());
            scratchOrderedLights_.push_back(L);

            const float r = std::max(0.25f, 0.5f * std::sqrt(std::max(L.area, 0.04f)));
            GpuLightBvhNode& dst = scratchBvhNodes_[nodeIdx];
            dst.bmin[0] = L.position[0] - r;
            dst.bmin[1] = L.position[1] - r;
            dst.bmin[2] = L.position[2] - r;
            dst.totalPower = L.power;
            dst.bmax[0] = L.position[0] + r;
            dst.bmax[1] = L.position[1] + r;
            dst.bmax[2] = L.position[2] + r;
            const uint32_t skipIdx = static_cast<uint32_t>(scratchBvhNodes_.size());
            dst.packedMeta = (1u << 31u) | ((skipIdx & 0x7FFFu) << 16u) | (leafLightIdx & 0xFFFFu);
            return;
        }

        float cmin[3] = {1e30f, 1e30f, 1e30f};
        float cmax[3] = {-1e30f, -1e30f, -1e30f};
        float bmin[3] = {1e30f, 1e30f, 1e30f};
        float bmax[3] = {-1e30f, -1e30f, -1e30f};
        float sumP = 0.0f;
        float wPos[3] = {0.0f, 0.0f, 0.0f};
        for (size_t i = begin; i < end; ++i) {
            const auto& L = srcLights[refs[i].srcIdx];
            const float r = std::max(0.25f, 0.5f * std::sqrt(std::max(L.area, 0.04f)));
            for (int a = 0; a < 3; ++a) {
                cmin[a] = std::min(cmin[a], L.position[a]);
                cmax[a] = std::max(cmax[a], L.position[a]);
                bmin[a] = std::min(bmin[a], L.position[a] - r);
                bmax[a] = std::max(bmax[a], L.position[a] + r);
                wPos[a] += L.position[a] * L.power;
            }
            sumP += L.power;
        }
        int splitAxis = 0;
        if ((cmax[1] - cmin[1]) > (cmax[splitAxis] - cmin[splitAxis])) splitAxis = 1;
        if ((cmax[2] - cmin[2]) > (cmax[splitAxis] - cmin[splitAxis])) splitAxis = 2;

        const size_t mid = begin + (end - begin) / 2u;
        std::nth_element(refs.begin() + static_cast<ptrdiff_t>(begin),
                         refs.begin() + static_cast<ptrdiff_t>(mid),
                         refs.begin() + static_cast<ptrdiff_t>(end),
                         [&](const LightRef& a, const LightRef& b) {
                             return srcLights[a.srcIdx].position[splitAxis] <
                                    srcLights[b.srcIdx].position[splitAxis];
                         });

        const uint32_t firstOrderedBefore = static_cast<uint32_t>(scratchOrderedLights_.size());
        self(self, begin, mid);
        self(self, mid, end);
        const uint32_t firstOrderedAfter = static_cast<uint32_t>(scratchOrderedLights_.size());

        // 选择离功率质心最近的叶子作为远场簇代表光源（有界立体角簇评估）
        uint32_t bestRep = firstOrderedBefore;
        if (sumP > 1e-5f && firstOrderedAfter > firstOrderedBefore) {
            const float invP = 1.0f / sumP;
            const float cx = wPos[0] * invP, cy = wPos[1] * invP, cz = wPos[2] * invP;
            float bestScore = 1e30f;
            for (uint32_t li = firstOrderedBefore; li < firstOrderedAfter; ++li) {
                const auto& cand = scratchOrderedLights_[li];
                const float dx = cand.position[0] - cx;
                const float dy = cand.position[1] - cy;
                const float dz = cand.position[2] - cz;
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < bestScore) {
                    bestScore = d2;
                    bestRep = li;
                }
            }
        }

        const uint32_t skipIdx = static_cast<uint32_t>(scratchBvhNodes_.size());
        GpuLightBvhNode& dst = scratchBvhNodes_[nodeIdx];
        dst.bmin[0] = bmin[0]; dst.bmin[1] = bmin[1]; dst.bmin[2] = bmin[2];
        dst.totalPower = sumP;
        dst.bmax[0] = bmax[0]; dst.bmax[1] = bmax[1]; dst.bmax[2] = bmax[2];
        dst.packedMeta = ((skipIdx & 0x7FFFu) << 16u) | (bestRep & 0xFFFFu);
    };

    buildRec(buildRec, 0u, refs.size());
    lightBvhNodeCount_ = static_cast<uint32_t>(scratchBvhNodes_.size());
    orderedLightCount_ = static_cast<uint32_t>(scratchOrderedLights_.size());
}

bool OpticalBrickWorld::recordSync(VkCommandBuffer cmd,
                                   scene::SceneDatabase& db,
                                   const acceleration::AccelerationStructureManager& asMgr,
                                   uint64_t submitSerial,
                                   uint64_t completedSerial,
                                   size_t maxSectionsPerFrame,
                                   OpticalWorldUpdateStats& outStats,
                                   std::string* outError,
                                   const float* cameraWorldPos) {
    outStats = OpticalWorldUpdateStats{};
    if (!device_ || !device_->initialized()) {
        if (outError) *outError = "OpticalBrickWorld 未初始化";
        return false;
    }

    stagingRing_.reclaimCompleted(completedSerial);

    if (db.worldEpoch() != lastWorldEpoch_) {
        resetWorld();
        lastWorldEpoch_ = db.worldEpoch();
        for (const auto& kv : db.sections()) {
            db.requeueBrickDirtySection(kv.first);
        }
    }

    // 1. 提取本帧双向体素编辑事件（用于 ChangePropagation 精确发现远近受影响表面光元）
    const auto rawEdits = db.consumeVoxelEditEvents(kMaxGpuEditEvents);
    activeEditRing_ = (activeEditRing_ + 1u) % kRingSize;
    activeEditCount_ = 0u;
    if (!rawEdits.empty()) {
        std::vector<GpuVoxelEdit> gpuEdits;
        gpuEdits.reserve(rawEdits.size());
        for (const auto& ev : rawEdits) {
            uint32_t flags = 1u;  // bit0 = geometry/albedo changed
            if (isBlockEmissive(ev.oldBlockId, db) || isBlockEmissive(ev.newBlockId, db)) {
                flags |= 2u;      // bit1 = emissive changed
            }
            gpuEdits.push_back(GpuVoxelEdit{ev.bx, ev.by, ev.bz, flags});
        }
        activeEditCount_ = static_cast<uint32_t>(gpuEdits.size());
        device_->uploadToBuffer(editEventBufs_[activeEditRing_],
                                gpuEdits.data(),
                                gpuEdits.size() * sizeof(GpuVoxelEdit));
    }
    outStats.editEventCount = activeEditCount_;

    // 2. 处理卸载区块
    std::vector<uint32_t> touchedDirIndices;
    const auto unloaded = db.consumeBrickUnloadedSections();
    for (const auto& uk : unloaded) {
        const uint32_t dIdx = computeDirIndex(uk);
        const bool wasOwner = (dirOccupied_[dIdx] && dirOwnerKey_[dIdx] == uk);
        freeSectionEntry(uk);
        if (wasOwner) {
            touchedDirIndices.push_back(dIdx);
            ++outStats.sectionsUnloaded;
        }
    }

    // 2.5 先同步方块模型表与子面片表，确保下方打包新增/更新区块时 hostCubeModels_ 元数据 100% 最新！
    syncCubeModelTable(db);

    // 3. 优先消费全部玩家实时交互脏区块（零延迟），再按流式预算平滑消费常规区块（零掉帧）
    auto dirtySecs = db.consumeBrickPrioritySections(32u);
    const size_t priorityCount = dirtySecs.size();
    if (maxSectionsPerFrame == 0u || dirtySecs.size() < maxSectionsPerFrame) {
        const size_t remBudget = (maxSectionsPerFrame == 0u) ? 0u : (maxSectionsPerFrame - dirtySecs.size());
        auto streamSecs = db.consumeBrickDirtySections(remBudget);
        dirtySecs.insert(dirtySecs.end(), streamSecs.begin(), streamSecs.end());
    }
    bool anyStagingCopy = false;

    std::vector<uint16_t> tempVoxels(4096u, 0u);
    for (size_t di = 0; di < dirtySecs.size(); ++di) {
        const scene::SectionKey k = dirtySecs[di];
        const scene::SectionRecord* sec = db.findSection(k);
        if (!sec) continue;

        GpuSectionMaskSlot maskSlot{};
        uint16_t firstCube = 0u;
        bool firstSet = false;
        bool allSameCube = true;
        bool anyCube = false;

        for (uint32_t ly = 0u; ly < 16u; ++ly) {
            const uint32_t my = ly >> 2u;
            const uint32_t fy = ly & 3u;
            for (uint32_t lz = 0u; lz < 16u; ++lz) {
                const uint32_t mz = lz >> 2u;
                const uint32_t fz = lz & 3u;
                const uint32_t rowBase = 16u * lz + 256u * ly;
                for (uint32_t lx = 0u; lx < 16u; ++lx) {
                    const uint32_t vIdx = rowBase + lx;
                    const uint32_t bId = sec->blocks[vIdx];
                    const uint16_t cid = (bId != 0u) ? resolveOrMapCubeModel(bId, db) : 0u;
                    tempVoxels[vIdx] = cid;

                    if (!firstSet) {
                        firstCube = cid;
                        firstSet = true;
                    } else if (cid != firstCube) {
                        allSameCube = false;
                    }

                    if (cid != 0u) {
                        anyCube = true;
                        const uint32_t mIdx = (lx >> 2u) + 4u * mz + 16u * my;
                        const uint32_t fBit = (lx & 3u) + 4u * fz + 16u * fy;
                        const uint64_t bit = (1ull << fBit);
                        maskSlot.fineActive[mIdx] |= bit;

                        const uint32_t meta = hostCubeModels_[cid].meta;
                        if ((meta & 0x3Fu) == 0x3Fu) {
                            maskSlot.fineOpaque[mIdx] |= bit;
                        }
                        if ((meta & (1u << 12u)) != 0u) maskSlot.flags |= 1ull;
                        if ((meta & (1u << 13u)) != 0u) maskSlot.flags |= 2ull;
                        if ((meta & (1u << 11u)) != 0u) {
                            maskSlot.macroEmissive |= (1ull << mIdx);
                        }
                    }
                }
            }
        }

        for (uint32_t m = 0u; m < 64u; ++m) {
            if (maskSlot.fineActive[m] != 0ull) maskSlot.macroActive |= (1ull << m);
            if (maskSlot.fineOpaque[m] != 0ull) maskSlot.macroOpaque |= (1ull << m);
        }

        const uint32_t dIdx = computeDirIndex(k);
        if (dirOccupied_[dIdx] && !(dirOwnerKey_[dIdx] == k)) {
            freeSectionEntry(dirOwnerKey_[dIdx]);
        }

        // 情形 A：无任何标准立方体（全空气或仅含 CustomMesh/Fluid）-> 0 砖块槽占用！
        if (!anyCube) {
            freeSectionEntry(k);
            hostDir_[dIdx] = GpuSecDirEntry{packSecTagAndMode(k, 0u), 0u};
            dirOwnerKey_[dIdx] = k;
            dirOccupied_[dIdx] = 0u;
            touchedDirIndices.push_back(dIdx);
            ++outStats.sectionsUpdated;
            continue;
        }

        // 情形 B：整块 16^3 为同一种不透明实心方块且无自发光（如地下深板岩/石头层）-> 0 砖块槽占用！
        const bool isUniformOpaque =
            allSameCube && firstCube != 0u &&
            ((hostCubeModels_[firstCube].meta & 0x3Fu) == 0x3Fu) &&
            ((hostCubeModels_[firstCube].meta & (1u << 11u)) == 0u);
        if (isUniformOpaque) {
            auto sIt = sectionToSlot_.find(k);
            if (sIt != sectionToSlot_.end()) {
                freeSlots_.push_back(sIt->second);
                sectionToSlot_.erase(sIt);
            }
            uniformSolidSections_[k] = firstCube;
            hostDir_[dIdx] = GpuSecDirEntry{packSecTagAndMode(k, 1u), uint32_t(firstCube)};
            dirOwnerKey_[dIdx] = k;
            dirOccupied_[dIdx] = 1u;
            touchedDirIndices.push_back(dIdx);
            ++outStats.sectionsUpdated;
            continue;
        }

        // 情形 C：活跃混合边界区块 -> 分配或就地复用紧凑砖块槽
        uniformSolidSections_.erase(k);
        uint32_t slotIdx = UINT32_MAX;
        auto existingIt = sectionToSlot_.find(k);
        if (existingIt != sectionToSlot_.end()) {
            slotIdx = existingIt->second;
        } else if (!freeSlots_.empty()) {
            slotIdx = freeSlots_.back();
            freeSlots_.pop_back();
            sectionToSlot_[k] = slotIdx;
        } else {
            // 活跃槽满时安全跳过扩张，保留近景已有槽位
            continue;
        }

        const VkDeviceSize maskOffset = static_cast<VkDeviceSize>(slotIdx) * sizeof(GpuSectionMaskSlot);
        const VkDeviceSize voxOffset = static_cast<VkDeviceSize>(slotIdx) * 4096ull * sizeof(uint16_t);

        if (!stagingRing_.stageAndCopy(
                cmd, secMaskBuf_.handle, maskOffset,
                &maskSlot, sizeof(GpuSectionMaskSlot), submitSerial, 16u) ||
            !stagingRing_.stageAndCopy(
                cmd, secVoxelBuf_.handle, voxOffset,
                tempVoxels.data(), 4096u * sizeof(uint16_t), submitSerial, 16u)) {
            // Staging 环满：安全放回队列留待下一帧
            for (size_t rem = di; rem < dirtySecs.size(); ++rem) {
                db.requeueBrickDirtySection(dirtySecs[rem], rem < priorityCount);
            }
            break;
        }
        anyStagingCopy = true;

        hostDir_[dIdx] = GpuSecDirEntry{packSecTagAndMode(k, 2u), slotIdx};
        dirOwnerKey_[dIdx] = k;
        dirOccupied_[dIdx] = 1u;
        touchedDirIndices.push_back(dIdx);
        ++outStats.sectionsUpdated;
    }

    // 4. 上传光学立方体模型表、轴对齐子面片表与环绕生物群系色彩表
    if (cubeModelsDirty_ && nextCompactCubeId_ > 0u) {
        const uint32_t modelBytes = static_cast<uint32_t>(nextCompactCubeId_) * sizeof(GpuCubeModel);
        if (stagingRing_.stageAndCopy(
                cmd, cubeModelBuf_.handle, 0u,
                hostCubeModels_.data(), modelBytes, submitSerial, 16u)) {
            anyStagingCopy = true;
            cubeModelsDirty_ = false;
        }
    }
    if ((subQuadsDirty_ || uploadedSubQuadCount_ < hostSubQuads_.size()) && !hostSubQuads_.empty()) {
        const uint32_t sqCount = static_cast<uint32_t>(hostSubQuads_.size());
        const uint32_t sqBytes = sqCount * sizeof(GpuSubQuad);
        if (stagingRing_.stageAndCopy(
                cmd, subQuadBuf_.handle, 0u,
                hostSubQuads_.data(), sqBytes, submitSerial, 16u)) {
            anyStagingCopy = true;
            subQuadsDirty_ = false;
            uploadedSubQuadCount_ = sqCount;
        }
    }
    uint32_t bMinRow = 0u, bMaxRow = 0u;
    if (db.consumeBiomeDirtyRange(bMinRow, bMaxRow)) {
        const VkDeviceSize rowBytes = static_cast<VkDeviceSize>(scene::kBiomeGridDim) * sizeof(scene::GpuBiomeCell);
        const VkDeviceSize bOffset = static_cast<VkDeviceSize>(bMinRow) * rowBytes;
        const uint32_t bSize = static_cast<uint32_t>((bMaxRow - bMinRow) * rowBytes);
        const auto& bGrid = db.biomeGrid();
        if (stagingRing_.stageAndCopy(
                cmd, biomeTintBuf_.handle, bOffset,
                bGrid.data() + static_cast<size_t>(bMinRow) * scene::kBiomeGridDim,
                bSize, submitSerial, 16u)) {
            anyStagingCopy = true;
        }
    }

    // 5. 同步环绕式区块目录（初载全量 1 MiB，稳态仅上传变更条目）
    if (fullDirDirty_) {
        if (stagingRing_.stageAndCopy(
                cmd, secDirBuf_.handle, 0u,
                hostDir_.data(), static_cast<uint32_t>(hostDir_.size() * sizeof(GpuSecDirEntry)),
                submitSerial, 16u)) {
            anyStagingCopy = true;
            fullDirDirty_ = false;
        }
    } else if (!touchedDirIndices.empty()) {
        std::sort(touchedDirIndices.begin(), touchedDirIndices.end());
        touchedDirIndices.erase(
            std::unique(touchedDirIndices.begin(), touchedDirIndices.end()),
            touchedDirIndices.end());
        if (touchedDirIndices.size() > 256u) {
            if (stagingRing_.stageAndCopy(
                    cmd, secDirBuf_.handle, 0u,
                    hostDir_.data(), static_cast<uint32_t>(hostDir_.size() * sizeof(GpuSecDirEntry)),
                    submitSerial, 16u)) {
                anyStagingCopy = true;
            }
        } else {
            for (uint32_t dIdx : touchedDirIndices) {
                if (stagingRing_.stageAndCopy(
                        cmd, secDirBuf_.handle, static_cast<VkDeviceSize>(dIdx) * sizeof(GpuSecDirEntry),
                        &hostDir_[dIdx], sizeof(GpuSecDirEntry), submitSerial, 8u)) {
                    anyStagingCopy = true;
                }
            }
        }
    }

    if (anyStagingCopy) {
        stagingRing_.cmdBarrierTransfersToUse(
            cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT);
    }

    // 6. 仅在玩家附近 88m 内局部光源集合或相机 16m 锚点变化时更新有序光源表与版本号（彻底屏蔽 200m 外地下岩浆流式加载引起的每帧重建！）
    bool camLightMoved = false;
    if (cameraWorldPos) {
        const int32_t lx = static_cast<int32_t>(std::floor(cameraWorldPos[0])) >> 4;
        const int32_t ly = static_cast<int32_t>(std::floor(cameraWorldPos[1])) >> 4;
        const int32_t lz = static_cast<int32_t>(std::floor(cameraWorldPos[2])) >> 4;
        if (lx != lightAnchorCell_[0] || ly != lightAnchorCell_[1] || lz != lightAnchorCell_[2]) {
            lightAnchorCell_[0] = lx;
            lightAnchorCell_[1] = ly;
            lightAnchorCell_[2] = lz;
            camLightMoved = true;
        }
    }
    if (uploadedLightsRev_ != asMgr.staticLightsRevision() || camLightMoved) {
        buildLightBvh(asMgr.activeStaticLights(), cameraWorldPos);
        uint64_t h = 1469598103934665603ull ^ uint64_t(orderedLightCount_);
        for (const auto& L : scratchOrderedLights_) {
            uint32_t bx = 0, by = 0, bz = 0, bp = 0;
            std::memcpy(&bx, &L.position[0], 4);
            std::memcpy(&by, &L.position[1], 4);
            std::memcpy(&bz, &L.position[2], 4);
            std::memcpy(&bp, &L.power, 4);
            h ^= uint64_t(bx) ^ (uint64_t(by) << 16) ^ (uint64_t(bz) << 32) ^ (uint64_t(bp) << 21);
            h *= 1099511628211ull;
        }
        uploadedLightsRev_ = asMgr.staticLightsRevision();
        if (h != nearbyLightsHash_) {
            nearbyLightsHash_ = h;
            ++nearbyLightsRev_;
            activeLightRing_ = (activeLightRing_ + 1u) % kRingSize;
            if (lightBvhNodeCount_ > 0u && orderedLightCount_ > 0u) {
                device_->uploadToBuffer(
                    lightNodeBufs_[activeLightRing_],
                    scratchBvhNodes_.data(),
                    static_cast<VkDeviceSize>(lightBvhNodeCount_) * sizeof(GpuLightBvhNode));
                device_->uploadToBuffer(
                    orderedLightBufs_[activeLightRing_],
                    scratchOrderedLights_.data(),
                    static_cast<VkDeviceSize>(orderedLightCount_) * sizeof(geometry::EmissiveLight));
            }
            outStats.lightBvhRebuilt = true;
        }
    }

    outStats.activeBrickSlots = activeBrickSlotCount();
    outStats.uniformSolidSections = static_cast<uint32_t>(uniformSolidSections_.size());
    outStats.lightBvhNodes = lightBvhNodeCount_;
    outStats.lightCount = orderedLightCount_;
    if (submitSerial == 370u) {
        auto dumpSec = [&](int sx, int sy, int sz) {
            scene::SectionKey sk{sx, sy, sz};
            uint32_t di = computeDirIndex(sk);
            const auto* srec = db.findSection(sk);
            diagnostics::logInfo("brick-probe", "sec(%d,%d,%d) inDb=%d dirMode=%u dirSlot=%u occ=%u",
                sx, sy, sz, srec ? 1 : 0, hostDir_[di].tagAndMode >> 30u, hostDir_[di].slotOrModel, dirOccupied_[di]);
        };
        dumpSec(12, 4, 32);
        dumpSec(12, 4, 31);
        dumpSec(12, 4, 30);
        dumpSec(10, 4, 37);
        dumpSec(9, 4, 37);
    }
    return true;
}

}  // namespace mcptracer::optical
