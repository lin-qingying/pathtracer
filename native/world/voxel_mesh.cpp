#include "mcptracer/voxel_mesh.h"

#include <cmath>
#include <cstring>

namespace mcptracer::world {

uint64_t gLastFaceCount = 0;

namespace {

constexpr int kSection = 16;

// Face directions: +X, -X, +Y, -Y, +Z, -Z.
constexpr int kDirs[6][3] = {
    {1, 0, 0}, {-1, 0, 0},
    {0, 1, 0}, {0, -1, 0},
    {0, 0, 1}, {0, 0, -1},
};

// Axis the face plane is perpendicular to. Which side of the block the plane
// sits on is part of FaceBasis::origin, not needed separately.
constexpr int kFaceAxis[6] = {0, 0, 1, 1, 2, 2};

// Quad corners (unit cube) per face, wound CCW when viewed from outside.
constexpr float kCorners[6][4][3] = {
    // +X: x=1 plane
    {{1, 0, 1}, {1, 0, 0}, {1, 1, 0}, {1, 1, 1}},
    // -X: x=0 plane
    {{0, 0, 0}, {0, 0, 1}, {0, 1, 1}, {0, 1, 0}},
    // +Y: y=1 plane
    {{0, 1, 1}, {1, 1, 1}, {1, 1, 0}, {0, 1, 0}},
    // -Y: y=0 plane
    {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}},
    // +Z: z=1 plane
    {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}},
    // -Z: z=0 plane
    {{1, 0, 0}, {0, 0, 0}, {0, 1, 0}, {1, 1, 0}},
};

// Sprite-space UV (0..1 inside the block's atlas rect) for each quad corner,
// matching kCorners order. Side faces run top->bottom on the first edge;
// top/bottom faces are aligned so texture "up" points to -Z (north), which is
// how vanilla bakes its cube_all models.
constexpr float kCornerUv[6][4][2] = {
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},  // +X
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},  // -X
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}},  // +Y
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}},  // -Y
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},  // +Z
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},  // -Z
};

// Lightmap coordinate for "fully lit". Vanilla stores block/sky light as
// 0..15 scaled by 16 (0..240); section light is not collected yet.
constexpr int16_t kFullBright = 240;

// One face's (u,v) frame: u/v are the two in-plane directions of the texture,
// `origin` is the corner of the block where (u,v) = (0,0).
//
// Derived from kCorners/kCornerUv instead of being written out by hand: the
// basis is by construction the one the corner table describes, so a quad with
// no merging reproduces kCorners exactly. Hand-copying the six frames is how
// mirrored sides end up with their texture flipped.
struct FaceBasis {
    float origin[3];
    float uDir[3];
    float vDir[3];
};

constexpr FaceBasis makeBasis(int f) {
    FaceBasis b{};
    int corner00 = -1, corner10 = -1, corner01 = -1;
    for (int k = 0; k < 4; ++k) {
        const float u = kCornerUv[f][k][0];
        const float v = kCornerUv[f][k][1];
        if (u == 0.0f && v == 0.0f) corner00 = k;
        else if (u == 1.0f && v == 0.0f) corner10 = k;
        else if (u == 0.0f && v == 1.0f) corner01 = k;
    }
    for (int a = 0; a < 3; ++a) {
        b.origin[a] = kCorners[f][corner00][a];
        b.uDir[a] = kCorners[f][corner10][a] - kCorners[f][corner00][a];
        b.vDir[a] = kCorners[f][corner01][a] - kCorners[f][corner00][a];
    }
    return b;
}

constexpr FaceBasis kBasis[6] = {
    makeBasis(0), makeBasis(1), makeBasis(2),
    makeBasis(3), makeBasis(4), makeBasis(5),
};

// unorm16 atlas coordinate.
inline uint16_t unorm16(float v) {
    const float c = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    return static_cast<uint16_t>(c * 65535.0f + 0.5f);
}

inline uint8_t u8(float v) {
    const float c = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
    return static_cast<uint8_t>(c * 255.0f + 0.5f);
}

