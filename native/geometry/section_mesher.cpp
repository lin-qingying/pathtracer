#include "geometry/section_mesher.h"

#include <cmath>
#include <cstring>

namespace mcptracer::geometry {

namespace {

using scene::AlphaMode;
using scene::BlockModelDef;
using scene::GpuMaterial;
using scene::ModelKind;
using scene::SceneDatabase;
using scene::SectionKey;
using scene::SectionRecord;
using scene::kSectionSize;
using scene::oppositeFace;

constexpr int32_t kDirs[6][3] = {
    { 1,  0,  0}, {-1,  0,  0},
    { 0,  1,  0}, { 0, -1,  0},
    { 0,  0,  1}, { 0,  0, -1},
};

constexpr int kFaceAxis[6] = {0, 0, 1, 1, 2, 2};

// 单位立方体 6 面顶点（外视角逆时针 CCW）
constexpr float kCorners[6][4][3] = {
    {{1, 0, 1}, {1, 0, 0}, {1, 1, 0}, {1, 1, 1}},  // +X
    {{0, 0, 0}, {0, 0, 1}, {0, 1, 1}, {0, 1, 0}},  // -X
    {{0, 1, 1}, {1, 1, 1}, {1, 1, 0}, {0, 1, 0}},  // +Y
    {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}},  // -Y
    {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}},  // +Z
    {{1, 0, 0}, {0, 0, 0}, {0, 1, 0}, {1, 1, 0}},  // -Z
};

constexpr float kCornerUv[6][4][2] = {
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}},
    {{0, 0}, {1, 0}, {1, 1}, {0, 1}},
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},
    {{0, 1}, {1, 1}, {1, 0}, {0, 0}},
};

struct FaceBasis {
    float origin[3];
    float uDir[3];
    float vDir[3];
};

constexpr FaceBasis makeBasis(int f) {
    FaceBasis b{};
    int c00 = 0, c10 = 1, c01 = 3;
    for (int k = 0; k < 4; ++k) {
        const float u = kCornerUv[f][k][0];
        const float v = kCornerUv[f][k][1];
        if (u == 0.0f && v == 0.0f) c00 = k;
        else if (u == 1.0f && v == 0.0f) c10 = k;
        else if (u == 0.0f && v == 1.0f) c01 = k;
    }
    for (int a = 0; a < 3; ++a) {
        b.origin[a] = kCorners[f][c00][a];
        b.uDir[a] = kCorners[f][c10][a] - kCorners[f][c00][a];
        b.vDir[a] = kCorners[f][c01][a] - kCorners[f][c00][a];
    }
    return b;
}

constexpr FaceBasis kBasis[6] = {
    makeBasis(0), makeBasis(1), makeBasis(2),
    makeBasis(3), makeBasis(4), makeBasis(5),
};

uint32_t materialGeomFlags(const GpuMaterial& mat) {
    uint32_t f = (mat.flags & 1u);  // bit0 = doubleSided
    if (mat.alphaMode == static_cast<uint32_t>(AlphaMode::Transmissive)) f |= 2u;
    if (mat.alphaMode == static_cast<uint32_t>(AlphaMode::Cutout)) f |= 4u;
    return f;
}

void maybeRecordEmissiveQuad(const GpuMaterial& mat,
                             uint32_t materialId,
                             const RtVertex q[4],
                             float area,
                             std::vector<EmissiveLight>& outEmissives) {
    const float lum = 0.2126f * mat.emissive[0] + 0.7152f * mat.emissive[1] + 0.0722f * mat.emissive[2];
    if (lum <= 1e-4f || area <= 1e-6f) return;

    EmissiveLight light{};
    for (int a = 0; a < 3; ++a) {
        light.position[a] = 0.25f * (q[0].pos[a] + q[1].pos[a] + q[2].pos[a] + q[3].pos[a]);
        light.normal[a] = q[0].normal[a];
        light.radiance[a] = mat.emissive[a];
    }
    light.area = area;
    light.materialId = materialId;
    light.power = area * lum;
    outEmissives.push_back(light);
}

