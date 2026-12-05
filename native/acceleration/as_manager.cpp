#include "acceleration/as_manager.h"

#include "diagnostics/diagnostics.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>
#include <unordered_set>

namespace mcptracer::acceleration {

namespace {

VkDeviceSize alignUpSize(VkDeviceSize v, VkDeviceSize a) {
    if (a <= 1u) return v;
    return (v + a - 1u) & ~(a - 1u);
}

// 计算 4x4 刚体/仿射矩阵（行主序 3x4 存储于前 12 float）的逆矩阵及 prev * inv(curr)
void computeCurrToPrev3x4(const float curr[16], const float prev[16],
                           float outRow0[4], float outRow1[4], float outRow2[4]) {
    // 3x3 线性部分求逆（支持旋转、缩放与平移）
    const float a00 = curr[0], a01 = curr[1], a02 = curr[2], tx = curr[3];
    const float a10 = curr[4], a11 = curr[5], a12 = curr[6], ty = curr[7];
    const float a20 = curr[8], a21 = curr[9], a22 = curr[10], tz = curr[11];

    const float c00 =  (a11 * a22 - a12 * a21);
    const float c01 = -(a10 * a22 - a12 * a20);
    const float c02 =  (a10 * a21 - a11 * a20);
    const float det = a00 * c00 + a01 * c01 + a02 * c02;
    if (det > -1e-7f && det < 1e-7f) {
        outRow0[0] = 1; outRow0[1] = 0; outRow0[2] = 0; outRow0[3] = 0;
        outRow1[0] = 0; outRow1[1] = 1; outRow1[2] = 0; outRow1[3] = 0;
        outRow2[0] = 0; outRow2[1] = 0; outRow2[2] = 1; outRow2[3] = 0;
        return;
    }
    const float invDet = 1.0f / det;
    float inv[3][4];
    inv[0][0] = c00 * invDet;
    inv[0][1] = -(a01 * a22 - a02 * a21) * invDet;
    inv[0][2] =  (a01 * a12 - a02 * a11) * invDet;
    inv[1][0] = c01 * invDet;
    inv[1][1] =  (a00 * a22 - a02 * a20) * invDet;
    inv[1][2] = -(a00 * a12 - a02 * a10) * invDet;
    inv[2][0] = c02 * invDet;
    inv[2][1] = -(a00 * a21 - a01 * a20) * invDet;
    inv[2][2] =  (a00 * a11 - a01 * a10) * invDet;
    inv[0][3] = -(inv[0][0] * tx + inv[0][1] * ty + inv[0][2] * tz);
    inv[1][3] = -(inv[1][0] * tx + inv[1][1] * ty + inv[1][2] * tz);
    inv[2][3] = -(inv[2][0] * tx + inv[2][1] * ty + inv[2][2] * tz);

    float* rows[3] = {outRow0, outRow1, outRow2};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            rows[r][c] = prev[r * 4 + 0] * inv[0][c] +
                         prev[r * 4 + 1] * inv[1][c] +
                         prev[r * 4 + 2] * inv[2][c];
        }
        rows[r][3] = prev[r * 4 + 0] * inv[0][3] +
                     prev[r * 4 + 1] * inv[1][3] +
                     prev[r * 4 + 2] * inv[2][3] +
                     prev[r * 4 + 3];
    }
}

uint64_t hashEntities(const scene::SceneDatabase& db) {
    uint64_t h = 1469598103934665603ull ^ db.entities().size();
    for (const auto& kv : db.entities()) {
        const auto& e = kv.second;
        h ^= uint64_t(e.id) | (uint64_t(e.modelId) << 32);
        h *= 1099511628211ull;
        for (int i = 0; i < 12; ++i) {
            uint32_t bitsC = 0, bitsP = 0;
            std::memcpy(&bitsC, &e.currentTransform[i], 4);
            std::memcpy(&bitsP, &e.previousTransform[i], 4);
            h ^= uint64_t(bitsC) ^ (uint64_t(bitsP) << 32);
            h *= 1099511628211ull;
        }
    }
    return h;
}

}  // namespace

AccelerationStructureManager::~AccelerationStructureManager() {
    shutdown();
}

bool AccelerationStructureManager::init(device::RtDevice& device,
                                        resource::GpuTimeline& timeline,
                                        resource::DeferredReclaimQueue& reclaim,
                                        const AsManagerConfig& config,
                                        std::string* outError) {
    shutdown();
    if (!device.initialized() || !timeline.initialized()) {
        if (outError) *outError = "AccelerationStructureManager::init: 设备或 Timeline 未初始化";
        return false;
    }

    // 查询驱动要求的 AS scratch 最小对齐（规范要求 >= minAccelerationStructureScratchOffsetAlignment）
    VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    props2.pNext = &asProps;
    device.inst().GetPhysicalDeviceProperties2(device.physicalDevice(), &props2);
    scratchAlignment_ = std::max(256u, asProps.minAccelerationStructureScratchOffsetAlignment);

    if (!vertexArena_.init(
            device,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            diagnostics::VramCategory::GeometryArena,
            config.vertexArenaPageBytes,
            config.maxArenaPages,
            outError)) {
        return false;
    }

    if (!blasArena_.init(
            device,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
            diagnostics::VramCategory::AccelerationStructure,
            config.blasArenaPageBytes,
            config.maxArenaPages,
            outError)) {
        shutdown();
        return false;
    }

    if (!stagingRing_.init(device, config.stagingRingBytes, outError)) {
        shutdown();
        return false;
    }

    // 全局单一共享复用 Scratch 缓冲（彻底替代每 section 独立 scratch）
    if (!device.createBuffer(
            config.scratchBufferBytes,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::ScratchPool,
            sharedScratch_,
            outError)) {
        shutdown();
        return false;
    }

    device_ = &device;
    timeline_ = &timeline;
    reclaim_ = &reclaim;
    tlasDirty_ = true;
    emissiveLightCount_ = 0;

    // 预置最小有效元数据与灯光缓冲，保证空场景下描述符绑定合法
    InstanceGeoMeta dummyMeta{};
    if (!device.createBuffer(
            sizeof(InstanceGeoMeta),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            tlasRing_[0].instanceMetaBuf,
            outError)) {
        shutdown();
        return false;
    }
    device.uploadToBuffer(tlasRing_[0].instanceMetaBuf, &dummyMeta, sizeof(dummyMeta));

    geometry::EmissiveLight dummyLight{};
    if (!device.createBuffer(
            sizeof(geometry::EmissiveLight),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            tlasRing_[0].emissiveLightBuf,
            outError)) {
        shutdown();
        return false;
    }
    device.uploadToBuffer(tlasRing_[0].emissiveLightBuf, &dummyLight, sizeof(dummyLight));

    // 分配 1.016 MiB 软硬混合 256x128x256 二级软件体素遮挡 Clipmap（常驻 GPU L2 缓存）
    voxelClipmapHost_.assign(sizeof(VoxelClipmapGpu) / sizeof(uint32_t), 0u);
    if (!device.createBuffer(
            sizeof(VoxelClipmapGpu),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure,
            voxelClipmapBuf_,
            outError)) {
        shutdown();
        return false;
    }
    clipOriginSecX_ = INT32_MIN;
    clipOriginSecY_ = INT32_MIN;
    clipOriginSecZ_ = INT32_MIN;
    clipmapValid_ = false;

    // 启动常驻后台多线程网格池（零每帧 OS 线程创建停顿）
    startMeshWorkerPool();

    return true;
}

void AccelerationStructureManager::startMeshWorkerPool() {
    stopMeshWorkerPool();
    const size_t hw = std::max<size_t>(2u, std::thread::hardware_concurrency());
    const size_t workerCount = std::min<size_t>(hw > 1u ? hw - 1u : 1u, 6u);
    meshPoolStop_ = false;
    meshJobEpoch_ = 0;
    meshWorkers_.reserve(workerCount);
    for (size_t i = 0; i < workerCount; ++i) {
        meshWorkers_.emplace_back([this]() {
            uint64_t seenEpoch = 0;
            for (;;) {
                {
                    std::unique_lock<std::mutex> lk(meshPoolMtx_);
                    meshPoolCv_.wait(lk, [&]() {
                        return meshPoolStop_ || meshJobEpoch_ != seenEpoch;
                    });
                    if (meshPoolStop_) return;
                    seenEpoch = meshJobEpoch_;
                }
                const size_t total = meshJobCount_;
                for (;;) {
                    const size_t idx = meshNextIdx_.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= total) break;
                    (*meshJobOk_)[idx] = geometry::buildSectionGeometry(
                                             *meshJobDb_, (*meshJobKeys_)[idx], (*meshJobOut_)[idx],
                                             skipFullCubeTriangles_)
                                             ? 1u
                                             : 0u;
                    if (meshDoneCount_.fetch_add(1u, std::memory_order_release) + 1u == total) {
                        std::lock_guard<std::mutex> lk(meshPoolMtx_);
                        meshPoolDoneCv_.notify_one();
                    }
                }
            }
        });
    }
}

void AccelerationStructureManager::stopMeshWorkerPool() {
    if (meshWorkers_.empty()) return;
    {
        std::lock_guard<std::mutex> lk(meshPoolMtx_);
        meshPoolStop_ = true;
    }
    meshPoolCv_.notify_all();
    for (auto& w : meshWorkers_) {
        if (w.joinable()) w.join();
    }
    meshWorkers_.clear();
    meshPoolStop_ = false;
}

