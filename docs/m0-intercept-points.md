# M0.4 拦截点清单

- 日期：2026-11-18
- 方法：javap 静态分析 MC 26.3 mapped client jar
- 结论：26.3 是**提取 → 提交 → 光栅化**三阶段架构。拦截点比旧版清晰得多，但"完整几何"（尤其实体骨骼）不在提取状态里，需要额外手段。

## 0. 渲染管线全景（26.3）

```
GameRenderer.extractCamera(DeltaTracker, float)
  └─ LevelExtractor.extract(DeltaTracker, Camera, float)     ← 采集：世界/实体/方块实体/粒子/天空 → LevelRenderState
       ├─ extractVisibleEntities(...)      → List<EntityRenderState>
       ├─ extractVisibleBlockEntities(...) → List<BlockEntityRenderState>
       ├─ setBlockDirty / blockChanged     → SectionUpdateRenderState（增量）
       └─ ParticlesRenderState.add(...)    → List<ParticleGroupRenderState>

GameRenderer.renderLevel()
  ├─ 设置投影矩阵缓冲（ProjectionMatrixBuffer.getBuffer）
  ├─ 设置雾缓冲（FogRenderer.getBuffer）
  └─ LevelRenderer.render(GraphicsResourceAllocator, boolean, CameraRenderState,
                          GpuBufferSlice, Vector4f, boolean, boolean)   ← 唯一世界光栅化入口
       └─ SubmitNodeStorage / FeatureRenderPhase → renderpearl GpuDevice
```

## 1. 候选拦截点总表

| # | 内容 | 拦截类/方法 | 时机 | 可拿到什么 | 评价 |
|---|---|---|---|---|---|
| P1 | 整个世界光栅化 | `LevelRenderer.render(Allocator, boolean, CameraRenderState, GpuBufferSlice, Vector4f, boolean, boolean)` | 每帧，extract 之后 | 完整 `LevelRenderState`（相机/时间/天气/天空/实体/方块实体/粒子列表）+ 投影/雾缓冲 | ★★★ 主拦截点。在此 `HEAD` 取消原渲染，改调自己的路径追踪；M0.2 探针已验证注入可行 |
| P2 | 世界数据采集 | `LevelExtractor.extract(DeltaTracker, Camera, float)` | 每帧，`@Inject(at="TAIL")` | 填充完毕的 `LevelRenderState`（全部列表已就绪） | ★★★ 最佳采集点。只读，不改原流程 |
| P3 | 实体元数据 | `LevelRenderState.entityRenderStates` | 每帧（经 P2） | `EntityRenderState`：entityType, x/y/z, bbox, ageInTicks, lightCoords, distanceToCameraSq | ★★ 只有顶层变换，**无骨骼矩阵** |
| P4 | 方块实体元数据 | `LevelRenderState.blockEntityRenderStates` | 每帧（经 P2） | `BlockEntityRenderState` 列表 | ★★ 同上，元数据级 |
| P5 | 区块增量 | `LevelExtractor.blockChanged(BlockPos,int)` / `setSectionDirty(int,int,int)` | 每 tick 变更时 | section 坐标 + 方块变化 | ★★★ 增量采集直接对应方案的数据通道 |
| P6 | 粒子 | `LevelRenderState.particlesRenderState.particles` | 每帧 | `List<ParticleGroupRenderState>`（已分组） | ★★ 分组后的代理数据，够用 |
| P7 | 天空 | `LevelRenderState.skyRenderState` | 每帧 | skybox, sunAngle, moonAngle, starAngle, skyColor, moonPhase | ★★★ 解析天空参数齐全 |
| P8 | 实体真实几何（骨骼） | `SubmitNodeStorage.submitModel(Model<S>, S, PoseStack, RenderType, ...)` | 每帧提交阶段 | 完整 `Model` + `PoseStack`（含每骨骼变换）+ RenderType | ★ 关键但昂贵：需 hook 每个模型提交，改动大、版本脆弱 |
| P9 | 最终上屏 | `GpuSurface.blitFromTexture(CommandEncoder, GpuTextureView)` | 每帧合成 | 把任意纹理 blit 到交换链 | ★★★ 不依赖反射的输出点，作为回退路径 |

## 2. 各类内容的处理策略

| 内容 | 数据来源 | 策略 | 阶段 |
|---|---|---|---|
| 世界方块 | P5 增量 + `ClientLevel` 区块数据 | 从 `ClientLevel` 直接读 section 方块状态生成几何；P5 只作脏标记 | M1 |
| 实体 | P3 元数据 + P8 几何 | 第一版用简化代理（bbox/模型 ID）；骨骼精确版走 P8，放 M5 | M5 |
| 方块实体 | P4 | 按类型建代理网格，动画用 refit | M5 |
| 粒子 | P6 | 批量公告牌代理 | M8 |
| 天空/太阳/月亮 | P7 | 解析大气，参数直接读 | M2 |
| 相机/环境 | P2 `cameraRenderState` | 已在 M0.2 验证可读 | M1/M2 |
| 输出 | P1 取消原渲染 / P9 blit | 双方案：P1 直接接管 + P9 回退 | M1 |

## 3. 关键风险

1. **实体骨骼不可从提取状态获得**：`EntityRenderState` 只有顶层变换。精确实体渲染必须走 P8（`submitModel`）或自行重算骨骼，二者都显著增加工作量与版本耦合。方案 M5 需重新评估。
2. **P1 取消原渲染的副作用**：`LevelRenderer.render` 还负责雾、投影缓冲设置与部分 gizmo。HEAD 直接 return 可能破坏这些状态。需在 `@Inject(cancellable=true)` 前保留必要 setup，或只在 `shouldRenderLevel` 且初始化完成后接管。
3. **提交系统抽象层**：`SubmitNodeStorage` / `FeatureRenderPhase` 是 26.3 新增的重构，Mixin 注入点比旧版 `LevelRenderer.renderEntities` 稳定，但仍是内部 API，版本升级需重测。
4. **P2/P5 只读性**：`LevelExtractor` 方法有 private 的 extract 子过程；在 `extract` TAIL 注入是安全的，但改其内部状态会破坏原渲染。

## 4. 与方案的差异

- 方案第 3 节假设"拦截 `LevelRenderer` 的世界/实体提交"。26.3 实际是 `LevelExtractor` 采集 + `SubmitNodeStorage` 提交，**没有旧式的 `LevelRenderer.renderEntities` 可直接替换**。
- 方案第 6 节"实体骨骼网格每帧更新"在 26.3 需经 P8，成本高于原估计。建议 M5 前做一次 P8 可行性验证。
- 好消息：P1/P2/P5/P7 覆盖了世界、相机、时间、天气、天空、区块增量，**M1–M4 的全部数据来源都已确认可达**。

## 5. 建议

- M1 采用 **P2 采集 + P1 接管**：`LevelExtractor.extract` TAIL 读状态，`LevelRenderer.render` HEAD 取消原渲染并调用路径追踪器。
- M2 直接用 P7 天空参数 + 自发光方块（从 `ClientLevel` 读）。
- M5 前单开一个 P8 spike，确认能否低成本拿到模型与骨骼；不可行则实体降级为代理体。
