# MC 26.3 全场景所有权矩阵

日期：2026-12-02。依据：`方案.md`、`实施方案.md`、ADR-006。

状态：完成 mapped jar 静态测绘；以下正式阻断点、setup 替代和世界零计数属于后续接管实现契约，**本次未激活全接管，未取得世界零 draw/dispatch 证据**。本次运行是显式 UI 设备专项探查，原版世界仍可在该独立会话运行。不能把该会话的画面认定为新渲染器输出。

## 1. 可复现的字节码依据

唯一目标 jar：`.gradle/loom-cache/minecraftMaven/net/minecraft/minecraft-clientOnly-1b0498e74c/26.3/minecraft-clientOnly-1b0498e74c-26.3.jar`。

SHA-256：`1fea2705c3cdb7e66da079b2d7a6fada532f6ddd26c081959ecd638517e90445`。

使用 Java 25.0.2 `javap -p -c -s` 捕获 **95 个实际存在的类**，包含 SectionRenderDispatcher 内部任务、feature 渲染器、PiP 渲染器和 LevelExtractor。完整类名、字节码文件 SHA-256 与工具路径在 [manifest](../mod/build/reports/ownership/manifest.json)。生成器遇到缺失类立即报错，不套用旧版 `RebuildTask` 等名称。

```powershell
$env:JAVA_HOME = 'C:/Users/lin17/.jdks/openjdk-25.0.2'
& 'C:/Users/lin17/.workbuddy/binaries/python/versions/3.13.12/python.exe' 'mod/tools/capture_ownership_bytecode.py'
```

所有输出文件为 UTF-8。以下数字是**方法内字节码偏移**，不是源码行号。原版调用事实与拟定新所有者分开登记。

| 证据 | 文件 |
|---|---|
| 游戏帧、窗口呈现 | [Minecraft](../mod/build/reports/ownership/net.minecraft.client.Minecraft.javap.txt) |
| 世界与 GUI 的父入口 | [GameRenderer](../mod/build/reports/ownership/net.minecraft.client.renderer.GameRenderer.javap.txt) |
| 世界生产、帧图、透明分支 | [LevelRenderer](../mod/build/reports/ownership/net.minecraft.client.renderer.LevelRenderer.javap.txt) |
| 原版世界提取与区块 region 快照 | [LevelExtractor](../mod/build/reports/ownership/net.minecraft.client.renderer.extract.LevelExtractor.javap.txt) |
| 区块编译与流体网格 | [SectionCompiler](../mod/build/reports/ownership/net.minecraft.client.renderer.chunk.SectionCompiler.javap.txt) |
| 区块 GPU 上传 | [SectionRenderDispatcher](../mod/build/reports/ownership/net.minecraft.client.renderer.chunk.SectionRenderDispatcher.javap.txt) |
| 共用 feature 准备与 GPU 生产 | [FeatureRenderDispatcher](../mod/build/reports/ownership/net.minecraft.client.renderer.feature.FeatureRenderDispatcher.javap.txt) |
| 二维 GUI 与三维预览分支 | [GuiRenderer](../mod/build/reports/ownership/net.minecraft.client.gui.render.GuiRenderer.javap.txt) |
| PiP 模型生产与绘制 | [PictureInPictureRenderer](../mod/build/reports/ownership/net.minecraft.client.gui.render.pip.PictureInPictureRenderer.javap.txt) |
| Vulkan 编码器 | [VulkanCommandEncoder](../mod/build/reports/ownership/com.mojang.renderpearl.backend.vulkan.VulkanCommandEncoder.javap.txt) |
| 交换链与窗口 present | [VulkanGpuSurface](../mod/build/reports/ownership/com.mojang.renderpearl.backend.vulkan.VulkanGpuSurface.javap.txt) |

## 2. 父调用链与必须共同接管的边界

`Minecraft.renderFrame(boolean)`：

- `426`：`GameRenderer.extract(DeltaTracker,boolean)`。
- `500`：`GameRenderer.render()`。
- `606`：`GpuSurface.blitFromTexture(CommandEncoder,GpuTextureView)`，源为主目标颜色。
- `686`：`CommandEncoder.submit()`。
- `716`：`GpuSurface.present()`。
- `754`：`LevelRenderer.endFrame()`。