void AccelerationStructureManager::runParallelMeshing(
    const scene::SceneDatabase& db,
    const std::vector<scene::SectionKey>& dirtyKeys,
    std::vector<geometry::SectionMeshResult>& outMeshes,
    std::vector<uint8_t>& outOk) {
    const size_t count = dirtyKeys.size();
    outMeshes.resize(count);
    outOk.assign(count, 0u);
    if (count == 0u) return;
    if (count == 1u || meshWorkers_.empty()) {
        for (size_t i = 0; i < count; ++i) {
            outOk[i] = geometry::buildSectionGeometry(
                           db, dirtyKeys[i], outMeshes[i], skipFullCubeTriangles_)
                           ? 1u
                           : 0u;
        }
        return;
    }
    meshJobDb_ = &db;
    meshJobKeys_ = &dirtyKeys;
    meshJobOut_ = &outMeshes;
    meshJobOk_ = &outOk;
    meshJobCount_ = count;
    meshNextIdx_.store(0u, std::memory_order_relaxed);
    meshDoneCount_.store(0u, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(meshPoolMtx_);
        ++meshJobEpoch_;
    }
    meshPoolCv_.notify_all();

    // 渲染线程同步参与工作窃取，零空闲等待
    for (;;) {
        const size_t idx = meshNextIdx_.fetch_add(1u, std::memory_order_relaxed);
        if (idx >= count) break;
        outOk[idx] = geometry::buildSectionGeometry(
                         db, dirtyKeys[idx], outMeshes[idx], skipFullCubeTriangles_)
                         ? 1u
                         : 0u;
        if (meshDoneCount_.fetch_add(1u, std::memory_order_release) + 1u == count) {
            break;
        }
    }
    if (meshDoneCount_.load(std::memory_order_acquire) < count) {
        std::unique_lock<std::mutex> lk(meshPoolMtx_);
        meshPoolDoneCv_.wait(lk, [&]() {
            return meshDoneCount_.load(std::memory_order_acquire) >= count;
        });
    }
}

void AccelerationStructureManager::updateVoxelClipmap(
    VkCommandBuffer cmd,
    const scene::SceneDatabase& db,
    const float* cameraWorldPos,
    const std::vector<scene::SectionKey>& touchedSections,
    const std::vector<scene::SectionKey>& unloadedSections,
    uint64_t submitSerial,
    bool forceUploadNow) {
    if (voxelClipmapBuf_.handle == VK_NULL_HANDLE || voxelClipmapHost_.size() < sizeof(VoxelClipmapGpu) / 4u) {
        return;
    }
    const float cx = cameraWorldPos ? cameraWorldPos[0] : 8.0f;
    const float cy = cameraWorldPos ? cameraWorldPos[1] : 64.0f;
    const float cz = cameraWorldPos ? cameraWorldPos[2] : 8.0f;
    const int32_t camSecX = scene::floorDiv16(static_cast<int32_t>(std::floor(cx)));
    const int32_t camSecY = scene::floorDiv16(static_cast<int32_t>(std::floor(cy)));
    const int32_t camSecZ = scene::floorDiv16(static_cast<int32_t>(std::floor(cz)));
    const int32_t newOrgX = camSecX - 8;  // 16 sections = 256 blocks
    const int32_t newOrgY = camSecY - 4;  //  8 sections = 128 blocks
    const int32_t newOrgZ = camSecZ - 8;  // 16 sections = 256 blocks

    auto* gpu = reinterpret_cast<VoxelClipmapGpu*>(voxelClipmapHost_.data());
    const bool recentered = (!clipmapValid_) ||
                            (newOrgX != clipOriginSecX_) ||
                            (newOrgY != clipOriginSecY_) ||
                            (newOrgZ != clipOriginSecZ_);

    auto stampSection = [&](const scene::SectionKey& k, const scene::SectionRecord* sec) {
        const int32_t relSx = k.sx - newOrgX;
        const int32_t relSy = k.sy - newOrgY;
        const int32_t relSz = k.sz - newOrgZ;
        if (relSx < 0 || relSx >= 16 || relSy < 0 || relSy >= 8 || relSz < 0 || relSz >= 16) {
            return false;
        }
        const int32_t bx0 = relSx * 16;
        const int32_t by0 = relSy * 16;
        const int32_t bz0 = relSz * 16;
        // 先清空该 section 对应的 16x16x16 fine 位段和 4x4x4 coarse 位段
        const uint32_t fineMask16 = ((bx0 & 16) != 0) ? 0xFFFF0000u : 0x0000FFFFu;
        const uint32_t fineShift = ((bx0 & 16) != 0) ? 16u : 0u;
        const uint32_t wordX = static_cast<uint32_t>(bx0 >> 5);  // 0..7 (8 uint32 per 256 X)

        for (int32_t ly = 0; ly < 16; ++ly) {
            const uint32_t gy = static_cast<uint32_t>(by0 + ly);
            for (int32_t lz = 0; lz < 16; ++lz) {
                const uint32_t gz = static_cast<uint32_t>(bz0 + lz);
                uint32_t bits16 = 0u;
                if (sec) {
                    const size_t rowBase = static_cast<size_t>(16 * lz + 256 * ly);
                    for (int32_t lx = 0; lx < 16; ++lx) {
                        if (db.isSolidOccluderBlock(sec->blocks[rowBase + static_cast<size_t>(lx)])) {
                            bits16 |= (1u << static_cast<uint32_t>(lx));
                        }
                    }
                }
                const uint32_t fineWordIdx = (gy * 256u + gz) * 8u + wordX;
                gpu->fineBits[fineWordIdx] = (gpu->fineBits[fineWordIdx] & ~fineMask16) | (bits16 << fineShift);
            }
        }
        // 更新该 section 覆盖的 4x4x4 粗粒度宏块（每个宏块代表 4x4x4 fine 体素）
        const int32_t cx0 = relSx * 4;
        const int32_t cy0 = relSy * 4;
        const int32_t cz0 = relSz * 4;
        for (int32_t mcy = 0; mcy < 4; ++mcy) {
            const uint32_t cgy = static_cast<uint32_t>(cy0 + mcy);
            for (int32_t mcz = 0; mcz < 4; ++mcz) {
                const uint32_t cgz = static_cast<uint32_t>(cz0 + mcz);
                uint32_t cMask4 = 0u;
                for (int32_t mcx = 0; mcx < 4; ++mcx) {
                    bool anySolid = false;
                    const uint32_t shift4 = fineShift + static_cast<uint32_t>(mcx * 4);
                    const uint32_t mask4 = 0xFu << shift4;
                    for (int32_t dy = 0; dy < 4 && !anySolid; ++dy) {
                        const uint32_t gy = static_cast<uint32_t>(by0 + mcy * 4 + dy);
                        for (int32_t dz = 0; dz < 4; ++dz) {
                            const uint32_t gz = static_cast<uint32_t>(bz0 + mcz * 4 + dz);
                            if ((gpu->fineBits[(gy * 256u + gz) * 8u + wordX] & mask4) != 0u) {
                                anySolid = true;
                                break;
                            }
                        }
                    }
                    if (anySolid) cMask4 |= (1u << static_cast<uint32_t>(mcx));
                }
                const uint32_t cWordX = static_cast<uint32_t>(cx0 >> 5);  // 0..1 (2 uint32 per 64 X)
                const uint32_t cBitShift = static_cast<uint32_t>(cx0 & 31);
                const uint32_t cWordIdx = (cgy * 64u + cgz) * 2u + cWordX;
                gpu->coarseBits[cWordIdx] = (gpu->coarseBits[cWordIdx] & ~(0xFu << cBitShift)) | (cMask4 << cBitShift);
            }
        }
        return true;
    };

    bool dirtyClipmap = false;
    if (recentered) {
        std::memset(gpu->coarseBits, 0, sizeof(gpu->coarseBits));
        std::memset(gpu->fineBits, 0, sizeof(gpu->fineBits));
        gpu->originAndValid[0] = newOrgX * 16;
        gpu->originAndValid[1] = newOrgY * 16;
        gpu->originAndValid[2] = newOrgZ * 16;
        gpu->originAndValid[3] = 1;
        for (const auto& kv : db.sections()) {
            stampSection(kv.first, &kv.second);
        }
        clipOriginSecX_ = newOrgX;
        clipOriginSecY_ = newOrgY;
        clipOriginSecZ_ = newOrgZ;
        clipmapValid_ = true;
        dirtyClipmap = true;
    } else {
        for (const auto& k : unloadedSections) {
            if (stampSection(k, nullptr)) dirtyClipmap = true;
        }
        for (const auto& k : touchedSections) {
            if (stampSection(k, db.findSection(k))) dirtyClipmap = true;
        }
    }

    ++clipmapFrameCounter_;
    if (dirtyClipmap) clipmapPendingUpload_ = true;
    // 重居中或玩家实时编辑/红石变更时本帧立即上传 Clipmap，阴影/AO 零滞后；纯远景流式加载每 16 帧批量上传 1 次！
    if (clipmapPendingUpload_ && (recentered || forceUploadNow || (clipmapFrameCounter_ % 16u == 0u))) {
        if (stagingRing_.stageAndCopy(
                cmd, voxelClipmapBuf_.handle, 0,
                voxelClipmapHost_.data(), sizeof(VoxelClipmapGpu), submitSerial, 16u)) {
            stagingRing_.cmdBarrierTransfersToUse(
                cmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_ACCESS_SHADER_READ_BIT);
            clipmapPendingUpload_ = false;
        }
    }
}

void AccelerationStructureManager::retireSectionGpu(SectionGpuEntry& entry, uint64_t retireSerial) {
    if (entry.blas != VK_NULL_HANDLE) {
        VkAccelerationStructureKHR oldBlas = entry.blas;
        entry.blas = VK_NULL_HANDLE;
        entry.blasAddress = 0;
        device::RtDevice* dev = device_;
        reclaim_->enqueue(retireSerial, [dev, oldBlas]() {
            if (dev && dev->initialized()) {
                dev->vk().DestroyAccelerationStructureKHR(dev->handle(), oldBlas, nullptr);
            }
        });
    }
    if (entry.blasSlot.valid()) {
        blasArena_.freeDeferred(*reclaim_, retireSerial, entry.blasSlot);
    }
    if (entry.vertexSlot.valid()) {
        vertexArena_.freeDeferred(*reclaim_, retireSerial, entry.vertexSlot);
    }
    entry.vertexCount = 0;
    entry.emissives.clear();
}

