// 正式路径追踪几何构建器（支持完整立方体等价贪心合并、真实非立方体模型、流体表面与自发光灯光提取）。
// 硬约束：
// 1. 贪心合并键严格覆盖 materialId 与几何属性，非等价属性绝不合并；
// 2. 邻接剔除依据实际 occlusionMask，透明/cutout/半砖/楼梯绝不被当作完整不透明遮挡体；
// 3. 纯无状态函数，无全局可变计数，线程安全，可直接投入工作线程池并行网格化；
// 4. 自动收集 section 内真实自发光面片作为可扩展面光源输入（不受旧 8 槽限制）。
#pragma once

#include "scene/scene_database.h"

#include <cstdint>
#include <vector>

namespace mcptracer::geometry {

// 正式光追三角形顶点格式（48 字节 = 3 x vec4，自然对齐，匹配 path_tracer.comp）
struct RtVertex {
    float pos[3];
    uint32_t materialId;
    float normal[3];
    uint32_t geomFlags;   // bit0=doubleSided, bit1=transmissive, bit2=cutout
    float uv[2];
    uint32_t tintRgba;
    uint32_t reserved;
};
static_assert(sizeof(RtVertex) == 48, "RtVertex must be 48 bytes");

// 可扩展自发光光源采样记录（48 字节 = 3 x vec4，直接上传至着色器灯光 SSBO）
struct EmissiveLight {
    float position[3];    // 面中心世界坐标
    float area;           // 表面积（平方米）
    float normal[3];      // 外向法线
    uint32_t materialId;
    float radiance[3];    // 线性 HDR 辐射亮度
    float power;          // 采样权重 = area * luminance(radiance)
};
static_assert(sizeof(EmissiveLight) == 48, "EmissiveLight must be 48 bytes");

struct SectionMeshResult {
    std::vector<RtVertex> vertices;        // 3 顶点组成 1 三角形（CCW 外向）
    std::vector<EmissiveLight> emissives;  // 本 section 内提取的真实自发光面光源
    uint64_t exposedCubeFaces = 0;         // 合并前暴露立方体面数（统计用）
    uint64_t mergedCubeQuads = 0;          // 等价贪心合并后立方体四边形数
    uint64_t customTriangles = 0;          // 非立方体模型三角形数
    uint64_t fluidQuads = 0;               // 流体表面四边形数
    uint32_t opaqueTriCount = 0;           // 分区后前置硬件不透明三角形数（供 BLAS 双几何快路径）
    bool hasNonOpaque = false;             // 是否包含 cutout 或透明几何
};

// 为指定 SectionKey 构建正式光追三角形几何与自发光光源列表。
// 当 skipFullCubeTriangles = true（稀疏光学砖块模式）时，标准 FullCube 由 64-bit 砖块解析求交，
// 此处仅提取 FullCube 自发光面光源并仅对 CustomMesh / Fluid 生成微 BLAS 三角形，显存与网格开销直降 90%+。
bool buildSectionGeometry(const scene::SceneDatabase& db,
                          scene::SectionKey key,
                          SectionMeshResult& out,
                          bool skipFullCubeTriangles = false);

}  // namespace mcptracer::geometry