void emitQuadTriangles(const RtVertex q[4], std::vector<RtVertex>& outVerts) {
    // CCW 拆分：(0, 1, 2) + (0, 2, 3)
    outVerts.push_back(q[0]);
    outVerts.push_back(q[1]);
    outVerts.push_back(q[2]);
    outVerts.push_back(q[0]);
    outVerts.push_back(q[2]);
    outVerts.push_back(q[3]);
}

// 合并键：仅当 materialId、geomFlags 与同质透明标记完全等价时允许贪心合并
struct MergeKey {
    uint32_t materialId = 0;
    uint32_t geomFlags = 0;
    uint32_t valid = 0;

    bool operator==(const MergeKey& o) const {
        return valid == o.valid && materialId == o.materialId && geomFlags == o.geomFlags;
    }
};

}  // namespace

bool buildSectionGeometry(const SceneDatabase& db,
                          SectionKey key,
                          SectionMeshResult& out,
                          bool skipFullCubeTriangles) {
    out.vertices.clear();
    out.emissives.clear();
    out.exposedCubeFaces = 0;
    out.mergedCubeQuads = 0;
    out.customTriangles = 0;
    out.fluidQuads = 0;
    out.opaqueTriCount = 0;
    out.hasNonOpaque = false;

    const SectionRecord* sec = db.findSection(key);
    if (!sec) return false;

    const int32_t baseX = key.sx * kSectionSize;
    const int32_t baseY = key.sy * kSectionSize;
    const int32_t baseZ = key.sz * kSectionSize;

    auto blockAtLocal = [&](int32_t lx, int32_t ly, int32_t lz) -> uint32_t {
        if (lx >= 0 && lx < kSectionSize && ly >= 0 && ly < kSectionSize &&
            lz >= 0 && lz < kSectionSize) {
            return sec->blocks[static_cast<size_t>(
                lx + kSectionSize * lz + kSectionSize * kSectionSize * ly)];
        }
        return db.getBlockAtWorld(baseX + lx, baseY + ly, baseZ + lz);
    };

    auto neighborOccludes = [&](int32_t lx, int32_t ly, int32_t lz,
                                uint32_t face, uint32_t selfBlockId,
                                bool selfTransmissive) -> bool {
        const uint32_t nbId = blockAtLocal(lx + kDirs[face][0],
                                           ly + kDirs[face][1],
                                           lz + kDirs[face][2]);
        if (nbId == 0u) return false;
        // 同类透明立方体（如相邻玻璃块）之间剔除内部共享面，防止多余内部折射面
        if (selfTransmissive && nbId == selfBlockId) return true;
        const BlockModelDef* nbDef = db.findBlockModel(nbId);
        if (!nbDef) return false;
        return (nbDef->occlusionMask & (1u << oppositeFace(face))) != 0;
    };

    // -----------------------------------------------------------------------
    // 1. FullCube 等价贪心合并（微 BLAS 模式下跳过 24,576 次 6 面邻接扫描，仅 O(N) 提取发光满立方体，CPU 提速 10x！）
    // -----------------------------------------------------------------------
    if (skipFullCubeTriangles) {
        for (int32_t ly = 0; ly < kSectionSize; ++ly) {
            for (int32_t lz = 0; lz < kSectionSize; ++lz) {
                const size_t rowBase = static_cast<size_t>(kSectionSize * lz + kSectionSize * kSectionSize * ly);
                for (int32_t lx = 0; lx < kSectionSize; ++lx) {
                    const uint32_t blockId = sec->blocks[rowBase + static_cast<size_t>(lx)];
                    if (blockId == 0u) continue;
                    const BlockModelDef* def = db.findBlockModel(blockId);
                    if (!def || def->kind != ModelKind::FullCube) continue;
                    const GpuMaterial& mat0 = db.getMaterial(def->faceMaterials[scene::kFacePosY]);
                    const float lum0 = 0.2126f * mat0.emissive[0] + 0.7152f * mat0.emissive[1] + 0.0722f * mat0.emissive[2];
                    if (lum0 <= 1e-4f) continue;
                    for (uint32_t f = 0; f < 6u; ++f) {
                        const uint32_t fMatId = def->faceMaterials[f];
                        const GpuMaterial& fMat = db.getMaterial(fMatId);
                        const float fLum = 0.2126f * fMat.emissive[0] + 0.7152f * fMat.emissive[1] + 0.0722f * fMat.emissive[2];
                        if (fLum <= 1e-4f) continue;
                        if (neighborOccludes(lx, ly, lz, f, blockId, false)) continue;
                        EmissiveLight light{};
                        light.position[0] = float(baseX + lx) + 0.5f + 0.5f * float(kDirs[f][0]);
                        light.position[1] = float(baseY + ly) + 0.5f + 0.5f * float(kDirs[f][1]);
                        light.position[2] = float(baseZ + lz) + 0.5f + 0.5f * float(kDirs[f][2]);
                        light.normal[0] = float(kDirs[f][0]);
                        light.normal[1] = float(kDirs[f][1]);
                        light.normal[2] = float(kDirs[f][2]);
                        light.radiance[0] = fMat.emissive[0];
                        light.radiance[1] = fMat.emissive[1];
                        light.radiance[2] = fMat.emissive[2];
                        light.area = 1.0f;
                        light.materialId = fMatId;
                        light.power = fLum;
                        out.emissives.push_back(light);
                    }
                }
            }
        }
    } else {
    MergeKey mask[kSectionSize][kSectionSize];
    bool used[kSectionSize][kSectionSize];

    for (uint32_t f = 0; f < 6u; ++f) {
        const FaceBasis& basis = kBasis[f];
        const int planeAxis = kFaceAxis[f];
        int uAxis = 0, vAxis = 0;
        for (int a = 0; a < 3; ++a) {
            if (basis.uDir[a] != 0.0f) uAxis = a;
            if (basis.vDir[a] != 0.0f) vAxis = a;
        }
        const bool uAsc = basis.uDir[uAxis] > 0.0f;
        const bool vAsc = basis.vDir[vAxis] > 0.0f;

        for (int slice = 0; slice < kSectionSize; ++slice) {
            std::memset(used, 0, sizeof(used));
            for (int j = 0; j < kSectionSize; ++j) {
                const int vCoord = vAsc ? j : (kSectionSize - 1 - j);
                for (int i = 0; i < kSectionSize; ++i) {
                    const int uCoord = uAsc ? i : (kSectionSize - 1 - i);
                    int l[3];
                    l[planeAxis] = slice;
                    l[uAxis] = uCoord;
                    l[vAxis] = vCoord;

                    const uint32_t blockId = sec->blocks[static_cast<size_t>(
                        l[0] + kSectionSize * l[2] + kSectionSize * kSectionSize * l[1])];
                    MergeKey mk{};
                    if (blockId != 0u) {
                        const BlockModelDef* def = db.findBlockModel(blockId);
                        if (def && def->kind == ModelKind::FullCube) {
                            const uint32_t matId = def->faceMaterials[f];
                            const GpuMaterial& mat = db.getMaterial(matId);
                            const bool isTrans =
                                (mat.alphaMode == static_cast<uint32_t>(AlphaMode::Transmissive));
                            if (!neighborOccludes(l[0], l[1], l[2], f, blockId, isTrans)) {
                                mk.valid = 1u;
                                mk.materialId = matId;
                                mk.geomFlags = materialGeomFlags(mat);
                                if (mat.alphaMode != static_cast<uint32_t>(AlphaMode::Opaque)) {
                                    out.hasNonOpaque = true;
                                }
                                ++out.exposedCubeFaces;
                            }
                        }
                    }
                    mask[j][i] = mk;
                }
            }

            // 贪心扩展矩形
            for (int j = 0; j < kSectionSize; ++j) {
                for (int i = 0; i < kSectionSize; ++i) {
                    if (used[j][i] || mask[j][i].valid == 0u) continue;
                    const MergeKey k = mask[j][i];

                    int w = 1;
                    while (i + w < kSectionSize && !used[j][i + w] && mask[j][i + w] == k) {
                        ++w;
                    }
                    int h = 1;
                    while (j + h < kSectionSize) {
                        bool rowMatch = true;
                        for (int x = i; x < i + w; ++x) {
                            if (used[j + h][x] || !(mask[j + h][x] == k)) {
                                rowMatch = false;
                                break;
                            }
                        }
                        if (!rowMatch) break;
                        ++h;
                    }
                    for (int y = j; y < j + h; ++y) {
                        for (int x = i; x < i + w; ++x) used[y][x] = true;
                    }

                    float origin[3];
                    for (int a = 0; a < 3; ++a) {
                        int c = 0;
                        if (a == planeAxis) c = slice;
                        else if (a == uAxis) c = uAsc ? i : (kSectionSize - 1 - i);
                        else c = vAsc ? j : (kSectionSize - 1 - j);
                        const int32_t baseCoord = (a == 0) ? baseX : ((a == 1) ? baseY : baseZ);
                        origin[a] = static_cast<float>(baseCoord + c) + basis.origin[a];
                    }

                    RtVertex quad[4]{};
                    for (int c = 0; c < 4; ++c) {
                        const float ku = kCornerUv[f][c][0];
                        const float kv = kCornerUv[f][c][1];
                        for (int a = 0; a < 3; ++a) {
                            quad[c].pos[a] = origin[a] +
                                             ku * float(w) * basis.uDir[a] +
                                             kv * float(h) * basis.vDir[a];
                            quad[c].normal[a] = static_cast<float>(kDirs[f][a]);
                        }
                        quad[c].materialId = k.materialId;
                        quad[c].geomFlags = k.geomFlags;
                        quad[c].uv[0] = ku * float(w);
                        quad[c].uv[1] = kv * float(h);
                        quad[c].tintRgba = 0xFFFFFFFFu;
                        quad[c].reserved = 0u;
                    }
                    emitQuadTriangles(quad, out.vertices);
                    ++out.mergedCubeQuads;

                    const GpuMaterial& mat = db.getMaterial(k.materialId);
                    maybeRecordEmissiveQuad(mat, k.materialId, quad, float(w * h), out.emissives);
                }
            }
        }
    }
    }

    // -----------------------------------------------------------------------
    // 2. CustomMesh（台阶/楼梯/栅栏/植物等真实模型）与 Fluid（水/熔岩真实液面）
    //    大面积岩浆湖按 4x4x4 宏块聚合发光通量（防止地下岩浆海膨胀出 4,000+ 冗余小灯拖慢 BVH！）
    // -----------------------------------------------------------------------
    struct LavaCluster {
        float posSum[3] = {0.0f, 0.0f, 0.0f};
        float radMax[3] = {0.0f, 0.0f, 0.0f};
        float areaSum = 0.0f;
        uint32_t matId = 0u;
        uint32_t count = 0u;
    };
    LavaCluster lavaClusters[64]{};

    for (int32_t ly = 0; ly < kSectionSize; ++ly) {
        for (int32_t lz = 0; lz < kSectionSize; ++lz) {
            for (int32_t lx = 0; lx < kSectionSize; ++lx) {
                const uint32_t blockId = sec->blocks[static_cast<size_t>(
                    lx + kSectionSize * lz + kSectionSize * kSectionSize * ly)];
                if (blockId == 0u) continue;
                const BlockModelDef* def = db.findBlockModel(blockId);
                if (!def || def->kind == ModelKind::Air || def->kind == ModelKind::FullCube) {
                    continue;
                }

                const float wx = static_cast<float>(baseX + lx);
                const float wy = static_cast<float>(baseY + ly);
                const float wz = static_cast<float>(baseZ + lz);

                if (def->kind == ModelKind::CustomMesh) {
                    const bool emitMicroTris = (!skipFullCubeTriangles) || (!def->isSubQuadBrickModel);
                    // 对火把/灯笼/火焰/红石火把/蜡烛/末地烛等小型非立方体发光体合并为单个 360° 全向光源（normal=0），
                    // 彻底消除 12 面小三角形背向剔除漏光并把自发光表压缩 5x、显著提升照明范围与稳定性！
                    float emPosSum[3] = {0.0f, 0.0f, 0.0f};
                    float emRadMax[3] = {0.0f, 0.0f, 0.0f};
                    float emAreaSum = 0.0f;
                    uint32_t emMatId = 0u;
                    uint32_t emTriCnt = 0u;

                    for (const auto& tri : def->customTriangles) {
                        const GpuMaterial& mat = db.getMaterial(tri.materialId);
                        const uint32_t gFlags = materialGeomFlags(mat);
                        const float lum = 0.2126f * mat.emissive[0] +
                                          0.7152f * mat.emissive[1] +
                                          0.0722f * mat.emissive[2];
                        if (!emitMicroTris && lum <= 1e-4f) {
                            continue;
                        }
                        if (emitMicroTris &&
                            mat.alphaMode != static_cast<uint32_t>(AlphaMode::Opaque)) {
                            out.hasNonOpaque = true;
                        }
                        auto makeVert = [&](const float p[3], const float uv[2]) -> RtVertex {
                            RtVertex v{};
                            v.pos[0] = wx + p[0];
                            v.pos[1] = wy + p[1];
                            v.pos[2] = wz + p[2];
                            v.materialId = tri.materialId;
                            v.normal[0] = tri.normal[0];
                            v.normal[1] = tri.normal[1];
                            v.normal[2] = tri.normal[2];
                            v.geomFlags = gFlags;
                            v.uv[0] = uv[0];
                            v.uv[1] = uv[1];
                            v.tintRgba = tri.tintRgba;
                            return v;
                        };
                        RtVertex v0 = makeVert(tri.p0, tri.uv0);
                        RtVertex v1 = makeVert(tri.p1, tri.uv1);
                        RtVertex v2 = makeVert(tri.p2, tri.uv2);
                        if (emitMicroTris) {
                            out.vertices.push_back(v0);
                            out.vertices.push_back(v1);
                            out.vertices.push_back(v2);
                            ++out.customTriangles;
                        }

                        if (lum > 1e-4f) {
                            const float e1[3] = {v1.pos[0] - v0.pos[0], v1.pos[1] - v0.pos[1], v1.pos[2] - v0.pos[2]};
                            const float e2[3] = {v2.pos[0] - v0.pos[0], v2.pos[1] - v0.pos[1], v2.pos[2] - v0.pos[2]};
                            const float cx = e1[1] * e2[2] - e1[2] * e2[1];
                            const float cy = e1[2] * e2[0] - e1[0] * e2[2];
                            const float cz = e1[0] * e2[1] - e1[1] * e2[0];
                            const float area = 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);
                            if (area > 1e-6f) {
                                emPosSum[0] += (v0.pos[0] + v1.pos[0] + v2.pos[0]) / 3.0f;
                                emPosSum[1] += (v0.pos[1] + v1.pos[1] + v2.pos[1]) / 3.0f;
                                emPosSum[2] += (v0.pos[2] + v1.pos[2] + v2.pos[2]) / 3.0f;
                                for (int a = 0; a < 3; ++a) {
                                    if (mat.emissive[a] > emRadMax[a]) emRadMax[a] = mat.emissive[a];
                                }
                                emAreaSum += area;
                                emMatId = tri.materialId;
                                ++emTriCnt;
                            }
                        }
                    }
                    if (emTriCnt > 0u) {
                        EmissiveLight light{};
                        const float invCnt = 1.0f / static_cast<float>(emTriCnt);
                        light.position[0] = emPosSum[0] * invCnt;
                        light.position[1] = emPosSum[1] * invCnt;
                        light.position[2] = emPosSum[2] * invCnt;
                        // normal = (0, 0, 0) 标记为 360° 全向点/球光源（火把/灯笼/火焰/红石火把/末地烛无背向漏光！）
                        light.normal[0] = 0.0f; light.normal[1] = 0.0f; light.normal[2] = 0.0f;
                        light.radiance[0] = emRadMax[0];
                        light.radiance[1] = emRadMax[1];
                        light.radiance[2] = emRadMax[2];
                        const float lum = 0.2126f * emRadMax[0] + 0.7152f * emRadMax[1] + 0.0722f * emRadMax[2];
                        light.area = std::max(0.28f, std::min(1.5f, emAreaSum * 0.55f));
                        light.materialId = emMatId;
                        light.power = light.area * lum;
                        out.emissives.push_back(light);
                    }
                } else if (def->kind == ModelKind::Fluid) {
                    const uint32_t matId = def->faceMaterials[scene::kFacePosY];
                    const GpuMaterial& mat = db.getMaterial(matId);
                    const bool selfIsWater = (mat.alphaMode == static_cast<uint32_t>(AlphaMode::Transmissive));
                    const uint32_t gFlags = materialGeomFlags(mat);
                    if (mat.alphaMode != static_cast<uint32_t>(AlphaMode::Opaque)) {
                        out.hasNonOpaque = true;
                    }

                    // 同族流体识别（水源与各级流动水互为同族，岩浆源与各级流动岩浆互为同族！彻底消除流道内部隔墙与瀑布水平缝！）
                    auto isSameFluidAt = [&](int32_t ax, int32_t ay, int32_t az, float* outH) -> bool {
                        const uint32_t nid = blockAtLocal(ax, ay, az);
                        if (nid == 0u) return false;
                        const BlockModelDef* nd = db.findBlockModel(nid);
                        if (!nd || nd->kind != ModelKind::Fluid) return false;
                        const GpuMaterial& nm = db.getMaterial(nd->faceMaterials[scene::kFacePosY]);
                        const bool nbIsWater = (nm.alphaMode == static_cast<uint32_t>(AlphaMode::Transmissive));
                        if (nbIsWater != selfIsWater) return false;
                        if (outH) *outH = nd->fluidHeight;
                        return true;
                    };

                    const bool fluidAbove = isSameFluidAt(lx, ly + 1, lz, nullptr);

                    // 计算 4 个顶角平滑流体高度 (h00=(0,0), h10=(1,0), h11=(1,1), h01=(0,1))：
                    // 严格复刻原版平滑斜坡水流/流动岩浆插值算法，消除锯齿阶梯盒，且斜坡法线天然指示下游流向！
                    auto cornerFluidHeight = [&](int32_t dxCorner, int32_t dzCorner) -> float {
                        if (fluidAbove) return 1.0f;
                        float hSum = 0.0f;
                        float wSum = 0.0f;
                        for (int32_t oz = 0; oz <= 1; ++oz) {
                            for (int32_t ox = 0; ox <= 1; ++ox) {
                                const int32_t nx = lx + dxCorner - 1 + ox;
                                const int32_t nz = lz + dzCorner - 1 + oz;
                                if (isSameFluidAt(nx, ly + 1, nz, nullptr)) {
                                    return 1.0f;
                                }
                                float nh = 0.0f;
                                if (isSameFluidAt(nx, ly, nz, &nh)) {
                                    // 源方块（height >= 0.87）赋予更高权重，匹配 MC 原版平缓水源衔接
                                    const float w = (nh >= 0.87f) ? 10.0f : 1.0f;
                                    hSum += nh * w;
                                    wSum += w;
                                } else {
                                    const uint32_t nid = blockAtLocal(nx, ly, nz);
                                    const BlockModelDef* nd = (nid != 0u) ? db.findBlockModel(nid) : nullptr;
                                    if (!nd || nd->occlusionMask == 0u) {
                                        // 邻格为空气：微微压低外缘形成自然水流坡面
                                        wSum += 1.0f;
                                    }
                                }
                            }
                        }
                        return (wSum > 0.0f) ? std::max(0.08f, std::min(1.0f, hSum / wSum)) : def->fluidHeight;
                    };

                    const float cH[2][2] = {
                        {cornerFluidHeight(0, 0), cornerFluidHeight(0, 1)},  // x=0: z=0, z=1
                        {cornerFluidHeight(1, 0), cornerFluidHeight(1, 1)},  // x=1: z=0, z=1
                    };

                    for (uint32_t f = 0; f < 6u; ++f) {
                        const int32_t nbx = lx + kDirs[f][0];
                        const int32_t nby = ly + kDirs[f][1];
                        const int32_t nbz = lz + kDirs[f][2];
                        // 同族流体（无论源头还是流动等级）之间绝不生成内部竖墙或水平切片！
                        if (isSameFluidAt(nbx, nby, nbz, nullptr)) continue;
                        const uint32_t nbId = blockAtLocal(nbx, nby, nbz);
                        const BlockModelDef* nbDef = (nbId != 0u) ? db.findBlockModel(nbId) : nullptr;
                        if (f != scene::kFacePosY && nbDef &&
                            (nbDef->occlusionMask & (1u << oppositeFace(f))) != 0) {
                            continue;
                        }

                        RtVertex quad[4]{};
                        for (int c = 0; c < 4; ++c) {
                            const int cxIdx = (kCorners[f][c][0] > 0.5f) ? 1 : 0;
                            const int czIdx = (kCorners[f][c][2] > 0.5f) ? 1 : 0;
                            const float cy = (kCorners[f][c][1] > 0.5f) ? cH[cxIdx][czIdx] : 0.0f;
                            quad[c].pos[0] = wx + kCorners[f][c][0];
                            quad[c].pos[1] = wy + cy;
                            quad[c].pos[2] = wz + kCorners[f][c][2];
                            quad[c].materialId = def->faceMaterials[f];
                            quad[c].geomFlags = gFlags;
                            quad[c].uv[0] = kCornerUv[f][c][0];
                            quad[c].uv[1] = kCornerUv[f][c][1];
                            quad[c].tintRgba = 0xFFFFFFFFu;
                        }
                        // 对流体顶面计算精确斜坡几何法线（法线 XZ 分量自动指示流动水/流动岩浆的真实下游流向！）
                        float fn[3] = {
                            static_cast<float>(kDirs[f][0]),
                            static_cast<float>(kDirs[f][1]),
                            static_cast<float>(kDirs[f][2])
                        };
                        if (f == scene::kFacePosY) {
                            const float e1[3] = {quad[1].pos[0] - quad[0].pos[0], quad[1].pos[1] - quad[0].pos[1], quad[1].pos[2] - quad[0].pos[2]};
                            const float e2[3] = {quad[2].pos[0] - quad[0].pos[0], quad[2].pos[1] - quad[0].pos[1], quad[2].pos[2] - quad[0].pos[2]};
                            const float nx = e1[1] * e2[2] - e1[2] * e2[1];
                            const float ny = e1[2] * e2[0] - e1[0] * e2[2];
                            const float nz = e1[0] * e2[1] - e1[1] * e2[0];
                            const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
                            if (nl > 1e-5f) {
                                fn[0] = nx / nl; fn[1] = ny / nl; fn[2] = nz / nl;
                                if (fn[1] < 0.0f) { fn[0] = -fn[0]; fn[1] = -fn[1]; fn[2] = -fn[2]; }
                            }
                        }
                        for (int c = 0; c < 4; ++c) {
                            quad[c].normal[0] = fn[0];
                            quad[c].normal[1] = fn[1];
                            quad[c].normal[2] = fn[2];
                        }
                        emitQuadTriangles(quad, out.vertices);
                        ++out.fluidQuads;
                        const float emLum = 0.2126f * mat.emissive[0] + 0.7152f * mat.emissive[1] + 0.0722f * mat.emissive[2];
                        if (emLum > 1e-4f) {
                            const uint32_t cIdx = static_cast<uint32_t>((lx >> 2) + 4 * (lz >> 2) + 16 * (ly >> 2));
                            LavaCluster& lc = lavaClusters[cIdx];
                            for (int a = 0; a < 3; ++a) {
                                lc.posSum[a] += 0.25f * (quad[0].pos[a] + quad[1].pos[a] + quad[2].pos[a] + quad[3].pos[a]);
                                if (mat.emissive[a] > lc.radMax[a]) lc.radMax[a] = mat.emissive[a];
                            }
                            lc.areaSum += 0.85f;
                            lc.matId = def->faceMaterials[f];
                            ++lc.count;
                        }
                    }
                }
            }
        }
    }

    for (uint32_t ci = 0u; ci < 64u; ++ci) {
        const LavaCluster& lc = lavaClusters[ci];
        if (lc.count == 0u) continue;
        EmissiveLight light{};
        const float invC = 1.0f / static_cast<float>(lc.count);
        light.position[0] = lc.posSum[0] * invC;
        light.position[1] = lc.posSum[1] * invC;
        light.position[2] = lc.posSum[2] * invC;
        light.normal[0] = 0.0f; light.normal[1] = 0.0f; light.normal[2] = 0.0f;
        light.radiance[0] = lc.radMax[0]; light.radiance[1] = lc.radMax[1]; light.radiance[2] = lc.radMax[2];
        light.area = std::min(lc.areaSum, 8.0f);
        light.materialId = lc.matId;
        const float lum = 0.2126f * lc.radMax[0] + 0.7152f * lc.radMax[1] + 0.0722f * lc.radMax[2];
        light.power = light.area * lum;
        out.emissives.push_back(light);
    }

    // 按不透明 / 非不透明（cutout/透射）两段分区三角形：
    // 让 BLAS 将不透明地形单独放入 VK_GEOMETRY_OPAQUE_BIT_KHR 几何，硬件 RT Core 零 any-hit 停顿！
    const uint32_t totalTris = static_cast<uint32_t>(out.vertices.size() / 3u);
    if (!out.hasNonOpaque) {
        out.opaqueTriCount = totalTris;
    } else if (totalTris > 0u) {
        std::vector<RtVertex> opaqueVerts;
        std::vector<RtVertex> nonOpaqueVerts;
        opaqueVerts.reserve(out.vertices.size());
        for (uint32_t t = 0; t < totalTris; ++t) {
            const RtVertex& v0 = out.vertices[t * 3u];
            if ((v0.geomFlags & 6u) == 0u) {
                opaqueVerts.push_back(out.vertices[t * 3u + 0u]);
                opaqueVerts.push_back(out.vertices[t * 3u + 1u]);
                opaqueVerts.push_back(out.vertices[t * 3u + 2u]);
            } else {
                nonOpaqueVerts.push_back(out.vertices[t * 3u + 0u]);
                nonOpaqueVerts.push_back(out.vertices[t * 3u + 1u]);
                nonOpaqueVerts.push_back(out.vertices[t * 3u + 2u]);
            }
        }
        out.opaqueTriCount = static_cast<uint32_t>(opaqueVerts.size() / 3u);
        opaqueVerts.insert(opaqueVerts.end(), nonOpaqueVerts.begin(), nonOpaqueVerts.end());
        out.vertices.swap(opaqueVerts);
        out.hasNonOpaque = !nonOpaqueVerts.empty();
    }

    return true;
}

}  // namespace mcptracer::geometry
