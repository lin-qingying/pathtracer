# M1 · 体素世界 → 批量 BLAS（2026-11-19）

## 目的

验证 M1 主线："静态世界路径追踪"的数据路径——
**方块 ID → section 网格（面剔除）→ 批量 BLAS → TLAS → ray query 渲染（逐方块颜色）**。

## 结果：PASS（EXIT=0）

```
[world-spike] 4 sections, 17232 vertices (620352 bytes)
[world-spike] 4 BLAS built
[world-spike] TLAS built
[world-spike] dispatched, 128x128
[world-spike] pixel classes: grass=6720 stone=294 wood=424 sky=7187 (total=16384)
[world-spike] RESULT: PASS
```

## 场景与验证

- 世界 32×32×32（2×2×2 sections），4 个非空 section
- 程序化地形：草地面、随机石头凸起（hash 确定性）、石墙木顶小屋（含门洞）
- 调色板：grass(0.20,0.75,0.25) / stone(0.55,0.55,0.58) / wood(0.60,0.42,0.25)
- 相机俯视小屋，fov 60°，128×128

像素分类统计确认三类方块颜色 + 天空全部出现且数量合理（草>2000、石>150、木>150、天>2000）。
面剔除跨 section 正确（地面连续、墙体面完整），法线两面向着色，中心像素 = 草地绿色带光照阴影。

## 交付

| 文件 | 内容 |
|---|---|
| `native/include/mcptracer/voxel_mesh.h` + `native/world/voxel_mesh.cpp` | section → 暴露面三角形（每顶点 pos/normal/color，36B stride），`GetBlock` 回调使面剔除跨 section 正确 |
| `native/shaders/world.comp` | 顶点数据 storage buffer 读取（9 float/顶点），primitiveIndex → 顶点索引，法线 Lambert，instanceCustomIndex 定位 section 顶点偏移 |
| `native/spike/world_spike.cpp` | 共享顶点 buffer + 逐 section BLAS（device address 偏移引用）+ TLAS + 渲染 + 颜色分类验证 |
| `native/rt/rt_core.cpp` | `Tlas::build` 新增可选 `customIndices` 参数（gl_InstanceCustomIndexEXT） |

## 关键设计决策

1. **共享顶点 buffer + 地址偏移**：所有 section 顶点合并进一个 storage buffer；BLAS 几何用 `deviceAddress + vertexOffset*36` 引用各自区间，shader 用 instanceCustomIndex（= 顶点偏移）定位。避免每 BLAS 独立 buffer 的描述符爆炸，M2+ 大世界沿用此形态。
2. **顶点取色而非调色板查找**：颜色烘焙进顶点（36B/顶点）。M2 若改 bindless 材质表，只需换 shader 读法，几何层不变。
3. **面剔除走世界级查询**：`buildSectionMesh` 通过 `GetBlock` 回调查邻居，section 边界面不重复生成。

## 数据规模基线（M2 参照）

- 全暴露面世界：~17K 顶点 / 64³ 区块 ≈ 620KB 顶点数据，4 BLAS
- 估算满载 section（16³ 全外露）≈ 3.1 万顶点 / 1.1MB；真实地形通常 <30% 暴露

## 下一步

M2（世界采集与增量）：Java Mixin 从 `LevelExtractor`/`blockChanged` 采真实方块数据 → `SectionDelta` IDL 结构 → native 增量重建 BLAS。剩余 native 侧工程：BLAS 更新/重建路径、帧循环。

## 2026-12-02 复测：world_spike 在当前环境全黑（待查）

改动顶点格式（10 → 12 floats，为 G1 光栅化加 UV）后复跑 `world_spike`，输出
`pixel classes: grass=0 stone=0 wood=0 sky=0`、`RESULT: FAIL`。

**已排除本次改动**：临时把顶点退回 10 floats、`Palette::kMaxBlocks` 退回 64（即改动前状态），
重新编译后结果完全相同（全 0，含 sky=0）。说明是 spike 自身的既有问题，不是 UV/stride 引入。

sky 也为 0 表示整幅图没有被写入，优先怀疑：
1. `world_spike` 加载的 `world.comp.spv` 与当前 shader 源不一致（spv 时间戳晚于源，但 glslang 版本可能变了）；
2. 相机 UBO / dispatch 在当前驱动（RTX 3050, api 1.4）下失效；
3. `classify()` 的阈值与该 shader 输出不匹配。

这条独立于 G1 主线，但会掩盖 PT 侧回归，接 G2 前必须查清。