`GameRenderer.render()` 的世界分支：`248 Lightmap.render` → `261 renderLevel` → `264 tryTakeScreenshotIfNeeded` → `275 LevelRenderer.blitEntityOutline` → `279 applyPostEffects`。二维 GUI 在 `354 GuiRenderer.render`；之前 `321 clearDepthTexture`、`333 Lighting.setupFor(ITEMS_3D)`、`338 useUiLightmap=true`。

因此，只取消 `GameRenderer.renderLevel()` **仍会留下世界 lightmap、实体轮廓和后处理**。正式 hook 必须一起阻断这些兄弟调用。`renderLevel()` 内 `385 LevelRenderer.render` 后还有 `396 render3dHud`；只取消 `LevelRenderer.render()` 仍会留下第一人称与屏幕三维效果。

`LevelRenderer.render(...)`：`34 repositionCamera`、`99 FeatureRenderDispatcher.prepareFrame`、`586 addSkyPass`、`659 prepareChunkRendersIndirect` / `685 prepareChunkRenders`、`701 addMainPass`、`743 PostChain.addToFrame`、`769 FrameGraphBuilder.execute`、`809 compileSections`。区块生产发生在帧图之后，不因取消某次地形 draw 而停止。

`LevelExtractor.extract(...)` 在 `457` 创建 `RenderRegionCache`，在 `588` 调用 `createRegion(ClientLevel,long)`，在 `591` 创建 `SectionUpdateRenderState`。这些是原版区块编译输入，不是新场景资源提取协议。它还按原版可见集提取实体/方块实体，不能当作 RT 的完整驻留集。

## 3. 世界生产与绘制矩阵

表中“阻断”均指正式会话初始化、正式激活、故障和关闭期间的共同所有权规则；原版基准会话拥有独立计数。计数标识按职责命名，尚未接入的埋点明确列在 §6。

