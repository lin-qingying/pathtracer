# ADR-005: G1 零回读接管（renderpearl 公共管线直绘）

- 状态：Superseded（2026-12-02，由 ADR-006 替代）
- 背景：v1 的游戏内接管会挂死渲染线程，且即便不挂也无法达到 2× 帧率。根因是
  自建 RT 设备渲染 → GPU→CPU 整帧回读 → CPU→GPU 经 renderpearl 上传 → blit
  的双向往返，以及外来设备/队列对 renderpearl 命令流的干扰。

> 本文件是历史地形光栅原型记录，不是现行架构。保留原版天空/实体/粒子不满足唯一场景画面来源；旧 400–810 FPS 完成声明已撤回，旧“挂死根因”判断需重新取证。现行主线直接采用完整场景硬件 RT 与正式 GPU 输出，不执行下面的 G1 决策。

## 决策

G1 阶段**废弃 v1 的「自建设备 + 跨设备 handle + 整帧回读」输出路径**，改为：

1. **使用游戏自己的 device / queue / CommandEncoder**。通过 renderpearl 公共 API
   （`RenderPipeline`, `GpuBuffer`, `RenderPass`, `CommandEncoder`）构建世界渲染管线，
   不自建 Vulkan 设备，不使用 external memory，不做任何 GPU→CPU 回读。
2. **世界网格只在变化时 CPU→GPU 上传一次**。`SectionManager` 的 CPU 缓存网格经
   `ptCopyG1Mesh` 导出为 `VoxelVertex`（10 floats），Java 转成 `POSITION_COLOR`
   后写入游戏 device 的 `GpuBuffer`；静止视角下稳态零上传。
3. **在 renderpearl 自己的 level RenderPass 内绘制**。`TerrainTakeoverMixin` 拦截
   `ChunkSectionsToRender.renderGroup(HEAD)`，取消原版区块组绘制，并把世界网格
   画进游戏正在录制同一个 `RenderPass`。因此：
   - 无第二次 submit、无命令调度冲突（挂死根因消失）；
   - 天空 / 实体 / 粒子 / UI 全部保留原管线，满足「UI 保留原管线」。
4. **完全接管**：原版世界光栅化（区块组绘制）被取消，新渲染器是世界唯一着色来源。
5. **回退**：`pathtracer.enabled=false` 或 `pathtracer.terrain.renderpearl=false`
   时所有 mixin 直通，原管线完整恢复。任何异常使新渲染器一次性失效并回退。
6. **短路原版无用 culling**（G1-M2 性能关键）：`SkipSectionExtractMixin` 在 G1 active 时
   让 `extractSectionDrawGroups` 返回 0。原版在视距 32 下每帧为 4225 chunks 构建上万 draw
   命令（2.5 ms），而这些命令因地形 draw 已被 cancel 而全部丢弃——纯浪费。短路后 `prepCull`
   2.5 ms → 0.003 ms，整帧 p50 从 8 ms 降到 1–2.5 ms（400–810 FPS），达到 G1 门槛的 2–4×。
7. **G1 路径零 Vulkan GPU 工作**：`nativeRebuildG1Mesh()` 只做 CPU 脏段重网格，
   不调用自建设备的 BLAS/TLAS（v1 的 `nativeRebuild()` 每帧在自建设备提交 GPU 工作，
   是调度冲突的另一来源）。顶点/UBO 用 renderpearl 映射缓冲直写，**不创建第二个
   CommandEncoder、不额外 submit**；且仅在网格修订号或相机签名变化时写入（G1 静止视角
   稳态零写入），彻底避开与游戏命令流/在途绘制的竞争。

## 为什么不选其它方案

- 单游戏 device 直写交换链（原生 Vulkan 反射）：需要注入游戏命令缓冲，仍可能与
  renderpearl 命令流冲突；renderpearl 公共 API 已能表达同样的事且天然同步。
- 保留自建设备 + external memory：游戏 device 无 external memory 扩展，直接 handle
  导入会挂死驱动（v1 实测）；回读路径性能不可能达到 2×。
- 光栅化简化/LOD 单独优化：不解决「完全接管」与回读根因。

## 后果

- G1-M1 的「不挂死」与「唯一着色来源」在架构层得到保证。
- 当前实现为最小可见原型：采集半径仍为 3×3×3 section（`WorldCollector.COLLECT_RADIUS=1`），
  网格非流式、无 frustum culling/LOD，画面为纯色块（无原版纹理/天空匹配）。
  G1-M2 需在此框架内扩展采集半径、增量流式上传与合批，才能冲击 2× 与逐像素观感。
- G2 接 PT 光影时，可在此管线中插入阴影 / 直接光 / GI 的 render pass，
  复用 v1 的 BLAS/TLAS、降噪、FSR 组件；G1 不需要 RT 扩展的游戏 device 届时按 ADR-001 重评。
