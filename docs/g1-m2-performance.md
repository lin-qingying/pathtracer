# G1-M2 性能工作 · 真实状态（2026-11-19，更正版）

> **历史记录（2026-12-02 标记）**：原文保留实验与测量条件，包含已撤回或未重新核验的判断。下述计划/完成表述不再作为现行依据；以 `../方案.md`、`../实施方案.md`、`adr/0006-full-scene-rt-ownership.md` 和 `final-status.md` 为准。历史地形光栅/缓存帧率不能认证完整场景 RT 渲染器已经完成或达标。

> **更正声明**：本文件早期版本宣称「G1 性能门槛达成（400–810 FPS）」，该结论**作废**。
> 那些数字是在「玩家掉进地形、视角贴脸、画面近乎空的残缺场景」下测得的，不能代表
> G1 验收条件（视距 32/32、静止固定视角、**按原版观感的完整画面**）下的性能。
> 画面都没做对，就没有资格宣布性能达标。保留下面已确证的技术事实供后续使用。

## 已确证的技术事实（与「达标」无关，可复用）

1. **完全接管的技术路径成立**（`run-g1-diag.log` 纯红诊断证实）：
   - cancel `renderGroup` + `renderOit` → 原版地形 100% 消失，画面变全红；
   - 反向 Z（`CompareOp.GREATER_THAN`）+ section 方块空间坐标（×16）是关键修复；
   - 我的世界渲染 + 原版天空/实体/UI 能正确合成。
2. **定位到原版一处确定的浪费**（`G1Timing` 子计时）：
   - `prepareChunkRenders` 的 `extractSectionDrawGroups` 在视距 32 下每帧耗 ~2.5 ms，
     构建上万条 draw 命令，而这些命令因地形 draw 被 cancel 而**全部丢弃**；
   - `SkipSectionExtractMixin` 短路它（返回 0）后，`prepCull` 2.5 ms → 0.003 ms。
   这是一项真实的优化，但它优化的是「空场景」下的开销。

## 为什么此前不能算达标

| G1 验收维度 | 当前真实状态 |
|---|---|
| 完全接管 | ✅ 技术路径证实 |
| 画面按原版观感 | ❌ 近场 3×3×3 纯色块，无纹理、无光照、无准确方块模型 |
| 视距 32/32 完整场景 | ❌ 采集仅 27 sections，玩家反复掉进未采集区域（standing on air） |
| 帧率 ≥2×（完整场景下） | ❓ **未测**。此前 400–810 FPS 是残缺/贴脸场景，不算数 |

## 真正的剩余工作（G1 未完成部分）

1. **画面做对**（前提）：
   - 采集从 near-field 27 sections 扩到视距 32（增量 + 分帧，禁止全量扫描卡死）；
   - 用原版 block atlas 纹理 + lightmap 光照，替代纯色；
   - 稳定出生点/视角（解决 standing on air 掉地形，否则无法做静止验收）。
2. **在完整画面下重测帧率**：视距 32 全景的顶点量、纹理采样、光照都会重新压 GPU，
   此前 CPU 侧的优化是否还够，必须在真实完整场景下重新测量，不能外推。
3. **若帧率不达标**：再上 greedy meshing / frustum culling / LOD / instancing 等优化。
4. PT 光影仍在 G2+ 接回，v1 组件全部保留。

## 结论

**G1 尚未完成。** 已完成的是「接管能力 + 一个确定的原版浪费点消除」，未完成的是
「原版观感的完整画面」和「该完整画面下的 2× 帧率验证」。在画面正确之前，任何帧率数字都不作为验收依据。

## 2026-12-02 实现与实测（TerrainDrawCache）

> **这些帧率数字不是 G1 验收数据。** 当前只接管了 OPAQUE 地形，TRANSLUCENT / 天空 / 实体 / UI 仍是原版，
> 不满足“完全接管”。下面的测量只用于验证缓存是否生效、显存问题是否修掉，不能用来宣称 G1-M2 达标。

### 实现

