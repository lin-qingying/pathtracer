# 视距 32 采集与几何规模

> **历史记录（2026-12-02 标记）**：原文保留实验与测量条件，包含已撤回或未重新核验的判断。下述计划/完成表述不再作为现行依据；以 `../方案.md`、`../实施方案.md`、`adr/0006-full-scene-rt-ownership.md` 和 `final-status.md` 为准。历史地形光栅/缓存帧率不能认证完整场景 RT 渲染器已经完成或达标。

日期：2026-12-02
状态：采集跑通；几何量证明全量体素网格不可行

## 采集调度

`WorldCollector` 不再一次性全量扫描（之前实测卡死渲染线程），改为按帧预算流式采集：

| 预算 | 值 | 作用 |
|---|---:|---|
| `MAX_SCAN_CHUNKS_PER_FRAME` | 24 | 每帧检查的 chunk 数 |
| `pathtracer.collect.push` | 16 | 每帧推给 native 的 section 数 |
| `pathtracer.collect.remesh` | 16 | 每帧重网格的 section 数 |
| `MAX_DIRTY_PER_FRAME` | 16 | 每帧处理的增量更新数 |

chunk 按到玩家的距离排序，近处先采。扫到未加载的 chunk 时记 `nullChunks`，
完成判定要求 `nullChunks == 0`，否则 1 秒后重扫，最多 30 次 —— 视距内 4225 个
chunk 要几秒才陆续加载完，早期的一次空扫描不能当成"世界采完了"。

玩家跨 chunk 时重建扫描表，新进入视距的 section 走同一套预算补采。

## 实测（RTX 3050 Laptop 4 GB，视距 32/32）

```
[terrain] collecting: 30467 sections, 317 queued, chunks 4225/4225
[terrain] world collected: 30784 sections, radius 32 (576 missing chunks skipped after 3 retries)
[terrain] mesh has 149099300 vertices (3976 MiB), above the 8000000 vertex single-buffer limit
```

- 视距 32 = 4225 chunks；实际加载 3649 个，576 个未就绪被跳过。
- 非空 section **30784 个**，平均每 section **4843 顶点**（≈1210 个外露面）。
- 总顶点 **1.49 亿**，按 `DefaultVertexFormat.BLOCK` 28 B/顶点 = **3.9 GiB**。

## 结论：全量体素网格不可行

3.9 GiB 装不进 4 GB 显存，也放不下 CPU 内存（本轮已实测 JVM `mmap` 1.35 GB 失败）。
原版视距 32 的几何约 1 GB，我们是它 4 倍，原因是原版**只编译可见 section**
（occlusion graph + frustum cull），我们**把所有 section 都网格化**，包括地底洞穴。

单靠调预算解决不了量级问题，必须减少几何：

1. **greedy meshing（优先）**：同材质相邻面合并。地形大量平面，实测类项目一般能减
   10–20×，1.49 亿 → 1000–1500 万（280–420 MiB），进得去。
   代价：UV 需要在 shader 里 `fract()` 平铺，**原版 terrain pipeline 做不到**，必须
   自带 shader（这也是 `方案.md` 要的"取消原版光栅化，重写渲染器"）。
2. **sky light 过滤**：只采地表以上 section，能砍掉地底洞穴那部分。比 1 简单，
   但会丢掉洞穴，且仍不够。
3. **LOD**：远处低分辨率采样，能减但会破坏"与原版无可见差异"。

## 本轮其它修复

| 问题 | 修复 |
|---|---|
| 新 section 从不进重网格队列（`dirty` 初值 true，`setSection` 没入队） | `Sec::dirty` 初值改 false，入队由 `setSection` 负责 |
| `rebuildMeshOnly` 每帧遍历 3 万 section 找 dirty | 新增 `dirty_` 列表（`std::map` 节点地址稳定），只走待办 |
| 网格化每方块一次 `std::map` 查找 | ① 本 section 从 `blocks[]` 数组直读，只有边界查表；② `sections_` 换 `unordered_map` + 打包 key |
| 顶点计数每次 `copyAllMeshes` 全量拷贝 | `meshVertexCount()` 只累加，不分配 |
| 上传保护里 `count * 28` int 溢出 | 改 `long` |

网格化单 section 耗时从 ~56 ms 降到 ~1.5 ms（仍偏高，`unordered_map` 后未单独复测）。

## 下一步

1. 实现 greedy meshing（native `voxel_mesh`），目标总顶点 < 1500 万。
2. 自带 terrain shader + pipeline：position/uv/light/color，UV 平铺用 `fract()`。
3. 增量上传：native 按 section 稳定 slot 导出，Java 侧 `GpuBuffer.map` 只写变化的
   section，避免每次全量重传。
4. 以上完成后才谈 2× 帧率；当前没有任何可用的性能结论。
