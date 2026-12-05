// Offline verification of the greedy section mesher.
//
// No GPU, no game: a deterministic synthetic world is fed through the real
// SectionManager, then every meshed section is compared against an independent
// oracle that enumerates exposed unit faces straight from SectionManager.
//
// What is actually asserted:
//   1. coverage  - the merged quads cover exactly the exposed unit faces, once
//                  each, with no face left out and no face duplicated;
//   2. winding   - every quad's geometric normal (from its vertex order) points
//                  at the air side, i.e. faces are not inside-out;
//   3. merging    - a 16x16 slab collapses to one quad per side;
//   4. culling    - a section buried inside solid blocks emits nothing;
//   5. translation - the same terrain meshes identically at positive and at
//                  negative coordinates (this is the check that catches the
//                  negative-coordinate block lookup), and
//   6. cost       - face/quad counts, forwarded so the view-distance budget is
//                  a measurement instead of a guess.
#include "mcptracer/section_manager.h"
#include "mcptracer/voxel_mesh.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <tuple>
#include <vector>

using mcptracer::world::Face;
using mcptracer::world::Palette;
using mcptracer::world::SectionManager;
using mcptracer::world::TerrainVertex;

namespace {

constexpr int kSec = 16;
using Blocks = std::array<int8_t, kSec * kSec * kSec>;

int gFailures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::printf("  FAIL  %s\n", what);
        ++gFailures;
    }
}

Palette makePalette() {
    Palette p;
    p.set(1, 0.20f, 0.75f, 0.25f);  // grass
    p.set(2, 0.55f, 0.55f, 0.58f);  // stone
    p.set(3, 0.10f, 0.30f, 0.80f);  // water
    p.set(4, 0.25f, 0.50f, 0.20f);  // leaves
    for (int id = 1; id < 5; ++id) {
        for (int f = 0; f < 6; ++f) {
            // Distinct rect per (id, face) so a wrong face/rect pairing shows up
            // in the UV assertions instead of passing by accident.
            const float u0 = 0.0625f * float((id * 6 + f) % 16);
            const float v0 = 0.0625f * float((id * 6 + f) / 16);
            p.setFaceUv(id, f, u0, v0, u0 + 0.0625f, v0 + 0.0625f);
        }
    }
    return p;
}

// ---------------------------------------------------------------------------
// Synthetic world
// ---------------------------------------------------------------------------