| 内容 | MC 26.3 原版生产/提取入口 | 绘制入口与静态证据 | 正式阻断点 | 必要 setup / 数据替代所有者 | 验证埋点 |
|---|---|---|---|---|---|
| 不透明、cutout 地形 | `SectionCompiler.compile(SectionPos,RenderSectionRegion,VertexSorting,SectionBufferBuilderPack)`；`316 BlockStateModelSet.get`、`326 ModelBlockRenderer.tesselateBlock` | `LevelRenderer.executeSolid` 在 `48` 调用 `ChunkSectionsToRender.renderGroup(OPAQUE,...)`；`OPAQUE` 含 `SOLID`、`CUTOUT` | 父世界入口 + `renderGroup` 的所有组；GPU 生产另见下行 | `extract/` 读取完整烘焙模型；Native 自有几何、AS、材质和相机射线；不使用原版 mesh/draw list | `terrain.opaque.draw`、`terrain.cutout.draw`；分别观测底层 SOLID/CUTOUT，而非只记 OPAQUE 次数 |
| 透明地形、玻璃、流体 | 同一 `SectionCompiler.compile` 创建 `FluidRenderer(FluidStateModelSet)`；原版流体与块网格进入 section 缓冲 | `executeClassicTransparency` 在 `119 renderGroup(TRANSLUCENT,...)`；OIT 路径由 `executeOit` 调用 `ChunkSectionsToRender.renderOit` | 同时阻断经典透明、OIT、water mask、depth bounds、translucent resort；不能只覆盖 OPAQUE | `extract/` 完整材质、流体角点高度与邻接；Native 自有透明/介质遍历和路径积分 | `terrain.translucent.draw`、`terrain.oit.draw`、`terrain.waterMask.draw`、`terrain.depthBounds.draw`、`terrain.resort.task` |
| 区块编译、region 提取、GPU 上传 | `LevelExtractor.extract` 的 `RenderRegionCache.createRegion`、`SectionUpdateRenderState`；`LevelRenderer.compileSections`；`RenderSection.compileSync/compileAsync`；`CompileTask.doTask` 在 `100 SectionCompiler.compile` | `SectionRenderDispatcher.uploadTerrainBuffersToGpu` 在 `60/72 UberGpuBuffer.uploadStagedAllocations`；`ResortTransparencyTask.doTask` 更新排序数据 | 停止原版 dirty→region→compile 调度；撤销在途任务发布；阻断上传与排序任务；不能用返回空 Results 伪造编译成功 | `extract/` 自有加载/变更/删除事件、不可变快照、epoch/revision；Native 自有局部几何上传与完成序号回收 | `section.region.create`、`section.compile.schedule`、`section.compile.task`、`section.mesh.publish`、`section.gpu.upload`、`section.gpu.uploadBytes` |
| 实体、装备、阴影、火焰、拴绳 | `LevelExtractor.extractVisibleEntities` → `EntityRenderDispatcher.extractEntity`；原版可见性不能成为 RT 驻留依据 | `LevelRenderer.submitFeatures` 的 `14 submitEntities` → `EntityRenderDispatcher.submit`；共用 feature 渲染器含 Model/Item/Shadow/Flame/Leash | 阻断世界 submit、feature 准备/上传与 draw；禁止原版实体颜色或深度合成 | `extract/` 实际模型、姿态、动画、当前/上一帧变换、装备和层材质；Native 正式实例/蒙皮 | `entity.submit`、`entity.model.prepare`、`entity.shadow.draw`、`entity.flame.draw`、`entity.leash.draw`、`entity.feature.draw` |
| 方块实体、文字与动态模型 | `LevelExtractor.extractVisibleBlockEntities` → `BlockEntityRenderDispatcher.tryExtractRenderState`；不能依赖已编译 section 的 blockEntity 列表 | `LevelRenderer.submitFeatures` 的 `31 submitBlockEntities` → `BlockEntityRenderDispatcher.submit` | 阻断世界 submit、feature 准备/上传与 draw；不保留原版告示牌/箱子层 | `extract/` 独立枚举完整方块实体，真实模型、姿态、文本、材质与删除事件 | `blockEntity.submit`、`blockEntity.feature.prepare`、`blockEntity.feature.draw` |
| 粒子与特殊粒子 | `ParticleEngine.extract(ParticlesRenderState,Frustum,Camera,float)`；`QuadParticleGroup.extractRenderState`、`ElderGuardianParticleGroup.extractRenderState` | `submitFeatures` 的 `77 ParticlesRenderState.submit`；`QuadParticleFeatureRenderer.prepareGroup/executeGroup` 及特殊模型 feature | 停止原版可见粒子 draw list / GPU 准备；粒子 tick/生成/寿命不能停止 | `extract/` 真实公告牌/模型/体积语义、纹理、位置、颜色、动画和生命周期；Native 自有透明/遮挡 | `particle.submit`、`particle.quad.prepare`、`particle.quad.draw`、`particle.special.draw` |
| 天空、日月星、维度天空 | `SkyRenderer.extractRenderState(ClientLevel,float,Camera,SkyRenderState)`；`LevelExtractor.extract` 在 `775` 调用；SkyRenderer 有 `buildStars/buildSunQuad/buildMoonPhases/buildEndSky` GPU 生产 | `addSkyPass`；`SkyRenderer.render` → sky/dark disc、sun/moon/stars、sunrise/sunset、end sky/flash | 阻断 sky pass 与原版天空 GPU 几何构建；SkyRenderer 在 `addSkyPass` 中懒创建，取消此父入口需验证构建计数 | `extract/` 环境属性、时刻、维度和天体语义；Native 环境辐射/几何/介质 | `sky.geometry.build`、`sky.draw`、`sky.celestial.draw`、`sky.dimension.draw` |
| 云 | 云纹理资源解析可作输入；`CloudRenderer.prepare(int,CloudStatus,float,int,Vec3,long,float)` 会构建网格/上传 | `LevelRenderer.prepareTranslucents` 在 `88 CloudRenderer.prepare`；经典 `CloudRenderer.render` 与 OIT `renderOit` | 同时停止网格 prepare 与两条 draw 路径；不能只取消经典 render | `extract/` 完整云资源/高度/颜色/运动语义；Native 自有可见表面和介质 | `cloud.mesh.prepare`、`cloud.gpu.upload`、`cloud.classic.draw`、`cloud.oit.draw` |
| 雨雪天气 | `WeatherEffectRenderer.extractRenderState`；`prepare(Vec3,WeatherRenderState)`、`uploadVertexBuffer` 在 `59 GpuDevice.createBuffer` | `prepareTranslucents` 的 `159 WeatherEffectRenderer.prepare`；`executeClassicTransparency` / `executeOit` 各调用 render / renderOit | 同时阻断 vertex 生产、经典与 OIT 绘制；保留游戏降雨语义和声音/粒子生成 | `extract/` 时间、天气、真实列/介质语义；Native 渲染 | `weather.vertex.prepare`、`weather.gpu.upload`、`weather.classic.draw`、`weather.oit.draw` |
| 世界边界 | `WorldBorderRenderer.prepare(WorldBorderRenderState,Vec3,double,double)`，`prepareTranslucents` 在 `140` 调用 | `WorldBorderRenderer.render/renderOit` | 阻断 prepare 与经典/OIT 世界边界 pass | `extract/` 边界状态；Native 自有几何/材质/遮挡 | `worldBorder.prepare`、`worldBorder.draw` |
| 第一人称手、物品、地图 | `LevelExtractor.extractPlayerState` 在 `121 FirstPersonHandsAndItems.extractRenderState` 提供动画语义 | `GameRenderer.renderLevel` 的 `396 render3dHud`；`render3dHud` 的 `141 renderItemInHand`；`FirstPersonHandsAndItemsRenderer.submitHandsWithItems` 与各 arm/map 分支 | 阻断整个 render3dHud、hand submit 与 feature 准备/draw；禁止 `integrate3DHudDepth` 带入原版深度 | `extract/` 实际模型、姿态、使用/装备动画、地图资源和独立投影；Native 特殊视图射线和 motion/depth | `firstPerson.submit`、`firstPerson.draw`、`firstPerson.depthIntegrate` |
| 水下/火焰/窒息/物品激活动画 | `ScreenEffectRenderer.submit`，含 `submitWater/submitFire/submitBlockSprite/renderItemActivationAnimation` | `render3dHud` 的 `184 ScreenEffectRenderer.submit`、`252 FeatureRenderDispatcher.renderAllFeatures`；debug crosshair 在 `419` 另绘制 | 阻断三维屏幕 feature 与 debug crosshair，二维 UI 中纯 HUD 保留 | 新渲染器世界后处理、第一人称与环境负责这些场景效果；`hook/` 保留纯二维 HUD | `screenEffect.submit`、`screenEffect.draw`、`worldDebugCrosshair.draw` |
| 世界文字、名称、告示牌文本 | EntityRenderer / 方块实体 submit、`TextFeatureRenderer.buildGroup`；字体资源可共享 | `FeatureRenderDispatcher` 的世界上下文文本 feature；GUI 的普通文本另走 GuiRenderer | 阻断世界文字 prepare/draw；不能按“文本”全局禁用 GUI 字体 | `extract/` 文本、位置、样式与交互状态；Native 自有深度/遮挡/材质 | `worldText.prepare`、`worldText.draw`；不能混入 `ui.text.draw` |
| 破坏动画、选择框、临时方块、gizmo | `LevelExtractor.extractBlockDestroyAnimation/extractBlockOutline`、transient block 队列与 gizmo 提取 | `submitFeatures` 的 `48 submitBlockDestroyAnimation`、`65 submitTransientBlocks`、`92 submitBlockOutline`、`112/128 DrawableGizmoPrimitives.submit` | 阻断这些世界 submit、feature GPU 生产和 draw；游戏交互事件仍须传播 | `extract/` 破坏进度、轮廓形状、临时模型、寿命/删除；Native 自有表面/遮挡 | `blockDestroy.submit`、`blockOutline.submit`、`transientBlock.submit`、`gizmo.world.draw` |
| 世界 lightmap、实体轮廓与后处理 | `Lightmap.render(LightmapRenderState)`；`preparePostEffects` 创建/解析世界 PostChain | `GameRenderer.render` 的 `248/275/279`；`LevelRenderer.render` 的 `743 PostChain.addToFrame`；`applyPostEffects` 的 `38 PostChain.process` | 世界分支兄弟入口一起阻断；新世界图像不得输入原版世界后处理/outline；纯二维界面 blur 需单独分类 | Native 负责光照、曝光、色调映射和世界后处理；Java 独立准备二维 UiLightmap/GUI 数据 | `worldLightmap.render`、`entityOutline.draw`、`worldPost.process`、`worldPost.framePass` |

