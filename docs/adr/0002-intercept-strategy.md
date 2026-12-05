# ADR-002: 拦截点策略

- 状态：Superseded（2026-12-02，由 ADR-006 替代）
- 日期：2026-11-18
- 依赖证据：`docs/m0-intercept-points.md`

> 本文件保留历史接管设计。现行方案要求阻断全部世界 GPU 生产/绘制，仅保留二维 UI；以下“原管线跑完再覆盖”和实体代理/后置采集路线不再生效。实际入口必须重新以所有权矩阵和 GPU 捕获验证。

## 背景

需要在不改动 MC 源码的前提下，每帧采集世界/实体/相机/天气，并接管世界渲染。26.3 的渲染架构为"提取 → 提交 → 光栅化"三阶段，与旧版不同。

## 决策

采用**双点策略**：采集与接管分离。

1. **采集点 P2**：`LevelExtractor.extract(DeltaTracker, Camera, float)` 的 `TAIL` 注入。
   - 只读，不改原流程。读填充完毕的 `LevelRenderState`（相机、gameTime、天空、实体/方块实体/粒子列表）。
   - 世界方块几何改从 `ClientLevel` 直接读，配合 `blockChanged`/`setSectionDirty`（P5）作脏标记，不依赖提取状态的 section 句柄。
2. **接管点 P1**：`LevelRenderer.render(Allocator, boolean, CameraRenderState, GpuBufferSlice, Vector4f, boolean, boolean)` 的 `HEAD` 注入（cancellable）。
   - 取消原世界光栅化，改调路径追踪器。
   - 注入前必须保留必要的投影/雾缓冲设置，避免破坏状态（风险见下）。
3. **输出回退 P9**：`GpuSurface.blitFromTexture(CommandEncoder, GpuTextureView)`。
   - 若 P1 直接接管风险过高，改为让原管线跑完，再把 PT 结果 blit 上屏。

实体精确几何（骨骼）暂不走 P8（`SubmitNodeStorage.submitModel`），M5 前单开 spike 评估。

## 理由

- P2 在提取完成后读状态，一次拿到全部数据，避免分头 hook 多个解散点。
- P1 是唯一世界光栅化总入口，单点接管即可覆盖整个世界，比逐实体/逐区块替换简单。
- P9 提供不依赖反射的输出路径，与 ADR-001 的反射方案互为备份。

## 后果 / 风险

- `LevelRenderer.render` 除世界绘制外还负责投影矩阵缓冲与雾缓冲设置；HEAD 直接 cancel 可能破坏这些状态。需在注入点前保留 setup，或改用 P9 blit 回退。
- 提取式状态是 26.3 新架构，版本升级需重测注入点（M9 版本适配清单）。
- 实体骨骼缺失（M0.4）仍是 M5 的主要风险。

## 备选（已否决）

- **P8 逐模型提交拦截**：能拿到骨骼，但改动面大、版本脆弱，第一版不采用。
- **逐实体/逐区块分别 hook**：旧版思路，26.3 无对应稳定入口。