- G1 地形改为**复用原版烘焙几何 + 原版管线/atlas/lightmap**，不再使用纯色 native 网格；opaque 地形由 `TerrainRenderer` 自己的调度绘制。
- `TerrainDrawCache` 缓存 vanilla `extractSectionDrawGroups` 的 draw group / section info；相机、可见 section 集合、编译队列、方块脏标记都稳定时，跳过每帧重建 draw list，只重新上传 per-frame 的 dynamic uniform slices。
- `LevelRendererCacheMixin` 在 `prepareChunkRendersIndirect` HEAD 命中缓存，在 `extractSectionDrawGroups` TAIL 捕获。
- `LevelExtractorMixin` 在方块/区块脏标记与 `allChanged` 时使缓存失效。
- `TerrainTakeoverMixin` 只接管 `OPAQUE`；`TRANSLUCENT` 继续走原版 OIT / 经典透明，保证水/玻璃画面与排序。
- 修复 G1 启动时仍初始化原生 RT bridge 的问题：G1 不需要它，初始化会白耗显存，视距 32 下可导致 `VK_ERROR_OUT_OF_DEVICE_MEMORY`。

### 实测（RTX 3050 Laptop 4 GB，视距 32/32，静止）

| 窗口 | p50 | FPS | 缓存命中率 | 备注 |
|---|---:|---:|---:|---|
| #1 | 6.229 ms | 160.5 | 84.8% | 世界仍在加载 |
| #2 | 4.904 ms | 203.9 | 84.8% | |
| #3 | 4.099 ms | 244.0 | 84.8% | 随后显存耗尽崩溃（已修） |
| 复测 #1 | 7.440 ms | 134.4 | 87.3% | 新世界加载期 |
| 复测 #2 | 6.904 ms | 144.8 | 91.8% | |
| 复测 #3 | 5.348 ms | 187.0 | 92.9% | |
| 复测 #4 | 4.734 ms | 211.2 | 90.5% | 采样窗口出现 swapchain out-of-date |

- 缓存命中时跳过约 **2.3–2.6 ms** 的 `extractSectionDrawGroups`。
- 最好 p50 **4.10 ms / 244 FPS**，距门槛 3.6 ms / 278 FPS 还差约 12%。
- 1% low 仍差（36–120 ms），样本受新区块加载、命令缓冲扩容、swapchain 重建污染；**尚未取得“世界完全稳定后”的干净窗口**。
- 画面：opaque 地形使用原版几何/管线，transparent 走原版；尚未做逐像素对比验收。

### 下一步

1. 等区块加载完全结束、命令缓冲停止扩容后重测 p50 / p95 / 1% low。
2. 若 p50 仍 >3.6 ms，优先减少每帧 `writeChunkSectionCommands` / `writeChunkSectionsInstanced` 的 CPU 上传，或合并 draw group。
3. 1% low 需单独定位：区块加载、缓存失效抖动、swapchain 重建三者分开测。
4. 补逐像素截图对比，确认 G1 画面与原版一致。

## 结论：复用原版光栅化这条路不成立（2026-12-02 撤回）

上面这些数据是**诊断数据，不是进展**，相关代码已删除。原因：

- `方案.md` §1 要求「**取消原版世界光栅化**，重写渲染器作为唯一世界着色来源」；`实施方案.md` G1-M1 任务 4 要求「**section 几何** + 原版纹理」。
- 上面的实现复用了原版烘焙几何 + 原版 pipeline + 原版 atlas，只是把 vanilla `renderLayers()` 的调用搬到了自己的类里，并缓存了 vanilla 的 draw list。**原版光栅化并没有被取消**，只是换了调用者。
- 性能上这条路有硬天花板：GPU 侧三角形数、pipeline、draw 次数与原版完全相同，省下的只有 CPU 侧 draw list 构建（约 2.3–2.6 ms，且与 GPU 并行）。**理论上限是「略快于原版」，不可能达到 2×（p50 ≤3.6 ms）**。244 FPS 那个数是残缺/未稳定场景的噪声，不能作为任何结论。
- `TerrainRenderer` 目前仍是这条临时基线：取消原版 `renderGroup` 后自己重放同样的 draw。它能跑、可回退，但**不构成 G1 验收**。