## 4. 菜单三维预览、二维 UI 与最终呈现

| 内容 | 原版入口与证据 | 正式处理 | setup 替代者 | 验证埋点 |
|---|---|---|---|---|
| 主菜单全景 | `Panorama.extractRenderState`；`GuiRenderer.render` 在 `30 CubeMap.render(float,float)`；CubeMap 具有 `initializeVertices` | 禁止原版 cube 生产和三维 draw；保留菜单按钮、文本与新背景纹理的二维合成 | `extract/` 全景资源语义；Native 生成菜单预览；`present/` 导入预览纹理 | `preview.panorama.geometry`、`preview.panorama.draw` |
| 背包实体、皮肤、旗帜、书等 PiP | `GuiRenderer.preparePictureInPictureState` 的 `34 PictureInPictureRenderer.prepare`；后者 `181 renderToTexture`、`189 prepareFrame`、`237 renderAllFeatures`；具体类 GuiEntityRenderer/GuiSkinRenderer/GuiBannerResultRenderer/GuiBookModelRenderer | 不允许借 GUI 父入口执行原版模型生产/draw；逐预览用新渲染器纹理替代；GuiProfilerChartRenderer 属于二维图表，不能误禁 | `extract/` 实际预览模型、姿态、材质和专用相机；`present/` 预览输出与 GUI 纹理合成 | `preview.entity.draw`、`preview.skin.draw`、`preview.banner.draw`、`preview.book.draw`；新增预览类型未适配须明确拒绝 |
| 背包/HUD 物品图标与超大物品 | `GuiRenderer.prepareItemElements/prepareItemAtlas` 与 `OversizedItemRenderer.renderToTexture`；不能仅依据最终显示在二维矩形判定内部是二维 | 平面图片、字体与已有二维 icon 保留；凡从三维模型生成的 atlas/oversized 预览由新渲染器生产，再由 GUI blit；禁用共用 feature 前必须替代 icon 生产 | `extract/` ItemModelResolver 语义与资源；Native 预览生产；GUI atlas/布局适配 | `preview.itemAtlas.modelDraw`、`preview.oversizedItem.draw` 与 `ui.icon.blit` 分开 |
| 二维 HUD、聊天、文本、屏幕、按钮 | `GameRenderer.extract` 的 `136 Gui.extractRenderState`；Gui/Hud；`GameRenderer.render` 的 `354 GuiRenderer.render`；GuiRenderer 的 `prepareText/addElementsToMeshes/draw` | 保留真正的二维输入和 draw；新世界图像先写入主目标，再清二维 UI 所需深度、绘制 UI；禁止把之前的原版世界颜色/深度传入 | `hook/` 独立 GUI/global settings/projection；UiLightmap 与二维管线；`present/` 负责合成顺序 | `ui.extract`、`ui.draw`、`ui.text.draw`、`ui.icon.blit` 应非零；来源标签证明只读新世界颜色 |
| 最终窗口 present | Minecraft.renderFrame 的 `606 blitFromTexture`、`686 submit`、`716 present`；VulkanGpuSurface.blitFromTexture 的 `874 waitSemaphore`、`880 execute`、`897 signalSemaphore` | 保留窗口/交换链基础设施；最终 blit 源只能是“新世界 + 二维 UI”的主目标；旧 InterfaceCompose 的末端替换不属于该路径 | `present/` 对合法 VulkanCommandEncoder 排入 shared ready wait/acquire/copy-or-compose/release/released signal，沿用游戏 submit/present | `newWorld.compose`、`shared.ready.wait`、`shared.released.signal`、`surface.blit`、`surface.present`；GPU 捕获确认源资源身份 |

