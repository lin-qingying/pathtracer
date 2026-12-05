# M3 · SectionManager 增量重建（dirty-only mesh + BLAS 保留）

日期：2026-11-19 · 状态：**PASS**

## 目标

M2 期间 `SectionManager::rebuild` 是全量重建：每帧对所有 section 重 mesh、
销毁并重建全部 BLAS。真实游戏场景（视距内数百 section、每帧零星变化）下
这是主要 CPU/GPU 浪费。本步把 rebuild 改成真正的增量路径。

## 实现（`native/world/section_manager.{h,cpp}`）

1. **mesh 缓存**：`Sec` 持有上次的 `std::vector<VoxelVertex>`，clean section
   不再重 mesh（跨 section 面剔除依赖的 `getBlock` 查询也不需要重跑）。
2. **段式顶点 buffer**：每 section 一个 slot（`slotOffset` / `slotCap`），
   位于共享 `vertBuf_` 中：
   - dirty 段新 mesh ≤ 旧 cap → **原地写**，offset 稳定；
   - 新 mesh > cap → **append 到 buffer 末尾**，旧空间留洞；
   - 空间不足 → **compact**（按 map 序前缀和重排全部段 + grow ×2），
     此时全部 BLAS 重建。正常编辑流极少触发。
3. **BLAS 保留**：clean 且 slot 地址未变的 BLAS 完全复用；只有 touched
   非空 section 在单个 command buffer 里重建。TLAS 每帧重建（实例数少，
   代价可忽略）。
4. **统计接口**：`Stats { sections, remeshed, blasBuilt, blasKept,
   relayouts, uploadBytes, meshMs, blasMs }` + `markAllDirty()` 测试钩子
   （强制全量路径，用于正确性比对）。
5. **动态 palette 通道**：`SectionManager::setPaletteEntry(id, rgb)` 更新
   颜色并 `markAllDirty()`（顶点色烘焙进 mesh，颜色变更需 remesh）；
   `section_bridge` 暴露 `ptSetPaletteColor` C ABI + JNI
   `nativeSetPaletteColor`，Java 侧遇到新方块类型时可即时注册颜色。

## 验证（`native/spike/incr_spike.cpp`，5 帧序列）

草地 + 石柱场景（8 section，其中 4 个非空），每帧先增量 rebuild 渲染，
再 `markAllDirty()` 强制全量渲染，逐字节比对：

| 帧 | 变化 | remeshed | blasBuilt | blasKept | relayouts | 断言 |
|---|---|---|---|---|---|---|
| 1 | 初始世界 | 8 | 4 | 0 | 1 | 首帧一次性布局 |
| 2 | fillAll 全部标脏（柱 stone→wood） | 8 | 4 | 0 | 0 | 全量等价 |
| 3 | 仅柱 section delta（柱移除） | **1** | **1** | **3** | 0 | 增量 == 全量 |
| 4 | 柱恢复（slot 原地写） | 1 | 1 | 3 | 0 | 输出 == frame1 |
| 5 | 柱加高（slot 增长 append） | 1 | 1 | 3 | 0 | append 无 relayout |

frame3 实测上传 117,504 B（frame2 全量 473,472 B 的 25%），BLAS 构建 1/4，
`forced-full == incremental` 逐字节一致全部通过。像素分类
（grass=10223/stone=0/wood=0/sky=6104）与 m2_spike 基准一致。

**全量回归**：m2_spike、m3_spike（跨设备导入）、SectionBridgeTest
（Java→JNI）全部 PASS，输出数字与既有基准完全一致。

## 已知限制（后续里程碑处理）

- slot cap 只增不减，缩小的 section 留洞直到下次 compact；
- BLAS 全部走 MODE_BUILD，未用 update/refit 模式（M5 实体动画时评估）；
- scratch buffer 每次 BLAS 构建单独分配/销毁，未池化；
- palette 更新触发全量 remesh（颜色变更低频，可接受；若以后高频需按
  blockId 反查受影响 section）。

## 下一步

游戏内 compose 集成（P1 渲染接管 + external memory image blit 到
renderpearl swapchain）或 M2 光源与天空（发光方块/太阳方向光）。