void AccelerationStructureManager::shutdown() {
    stopMeshWorkerPool();
    if (device_ && device_->initialized()) {
        const auto& vk = device_->vk();
        VkDevice dev = device_->handle();

        for (auto& kv : sectionGpu_) {
            if (kv.second.blas != VK_NULL_HANDLE) {
                vk.DestroyAccelerationStructureKHR(dev, kv.second.blas, nullptr);
            }
            blasArena_.freeImmediate(kv.second.blasSlot);
            vertexArena_.freeImmediate(kv.second.vertexSlot);
        }
        sectionGpu_.clear();

        for (auto& kv : modelBlasCache_) {
            if (kv.second.blas != VK_NULL_HANDLE) {
                vk.DestroyAccelerationStructureKHR(dev, kv.second.blas, nullptr);
            }
            blasArena_.freeImmediate(kv.second.blasSlot);
            vertexArena_.freeImmediate(kv.second.vertexSlot);
        }
        modelBlasCache_.clear();

        for (uint32_t i = 0; i < kTlasRing; ++i) {
            if (tlasRing_[i].tlas != VK_NULL_HANDLE) {
                vk.DestroyAccelerationStructureKHR(dev, tlasRing_[i].tlas, nullptr);
                tlasRing_[i].tlas = VK_NULL_HANDLE;
            }
            device_->destroyBuffer(tlasRing_[i].tlasBacking);
            device_->destroyBuffer(tlasRing_[i].tlasInstancesBuf);
            device_->destroyBuffer(tlasRing_[i].instanceMetaBuf);
            device_->destroyBuffer(tlasRing_[i].emissiveLightBuf);
            tlasRing_[i].tlasCapacityBytes = 0;
            tlasRing_[i].lastSubmitSerial = 0;
        }
        auto destroyDynRing = [&](DynamicSkinnedSlot ring[kTlasRing]) {
            for (uint32_t i = 0; i < kTlasRing; ++i) {
                if (ring[i].blas != VK_NULL_HANDLE) {
                    vk.DestroyAccelerationStructureKHR(dev, ring[i].blas, nullptr);
                    ring[i].blas = VK_NULL_HANDLE;
                }
                device_->destroyBuffer(ring[i].blasBacking);
                device_->destroyBuffer(ring[i].vertexBuf);
                ring[i].blasAddress = 0;
                ring[i].blasCapacityBytes = 0;
                ring[i].vertexCount = 0;
                ring[i].opaqueTriCount = 0;
                ring[i].hasNonOpaque = false;
                ring[i].lastSubmitSerial = 0;
            }
        };
        destroyDynRing(dynSkinnedRing_);
        destroyDynRing(fpViewModelRing_);
        device_->destroyBuffer(sharedScratch_);
        device_->destroyBuffer(voxelClipmapBuf_);
    } else {
        sectionGpu_.clear();
        for (uint32_t i = 0; i < kTlasRing; ++i) {
            tlasRing_[i].tlas = VK_NULL_HANDLE;
            tlasRing_[i].tlasCapacityBytes = 0;
            tlasRing_[i].lastSubmitSerial = 0;
            dynSkinnedRing_[i].blas = VK_NULL_HANDLE;
            dynSkinnedRing_[i].blasCapacityBytes = 0;
            dynSkinnedRing_[i].lastSubmitSerial = 0;
            fpViewModelRing_[i].blas = VK_NULL_HANDLE;
            fpViewModelRing_[i].blasCapacityBytes = 0;
            fpViewModelRing_[i].lastSubmitSerial = 0;
        }
    }
    activeTlasRing_ = 0;
    activeDynSkinnedRing_ = 0;
    hasDynSkinnedBlas_ = false;
    lastDynSkinnedHash_ = 0;
    activeFpViewModelRing_ = 0;
    hasFpViewModelBlas_ = false;
    lastFpViewModelHash_ = 0;
    clipmapPendingUpload_ = false;
    clipmapFrameCounter_ = 0;

    stagingRing_.shutdown();
    blasArena_.shutdown();
    vertexArena_.shutdown();
    device_ = nullptr;
    timeline_ = nullptr;
    reclaim_ = nullptr;
    emissiveLightCount_ = 0;
    tlasDirty_ = true;
    staticTopologyDirty_ = true;
    hasCamAnchor_ = false;
    tlasAnchorCell_[0] = INT32_MIN;
    cachedStaticInstances_.clear();
    cachedStaticMetas_.clear();
    cachedStaticLights_.clear();
    scratchInstances_.clear();
    scratchMetas_.clear();
    voxelClipmapHost_.clear();
    clipOriginSecX_ = INT32_MIN;
    clipOriginSecY_ = INT32_MIN;
    clipOriginSecZ_ = INT32_MIN;
    clipmapValid_ = false;
}

void AccelerationStructureManager::setSkipFullCubeTriangles(bool skip) {
    if (skipFullCubeTriangles_ == skip) return;
    skipFullCubeTriangles_ = skip;
    pendingModeSwitchRebuild_ = true;
}

