#include "mcptracer/section_manager.h"

#include <chrono>
#include <cstdio>

namespace mcptracer::world {

namespace vk = mcptracer::vk;

namespace {
double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - t)
        .count();
}

// 21 bits per axis covers +/-1,048,575 section coordinates, far beyond the
// reachable world, and keeps the key a single register-sized integer.
constexpr int64_t packSec(int sx, int sy, int sz) {
    return (static_cast<int64_t>(static_cast<uint32_t>(sx) & 0x1FFFFFu) << 42)
         | (static_cast<int64_t>(static_cast<uint32_t>(sy) & 0x1FFFFFu) << 21)
         |  static_cast<int64_t>(static_cast<uint32_t>(sz) & 0x1FFFFFu);
}
}  // namespace

void SectionManager::setSection(int sx, int sy, int sz, const int8_t* blocks4096) {
    Sec& s = sections_[packSec(sx, sy, sz)];
    s.x = sx; s.y = sy; s.z = sz;
    std::memcpy(s.blocks.data(), blocks4096, s.blocks.size());
    if (!s.dirty) {
        s.dirty = true;
        dirty_.push_back(&s);
    }
}

int8_t SectionManager::getBlock(int x, int y, int z) const {
    // Floor division, not C truncation: the world spans negative coordinates
    // (y starts at -64), and /16 rounds toward zero. With truncation every
    // block at x = -1..-15 resolved to section 0 and the index went negative -
    // an out-of-bounds read that reported garbage, and one that made every
    // section in the negative octants emit all six boundary faces.
    const auto floorSec = [](int v) {
        return (v >= 0 ? v / kSec : -((-v + kSec - 1) / kSec)) * kSec;
    };
    auto it = sections_.find(packSec(floorSec(x), floorSec(y), floorSec(z)));
    if (it == sections_.end()) return 0;
    const Sec& s = it->second;
    const int lx = x - s.x, ly = y - s.y, lz = z - s.z;
    if (lx < 0 || lx >= kSec || ly < 0 || ly >= kSec || lz < 0 || lz >= kSec) {
        return 0;
    }
    return s.blocks[lx + kSec * lz + kSec * kSec * ly];
}

void SectionManager::markAllDirty() {
    dirty_.clear();
    dirty_.reserve(sections_.size());
    for (auto& [key, s] : sections_) {
        s.dirty = true;
        dirty_.push_back(&s);
    }
}

