// Section manager: holds block data per 16^3 section, re-meshes dirty
// sections only, keeps a slot-based shared vertex buffer with stable
// offsets, and rebuilds BLAS for dirty sections only.
// TLAS is rebuilt each frame (cheap: one instance per non-empty section).
#pragma once

#include "mcptracer/rt_core.h"
#include "mcptracer/voxel_mesh.h"

#include <array>
#include <cstdint>
#include <functional>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mcptracer::world {

using mcptracer::rt::Context;
using mcptracer::rt::Buffer;
using mcptracer::rt::Tlas;

class SectionManager {
public:
    static constexpr int kSec = 16;

    // Per-rebuild statistics (accumulated counters; reset by resetStats()).
    struct Stats {
        uint32_t sections = 0;       // total known sections
        uint32_t remeshed = 0;       // sections re-meshed this rebuild
        uint32_t blasBuilt = 0;      // BLAS (re)built this rebuild
        uint32_t blasKept = 0;       // BLAS reused untouched
        uint32_t relayouts = 0;      // full vertex-buffer relayouts
        uint64_t uploadBytes = 0;    // bytes written into the vertex buffer
        double meshMs = 0.0;         // CPU meshing time
        double blasMs = 0.0;         // GPU submit+wait time for BLAS+TLAS
    };

    void setPalette(const Palette& p) { palette_ = p; }

    // Dynamic palette entry (rare, e.g. a new block type appears in-game):
    // updates the color and marks every section dirty so meshes re-bake
    // vertex colors on the next rebuild().
    void setPaletteEntry(uint8_t id, float r, float g, float b) {
        palette_.set(id, r, g, b);
        markAllDirty();
    }

    // Full block data for one section (origin in world blocks).
    // blocks4096 is indexed [x + 16*z + 256*y] (y-major, matches MC chunk order).
    void setSection(int sx, int sy, int sz, const int8_t* blocks4096);

    // Re-mesh dirty sections, write vertex data, rebuild only dirty BLAS.
    // Returns false on Vulkan failure.
    bool rebuild(Context& ctx);

    // CPU-only path: re-mesh dirty sections and refresh cached CPU meshes,
    // with NO Vulkan/BLAS work at all. The renderpearl path uploads these
    // meshes to the game device; the self-built RT device is not touched.
    // `maxSections` bounds the work per call so streaming the world in one
    // frame cannot stall the render thread (0 = no limit).
    // Returns the number of sections actually re-meshed.
    int rebuildMeshOnly(int maxSections = 0);

    // World block query (0 outside known sections).
    int8_t getBlock(int x, int y, int z) const;

    // zero-readback path: copy every cached CPU section mesh into `out` as raw
    // TerrainVertex records (36 bytes each, the terrain renderer's own vertex
    // format). No GPU involvement - the renderpearl path uploads these straight
    // into a game-device GpuBuffer.
    size_t copyAllMeshes(std::vector<TerrainVertex>& out) const;

    /** Total vertices across all cached CPU meshes (cheap, no copy). */
    size_t meshVertexCount() const;

    /** Exposed block faces before greedy merging, across all cached meshes.
     *  Reported next to meshVertexCount() so the merge ratio is measured, not
     *  assumed. */
    uint64_t meshFaceCount() const;

    // Render resources valid after a successful rebuild().
    VkAccelerationStructureKHR tlasHandle() const { return tlas_.handle; }
    const Buffer& vertexBuffer() const { return vertBuf_; }
    const std::vector<uint32_t>& instanceCustomIndices() const { return customIdx_; }
    uint32_t sectionCount() const { return static_cast<uint32_t>(sections_.size()); }
    size_t vertexCount() const { return totalVerts_; }

    // BLAS of one section, for building custom TLAS instances (entity proxies).
    // Returns VK_NULL_HANDLE when the section is missing or empty.
    VkAccelerationStructureKHR blasAt(int sx, int sy, int sz) const;
    uint32_t slotOffsetAt(int sx, int sy, int sz) const;

    const Stats& stats() const { return stats_; }
    void resetStats() { stats_ = Stats{}; }

    // Test hook: force full re-mesh + BLAS rebuild on next rebuild().
    void markAllDirty();

    void destroy(Context& ctx);

private:
    struct Sec {
        int x, y, z;
        std::array<int8_t, kSec * kSec * kSec> blocks{};
        // Starts clean so the first setSection() queues the section: the dirty
        // list, not this flag alone, is what the re-mesh pass walks.
        bool dirty = false;
        // Cached CPU mesh (valid after first rebuild): greedy quads, 4
        // vertices per quad, in the terrain renderer's vertex format.
        std::vector<TerrainVertex> mesh;
        // Exposed unit faces this mesh was built from (pre-merge).
        uint32_t faces = 0;
        // Triangle expansion of `mesh` for the path tracer's BLAS. Only built
        // by rebuild(), which is the RT path; the terrain path never touches it
        // and pays no memory for it.
        std::vector<VoxelVertex> tris;
        // GPU slot in the shared vertex buffer.
        uint32_t slotOffset = 0;  // vertex index of the section's first vertex
        uint32_t slotCap = 0;     // allocated capacity in vertices
        // BLAS for this section's mesh (VK_NULL_HANDLE when mesh is empty).
        VkAccelerationStructureKHR blas = VK_NULL_HANDLE;
        Buffer blasBacking;
        Buffer blasScratch;
    };

    Sec* findSection(int sx, int sy, int sz);

    // Builds one section's BLAS into `cmd` from its mesh at slotOffset.
    bool buildBlas(Context& ctx, Sec& s, VkCommandBuffer cmd, VkDeviceAddress base);

    // Packed section key -> section. Hashed, not a tree: meshing a section
    // queries the 1-block shell around it, and a tree lookup there costs
    // ~8x more per query at 30k sections.
    std::unordered_map<int64_t, Sec> sections_;
    // Sections waiting to be re-meshed, in insertion order. Iterating this
    // instead of the whole map is what makes a bounded per-frame re-mesh budget
    // actually cheap: with 28k sections, scanning the map every frame to find a
    // handful of dirty entries is the difference between 60 FPS and 1 FPS.
    std::vector<Sec*> dirty_;  // node addresses are stable (std::map)
    Palette palette_;

    // GPU resources from the last rebuild.
    Buffer vertBuf_;             // capacity = vertBufCapVerts_ vertices
    size_t vertBufCapVerts_ = 0;
    size_t usedVerts_ = 0;       // sum of slotCap (allocated) vertices
    Tlas tlas_;
    std::vector<uint32_t> customIdx_;
    size_t totalVerts_ = 0;
    Stats stats_;
};

}  // namespace mcptracer::world