bool AccelerationStructureManager::recordIncrementalUpdate(VkCommandBuffer cmd,
                                                           scene::SceneDatabase& db,
                                                           uint64_t submitSerial,
                                                           uint64_t lastReadSerial,
                                                           size_t maxDirtySections,
                                                           AsUpdateStats& outStats,
                                                           std::string* outError,
                                                           const float* cameraWorldPos) {
    outStats = AsUpdateStats{};
    if (!device_ || !timeline_ || !reclaim_) {
        if (outError) *outError = "AccelerationStructureManager 未初始化";
        return false;
    }

    // 1. 非阻塞回收所有已完成序号对应的旧 Staging 区间与旧 GPU 槽/BLAS
    const uint64_t completedSerial = timeline_->queryCompletedSerial();
    if (cameraWorldPos) {
        lastCamWorldPos_[0] = cameraWorldPos[0];
        lastCamWorldPos_[1] = cameraWorldPos[1];
        lastCamWorldPos_[2] = cameraWorldPos[2];
        const int32_t ax = static_cast<int32_t>(std::floor(cameraWorldPos[0])) >> 5;
        const int32_t ay = static_cast<int32_t>(std::floor(cameraWorldPos[1])) >> 5;
        const int32_t az = static_cast<int32_t>(std::floor(cameraWorldPos[2])) >> 5;
        if (!hasCamAnchor_ || ax != tlasAnchorCell_[0] || ay != tlasAnchorCell_[1] || az != tlasAnchorCell_[2]) {
            tlasAnchorCell_[0] = ax;
            tlasAnchorCell_[1] = ay;
            tlasAnchorCell_[2] = az;
            hasCamAnchor_ = true;
            if (skipFullCubeTriangles_) {
                staticTopologyDirty_ = true;
                tlasDirty_ = true;
            }
        }
    }
    stagingRing_.reclaimCompleted(completedSerial);
    reclaim_->pollWithCompletedSerial(completedSerial);

    if (pendingModeSwitchRebuild_) {
        pendingModeSwitchRebuild_ = false;
        for (const auto& kv : db.sections()) {
            db.requeueDirtySection(kv.first);
        }
    }

    // 2. 处理被卸载或因 worldEpoch 切换清空的 section（旧 GPU 资源严格绑定 lastReadSerial 延迟回收）
    const auto unloaded = db.consumeUnloadedSections();
    for (const auto& k : unloaded) {
        auto it = sectionGpu_.find(k);
        if (it != sectionGpu_.end()) {
            retireSectionGpu(it->second, lastReadSerial);
            sectionGpu_.erase(it);
            ++outStats.unloadedSections;
            tlasDirty_ = true;
            staticTopologyDirty_ = true;
        }
    }

    // 3. 零延迟高优车道：每帧无条件立刻消费全部玩家放置/挖掘/红石 tick 变更（上限 16/帧，不受流式限流阻塞！），
    //    再按 maxDirtySections 预算平滑消费远景流式加载区块！
    std::vector<scene::SectionKey> dirtyKeys = db.consumePriorityDirtySections(16u);
    const bool hadPriorityEdits = !dirtyKeys.empty();
    if (maxDirtySections != SIZE_MAX) {
        auto streamKeys = db.consumeDirtySections(maxDirtySections);
        dirtyKeys.insert(dirtyKeys.end(), streamKeys.begin(), streamKeys.end());
    }
    std::vector<geometry::SectionMeshResult> builtMeshes;
    std::vector<uint8_t> meshOk;
    if (!dirtyKeys.empty()) {
        runParallelMeshing(db, dirtyKeys, builtMeshes, meshOk);
    }

    // 3.5 仅传统蒙特卡洛路径追踪模式需要更新旧版 256x128x256 Clipmap；
    //     稀疏光学砖块模式（skipFullCubeTriangles_ == true）自带全 32 视距 64-bit 砖块，直接跳过省去 1 MiB 拷贝！
    if (!skipFullCubeTriangles_) {
        updateVoxelClipmap(cmd, db, cameraWorldPos, dirtyKeys, unloaded, submitSerial, hadPriorityEdits);
    }

    struct PendingBlasBuild {
        scene::SectionKey key;
        SectionGpuEntry* entry = nullptr;
        uint32_t geomCount = 1;
        uint32_t triCounts[2] = {0, 0};
        VkDeviceSize scratchNeeded = 0;
        VkAccelerationStructureGeometryKHR geoms[2]{};
        VkAccelerationStructureBuildGeometryInfoKHR bgi{};
    };
    std::vector<PendingBlasBuild> pendingBuilds;
    pendingBuilds.reserve(dirtyKeys.size());

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    bool anyVertexUploaded = false;

    // 单帧顶点上传字节预算上限（留足余量给 TLAS 实例缓冲及多帧在途环形窗口，杜绝 Staging 耗尽故障）
    const uint32_t frameVertexBudget = std::max(2u * 1024u * 1024u, stagingRing_.capacityBytes() / 4u);

    // 显存安全水位检测：在 4 GB 显卡（如 RTX 3050 Laptop）满 32 视距场景下，接近显存预算时优雅暂停加载更远新区块，
    // 但始终保障玩家周围至少 256 个核心 section（绝不因后台其他进程挤压 WDDM 预算导致开局空世界/全天空！）。
    uint64_t memUsageBytes = 0, memBudgetBytes = 0;
    const bool hasMemBudget = device_->queryDeviceLocalMemoryBudget(memUsageBytes, memBudgetBytes) && memBudgetBytes > 0;
    const uint64_t safeVramCap = hasMemBudget ? (memBudgetBytes * 90ull) / 100ull : UINT64_MAX;
    bool vramCapReached = hasMemBudget && (sectionGpu_.size() >= 256u) && (memUsageBytes >= safeVramCap);

    for (size_t di = 0; di < dirtyKeys.size(); ++di) {
        const auto& k = dirtyKeys[di];
        if (!meshOk[di]) {
            continue;
        }
        geometry::SectionMeshResult& mesh = builtMeshes[di];

        if (mesh.vertices.empty()) {
            ++outStats.dirtyMeshed;
            auto it = sectionGpu_.find(k);
            if (mesh.emissives.empty()) {
                if (it != sectionGpu_.end()) {
                    retireSectionGpu(it->second, lastReadSerial);
                    sectionGpu_.erase(it);
                    tlasDirty_ = true;
                    staticTopologyDirty_ = true;
                }
            } else {
                // 微 BLAS 模式下纯发光立方体区块无三角形，但需保留其精确自发光面光源列表！
                auto& e = sectionGpu_[k];
                if (e.blas != VK_NULL_HANDLE || e.vertexSlot.valid() || e.blasSlot.valid()) {
                    retireSectionGpu(e, lastReadSerial);
                }
                e.emissives = std::move(mesh.emissives);
                tlasDirty_ = true;
                staticTopologyDirty_ = true;
            }
            continue;
        }

        const bool isExistingSection = (sectionGpu_.find(k) != sectionGpu_.end());
        if (vramCapReached && !isExistingSection) {
            continue;  // 显存达安全水位：保留已有区域与方块编辑更新，不再扩张更远区块
        }

        const uint32_t vertCount = static_cast<uint32_t>(mesh.vertices.size());
        const uint32_t triCount = vertCount / 3u;
        const uint32_t vbBytes = static_cast<uint32_t>(mesh.vertices.size() * sizeof(geometry::RtVertex));

        // 达到本帧上传预算（且本帧至少已处理过 1 个 section）时触发平滑背压，放回脏队列留待下帧
        if (outStats.uploadedVertexBytes > 0u &&
            outStats.uploadedVertexBytes + vbBytes > frameVertexBudget) {
            for (size_t rem = di; rem < dirtyKeys.size(); ++rem) {
                db.requeueDirtySection(dirtyKeys[rem]);
            }
            break;
        }

        // 先尝试分配顶点槽并写入环形 Staging；若显存页满或环形剩余空间不足，优雅降压而非触发 FAULTED
        resource::StableSlotHandle newVertexSlot{};
        std::string arenaErr;
        if (!vertexArena_.allocate(vbBytes, 16u, newVertexSlot, &arenaErr)) {
            vramCapReached = true;
            diagnostics::logWarn("acceleration", "顶点分页 Arena 触达显存水位上限，暂停扩张更远区块: %s", arenaErr.c_str());
            continue;
        }
        if (!stagingRing_.stageAndCopy(
                cmd, newVertexSlot.buffer, newVertexSlot.offsetBytes,
                mesh.vertices.data(), vbBytes, submitSerial, 16u)) {
            vertexArena_.freeImmediate(newVertexSlot);
            for (size_t rem = di; rem < dirtyKeys.size(); ++rem) {
                db.requeueDirtySection(dirtyKeys[rem]);
            }
            break;
        }

        ++outStats.dirtyMeshed;
        auto& entry = sectionGpu_[k];
        // 仅在新槽上传确认成功后才将旧版本槽位与旧 BLAS 绑定 lastReadSerial 延迟回收
        if (entry.blas != VK_NULL_HANDLE || entry.vertexSlot.valid() || entry.blasSlot.valid()) {
            retireSectionGpu(entry, lastReadSerial);
            tlasDirty_ = true;
        }
        entry.vertexSlot = newVertexSlot;
        anyVertexUploaded = true;
        outStats.uploadedVertexBytes += vbBytes;

        entry.vertexCount = vertCount;
        entry.opaqueTriCount = mesh.opaqueTriCount;
        entry.hasNonOpaque = mesh.hasNonOpaque;
        entry.hasFluid = (mesh.fluidQuads > 0u);
        entry.emissives = std::move(mesh.emissives);

        // 查询本 section BLAS 尺寸：不透明与非不透明（cutout/透射）分拆为独立几何，
        // 使全部不透明地形享有 VK_GEOMETRY_OPAQUE_BIT_KHR 硬件 RT Core 快路径，零 any-hit 停顿！
        PendingBlasBuild pb{};
        pb.key = k;
        pb.entry = &entry;
        const uint32_t opaqueTris = std::min(mesh.opaqueTriCount, triCount);
        const uint32_t nonOpaqueTris = triCount - opaqueTris;

        auto fillTriGeom = [&](VkAccelerationStructureGeometryKHR& g,
                               VkDeviceAddress addr,
                               uint32_t subVertCount,
                               VkGeometryFlagsKHR flags) {
            VkAccelerationStructureGeometryTrianglesDataKHR tri{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
            tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            tri.vertexData.deviceAddress = addr;
            tri.vertexStride = sizeof(geometry::RtVertex);
            tri.maxVertex = subVertCount - 1u;  // 规范：最高顶点索引
            tri.indexType = VK_INDEX_TYPE_NONE_KHR;

            g = VkAccelerationStructureGeometryKHR{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            g.flags = flags;
            g.geometry.triangles = tri;
        };

        if (opaqueTris > 0u && nonOpaqueTris > 0u) {
            pb.geomCount = 2u;
            pb.triCounts[0] = opaqueTris;
            pb.triCounts[1] = nonOpaqueTris;
            fillTriGeom(pb.geoms[0], entry.vertexSlot.deviceAddress,
                        opaqueTris * 3u, VK_GEOMETRY_OPAQUE_BIT_KHR);
            const VkDeviceAddress nonOpAddr =
                entry.vertexSlot.deviceAddress +
                static_cast<VkDeviceSize>(opaqueTris) * 3ull * sizeof(geometry::RtVertex);
            fillTriGeom(pb.geoms[1], nonOpAddr, nonOpaqueTris * 3u, 0u);
        } else if (opaqueTris > 0u) {
            pb.geomCount = 1u;
            pb.triCounts[0] = opaqueTris;
            fillTriGeom(pb.geoms[0], entry.vertexSlot.deviceAddress,
                        opaqueTris * 3u, VK_GEOMETRY_OPAQUE_BIT_KHR);
        } else {
            pb.geomCount = 1u;
            pb.triCounts[0] = nonOpaqueTris;
            fillTriGeom(pb.geoms[0], entry.vertexSlot.deviceAddress,
                        nonOpaqueTris * 3u, 0u);
        }

        pb.bgi = VkAccelerationStructureBuildGeometryInfoKHR{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        pb.bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        pb.bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        pb.bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        pb.bgi.geometryCount = pb.geomCount;
        pb.bgi.pGeometries = pb.geoms;

        VkAccelerationStructureBuildSizesInfoKHR sizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vk.GetAccelerationStructureBuildSizesKHR(
            dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &pb.bgi, pb.triCounts, &sizes);

        if (sizes.buildScratchSize > sharedScratch_.size) {
            if (outError) *outError = "单个 section BLAS scratch 超过共享 Scratch 缓冲容量";
            return false;
        }
        pb.scratchNeeded = sizes.buildScratchSize;

        // Vulkan 规范 VUID-VkAccelerationStructureCreateInfoKHR-offset-03734 要求 256 字节对齐
        std::string blasErr;
        if (!blasArena_.allocate(
                static_cast<uint32_t>(sizes.accelerationStructureSize),
                256u,
                entry.blasSlot,
                &blasErr)) {
            // 显存页满：撤销本 section 顶点槽，保持已有场景正常运行不进 FAULTED
            vertexArena_.freeImmediate(entry.vertexSlot);
            entry.vertexSlot = resource::StableSlotHandle{};
            entry.vertexCount = 0;
            sectionGpu_.erase(k);
            vramCapReached = true;
            diagnostics::logWarn("acceleration", "BLAS 分页 Arena 触达显存水位上限，暂停扩张更远区块: %s", blasErr.c_str());
            continue;
        }

        VkAccelerationStructureCreateInfoKHR asci{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        asci.buffer = entry.blasSlot.buffer;
        asci.offset = entry.blasSlot.offsetBytes;
        asci.size = sizes.accelerationStructureSize;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (vk.CreateAccelerationStructureKHR(dev, &asci, nullptr, &entry.blas) != VK_SUCCESS) {
            if (outError) *outError = "创建 section BLAS 失败";
            return false;
        }

        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        addrInfo.accelerationStructure = entry.blas;
        entry.blasAddress = vk.GetAccelerationStructureDeviceAddressKHR(dev, &addrInfo);

        pendingBuilds.push_back(pb);
        tlasDirty_ = true;
        staticTopologyDirty_ = true;
    }

    // 4. 在 BLAS 构建之前插入 TRANSFER_WRITE -> AS_BUILD_READ 屏障
    if (anyVertexUploaded) {
        stagingRing_.cmdBarrierTransfersToUse(
            cmd,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);
    }

    // 5. 使用单一共享 Scratch 缓冲切片并发/分波录制全部脏 BLAS 构建
    if (!pendingBuilds.empty()) {
        const VkDeviceAddress scratchBase = device_->bufferDeviceAddress(sharedScratch_);
        VkDeviceSize scratchCursor = 0;

        for (auto& pb : pendingBuilds) {
            const VkDeviceSize alignedOff = alignUpSize(scratchCursor, scratchAlignment_);
            if (alignedOff + pb.scratchNeeded > sharedScratch_.size) {
                // 本波用满共享 Scratch：插入 AS_WRITE -> AS_WRITE 屏障后从偏移 0 复用
                VkMemoryBarrier bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                bar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
                bar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                                    VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
                vk.CmdPipelineBarrier(cmd,
                                      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                      VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                      0, 1, &bar, 0, nullptr, 0, nullptr);
                scratchCursor = 0;
            }
            const VkDeviceSize useOff = alignUpSize(scratchCursor, scratchAlignment_);
            scratchCursor = useOff + pb.scratchNeeded;

            pb.bgi.pGeometries = pb.geoms;
            pb.bgi.dstAccelerationStructure = pb.entry->blas;
            pb.bgi.scratchData.deviceAddress = scratchBase + useOff;

            VkAccelerationStructureBuildRangeInfoKHR ranges[2]{};
            ranges[0].primitiveCount = pb.triCounts[0];
            ranges[1].primitiveCount = pb.triCounts[1];
            const VkAccelerationStructureBuildRangeInfoKHR* pRange = ranges;
            vk.CmdBuildAccelerationStructuresKHR(cmd, 1, &pb.bgi, &pRange);
            ++outStats.blasBuilt;
        }

        // BLAS 写 -> TLAS 构建读 + Scratch 复用屏障
        VkMemoryBarrier blasToTlas{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        blasToTlas.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        blasToTlas.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                                   VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              0, 1, &blasToTlas, 0, nullptr, 0, nullptr);
    }

    // 5.5 为静态可复用实体模型缓存 BLAS，并将全部活跃动态骨骼实体合并至单一常驻 3 槽环形 BLAS（0 每帧创建开销！）
    if (!ensureEntityModelBlases(cmd, db, submitSerial, lastReadSerial, outError)) {
        return false;
    }
    if (!rebuildDynamicSkinnedBlas(cmd, db, submitSerial, lastReadSerial, outError)) {
        return false;
    }
    const uint64_t entHash = hashEntities(db);
    if (entHash != lastEntityHash_) {
        lastEntityHash_ = entHash;
        tlasDirty_ = true;
    }

    const uint32_t totalNonEmpty = static_cast<uint32_t>(sectionGpu_.size());
    outStats.blasKept = (totalNonEmpty > outStats.blasBuilt) ? (totalNonEmpty - outStats.blasBuilt) : 0u;

    // 6. 仅当场景拓扑/集合或实体变换变化或尚未构建 TLAS 时重建 TLAS、实例元数据表与自发光灯光表
    if (tlasDirty_ || tlasRing_[activeTlasRing_].tlas == VK_NULL_HANDLE) {
        if (!rebuildTlasInCmd(cmd, db, submitSerial, lastReadSerial, outStats, outError)) {
            return false;
        }
        tlasDirty_ = false;
    } else {
        outStats.activeInstances = totalNonEmpty + static_cast<uint32_t>(db.entities().size());
        outStats.emissiveLights = emissiveLightCount_;
    }

    return true;
}

bool AccelerationStructureManager::ensureEntityModelBlases(VkCommandBuffer cmd,
                                                           const scene::SceneDatabase& db,
                                                           uint64_t submitSerial,
                                                           uint64_t lastReadSerial,
                                                           std::string* outError) {
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    bool builtAny = false;

    // 收集本帧活跃动态实体引用的 modelId，自动回收已离场/超出视距的动态骨骼模型（modelId >= 0x70000000）防显存泄漏
    std::unordered_set<uint32_t> activeModelIds;
    activeModelIds.reserve(db.entities().size() + 1u);
    for (const auto& kv : db.entities()) {
        activeModelIds.insert(kv.second.modelId);
    }
    for (auto it = modelBlasCache_.begin(); it != modelBlasCache_.end(); ) {
        if (it->first >= 0x70000000u && activeModelIds.find(it->first) == activeModelIds.end()) {
            retireSectionGpu(it->second, lastReadSerial);
            it = modelBlasCache_.erase(it);
            builtAny = true;
        } else {
            ++it;
        }
    }

    if (db.entities().empty()) {
        if (builtAny) tlasDirty_ = true;
        return true;
    }

    std::unordered_set<uint32_t> processedModels;
    processedModels.reserve(db.entities().size());
    for (const auto& kv : db.entities()) {
        const uint32_t modelId = kv.second.modelId;
        if (modelId >= 0x70000000u) continue;  // 动态骨骼实体由 rebuildDynamicSkinnedBlas 统一合并构建
        if (!processedModels.insert(modelId).second) continue;

        const scene::BlockModelDef* def = db.findBlockModel(modelId);
        if (!def || def->customTriangles.empty()) continue;

        auto cacheIt = modelBlasCache_.find(modelId);
        if (cacheIt != modelBlasCache_.end() && cacheIt->second.cachedModelRevision == def->revision) {
            continue;
        }

        // 将实体三角形分为不透明（geom 0，硬件 OPAQUE 快路径）与镂空/透明（geom 1，支持玩家外层皮肤帽子/夹克/羊毛镂空）
        std::vector<geometry::RtVertex> opaqueVerts;
        std::vector<geometry::RtVertex> nonOpaqueVerts;
        opaqueVerts.reserve(def->customTriangles.size() * 3u);
        for (const auto& tri : def->customTriangles) {
            const uint32_t matId =
                (kv.second.materialOverrideId != 0u) ? kv.second.materialOverrideId : tri.materialId;
            const auto& mat = db.getMaterial(matId);
            const bool isOpaque = (mat.alphaMode == static_cast<uint32_t>(scene::AlphaMode::Opaque));
            auto& dst = isOpaque ? opaqueVerts : nonOpaqueVerts;
            auto makeV = [&](const float p[3], const float uv[2]) {
                geometry::RtVertex v{};
                v.pos[0] = p[0]; v.pos[1] = p[1]; v.pos[2] = p[2];
                v.materialId = matId;
                v.normal[0] = tri.normal[0]; v.normal[1] = tri.normal[1]; v.normal[2] = tri.normal[2];
                v.uv[0] = uv[0]; v.uv[1] = uv[1];
                v.tintRgba = tri.tintRgba;
                return v;
            };
            dst.push_back(makeV(tri.p0, tri.uv0));
            dst.push_back(makeV(tri.p1, tri.uv1));
            dst.push_back(makeV(tri.p2, tri.uv2));
        }

        const uint32_t opaqueTriCount = static_cast<uint32_t>(opaqueVerts.size() / 3u);
        const uint32_t nonOpaqueTriCount = static_cast<uint32_t>(nonOpaqueVerts.size() / 3u);
        std::vector<geometry::RtVertex> verts;
        verts.reserve(opaqueVerts.size() + nonOpaqueVerts.size());
        verts.insert(verts.end(), opaqueVerts.begin(), opaqueVerts.end());
        verts.insert(verts.end(), nonOpaqueVerts.begin(), nonOpaqueVerts.end());
        if (verts.empty()) continue;

        SectionGpuEntry entry{};
        const uint32_t vertCount = static_cast<uint32_t>(verts.size());
        const uint32_t vbBytes = static_cast<uint32_t>(verts.size() * sizeof(geometry::RtVertex));
        if (!vertexArena_.allocate(vbBytes, 16u, entry.vertexSlot, outError)) return false;
        if (!stagingRing_.stageAndCopy(cmd, entry.vertexSlot.buffer, entry.vertexSlot.offsetBytes,
                                       verts.data(), vbBytes, submitSerial, 16u)) {
            vertexArena_.freeImmediate(entry.vertexSlot);
            // Staging 满时延后下帧更新动态骨骼，不触发致命故障
            continue;
        }
        stagingRing_.cmdBarrierTransfersToUse(
            cmd,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

        VkAccelerationStructureGeometryKHR geoms[2]{};
        uint32_t triCounts[2]{0u, 0u};
        uint32_t geomCount = 0u;
        if (opaqueTriCount > 0u) {
            VkAccelerationStructureGeometryTrianglesDataKHR td{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
            td.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            td.vertexData.deviceAddress = entry.vertexSlot.deviceAddress;
            td.vertexStride = sizeof(geometry::RtVertex);
            td.maxVertex = opaqueTriCount * 3u - 1u;
            td.indexType = VK_INDEX_TYPE_NONE_KHR;
            geoms[geomCount].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            geoms[geomCount].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geoms[geomCount].flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            geoms[geomCount].geometry.triangles = td;
            triCounts[geomCount] = opaqueTriCount;
            ++geomCount;
        }
        if (nonOpaqueTriCount > 0u) {
            VkAccelerationStructureGeometryTrianglesDataKHR td{
                VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
            td.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            td.vertexData.deviceAddress =
                entry.vertexSlot.deviceAddress + VkDeviceAddress(opaqueTriCount * 3u) * sizeof(geometry::RtVertex);
            td.vertexStride = sizeof(geometry::RtVertex);
            td.maxVertex = nonOpaqueTriCount * 3u - 1u;
            td.indexType = VK_INDEX_TYPE_NONE_KHR;
            geoms[geomCount].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            geoms[geomCount].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geoms[geomCount].flags = 0u;  // 触发 any-hit 精确皮肤外层/羊毛 Alpha Cutout
            geoms[geomCount].geometry.triangles = td;
            triCounts[geomCount] = nonOpaqueTriCount;
            ++geomCount;
        }

        const bool isDynamicSkinned = (modelId >= 0x70000000u);
        VkAccelerationStructureBuildGeometryInfoKHR bgi{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
        bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        bgi.flags = isDynamicSkinned
            ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR
            : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        bgi.geometryCount = geomCount;
        bgi.pGeometries = geoms;

        VkAccelerationStructureBuildSizesInfoKHR sizes{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        vk.GetAccelerationStructureBuildSizesKHR(
            dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, triCounts, &sizes);
        if (sizes.buildScratchSize > sharedScratch_.size) {
            vertexArena_.freeImmediate(entry.vertexSlot);
            if (outError) *outError = "实体模型 BLAS scratch 超出共享缓冲容量";
            return false;
        }
        if (!blasArena_.allocate(static_cast<uint32_t>(sizes.accelerationStructureSize),
                                 256u, entry.blasSlot, outError)) {
            vertexArena_.freeImmediate(entry.vertexSlot);
            return false;
        }

        VkAccelerationStructureCreateInfoKHR asci{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        asci.buffer = entry.blasSlot.buffer;
        asci.offset = entry.blasSlot.offsetBytes;
        asci.size = sizes.accelerationStructureSize;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (vk.CreateAccelerationStructureKHR(dev, &asci, nullptr, &entry.blas) != VK_SUCCESS) {
            blasArena_.freeImmediate(entry.blasSlot);
            vertexArena_.freeImmediate(entry.vertexSlot);
            if (outError) *outError = "创建实体模型 BLAS 失败";
            return false;
        }
        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        addrInfo.accelerationStructure = entry.blas;
        entry.blasAddress = vk.GetAccelerationStructureDeviceAddressKHR(dev, &addrInfo);
        entry.vertexCount = vertCount;
        entry.opaqueTriCount = opaqueTriCount;
        entry.hasNonOpaque = (nonOpaqueTriCount > 0u);
        entry.cachedModelRevision = def->revision;

        bgi.dstAccelerationStructure = entry.blas;
        bgi.scratchData.deviceAddress = device_->bufferDeviceAddress(sharedScratch_);
        VkAccelerationStructureBuildRangeInfoKHR ranges[2]{};
        ranges[0].primitiveCount = triCounts[0];
        ranges[1].primitiveCount = triCounts[1];
        const VkAccelerationStructureBuildRangeInfoKHR* pRanges = ranges;
        vk.CmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pRanges);

        VkMemoryBarrier bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        bar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        bar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        vk.CmdPipelineBarrier(cmd,
                              VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                              0, 1, &bar, 0, nullptr, 0, nullptr);

        // 安全延迟回收旧版骨骼 BLAS 后替换为新版
        if (cacheIt != modelBlasCache_.end()) {
            retireSectionGpu(cacheIt->second, lastReadSerial);
            cacheIt->second = std::move(entry);
        } else {
            modelBlasCache_.emplace(modelId, std::move(entry));
        }
        builtAny = true;
    }
    if (builtAny) tlasDirty_ = true;
    return true;
}

bool AccelerationStructureManager::rebuildDynamicSkinnedBlas(VkCommandBuffer cmd,
                                                             const scene::SceneDatabase& db,
                                                             uint64_t submitSerial,
                                                             uint64_t lastReadSerial,
                                                             std::string* outError) {
    const uint64_t prevDynHash = lastDynSkinnedHash_;
    const uint64_t prevFpHash = lastFpViewModelHash_;
    if (!rebuildSingleDynamicBlas(cmd, db, false, dynSkinnedRing_, activeDynSkinnedRing_,
                                  hasDynSkinnedBlas_, lastDynSkinnedHash_,
                                  submitSerial, lastReadSerial, outError)) {
        return false;
    }
    if (!rebuildSingleDynamicBlas(cmd, db, true, fpViewModelRing_, activeFpViewModelRing_,
                                  hasFpViewModelBlas_, lastFpViewModelHash_,
                                  submitSerial, lastReadSerial, outError)) {
        return false;
    }
    if ((hasDynSkinnedBlas_ && lastDynSkinnedHash_ != prevDynHash) ||
        (hasFpViewModelBlas_ && lastFpViewModelHash_ != prevFpHash)) {
        VkMemoryBarrier bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        bar.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        bar.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        device_->vk().CmdPipelineBarrier(cmd,
                                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                                         0, 1, &bar, 0, nullptr, 0, nullptr);
    }
    return true;
}

bool AccelerationStructureManager::rebuildSingleDynamicBlas(VkCommandBuffer cmd,
                                                            const scene::SceneDatabase& db,
                                                            bool onlyViewModel,
                                                            DynamicSkinnedSlot ringSlots[kTlasRing],
                                                            uint32_t& activeRing,
                                                            bool& hasBlas,
                                                            uint64_t& lastHash,
                                                            uint64_t submitSerial,
                                                            uint64_t lastReadSerial,
                                                            std::string* outError) {
    constexpr uint32_t kFirstPersonViewModelId = 0x7FFFFF01u;
    uint64_t dynHash = 1469598103934665603ull;
    std::vector<geometry::RtVertex> opaqueVerts;
    std::vector<geometry::RtVertex> nonOpaqueVerts;
    opaqueVerts.reserve(onlyViewModel ? 512u : 4096u);
    nonOpaqueVerts.reserve(onlyViewModel ? 512u : 2048u);

    for (const auto& kv : db.entities()) {
        const scene::EntityRecord& ent = kv.second;
        if (ent.modelId < 0x70000000u) continue;
        const bool isVm = (ent.modelId == kFirstPersonViewModelId);
        if (isVm != onlyViewModel) continue;
        const scene::BlockModelDef* def = db.findBlockModel(ent.modelId);
        if (!def || def->customTriangles.empty()) continue;

        dynHash ^= uint64_t(ent.modelId) ^ (def->revision * 2654435761ull);
        dynHash *= 1099511628211ull;
        const float* m = ent.currentTransform;
        for (int i = 0; i < 12; ++i) {
            uint32_t bits = 0;
            std::memcpy(&bits, &m[i], 4);
            dynHash ^= bits;
            dynHash *= 1099511628211ull;
        }

        for (const auto& tri : def->customTriangles) {
            const uint32_t matId =
                (ent.materialOverrideId != 0u) ? ent.materialOverrideId : tri.materialId;
            const auto& mat = db.getMaterial(matId);
            const bool isOpaque = (mat.alphaMode == static_cast<uint32_t>(scene::AlphaMode::Opaque));
            auto& dst = isOpaque ? opaqueVerts : nonOpaqueVerts;

            float wn[3] = {
                m[0] * tri.normal[0] + m[1] * tri.normal[1] + m[2] * tri.normal[2],
                m[4] * tri.normal[0] + m[5] * tri.normal[1] + m[6] * tri.normal[2],
                m[8] * tri.normal[0] + m[9] * tri.normal[1] + m[10] * tri.normal[2],
            };
            auto makeWorldV = [&](const float p[3], const float uv[2]) {
                geometry::RtVertex v{};
                v.pos[0] = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
                v.pos[1] = m[4] * p[0] + m[5] * p[1] + m[6] * p[2] + m[7];
                v.pos[2] = m[8] * p[0] + m[9] * p[1] + m[10] * p[2] + m[11];
                v.materialId = matId;
                v.normal[0] = wn[0]; v.normal[1] = wn[1]; v.normal[2] = wn[2];
                v.uv[0] = uv[0]; v.uv[1] = uv[1];
                v.tintRgba = tri.tintRgba;
                return v;
            };
            dst.push_back(makeWorldV(tri.p0, tri.uv0));
            dst.push_back(makeWorldV(tri.p1, tri.uv1));
            dst.push_back(makeWorldV(tri.p2, tri.uv2));
        }
    }

    const uint32_t opaqueTriCount = static_cast<uint32_t>(opaqueVerts.size() / 3u);
    const uint32_t nonOpaqueTriCount = static_cast<uint32_t>(nonOpaqueVerts.size() / 3u);
    const uint32_t totalVerts = static_cast<uint32_t>(opaqueVerts.size() + nonOpaqueVerts.size());

    if (totalVerts == 0u) {
        if (hasBlas) {
            hasBlas = false;
            lastHash = 0;
            tlasDirty_ = true;
        }
        return true;
    }
    if (hasBlas && dynHash == lastHash) {
        return true;
    }

    std::vector<geometry::RtVertex> verts;
    verts.reserve(totalVerts);
    verts.insert(verts.end(), opaqueVerts.begin(), opaqueVerts.end());
    verts.insert(verts.end(), nonOpaqueVerts.begin(), nonOpaqueVerts.end());

    const uint32_t nextRing = (activeRing + 1u) % kTlasRing;
    DynamicSkinnedSlot& slot = ringSlots[nextRing];
    const uint64_t retireSerial = std::max(lastReadSerial, slot.lastSubmitSerial);

    const VkDeviceSize vbBytes = static_cast<VkDeviceSize>(verts.size()) * sizeof(geometry::RtVertex);
    if (slot.vertexBuf.handle == VK_NULL_HANDLE || slot.vertexBuf.size < vbBytes) {
        if (slot.vertexBuf.handle != VK_NULL_HANDLE) {
            device::GpuBuffer oldBuf = slot.vertexBuf;
            slot.vertexBuf = device::GpuBuffer{};
            device::RtDevice* d = device_;
            reclaim_->enqueue(retireSerial, [d, oldBuf]() mutable {
                if (d && d->initialized()) d->destroyBuffer(oldBuf);
            });
        }
        const VkDeviceSize allocBytes = std::max<VkDeviceSize>(vbBytes * 2ull, 256ull * 1024ull);
        if (!device_->createBuffer(
                allocBytes,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                diagnostics::VramCategory::GeometryArena,
                slot.vertexBuf,
                outError)) {
            return false;
        }
    }

    if (!stagingRing_.stageAndCopy(
            cmd, slot.vertexBuf.handle, 0, verts.data(),
            static_cast<uint32_t>(vbBytes), submitSerial, 16u)) {
        return true;  // Staging 满时跳过本帧骨骼更新，保留上一帧状态不故障
    }
    stagingRing_.cmdBarrierTransfersToUse(
        cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    const VkDeviceAddress vbAddr = device_->bufferDeviceAddress(slot.vertexBuf);
    VkAccelerationStructureGeometryKHR geoms[2]{};
    uint32_t triCounts[2]{0u, 0u};
    uint32_t geomCount = 0u;
    if (opaqueTriCount > 0u) {
        VkAccelerationStructureGeometryTrianglesDataKHR td{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        td.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        td.vertexData.deviceAddress = vbAddr;
        td.vertexStride = sizeof(geometry::RtVertex);
        td.maxVertex = opaqueTriCount * 3u - 1u;
        td.indexType = VK_INDEX_TYPE_NONE_KHR;
        geoms[geomCount].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        geoms[geomCount].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geoms[geomCount].flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        geoms[geomCount].geometry.triangles = td;
        triCounts[geomCount] = opaqueTriCount;
        ++geomCount;
    }
    if (nonOpaqueTriCount > 0u) {
        VkAccelerationStructureGeometryTrianglesDataKHR td{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
        td.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        td.vertexData.deviceAddress =
            vbAddr + VkDeviceAddress(opaqueTriCount * 3u) * sizeof(geometry::RtVertex);
        td.vertexStride = sizeof(geometry::RtVertex);
        td.maxVertex = nonOpaqueTriCount * 3u - 1u;
        td.indexType = VK_INDEX_TYPE_NONE_KHR;
        geoms[geomCount].sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        geoms[geomCount].geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        geoms[geomCount].flags = 0u;
        geoms[geomCount].geometry.triangles = td;
        triCounts[geomCount] = nonOpaqueTriCount;
        ++geomCount;
    }

    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();
    VkAccelerationStructureBuildGeometryInfoKHR bgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bgi.geometryCount = geomCount;
    bgi.pGeometries = geoms;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk.GetAccelerationStructureBuildSizesKHR(
        dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi, triCounts, &sizes);
    const VkDeviceSize scratchOff = onlyViewModel ? alignUpSize(sharedScratch_.size / 2u, scratchAlignment_) : 0u;
    if (sizes.buildScratchSize > (sharedScratch_.size - scratchOff)) {
        return true;
    }

    if (slot.blas == VK_NULL_HANDLE || slot.blasCapacityBytes < sizes.accelerationStructureSize) {
        if (slot.blas != VK_NULL_HANDLE) {
            VkAccelerationStructureKHR oldBlas = slot.blas;
            slot.blas = VK_NULL_HANDLE;
            device::RtDevice* d = device_;
            reclaim_->enqueue(retireSerial, [d, oldBlas]() {
                if (d && d->initialized()) {
                    d->vk().DestroyAccelerationStructureKHR(d->handle(), oldBlas, nullptr);
                }
            });
        }
        if (slot.blasBacking.handle != VK_NULL_HANDLE) {
            device::GpuBuffer oldBack = slot.blasBacking;
            slot.blasBacking = device::GpuBuffer{};
            device::RtDevice* d = device_;
            reclaim_->enqueue(retireSerial, [d, oldBack]() mutable {
                if (d && d->initialized()) d->destroyBuffer(oldBack);
            });
        }
        const VkDeviceSize allocBlas = std::max<VkDeviceSize>(
            alignUpSize(sizes.accelerationStructureSize * 2ull, 256ull), 256ull * 1024ull);
        if (!device_->createBuffer(
                allocBlas,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                diagnostics::VramCategory::AccelerationStructure,
                slot.blasBacking,
                outError)) {
            return false;
        }
        VkAccelerationStructureCreateInfoKHR asci{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        asci.buffer = slot.blasBacking.handle;
        asci.offset = 0;
        asci.size = allocBlas;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (vk.CreateAccelerationStructureKHR(dev, &asci, nullptr, &slot.blas) != VK_SUCCESS) {
            if (outError) *outError = "创建统一动态骨骼 BLAS 失败";
            return false;
        }
        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        addrInfo.accelerationStructure = slot.blas;
        slot.blasAddress = vk.GetAccelerationStructureDeviceAddressKHR(dev, &addrInfo);
        slot.blasCapacityBytes = allocBlas;
    }

    bgi.dstAccelerationStructure = slot.blas;
    bgi.scratchData.deviceAddress = device_->bufferDeviceAddress(sharedScratch_) + scratchOff;
    VkAccelerationStructureBuildRangeInfoKHR ranges[2]{};
    ranges[0].primitiveCount = triCounts[0];
    ranges[1].primitiveCount = triCounts[1];
    const VkAccelerationStructureBuildRangeInfoKHR* pRanges = ranges;
    vk.CmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pRanges);

    slot.vertexCount = totalVerts;
    slot.opaqueTriCount = opaqueTriCount;
    slot.hasNonOpaque = (nonOpaqueTriCount > 0u);
    slot.lastSubmitSerial = submitSerial;
    activeRing = nextRing;
    hasBlas = true;
    lastHash = dynHash;
    tlasDirty_ = true;
    return true;
}

bool AccelerationStructureManager::rebuildTlasInCmd(VkCommandBuffer cmd,
                                                    const scene::SceneDatabase& db,
                                                    uint64_t submitSerial,
                                                    uint64_t lastReadSerial,
                                                    AsUpdateStats& stats,
                                                    std::string* outError) {
    const auto& vk = device_->vk();
    VkDevice dev = device_->handle();

    // 仅在静态 section 拓扑变更时重建静态实例/元数据/灯光缓存，实体移动帧直接 O(entities) 极速追加！
    if (staticTopologyDirty_) {
        cachedStaticInstances_.clear();
        cachedStaticMetas_.clear();
        cachedStaticLights_.clear();
        cachedStaticInstances_.reserve(sectionGpu_.size());
        cachedStaticMetas_.reserve(sectionGpu_.size());

        uint32_t sIdx = 0;
        for (const auto& kv : sectionGpu_) {
            const SectionGpuEntry& e = kv.second;
            if (!e.emissives.empty()) {
                cachedStaticLights_.insert(cachedStaticLights_.end(), e.emissives.begin(), e.emissives.end());
            }
            if (e.blas == VK_NULL_HANDLE || e.vertexCount == 0) continue;

            // 在确定性光学砖块模式下，64-bit 砖块已承担全视距地形/建筑/半砖/楼梯/栅栏，
            // 纯碎草花簇微 BLAS 超过 76m 均已小于 0.4 像素，仅保留近景 76m 内草花与全视距流体（江河海洋/岩浆）入 TLAS！
            if (skipFullCubeTriangles_ && hasCamAnchor_ && !e.hasFluid) {
                const float scx = float(kv.first.sx * 16) + 8.0f - lastCamWorldPos_[0];
                const float scy = float(kv.first.sy * 16) + 8.0f - lastCamWorldPos_[1];
                const float scz = float(kv.first.sz * 16) + 8.0f - lastCamWorldPos_[2];
                if ((scx * scx + scz * scz) > (80.0f * 80.0f) || std::fabs(scy) > 56.0f) {
                    continue;
                }
            }

            VkAccelerationStructureInstanceKHR inst{};
            inst.transform.matrix[0][0] = 1.0f;
            inst.transform.matrix[1][1] = 1.0f;
            inst.transform.matrix[2][2] = 1.0f;
            inst.instanceCustomIndex = sIdx;
            inst.mask = 0xFF;
            inst.instanceShaderBindingTableRecordOffset = 0;
            inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            inst.accelerationStructureReference = e.blasAddress;
            cachedStaticInstances_.push_back(inst);

            InstanceGeoMeta meta{};
            meta.vertexDeviceAddress = e.vertexSlot.deviceAddress;
            meta.vertexCount = e.vertexCount;
            meta.flags = (e.opaqueTriCount << 4u) | (e.hasNonOpaque ? 1u : 0u);
            cachedStaticMetas_.push_back(meta);
            ++sIdx;
        }
        ++staticLightsRevision_;
        staticTopologyDirty_ = false;
    }

    scratchInstances_ = cachedStaticInstances_;
    scratchMetas_ = cachedStaticMetas_;
    auto& instances = scratchInstances_;
    auto& metas = scratchMetas_;
    const auto& allLights = cachedStaticLights_;
    uint32_t instIdx = static_cast<uint32_t>(instances.size());

    // 追加统一合并的动态骨骼实体 BLAS（1 个 TLAS 实例承载全部活跃玩家/生物/盔甲/箱子开合骨骼！）
    if (hasDynSkinnedBlas_) {
        const DynamicSkinnedSlot& dslot = dynSkinnedRing_[activeDynSkinnedRing_];
        if (dslot.blas != VK_NULL_HANDLE && dslot.vertexCount > 0u) {
            VkAccelerationStructureInstanceKHR inst{};
            inst.transform.matrix[0][0] = 1.0f;
            inst.transform.matrix[1][1] = 1.0f;
            inst.transform.matrix[2][2] = 1.0f;
            inst.instanceCustomIndex = instIdx;
            inst.mask = 0xFF;
            inst.instanceShaderBindingTableRecordOffset = 0;
            inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            inst.accelerationStructureReference = dslot.blasAddress;
            instances.push_back(inst);

            InstanceGeoMeta meta{};
            meta.vertexDeviceAddress = device_->bufferDeviceAddress(dslot.vertexBuf);
            meta.vertexCount = dslot.vertexCount;
            meta.flags = (dslot.opaqueTriCount << 4u) | 2u | (dslot.hasNonOpaque ? 1u : 0u);
            metas.push_back(meta);
            ++instIdx;
        }
    }

    // 追加独立第一人称手部/武器 ViewModel BLAS（mask=0x01 仅主射线可见不投近景怪影，bit2=4 标记零运动向量彻底消除移动抖动！）
    if (hasFpViewModelBlas_) {
        const DynamicSkinnedSlot& fslot = fpViewModelRing_[activeFpViewModelRing_];
        if (fslot.blas != VK_NULL_HANDLE && fslot.vertexCount > 0u) {
            VkAccelerationStructureInstanceKHR inst{};
            inst.transform.matrix[0][0] = 1.0f;
            inst.transform.matrix[1][1] = 1.0f;
            inst.transform.matrix[2][2] = 1.0f;
            inst.instanceCustomIndex = instIdx;
            inst.mask = 0x01;  // 主射线 0xFF 可见，阴影/次级射线 0xFE 跳过（杜绝第一人称手臂往地上投巨大浮空黑影）
            inst.instanceShaderBindingTableRecordOffset = 0;
            inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
            inst.accelerationStructureReference = fslot.blasAddress;
            instances.push_back(inst);

            InstanceGeoMeta meta{};
            meta.vertexDeviceAddress = device_->bufferDeviceAddress(fslot.vertexBuf);
            meta.vertexCount = fslot.vertexCount;
            meta.flags = (fslot.opaqueTriCount << 4u) | 6u | (fslot.hasNonOpaque ? 1u : 0u);  // bit1=dynamic, bit2=viewModel
            metas.push_back(meta);
            ++instIdx;
        }
    }

    // 追加静态可复用实体实例（粒子/雨滴/远距模型，复用模型 BLAS 并携带刚体 currToPrev 运动矩阵）
    for (const auto& kv : db.entities()) {
        const scene::EntityRecord& ent = kv.second;
        if (ent.modelId >= 0x70000000u) continue;
        auto mIt = modelBlasCache_.find(ent.modelId);
        if (mIt == modelBlasCache_.end() || mIt->second.blas == VK_NULL_HANDLE) continue;
        const SectionGpuEntry& modelEntry = mIt->second;

        VkAccelerationStructureInstanceKHR inst{};
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                inst.transform.matrix[r][c] = ent.currentTransform[r * 4 + c];
            }
        }
        inst.instanceCustomIndex = instIdx;
        inst.mask = 0xFF;
        inst.instanceShaderBindingTableRecordOffset = 0;
        inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        inst.accelerationStructureReference = modelEntry.blasAddress;
        instances.push_back(inst);

        InstanceGeoMeta meta{};
        meta.vertexDeviceAddress = modelEntry.vertexSlot.deviceAddress;
        meta.vertexCount = modelEntry.vertexCount;
        meta.flags = (modelEntry.opaqueTriCount << 4u) | 2u | (modelEntry.hasNonOpaque ? 1u : 0u);  // bit1 = dynamicEntity
        computeCurrToPrev3x4(ent.currentTransform, ent.previousTransform,
                             meta.currToPrevRow0, meta.currToPrevRow1, meta.currToPrevRow2);
        metas.push_back(meta);
        ++instIdx;
    }

    // 轮转至下一个常驻 TLAS 环槽（3 槽覆盖双帧在途，空闲槽就地复用，彻底消除每帧 vkAllocateMemory 核态停顿！）
    const uint32_t nextRing = (activeTlasRing_ + 1u) % kTlasRing;
    TlasRingSlot& slot = tlasRing_[nextRing];
    const uint64_t completedSerial = timeline_->queryCompletedSerial();
    const bool slotInFlight = (slot.lastSubmitSerial > completedSerial);
    const uint64_t retireSerial = std::max(lastReadSerial, slot.lastSubmitSerial);

    auto deferDestroyBuffer = [&](device::GpuBuffer& buf) {
        if (buf.handle == VK_NULL_HANDLE && buf.memory == VK_NULL_HANDLE) return;
        device::GpuBuffer moved = buf;
        buf = device::GpuBuffer{};
        device::RtDevice* d = device_;
        reclaim_->enqueue(retireSerial, [d, moved]() mutable {
            if (d && d->initialized()) d->destroyBuffer(moved);
        });
    };

    // 全部热点光追元数据/灯光/TLAS 实例输入全部常驻 DEVICE_LOCAL 高速显存（通过零分配环形 Staging 拷贝，彻底消除 RTX 3050 Laptop PCIe 总线回读停顿！）
    auto ensureDeviceBuffer = [&](device::GpuBuffer& buf, VkDeviceSize neededBytes,
                                  VkBufferUsageFlags usage, VkDeviceSize minCap) -> bool {
        if (!slotInFlight && buf.handle != VK_NULL_HANDLE && buf.size >= neededBytes) {
            return true;  // 就地复用，零分配！
        }
        deferDestroyBuffer(buf);
        const VkDeviceSize allocBytes = std::max(std::max(neededBytes * 2ull, minCap), 4096ull);
        return device_->createBuffer(
            allocBytes, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            diagnostics::VramCategory::AccelerationStructure, buf, outError);
    };

    // 上传实例元数据表至 DEVICE_LOCAL 显存（空场景留 1 项哑元保证描述符绑定合法）
    if (metas.empty()) metas.push_back(InstanceGeoMeta{});
    const VkDeviceSize metaBytes = metas.size() * sizeof(InstanceGeoMeta);
    if (!ensureDeviceBuffer(slot.instanceMetaBuf, metaBytes,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 256ull * 1024ull)) {
        return false;
    }
    if (!stagingRing_.stageAndCopy(cmd, slot.instanceMetaBuf.handle, 0,
                                   metas.data(), static_cast<uint32_t>(metaBytes), submitSerial, 16u)) {
        if (outError) *outError = "instanceMetaBuf Staging 环形空间不足";
        return false;
    }

    // 上传可扩展自发光光源表至 DEVICE_LOCAL 显存（每像素 RIS 8 次随机采样全部命中高速 VRAM/L2！）
    emissiveLightCount_ = static_cast<uint32_t>(allLights.size());
    geometry::EmissiveLight dummyLight{};
    const void* lightSrc = allLights.empty() ? &dummyLight : allLights.data();
    const VkDeviceSize lightBytes = allLights.empty()
                                        ? sizeof(geometry::EmissiveLight)
                                        : (allLights.size() * sizeof(geometry::EmissiveLight));
    if (!ensureDeviceBuffer(slot.emissiveLightBuf, lightBytes,
                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 64ull * 1024ull)) {
        return false;
    }
    if (!stagingRing_.stageAndCopy(cmd, slot.emissiveLightBuf.handle, 0,
                                   lightSrc, static_cast<uint32_t>(lightBytes), submitSerial, 16u)) {
        if (outError) *outError = "emissiveLightBuf Staging 环形空间不足";
        return false;
    }

    // 构建 TLAS（支持 0 实例空世界，实例输入缓冲常驻 DEVICE_LOCAL 显存加速 TLAS 构建！）
    const uint32_t instCount = static_cast<uint32_t>(instances.size());
    const VkDeviceSize instBytes = std::max<VkDeviceSize>(
        sizeof(VkAccelerationStructureInstanceKHR),
        instances.size() * sizeof(VkAccelerationStructureInstanceKHR));
    if (!ensureDeviceBuffer(slot.tlasInstancesBuf, instBytes,
                            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            256ull * 1024ull)) {
        return false;
    }
    if (!instances.empty()) {
        if (!stagingRing_.stageAndCopy(
                cmd, slot.tlasInstancesBuf.handle, 0, instances.data(),
                static_cast<uint32_t>(instances.size() * sizeof(VkAccelerationStructureInstanceKHR)),
                submitSerial, 16u)) {
            if (outError) *outError = "tlasInstancesBuf Staging 环形空间不足";
            return false;
        }
    }
    stagingRing_.cmdBarrierTransfersToUse(
        cmd,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT);

    VkAccelerationStructureGeometryInstancesDataKHR instData{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = device_->bufferDeviceAddress(slot.tlasInstancesBuf);

    VkAccelerationStructureGeometryKHR tlasGeom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    tlasGeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlasGeom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR tlasBgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    tlasBgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    // 每帧动态重建的顶层 TLAS 采用 PREFER_FAST_BUILD，在几乎零追踪开销下把每帧 gpuAS 从 ~1.1ms 压低至 ~0.3ms！
    tlasBgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    tlasBgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlasBgi.geometryCount = 1;
    tlasBgi.pGeometries = &tlasGeom;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk.GetAccelerationStructureBuildSizesKHR(
        dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &tlasBgi, &instCount, &sizes);

    if (sizes.buildScratchSize > sharedScratch_.size) {
        if (outError) *outError = "TLAS scratch 超过共享 Scratch 缓冲容量";
        return false;
    }

    // 仅在 TLAS 槽尚未创建、仍在途或容量不足时重新分配（按 2 倍余量扩容），常规帧零分配就地重建！
    if (slotInFlight || slot.tlas == VK_NULL_HANDLE ||
        sizes.accelerationStructureSize > slot.tlasCapacityBytes) {
        if (slot.tlas != VK_NULL_HANDLE) {
            VkAccelerationStructureKHR oldTlas = slot.tlas;
            slot.tlas = VK_NULL_HANDLE;
            device::RtDevice* d = device_;
            reclaim_->enqueue(retireSerial, [d, oldTlas]() {
                if (d && d->initialized()) {
                    d->vk().DestroyAccelerationStructureKHR(d->handle(), oldTlas, nullptr);
                }
            });
        }
        deferDestroyBuffer(slot.tlasBacking);

        const VkDeviceSize newTlasBytes =
            std::max(sizes.accelerationStructureSize * 2ull, 2ull * 1024ull * 1024ull);
        if (!device_->createBuffer(
                newTlasBytes,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                diagnostics::VramCategory::AccelerationStructure,
                slot.tlasBacking,
                outError)) {
            return false;
        }

        VkAccelerationStructureCreateInfoKHR asci{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
        asci.buffer = slot.tlasBacking.handle;
        asci.offset = 0;
        asci.size = newTlasBytes;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        if (vk.CreateAccelerationStructureKHR(dev, &asci, nullptr, &slot.tlas) != VK_SUCCESS) {
            if (outError) *outError = "创建 TLAS 失败";
            return false;
        }
        slot.tlasCapacityBytes = newTlasBytes;
    }

    tlasBgi.dstAccelerationStructure = slot.tlas;
    tlasBgi.scratchData.deviceAddress = device_->bufferDeviceAddress(sharedScratch_);
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = instCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;
    vk.CmdBuildAccelerationStructuresKHR(cmd, 1, &tlasBgi, &pRange);

    // TLAS 构建完成 -> Compute Shader 光线查询读取屏障
    VkMemoryBarrier tlasToTrace{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    tlasToTrace.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    tlasToTrace.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
    vk.CmdPipelineBarrier(cmd,
                          VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                          0, 1, &tlasToTrace, 0, nullptr, 0, nullptr);

    slot.lastSubmitSerial = submitSerial;
    activeTlasRing_ = nextRing;

    stats.activeInstances = instCount;
    stats.emissiveLights = emissiveLightCount_;
    stats.tlasRebuilt = true;
    return true;
}

}  // namespace mcptracer::acceleration