uint32_t hash3(int x, int y, int z) {
    uint32_t h = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u
               ^ uint32_t(z) * 83492791u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

// Terrain crosses y = 0 on purpose: half of it is at negative coordinates,
// which is what the block lookup used to get wrong.
int terrainHeight(int x, int z) {
    return int(6.0 * std::sin(x * 0.13) + 5.0 * std::cos(z * 0.17)
               + 4.0 * std::sin((x + z) * 0.05));
}

int8_t blockAt(int x, int y, int z) {
    const int h = terrainHeight(x, z);
    // Sparse trees: a trunk plus a small canopy, so exposed faces of a
    // non-terrain block type are part of the comparison too.
    const int tx = x >= 0 ? x % 11 : 11 - ((-x) % 11);
    const int tz = z >= 0 ? z % 11 : 11 - ((-z) % 11);
    if (tx == 0 && tz == 0 && (hash3(x / 11, 3, z / 11) % 7) == 0) {
        if (y > h && y <= h + 4) return 4;  // trunk / canopy proxy
    }
    if (y <= h) {
        if (y < h - 2 && (hash3(x, y, z) % 101) == 0) return 0;  // cave
        return y == h ? int8_t(1) : int8_t(2);
    }
    if (y <= -3) return 3;  // water
    return 0;
}

struct Fixture {
    SectionManager mgr;
    Palette palette = makePalette();
    std::map<std::tuple<int, int, int>, Blocks> blocks;  // key: block origin

    Fixture() { mgr.setPalette(palette); }

    void add(int sx, int sy, int sz, const Blocks& b) {
        blocks[std::make_tuple(sx, sy, sz)] = b;
        mgr.setSection(sx, sy, sz, b.data());
    }

    const Blocks& at(int sx, int sy, int sz) const {
        return blocks.at(std::make_tuple(sx, sy, sz));
    }
};

// One 16^3 section of the synthetic world. `terrainX/Z` is where this section
// sits in terrain space, independent of where it is placed in world space.
Blocks sectionBlocks(int secX, int secY, int secZ, int terrainX, int terrainZ) {
    Blocks b{};
    for (int y = 0; y < kSec; ++y) {
        for (int z = 0; z < kSec; ++z) {
            for (int x = 0; x < kSec; ++x) {
                b[x + kSec * z + kSec * kSec * y] =
                    blockAt(terrainX + secX * kSec + x,
                            secY * kSec + y,
                            terrainZ + secZ * kSec + z);
            }
        }
    }
    return b;
}

using FaceKey = std::tuple<int, int, int, int>;  // face, block x, y, z

// Oracle: every exposed unit face of a section, read straight from the manager.
std::set<FaceKey> oracleFaces(const SectionManager& mgr, int sx, int sy, int sz) {
    static const int dirs[6][3] = {
        {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    std::set<FaceKey> out;
    for (int y = 0; y < kSec; ++y)
    for (int z = 0; z < kSec; ++z)
    for (int x = 0; x < kSec; ++x) {
        const int wx = sx + x, wy = sy + y, wz = sz + z;
        if (mgr.getBlock(wx, wy, wz) == 0) continue;
        for (int f = 0; f < 6; ++f) {
            if (mgr.getBlock(wx + dirs[f][0], wy + dirs[f][1], wz + dirs[f][2]) == 0) {
                out.insert(FaceKey(f, wx, wy, wz));
            }
        }
    }
    return out;
}

// Expands the merged quads back into unit faces, and checks the winding at the
// same time: the normal implied by the vertex order must point into air.
std::set<FaceKey> quadFaces(const SectionManager& mgr,
                            const std::vector<TerrainVertex>& mesh,
                            int& windingErrors) {
    std::set<FaceKey> out;
    const size_t quads = mesh.size() / 4;
    for (size_t q = 0; q < quads; ++q) {
        const TerrainVertex* v = &mesh[q * 4];
        const float e1[3] = {v[1].pos[0] - v[0].pos[0], v[1].pos[1] - v[0].pos[1],
                             v[1].pos[2] - v[0].pos[2]};
        const float e2[3] = {v[2].pos[0] - v[0].pos[0], v[2].pos[1] - v[0].pos[1],
                             v[2].pos[2] - v[0].pos[2]};
        const float n[3] = {e1[1] * e2[2] - e1[2] * e2[1],
                            e1[2] * e2[0] - e1[0] * e2[2],
                            e1[0] * e2[1] - e1[1] * e2[0]};

        int axis = -1;
        for (int a = 0; a < 3; ++a) {
            if (n[a] != 0.0f) {
                if (axis != -1) { axis = -2; break; }  // not axis aligned
                axis = a;
            }
        }
        if (axis < 0) { ++windingErrors; continue; }
        const int sign = n[axis] > 0.0f ? 1 : -1;
        const int face = axis * 2 + (sign > 0 ? 0 : 1);

        const float plane = v[0].pos[axis];
        const int blockPlane = int(std::lround(plane)) - (sign > 0 ? 1 : 0);
        const int outside = (face % 2 == 0) ? 1 : -1;

        int lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
        for (int a = 0; a < 3; ++a) {
            float mn = v[0].pos[a], mx = v[0].pos[a];
            for (int k = 1; k < 4; ++k) {
                if (v[k].pos[a] < mn) mn = v[k].pos[a];
                if (v[k].pos[a] > mx) mx = v[k].pos[a];
            }
            lo[a] = int(std::lround(mn));
            hi[a] = int(std::lround(mx));
        }

        int inPlane[2] = {-1, -1};
        int n2 = 0;
        for (int a = 0; a < 3; ++a) {
            if (a != axis) inPlane[n2++] = a;
        }
        for (int u = lo[inPlane[0]]; u < hi[inPlane[0]]; ++u) {
            for (int w = lo[inPlane[1]]; w < hi[inPlane[1]]; ++w) {
                int c[3];
                c[axis] = blockPlane;
                c[inPlane[0]] = u;
                c[inPlane[1]] = w;
                out.insert(FaceKey(face, c[0], c[1], c[2]));

                // Air on the side the normal points to, solid behind it. An
                // inside-out quad shows up here as "air behind the face".
                int outPos[3] = {c[0], c[1], c[2]};
                outPos[axis] += outside;
                if (mgr.getBlock(outPos[0], outPos[1], outPos[2]) != 0
                        || mgr.getBlock(c[0], c[1], c[2]) == 0) {
                    ++windingErrors;
                }
            }
        }
    }
    return out;
}

std::vector<TerrainVertex> meshOf(Fixture& fx, int sx, int sy, int sz) {
    const Blocks& b = fx.at(sx, sy, sz);
    auto gb = [&fx](int x, int y, int z) { return fx.mgr.getBlock(x, y, z); };
    return mcptracer::world::buildSectionMesh(b.data(), sx, sy, sz, fx.palette, gb);
}

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

void testSingleBlock() {
    std::printf("[single block]\n");
    Fixture fx;
    Blocks b{};
    b[8 + kSec * 8 + kSec * kSec * 8] = 2;
    fx.add(0, 0, 0, b);
    auto mesh = meshOf(fx, 0, 0, 0);
    check(mcptracer::world::gLastFaceCount == 6, "6 exposed faces");
    check(mesh.size() == 24, "24 vertices");
    int wind = 0;
    auto faces = quadFaces(fx.mgr, mesh, wind);
    check(faces == oracleFaces(fx.mgr, 0, 0, 0), "coverage matches oracle");
    check(wind == 0, "winding points outward");
}

void testSlab() {
    std::printf("[flat 16x16 slab]\n");
    Fixture fx;
    Blocks b{};
    for (int z = 0; z < kSec; ++z) {
        for (int x = 0; x < kSec; ++x) b[x + kSec * z + kSec * kSec * 8] = 1;
    }
    fx.add(0, 0, 0, b);
    auto mesh = meshOf(fx, 0, 0, 0);
    // A 16x16 plane: 256 top + 256 bottom + 4 sides of 16 = 576 unit faces.
    check(mcptracer::world::gLastFaceCount == 576, "576 exposed faces");
    check(mesh.size() == 6 * 4, "6 quads (one per side)");

    // The top quad must repeat the sprite 16x16 times, and its atlas rect must
    // be the +Y rect of grass.
    bool foundTop = false;
    for (size_t q = 0; q < mesh.size() / 4; ++q) {
        const TerrainVertex* v = &mesh[q * 4];
        bool allTop = true;
        for (int k = 0; k < 4; ++k) {
            if (v[k].pos[1] != 9.0f) allTop = false;
        }
        if (!allTop) continue;
        foundTop = true;
        float maxU = 0.0f, maxV = 0.0f;
        for (int k = 0; k < 4; ++k) {
            if (v[k].uv[0] > maxU) maxU = v[k].uv[0];
            if (v[k].uv[1] > maxV) maxV = v[k].uv[1];
        }
        check(maxU == 16.0f && maxV == 16.0f, "top quad tiles 16x16");
        const float* rect = fx.palette.faceUv[1][2];
        const float tol = 1.0f / 65535.0f;
        check(std::fabs(v[0].rect[0] / 65535.0f - rect[0]) <= tol
              && std::fabs(v[0].rect[2] / 65535.0f - rect[2]) <= tol,
              "top quad carries the +Y atlas rect");
    }
    check(foundTop, "top quad present");

    int wind = 0;
    auto faces = quadFaces(fx.mgr, mesh, wind);
    check(faces == oracleFaces(fx.mgr, 0, 0, 0), "coverage matches oracle");
    check(wind == 0, "winding points outward");

    // The path tracer consumes the same quads as triangles. Its BLAS has no
    // index buffer, so the expansion has to keep the outward winding of the
    // quad it came from.
    std::vector<mcptracer::world::VoxelVertex> tris;
    mcptracer::world::triangulateQuads(mesh, tris);
    check(tris.size() == mesh.size() / 4 * 6, "6 triangle vertices per quad");

    auto normalOf = [](const float* p0, const float* p1, const float* p2, float* n) {
        const float e1[3] = {p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]};
        const float e2[3] = {p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]};
        n[0] = e1[1] * e2[2] - e1[2] * e2[1];
        n[1] = e1[2] * e2[0] - e1[0] * e2[2];
        n[2] = e1[0] * e2[1] - e1[1] * e2[0];
    };
    int badTriangles = 0;
    for (size_t q = 0; q < mesh.size() / 4; ++q) {
        const TerrainVertex* v = &mesh[q * 4];
        float qn[3];
        normalOf(v[0].pos, v[1].pos, v[2].pos, qn);
        for (int t = 0; t < 2; ++t) {
            const mcptracer::world::VoxelVertex* p = &tris[q * 6 + size_t(t) * 3];
            float tn[3];
            normalOf(p[0].pos, p[1].pos, p[2].pos, tn);
            if (tn[0] * qn[0] + tn[1] * qn[1] + tn[2] * qn[2] <= 0.0f) ++badTriangles;
        }
    }
    check(badTriangles == 0, "triangles keep the quad winding");
}

void testBuried() {
    std::printf("[buried section]\n");
    Fixture fx;
    Blocks solid{};
    solid.fill(2);
    for (int sy = -1; sy <= 1; ++sy)
        for (int sz = -1; sz <= 1; ++sz)
            for (int sx = -1; sx <= 1; ++sx) fx.add(sx * kSec, sy * kSec, sz * kSec, solid);
    auto mesh = meshOf(fx, 0, 0, 0);
    check(mcptracer::world::gLastFaceCount == 0, "no exposed faces");
    check(mesh.empty(), "empty mesh");
}

void testTerrainRegion(bool negative) {
    std::printf("[terrain region, %s coordinates]\n", negative ? "negative" : "positive");
    Fixture fx;
    const int chunks = 3;
    const int secY0 = -3, secY1 = 3;  // y from -48 to 47: crosses zero
    const int worldShift = negative ? -512 : 0;
    const int baseSec = worldShift / kSec;

    for (int sy = secY0; sy <= secY1; ++sy)
        for (int sz = 0; sz < chunks; ++sz)
            for (int sx = 0; sx < chunks; ++sx) {
                const Blocks b = sectionBlocks(sx, sy, sz, 0, 0);
                fx.add((baseSec + sx) * kSec, sy * kSec, (baseSec + sz) * kSec, b);
            }

    uint64_t faces = 0, quads = 0, windErrors = 0;
    bool coverage = true;
    std::vector<uint64_t> perSection;  // faces*1e6 + quads, for the A/B compare

    for (int sy = secY0; sy <= secY1; ++sy)
        for (int sz = 0; sz < chunks; ++sz)
            for (int sx = 0; sx < chunks; ++sx) {
                const int ox = (baseSec + sx) * kSec;
                const int oy = sy * kSec;
                const int oz = (baseSec + sz) * kSec;
                auto mesh = meshOf(fx, ox, oy, oz);
                const uint64_t f = mcptracer::world::gLastFaceCount;
                const uint64_t q = mesh.size() / 4;
                faces += f;
                quads += q;
                perSection.push_back(f * 1000000ull + q);
                int wind = 0;
                if (quadFaces(fx.mgr, mesh, wind) != oracleFaces(fx.mgr, ox, oy, oz)) {
                    coverage = false;
                }
                windErrors += uint64_t(wind);
            }

    check(coverage, "coverage matches oracle on every section");
    check(windErrors == 0, "winding points outward");

    const double naiveVerts = double(faces) * 4.0;
    const double quadVerts = double(quads) * 4.0;
    std::printf("  faces %llu, quads %llu, merge %.2fx\n",
                (unsigned long long)faces, (unsigned long long)quads,
                quads ? double(faces) / double(quads) : 0.0);
    std::printf("  vertices: one-quad-per-face %.2fM (%.0f MiB) -> greedy %.2fM (%.0f MiB)\n",
                naiveVerts / 1e6, naiveVerts * 28.0 / (1024.0 * 1024.0),
                quadVerts / 1e6, quadVerts * 36.0 / (1024.0 * 1024.0));

    // Translation invariance: identical geometry, shifted.
    if (!negative) {
        return;
    }
    Fixture pos;
    for (int sy = secY0; sy <= secY1; ++sy)
        for (int sz = 0; sz < chunks; ++sz)
            for (int sx = 0; sx < chunks; ++sx) {
                const Blocks b = sectionBlocks(sx, sy, sz, 0, 0);
                pos.add(sx * kSec, sy * kSec, sz * kSec, b);
            }
    size_t i = 0;
    bool same = true;
    for (int sy = secY0; sy <= secY1; ++sy)
        for (int sz = 0; sz < chunks; ++sz)
            for (int sx = 0; sx < chunks; ++sx) {
                auto mesh = meshOf(pos, sx * kSec, sy * kSec, sz * kSec);
                const uint64_t f = mcptracer::world::gLastFaceCount;
                const uint64_t q = mesh.size() / 4;
                if (f * 1000000ull + q != perSection[i++]) same = false;
            }
    check(same, "same face/quad count at positive and negative coordinates");
}

}  // namespace

int main() {
    testSingleBlock();
    testSlab();
    testBuried();
    testTerrainRegion(false);
    testTerrainRegion(true);

    if (gFailures == 0) {
        std::printf("mesh test: all checks passed\n");
        return 0;
    }
    std::printf("mesh test: %d check(s) failed\n", gFailures);
    return 1;
}