// Remaining fraction of a tile-space coordinate, with `1` instead of `0` at an
// exact tile boundary: corner UVs land exactly on integers, and fract() would
// fold the far edge back to the near edge of the sprite.
inline float tileFrac(float t) {
    if (t <= 0.0f) return 0.0f;
    const float r = t - std::floor(t);
    return r == 0.0f ? 1.0f : r;
}

}  // namespace

std::vector<TerrainVertex> buildSectionMesh(const int8_t* blocks,
                                            int sx, int sy, int sz,
                                            const Palette& palette,
                                            const GetBlock& world) {
    std::vector<TerrainVertex> out;
    out.reserve(4 * 256);  // a typical terrain section merges down to this

    // Local read first (array), world query only for the 1-block shell around
    // the section. The shell is what makes seam faces between sections cull.
    auto at = [&](int lx, int ly, int lz) -> int8_t {
        if (lx >= 0 && lx < kSection && ly >= 0 && ly < kSection
                && lz >= 0 && lz < kSection) {
            return blocks[lx + kSection * lz + kSection * kSection * ly];
        }
        return world(sx + lx, sy + ly, sz + lz);
    };

    // 16x16 plane mask per face/slice: block id of the cell, 0 when the face is
    // hidden. Merging by id alone is correct because a palette id is one block
    // state, and a block state maps to exactly one sprite per face. When the
    // section channel starts carrying light, the light level has to join this
    // key: two neighbours with different light cannot share a quad.
    uint32_t key[kSection][kSection];
    bool used[kSection][kSection];

    uint64_t faceCount = 0;

    for (int f = 0; f < 6; ++f) {
        const FaceBasis& b = kBasis[f];
        const int planeAxis = kFaceAxis[f];
        const int nd[3] = {kDirs[f][0], kDirs[f][1], kDirs[f][2]};

        // The two in-plane axes, and whether mask index 0 is the low or high
        // world coordinate along them. The mask has to be indexed so that
        // neighbouring cells are neighbouring blocks, otherwise a merged rect
        // is not a rect in world space.
        int uAxis = 0, vAxis = 0;
        for (int a = 0; a < 3; ++a) {
            if (b.uDir[a] != 0.0f) uAxis = a;
            if (b.vDir[a] != 0.0f) vAxis = a;
        }
        const bool uAscending = b.uDir[uAxis] > 0.0f;
        const bool vAscending = b.vDir[vAxis] > 0.0f;

        for (int slice = 0; slice < kSection; ++slice) {
            std::memset(used, 0, sizeof(used));

            // Build the mask for this plane.
            for (int j = 0; j < kSection; ++j) {
                const int vCoord = vAscending ? j : kSection - 1 - j;
                for (int i = 0; i < kSection; ++i) {
                    const int uCoord = uAscending ? i : kSection - 1 - i;
                    int l[3];
                    l[planeAxis] = slice;
                    l[uAxis] = uCoord;
                    l[vAxis] = vCoord;
                    const int id = blocks[l[0] + kSection * l[2]
                                          + kSection * kSection * l[1]];
                    uint32_t k = 0;
                    // A face exists when this block is opaque terrain and the
                    // neighbour is not: air, or a block drawn by the vanilla
                    // translucent pass (water, glass), which does not occlude.
                    if (palette.solid(id)
                            && !palette.solid(at(l[0] + nd[0], l[1] + nd[1],
                                                 l[2] + nd[2]))) {
                        k = static_cast<uint32_t>(id);
                        ++faceCount;
                    }
                    key[j][i] = k;
                }
            }

            // Greedy merge: widest run first, then grow it downwards while the
            // whole row matches.
            for (int j = 0; j < kSection; ++j) {
                for (int i = 0; i < kSection; ++i) {
                    if (used[j][i] || key[j][i] == 0) continue;
                    const uint32_t k = key[j][i];

                    int w = 1;
                    while (i + w < kSection && !used[j][i + w] && key[j][i + w] == k) {
                        ++w;
                    }
                    int h = 1;
                    while (j + h < kSection) {
                        bool row = true;
                        for (int x = i; x < i + w; ++x) {
                            if (used[j + h][x] || key[j + h][x] != k) {
                                row = false;
                                break;
                            }
                        }
                        if (!row) break;
                        ++h;
                    }
                    for (int y = j; y < j + h; ++y) {
                        for (int x = i; x < i + w; ++x) used[y][x] = true;
                    }

                    // World position of this cell's (u=0,v=0) face corner.
                    float origin[3];
                    for (int a = 0; a < 3; ++a) {
                        int c = 0;
                        if (a == planeAxis) {
                            c = slice;
                        } else if (a == uAxis) {
                            c = uAscending ? i : kSection - 1 - i;
                        } else {
                            c = vAscending ? j : kSection - 1 - j;
                        }
                        const int baseCoord = a == 0 ? sx : (a == 1 ? sy : sz);
                        origin[a] = float(baseCoord + c) + b.origin[a];
                    }

                    const int id = static_cast<int>(k);
                    const float* rect = palette.faceUv[id][f];
                    const float* color = palette.colors[id];
                    const uint8_t cr = u8(color[0]);
                    const uint8_t cg = u8(color[1]);
                    const uint8_t cb = u8(color[2]);

                    for (int c = 0; c < 4; ++c) {
                        const float ku = kCornerUv[f][c][0];
                        const float kv = kCornerUv[f][c][1];
                        TerrainVertex v{};
                        for (int a = 0; a < 3; ++a) {
                            v.pos[a] = origin[a]
                                     + ku * float(w) * b.uDir[a]
                                     + kv * float(h) * b.vDir[a];
                        }
                        // Tile-space UV: the shader takes fract() of this, so a
                        // merged quad repeats the sprite once per block.
                        v.uv[0] = ku * float(w);
                        v.uv[1] = kv * float(h);
                        v.rect[0] = unorm16(rect[0]);
                        v.rect[1] = unorm16(rect[1]);
                        v.rect[2] = unorm16(rect[2]);
                        v.rect[3] = unorm16(rect[3]);
                        v.color[0] = cr;
                        v.color[1] = cg;
                        v.color[2] = cb;
                        v.color[3] = 255;
                        v.light[0] = kFullBright;
                        v.light[1] = kFullBright;
                        out.push_back(v);
                    }
                }
            }
        }
    }

    gLastFaceCount = faceCount;
    return out;
}