## 5. 正式 setup 与生命周期实施边界

1. `hook/` 不得直接 HEAD 取消全部 `GameRenderer.render` 后放弃 UI。要抽离窗口状态、主目标、global settings、二维 projection、UI depth 与 UiLightmap setup，保留二维 GUI 的提取/绘制/收尾。`renderLevel` 内世界 projection、fog、手部投影改由新场景快照与 Native 拥有，不能为获取这些 setup 再调用原版世界。
2. `GameRenderer.render` 开始已有主目标颜色/深度清理；共享图像合成须在该清理之后、GUI 绘制之前。失败时使用明确二维错误状态，不把旧世界颜色或 stale shared frame 当作正常世界继续展示。
3. 原子激活前，关闭原版 section region/compile/resort/upload 调度并处置已排队任务；完成中的旧任务不得在激活之后 publish。只清 compile queue、只拦 `SectionCompiler.compile`、只取消 terrain renderGroup 都不够。故障状态与关闭期间也不能重新放开这些入口。
4. 模型资源解析、blockstate 烘焙、纹理/字体资源与游戏动画/粒子 tick 可保留为数据输入。原版剔除集、draw list、mesh、lightmap 和 world render pass 不得成为新场景事实来源。资源重载必须有 resourceEpoch，换维度/重进世界必须有 worldEpoch；卸载和删除不依赖原版编译成功。
5. `FeatureRenderDispatcher.prepareFrame` 在 `prepareFrameWithContext` 的 `292` 上传 StagedVertexBuffer。它同时服务世界、手部、PiP 和物品图标，不能只在静态 `renderAllFeatures` 上挂一个全局取消器而仍生产 GPU 数据；需按场景上下文停止其生产，并完成新预览纹理替代。
6. 外部图像同步接入 `VulkanCommandEncoder` 的合法排队边界。`waitSemaphore/execute/signalSemaphore` 均拒绝在活动 RenderPass 中调用，并先结束当前 command buffer；`submit` 关闭 Submission、推进内部 timeline 序号和回收队列。真实操作返回计数不证明 GPU 完成，不能用于回收 slot。
7. 对外部图像执行 acquire/release 与 EXTERNAL 队列所有权；原版交换链仍由 VulkanGpuSurface 自己在 blit 中转换布局并等待 acquire/semaphore，再 present。共享输出不能假定交换链永久 TRANSFER_DST，也不能直接裸 submit 游戏 queue。
8. 缩放/最小化/恢复/交换链重建由 `present/` 发布新输出 epoch；旧 epoch 等双端实际完成后回收。游戏 UI device 销毁之前先结束独立世界会话与共享导入资源。窗口关闭专项记录见 [UI 探针说明](ui-device-probe.md)，当前世界保存/窗口关闭 watchdog 尚未通过。