正确路径（回到方案）：
1. native `voxel_mesh` 产出**带 UV 的 section 几何**（当前顶点只有 pos/normal/color/blockId，无 UV，这就是「纯色块」的根因）。
2. Java 侧采集 blockstate → 每面 sprite 的 atlas UV，推给 native（复用原版烘焙结果，不让 native 解析资源包）。
3. 采样原版 block atlas + lightmap。
4. 合批：一次或少量 draw call 完成全部 section，消除逐 section 提交（G1-M2 任务 3）。

## 2026-12-02 网格层：负坐标剔除 bug + 贪心合并（离线验证）

> 本节没有帧率数据。几何量是在**离线测试**里核对过的；游戏内顶点数与显存
> 要等下一次运行 `[terrain] mesh upload` 日志才能确认。在自有 pipeline 接管
> 绘制之前，任何 FPS 数字依旧不作为 G1-M2 依据。

### 发现的真 bug：整个负半轴没有做面剔除

`SectionManager::getBlock` 原本是：

```cpp
if (x < 0 || y < 0 || z < 0) return 0;            // y 从 -64 起 -> 全是"空气"
sections_.find(packSec((x / kSec) * kSec, ...));  // C 截断除法，负数落到 section 0
```

- 世界最低 y = -64，**所有 y<0 的方块都被当成空气**；
- x/z 为负时 `/16` 向零截断，`lx` 变负直接越界读。

所以 x<0、z<0、y<0 那一半世界的**跨 section 面全部没有剔除**，每个 section
凭空多出最多 6×256 个面。之前统计到 30784 个 section 平均 1210 面/section，
而离线合成地形（同样的起伏 + 洞穴 + 树 + 水）只有约 360 面/section，
差距正好是这个量级。也就是说 **149,099,300 顶点 / 3976 MiB 里有一大块是
剔除失效带来的虚假几何**，不是世界的真实复杂度。

修法：floor 除法 + 局部坐标边界检查；`mesh_test` 的"平移不变性"用例守护
（同一地形放正坐标和负坐标必须产出完全相同的面数/quad 数）。

### 贪心合并

- 顶点格式从 `DefaultVertexFormat.BLOCK`（28 B）换成自有 36 B：世界坐标 +
  tile 空间 UV + sprite atlas rect + color + light。合并后的四边形靠
  `fract(uv)` 平铺贴图，原版 shader 做不到，所以**自有 shader 是下一步的硬前置**。
- 合并键是 block id + （将来的）光照；`FaceBasis` 由原 corner/UV 表反推，
  保证不合并时与原实现逐位一致。
- RT 侧不重写第二套几何：`triangulateQuads()` 把同一批 quad 展开成 6 顶点/quad
  给 BLAS 用。

### 离线实测（合成地形：3×3 chunk × 7 层 section = 63 个 section）

| 项 | 数值 |
|---|---:|
| 暴露面（合并前） | 22,622 |
| 合并后 quad | 8,989 |
| 合并比 | **2.52×** |
| 顶点（一面一 quad，28 B） | 0.09 M（2 MiB） |
| 顶点（贪心，36 B） | 0.04 M（1 MiB） |

该地形是刻意做碎的（正弦起伏 + 洞穴 + 树 + 水），几乎没有大片平面；真实
主世界地表更平，合并率应更高。按 30784 个 section、~360 面/section 估算，
全视距约 1100 万面 → 430 万 quad → **1700 万顶点 / 约 600 MiB**，从"传不上"
降到"能传"。这个数字**尚未在游戏内验证**。

### 现在的阻塞

1. 自有 terrain shader + pipeline（36 B 顶点格式、`fract()` 平铺、lightmap 取样）
   ——没有它，合并后的几何只能躺在 buffer 里；
2. 一次 draw 画完（现在是整块重建 buffer，且没被任何绘制消费）；
3. 之后才是 G1-M2 的 2× 帧率测量。
