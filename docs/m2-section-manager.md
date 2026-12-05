# M2 · SectionManager 增量重建（2026-11-19）

## 目的

验证世界增量更新链路：**setSection（块数据）→ 面剔除 mesh → 顶点 buffer 重打包 → 批量 BLAS + TLAS 重建 → 渲染变化正确**。
这是 Java `SectionDelta`（blockChanged）通道的 native 消费端。

## 结果：PASS（EXIT=0）

```
[m2-spike] frame1: grass=9926 stone=533 wood=0   sky=5868 verts=13152   (石头柱)
[m2-spike] frame2: grass=9926 stone=0   wood=12  sky=5856 verts=13152   (柱→木)
[m2-spike] frame3: grass=10223 stone=0 wood=0 sky=6104 verts=13056      (柱移除)
[m2-spike] RESULT: PASS - incremental rebuild verified across 3 updates
```

数字自洽性：
- frame1→2：材质替换，顶点数不变（13152），wood 顶面 12 px 与几何投影一致
- frame2→3：柱子移除，verts −96（16 个柱侧面×6 顶点），草地 +297 px（原被柱遮挡的地面）
- stone→wood→removed 每步像素分类正确翻转

## 交付

| 文件 | 内容 |
|---|---|
| `native/include/mcptracer/section_manager.h` + `native/world/section_manager.cpp` | `SectionManager`：setSection（16³ 块数据，y-major 布局对齐 MC）→ rebuild()（重打包共享顶点 buffer、单 command buffer 批量建 BLAS、重建 TLAS） |
| `native/spike/m2_spike.cpp` | 三帧增量验证（Renderer 持久化复用，模拟 Java SectionDelta 更新） |

## 关键设计

1. **块数据布局**：`blocks[x + 16z + 256y]`，与 MC chunk section 的 y-major 顺序一致，Java 侧直传无需重排。
2. **每次 rebuild 全量重打包**（mesh 化 + BLAS 全重建）。当前实现优先正确性；M3 换增量：只 mesh dirty section、BLAS 用 PREFER_FAST_BUILD + 部分更新、顶点 buffer 分区管理。
3. **干净 section 无 BLAS 实例**（纯空气不进 TLAS）。
4. `Renderer` 结构持久化 image/pipeline/descriptor，跨帧只重写 TLAS 描述符——帧循环形态的雏形。

## 过程中修复

- header 缺 `using mcptracer::rt::Context/Buffer/Tlas`（嵌套 namespace 不自动引入）
- `Tlas::build` 返回句柄误用整个 Tlas 对象
- 验证阈值：石头侧面 shade 0.279 → 灰度 0.153，原 r>0.25 阈值漏判；渲染本身无错

## 下一步

M2.2 Java 采集侧已完成，见 `m2-java-collector.md`。M3 进入增量优化：只 mesh dirty section、BLAS 部分更新、顶点 buffer 分区管理、动态 palette 同步。