void triangulateQuads(const std::vector<TerrainVertex>& quads,
                      std::vector<VoxelVertex>& out) {
    out.clear();
    out.reserve(quads.size() / 4 * 6);
    const size_t quadCount = quads.size() / 4;
    for (size_t q = 0; q < quadCount; ++q) {
        const TerrainVertex* c = &quads[q * 4];
        // (0,1,2) + (0,2,3): the quad's CCW winding, split on the shared edge.
        static constexpr int kOrder[6] = {0, 1, 2, 0, 2, 3};
        for (int k = 0; k < 6; ++k) {
            const TerrainVertex& t = c[kOrder[k]];
            const float r0 = t.rect[0] / 65535.0f;
            const float r1 = t.rect[1] / 65535.0f;
            const float r2 = t.rect[2] / 65535.0f;
            const float r3 = t.rect[3] / 65535.0f;
            // Atlas coords from the tile-space UV. Only the path tracer's
            // colour path consumes these (it has no texture sampling).
            const float tu = tileFrac(t.uv[0]);
            const float tv = tileFrac(t.uv[1]);
            VoxelVertex v{};
            v.pos[0] = t.pos[0];
            v.pos[1] = t.pos[1];
            v.pos[2] = t.pos[2];
            std::memcpy(v.color, t.color, 4);
            v.uv[0] = r0 + tu * (r2 - r0);
            v.uv[1] = r1 + tv * (r3 - r1);
            v.light[0] = t.light[0];
            v.light[1] = t.light[1];
            out.push_back(v);
        }
    }
}

}  // namespace mcptracer::world
