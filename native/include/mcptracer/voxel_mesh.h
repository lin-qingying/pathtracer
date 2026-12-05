// Voxel section meshing: greedy-merged exposed quads for one 16^3 section.
//
// Why greedy: a view-distance-32 world has ~37M exposed block faces. One quad
// per face is 149M vertices (3.9 GiB) - more than a single vertex buffer can
// hold. Merging coplanar faces that share a block id and light level collapses
// flat terrain into large rectangles; the result is the same surface with a
// fraction of the vertices.
//
// Merging breaks the vanilla terrain pipeline: a merged quad has to repeat the
// sprite across the whole rectangle, and the vanilla shader samples UV 0..1
// inside one block. The terrain path therefore owns its vertex format and its
// shader (see TerrainVertex): each vertex carries the sprite's atlas rect plus
// a tile-space UV, so the shader can do `fract(uv)` and stay inside the rect.
//
// The path tracer cannot use quads (BLAS wants triangles), so it consumes the
// same quads through triangulateQuads() - one geometry source, two consumers.
#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace mcptracer::world {

struct VoxelVertex {
    float pos[3];       // RGB32_FLOAT
    uint8_t color[4];   // RGBA8_UNORM
    float uv[2];        // RG32_FLOAT, normalised atlas coords
    int16_t light[2];   // RG16_SINT: block light, sky light (0..240)
};

static_assert(sizeof(VoxelVertex) == 28,
              "must match DefaultVertexFormat.BLOCK; update world.comp too");

// One vertex of a greedy quad, for the terrain renderer's own pipeline.
//
//   pos   : world-space position (float3)
//   uv    : tile-space UV, 0..tiles. The shader takes fract(uv) to get the
//           position inside one block and then remaps into `rect`.
//   rect  : sprite atlas rect (u0, v0, u1, v1) as unorm16
//   color : flat albedo (used by the path tracer / debug views)
//   light : block / sky light, same units as vanilla (0..240)
//
// 36 bytes, and 9 floats exactly, so the JNI float export stays a flat memcpy.
struct TerrainVertex {
    float pos[3];
    float uv[2];
    uint16_t rect[4];
    uint8_t color[4];
    int16_t light[2];
};

static_assert(sizeof(TerrainVertex) == 36, "JNI export assumes 9 floats/vertex");

// World block query: return blockId (0 = air). Coordinates are world-space and
// may be negative; the world's y range starts below zero.
using GetBlock = std::function<int8_t(int, int, int)>;

// Face order used everywhere: +X, -X, +Y, -Y, +Z, -Z.
enum Face : int { kPosX = 0, kNegX = 1, kPosY = 2, kNegY = 3, kPosZ = 4, kNegZ = 5 };

// Per-block data shared with the shaders.
//   colors  : flat albedo (path tracer, which has no texture sampling yet)
//   faceUv  : atlas rect per face (raster path)
struct Palette {
    // Block ids travel through the IDL as int8_t (Java byte[]), so the table
    // cannot exceed 128 entries. 0 is air, 1..127 are real blocks.
    static constexpr int kMaxBlocks = 128;
    float colors[kMaxBlocks][3] = {};
    float faceUv[kMaxBlocks][6][4] = {};  // u0, v0, u1, v1
    // Blocks the terrain mesh must not emit. Water, glass and ice belong to the
    // vanilla translucent pass: drawing them here as opaque cubes both looks
    // wrong and hides whatever is behind them. A hidden block also stops
    // occluding its neighbours, so the seabed behind water is meshed.
    bool hidden[kMaxBlocks] = {};

    void set(uint8_t id, float r, float g, float b) {
        colors[id][0] = r;
        colors[id][1] = g;
        colors[id][2] = b;
    }

    void setHidden(uint8_t id, bool hidden) {
        if (id == 0 || id >= kMaxBlocks) return;
        this->hidden[id] = hidden;
    }

    // True when this id is part of the opaque terrain surface.
    bool solid(int id) const {
        return id > 0 && id < kMaxBlocks && !hidden[id];
    }

    void setFaceUv(uint8_t id, int face, float u0, float v0, float u1, float v1) {
        if (face < 0 || face >= 6) return;
        faceUv[id][face][0] = u0;
        faceUv[id][face][1] = v0;
        faceUv[id][face][2] = u1;
        faceUv[id][face][3] = v1;
    }
};

// Test hook: number of exposed block faces before merging, i.e. what the
// one-quad-per-face mesher would have produced (x4 vertices). Set by
// buildSectionMesh; used by the offline mesher test to report the merge ratio.
extern uint64_t gLastFaceCount;

// Generate greedy-merged exposed quads for one 16^3 section whose origin is
// (sx, sy, sz) in world blocks.
//
// `blocks` is the section's own 4096 block ids, indexed [x + 16*z + 256*y].
// Reading the section from the array instead of the world query is what keeps
// meshing cheap: with tens of thousands of sections a hash lookup per block
// costs ~40x more than an array read. `world` is only consulted for neighbors
// outside the section, so cross-section faces are still culled correctly.
//
// Output is 4 vertices per merged quad, in the corner order of the underlying
// face (see kCornerUv in the .cpp): quad k = (0,1,2,3) winds CCW seen from
// outside, the same winding the vanilla cube models use.
//
// Per-vertex light is currently a constant full-bright value: the section
// channel still carries blocks only. Collecting real sky/block light is what
// makes caves and night match vanilla.
std::vector<TerrainVertex> buildSectionMesh(const int8_t* blocks,
                                            int sx, int sy, int sz,
                                            const Palette& palette,
                                            const GetBlock& world);

// Expands greedy quads into the triangle list the path tracer's BLAS needs
// (6 vertices per quad, no index buffer). Only the RT path calls this; the
// terrain path uploads the quads directly.
void triangulateQuads(const std::vector<TerrainVertex>& quads,
                      std::vector<VoxelVertex>& out);

}  // namespace mcptracer::world