## 6. 零计数埋点契约与当前缺口

**这些世界埋点本次尚未实现；表中的名称是待接入的具体审计契约，不是已经观测到的零值。** 本次已经工作的埋点仅为 UI 设备创建、交换链创建、首三次编码器操作、present 和 UI 设备 close；结果见能力报告。

正式 `hook/` 审计需同时记录：

| 层次 | 必须放置的位置 | 合法计数 |
|---|---|---|
| 原版入口尝试 | 各入口所有权判断之前，记录 attempt/blocked 与会话/来源标签 | blocked 可以非零；不得用它冒充零 executed |
| 实际生产执行 | 所有权判断之后、原版 region/compile/feature prepare/upload/publish 之前；异步任务携带 epoch | 初始化屏/正式/故障/关闭的世界 executed、上传字节与发布次数均为零 |
| 实际 GPU 世界 draw/dispatch | 每个分类的底层 render pass/draw/dispatch，附 GPU marker 与目标资源标签 | 所有原版世界与三维预览类别均为零；不能仅统计父方法调用次数 |
| 二维 UI 与新来源 | GUI draw、共享合成、最终 blit/present | 可正常非零；每次 UI 的背景颜色来源只能是新世界或初始化/错误屏 |
| 第三方自定义 feature | adapter 注册、world/preview 作用域和 GPU 提交入口 | 未适配必须报不兼容，不得放行未知世界 draw |

基准会话先用完整场景触发各个原版路径，证明埋点确实能计到非零；正式会话覆盖首帧、透明/OIT、手部、实体文字、特殊粒子、天空天气、所有 PiP、资源重载、换维度和失败，再检查零值及 GPU 捕获。不能在从未触发入口的空场景上宣称全所有权通过。

尚未完成：正式状态机与错误 UI、原子生产/绘制阻断、全部 setup 替代、零计数埋点、GPU 捕获、共享资源 import/ready/released、窗口重建、完整场景提取与模型/预览输出。JNI 与 IDL 未在本次更改；共享协议以 Native 会话产出的 `p1-present-contract.md` 为对齐输入，冻结后再接入。