bool SectionManager::buildBlas(Context& ctx, Sec& s, VkCommandBuffer cmd,
                               VkDeviceAddress base) {
    const uint32_t vertCount = static_cast<uint32_t>(s.tris.size());
    const uint32_t triCount = vertCount / 3;

    VkAccelerationStructureGeometryTrianglesDataKHR tri{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    tri.vertexData.deviceAddress = base + size_t(s.slotOffset) * sizeof(VoxelVertex);
    tri.vertexStride = sizeof(VoxelVertex);
    tri.maxVertex = vertCount > 0 ? (vertCount - 1) : 0;
    tri.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureGeometryKHR geom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geom.geometry.triangles = tri;

    VkAccelerationStructureBuildGeometryInfoKHR bgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bgi.geometryCount = 1;
    bgi.pGeometries = &geom;
    bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk::fpGetAccelerationStructureBuildSizesKHR(
        ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &bgi, &triCount, &sizes);

    if (s.blas) vk::fpDestroyAccelerationStructureKHR(ctx.device, s.blas, nullptr);
    s.blasBacking.destroy(ctx);
    s.blasScratch.destroy(ctx);

    if (!s.blasBacking.create(ctx, sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return false;
    if (!s.blasScratch.create(ctx, sizes.buildScratchSize,
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return false;

    VkAccelerationStructureCreateInfoKHR asci{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    asci.buffer = s.blasBacking.handle;
    asci.size = sizes.accelerationStructureSize;
    if (vk::fpCreateAccelerationStructureKHR(ctx.device, &asci, nullptr, &s.blas)
            != VK_SUCCESS) return false;

    bgi.scratchData.deviceAddress = s.blasScratch.deviceAddress(ctx);
    bgi.dstAccelerationStructure = s.blas;
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = triCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;
    vk::fpCmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pRange);
    stats_.blasBuilt++;
    return true;
}

int SectionManager::rebuildMeshOnly(int maxSections) {
    using clock = std::chrono::steady_clock;
    stats_.sections = static_cast<uint32_t>(sections_.size());
    auto meshStart = clock::now();
    auto gb = [this](int x, int y, int z) { return getBlock(x, y, z); };
    int done = 0;
    while (!dirty_.empty() && (maxSections <= 0 || done < maxSections)) {
        Sec* s = dirty_.back();
        dirty_.pop_back();
        if (!s->dirty) continue;  // already handled by another path
        s->mesh = buildSectionMesh(s->blocks.data(), s->x, s->y, s->z, palette_, gb);
        s->faces = static_cast<uint32_t>(gLastFaceCount);
        s->dirty = false;
        stats_.remeshed++;
        done++;
    }
    stats_.meshMs = msSince(meshStart);
    return done;
}

bool SectionManager::rebuild(Context& ctx) {
    using clock = std::chrono::steady_clock;
    stats_.sections = static_cast<uint32_t>(sections_.size());

    // 1. (Re)mesh dirty sections only; remember which were touched.
    auto meshStart = clock::now();
    auto gb = [this](int x, int y, int z) { return getBlock(x, y, z); };
    std::vector<Sec*> touched;
    size_t growthVerts = 0;
    for (auto& [key, s] : sections_) {
        if (!s.dirty) continue;
        s.mesh = buildSectionMesh(s.blocks.data(), s.x, s.y, s.z, palette_, gb);
        // The path tracer's BLAS wants triangles; expand the greedy quads once
        // here instead of keeping a second mesher around.
        triangulateQuads(s.mesh, s.tris);
        s.faces = static_cast<uint32_t>(gLastFaceCount);
        s.dirty = false;
        stats_.remeshed++;
        touched.push_back(&s);
        if (s.tris.size() > s.slotCap) growthVerts += s.tris.size() - s.slotCap;
    }
    stats_.meshMs = msSince(meshStart);
    dirty_.clear();  // every dirty section was handled above

    // 2. Layout: compact everything when appended growth would not fit.
    const bool fullRelayout = growthVerts > 0 &&
                              usedVerts_ + growthVerts > vertBufCapVerts_;

    VkDeviceAddress base = 0;
    auto gpuStart = clock::now();

    if (fullRelayout) {
        stats_.relayouts++;
        // All slots move: drop every BLAS, resize the buffer, re-lay out.
        for (auto& [key, s] : sections_) {
            if (s.blas) {
                vk::fpDestroyAccelerationStructureKHR(ctx.device, s.blas, nullptr);
                s.blas = VK_NULL_HANDLE;
            }
            s.blasBacking.destroy(ctx);
            s.blasScratch.destroy(ctx);
        }
        vertBuf_.destroy(ctx);
        size_t needed = 0;
        for (auto& [key, s] : sections_) {
            s.slotCap = static_cast<uint32_t>(std::max<size_t>(s.slotCap, s.tris.size()));
            needed += s.slotCap;
        }
        vertBufCapVerts_ = std::max<size_t>(needed * 2, 4096);
        if (!vertBuf_.create(ctx, vertBufCapVerts_ * sizeof(VoxelVertex),
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            return false;
        }
        // Assign offsets as prefix sums of slot caps, then upload every mesh.
        size_t off = 0, total = 0;
        for (auto& [key, s] : sections_) {
            s.slotOffset = static_cast<uint32_t>(off);
            off += s.slotCap;
            total += s.tris.size();
        }
        usedVerts_ = off;
        totalVerts_ = total;
        auto* dst = static_cast<uint8_t*>(vertBuf_.mapped);
        for (auto& [key, s] : sections_) {
            if (s.tris.empty()) continue;
            const size_t bytes = s.tris.size() * sizeof(VoxelVertex);
            std::memcpy(dst + size_t(s.slotOffset) * sizeof(VoxelVertex),
                        s.tris.data(), bytes);
            stats_.uploadBytes += bytes;
        }
    } else {
        // Offsets stay stable. Upload touched meshes; append grown slots.
        auto* dst = static_cast<uint8_t*>(vertBuf_.mapped);
        for (Sec* s : touched) {
            if (s->tris.empty()) continue;
            if (s->tris.size() > s->slotCap) {
                s->slotOffset = static_cast<uint32_t>(usedVerts_);
                s->slotCap = static_cast<uint32_t>(s->tris.size());
                usedVerts_ += s->tris.size();
            }
            const size_t bytes = s->tris.size() * sizeof(VoxelVertex);
            std::memcpy(dst + size_t(s->slotOffset) * sizeof(VoxelVertex),
                        s->tris.data(), bytes);
            stats_.uploadBytes += bytes;
        }
    }

    base = vertBuf_.handle ? vertBuf_.deviceAddress(ctx) : 0;

    // 3. BLAS: build touched non-empty sections; keep the rest untouched.
    if (vertBuf_.handle) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = ctx.commandPool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkCommandBuffer cmd;
        if (vk::fpAllocateCommandBuffers(ctx.device, &ai, &cmd) != VK_SUCCESS) return false;
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vk::fpBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return false;

        std::vector<Sec*> toBuild;
        if (fullRelayout) {
            for (auto& [key, s] : sections_) {
                if (!s.tris.empty()) toBuild.push_back(&s);
            }
        } else {
            for (Sec* s : touched) {
                if (!s->tris.empty()) toBuild.push_back(s);
            }
        }
        for (Sec* s : toBuild) {
            if (!buildBlas(ctx, *s, cmd, base)) return false;
        }

        vk::fpEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vk::fpQueueSubmit(ctx.computeQueue, 1, &si, VK_NULL_HANDLE);
        vk::fpQueueWaitIdle(ctx.computeQueue);
        vk::fpFreeCommandBuffers(ctx.device, ctx.commandPool, 1, &cmd);
    }
    if (sections_.size() > stats_.blasBuilt) {
        stats_.blasKept = static_cast<uint32_t>(sections_.size()) - stats_.blasBuilt;
    }

    // 4. TLAS: rebuilt every pass (one instance per non-empty section).
    std::vector<VkDeviceAddress> asAddrs;
    std::vector<uint32_t> tlasCustom;
    customIdx_.clear();
    uint32_t nonEmpty = 0;
    for (auto& [key, s] : sections_) {
        if (s.tris.empty() || s.blas == VK_NULL_HANDLE) continue;
        nonEmpty++;
        VkAccelerationStructureDeviceAddressInfoKHR ai{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        ai.accelerationStructure = s.blas;
        asAddrs.push_back(vk::fpGetAccelerationStructureDeviceAddressKHR(ctx.device, &ai));
        tlasCustom.push_back(s.slotOffset);
        customIdx_.push_back(s.slotOffset);
    }
    stats_.blasKept = nonEmpty > stats_.blasBuilt ? nonEmpty - stats_.blasBuilt : 0;
    tlas_.destroy(ctx);
    if (!asAddrs.empty()) {
        if (!tlas_.build(ctx, asAddrs, tlasCustom)) return false;
    }
    stats_.blasMs = msSince(gpuStart);
    return true;
}

VkAccelerationStructureKHR SectionManager::blasAt(int sx, int sy, int sz) const {
    auto it = sections_.find(packSec(sx, sy, sz));
    return it == sections_.end() ? VK_NULL_HANDLE : it->second.blas;
}

uint32_t SectionManager::slotOffsetAt(int sx, int sy, int sz) const {
    auto it = sections_.find(packSec(sx, sy, sz));
    return it == sections_.end() ? 0u : it->second.slotOffset;
}

size_t SectionManager::copyAllMeshes(std::vector<TerrainVertex>& out) const {
    out.clear();
    out.reserve(meshVertexCount());
    for (const auto& [key, s] : sections_) {
        out.insert(out.end(), s.mesh.begin(), s.mesh.end());
    }
    return out.size();
}

uint64_t SectionManager::meshFaceCount() const {
    uint64_t n = 0;
    for (const auto& [key, s] : sections_) n += s.faces;
    return n;
}

size_t SectionManager::meshVertexCount() const {
    size_t n = 0;
    for (const auto& [key, s] : sections_) {
        n += s.mesh.size();
    }
    return n;
}

void SectionManager::destroy(Context& ctx) {
    for (auto& [key, s] : sections_) {
        if (s.blas) {
            vk::fpDestroyAccelerationStructureKHR(ctx.device, s.blas, nullptr);
            s.blas = VK_NULL_HANDLE;
        }
        s.blasBacking.destroy(ctx);
        s.blasScratch.destroy(ctx);
    }
    tlas_.destroy(ctx);
    vertBuf_.destroy(ctx);
    sections_.clear();
    dirty_.clear();
    vertBufCapVerts_ = 0;
    usedVerts_ = 0;
    totalVerts_ = 0;
    stats_ = Stats{};
}

}  // namespace mcptracer::world
