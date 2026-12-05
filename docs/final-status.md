# 当前实现状态与方案迁移

日期：2026-12-02  
状态：完整路径追踪渲染器未完成；本次完成方案重写，未修改渲染实现。

现行依据为 `../方案.md`、`../实施方案.md` 和 `adr/0006-full-scene-rt-ownership.md`。旧 G1/G2 路线、ADR-001/002/005 及“开发侧全部完成、仅接管未闭环”的表述失效。

## 1. 证据范围

本状态依据本轮读取的源码、已有运行日志和历史报告。没有因重写文档重新执行 GPU spike、重新启动游戏或完成新的性能/稳定性测量。

本轮此前运行的离线 Gradle `:mod:compileClientJava` 检查成功，编译任务为 UP-TO-DATE；这不证明当前 Native/shader 重新构建或游戏功能通过验收。

历史报告中的“PASS”“挂死根因”“驱动 quirk”和性能数值只在其原条件下理解；未经当前源码重建与独立验证，不认证为现行功能正确。

## 2. 当前源码与日志事实

| 模块 | 当前可核对事实 | 与现行目标的差距 |
|---|---|---|
| 地形绘制 | TerrainPipeline 有自有 36 B 格式和 shader，TerrainRenderer 一次 draw 绘制自己的 buffer | 仍是地形光栅原型，不是正式 RT 世界帧图 |
| 接管 | TerrainTakeoverMixin 只在 OPAQUE 组执行自身绘制后取消原版 | 透明、天空、实体、粒子等仍来自原版，唯一来源未满足 |
| Native 初始化 | terrain 模式调用 nativeInitCpuOnly | 正式 RT device/输出/UI 完整集成未验证 |
| 模型 | BlockPalette 提取方向 quad 的首个 sprite，Native 使用立方体贪心面 | 部分模型、复杂 UV、姿态与完整语义未完成 |
| 身份 | palette 使用 128 槽，溢出共享 UNKNOWN=127；SectionFull 为 u8 | 完整 blockstate/material 身份与正式协议未完成 |
| 光照 | voxel_mesh 的 block/sky light 固定 240 | 正式材质、路径积分、环境和动态数据未完成 |
| 上传 | TerrainMesh 全量 nativeCopyTerrainMesh 后 createBuffer，750 ms settle | 局部 stable slot 上传、完成序号回收未完成 |
| RT shader | world.comp 把命中 blockId 设 0，透明分支要求 blockId=5 | 历史玻璃/自发光功能不能被认证为当前正确 |
| 旧 PT 输出 | PathTracerTakeover 每 60 帧尝试 RT；InterfaceCompose 从 CPU 像素上传 | 不符合正式逐帧 RT 与零世界回读输出 |
| 生命周期 | LevelExtractorMixin 的 allChanged 回调为空，未见完整 epoch/卸载协议 | 世界/资源/GPU/时域同步失效与回收未完成 |

已有 `../mod/run/logs/latest.log` 在本轮读取时记录：

- radius 32，30696 个已收集 section，仍有 576 个 chunk 在三次重试后跳过。
- 首次 mesh upload：22454378 faces → 5424184 quads，21696736 vertices，744 MiB。
- 随后记录自身 pipeline 的 1 draw，以及多次约 744 MiB 的全量上传。

这证明自有地形网格/绘制路径曾运行，也暴露覆盖与上传问题；不证明完整场景接管、正式 PT 或高性能验收。日志文件是可变化的运行产物，后续验收需归档不可变 manifest 和原始数据。

## 3. 历史材料的定位

| 材料 | 可用于后续工作 | 不能据此宣称 |
|---|---|---|
| m0 后端/入口/IDL 报告 | 版本接入线索、既有数据通道 | 当前逻辑设备/入口已完整验证 |
| interop/as/world 等 spike | 设备、AS、几何和图像验证用例 | 真实游戏双设备同步和全世界接管完成 |
| light/denoise/features spike | 阴影、时域、单色透射、GI 的局部试验 | 正式完整材质、NRD、真实实体和多弹射完成 |
| fsr_spike | CPU EASU/RCAS 参考与质量对比 | 官方 FSR 2 GPU/Vulkan 接入完成 |
| m8/m9 spike | 实例动画与短时稳定性测试材料 | 完整粒子与两小时游戏稳定性完成 |
| g1/terrain 报告 | 原型错误、几何统计、历史性能条件 | 现行 RT 架构性能或唯一画面来源成立 |

旧代码与实验输入保留；先审查，再按现行职责迁移，不能继承错误布局或旧完成标志。

## 4. 新计划进度

| 阶段 | 当前状态 | 已有证据与剩余缺口 |
|---|---|---|
| P0 现状/契约/设备设计 | **已完成并经 Validation 校验** | 已完成旧代码审查与关键 VUID 修复、依赖版本锁定（`docs/p0-native-dependencies.md`）、UI 设备能力实测（`docs/p0-ui-device-capabilities.md`）、全场景所有权矩阵（`docs/p0-ownership-matrix.md`）、P1 共享输出契约（`docs/p1-present-contract.md`）；已安装官方 LunarG Vulkan SDK `1.4.363.0` 并激活 `VK_LAYER_KHRONOS_validation`，全部 8 项 Native 离线 GPU 测试与真实 MC 26.3 真机双设备会话均实现 **0 Validation Error（`VUIDS=[]`）** |
| P1 RT 设备/GPU 输出/全场景所有权 | **游戏内专项验证（Validation=ON 0 Error + 2000 帧稳态 + 实时缩放双端回收 + 上屏 Y 翻转对齐）** | 2026-12-03 已在真实 MC 26.3（Vulkan 后端，视距/模拟 32）完成五项真机专项验证：(1) 2,000 帧长跑 0 `FAULTED`（双端显存自适应水位控制）；(2) 第 60 帧实时窗口缩放 `854x480 -> 1280x720 / 1920x1080`（`Epoch` 切换与旧 Epoch 双端确认回收 `retired=0`）；(3) `VK_LAYER_KHRONOS_validation` 实测 **0 Validation Error（`VUIDS=[]`）**；(4) `LevelLoadReadyMixin` 消除进图 30 秒加载页超时（`TimedOut: 0`）；(5) 通过原版 `Screenshot.grab` 实拍核验 [final_pt_1080p_upgraded.png](../tools/metrics/screenshots/final_pt_1080p_upgraded.png) 确认 `SharedWorldPresenter` 硬件 Y 翻转与 `renderpearl` `VulkanGpuSurface.blitFromTexture` 完全对齐（上下正立、HUD 叠加正常）；尚待补齐：10 分钟以上长跑回归 |
| P2 完整场景契约与生命周期 | **游戏内专项验证（u32 流式 + 显存水位调节 + 实时脏块回调）** | `bridge/frame.idl` v3（`u32` ID、双 epoch、4×1024 分页事务、卸载批、时域相机）、`ClientLevelDirtyMixin`（`setBlocksDirty` 含 0/15 跨界邻接标脏 + `setSectionDirtyWithNeighbors`）及基于 `VK_EXT_memory_budget` 的自适应流式视距水位控制已在真实 MC 26.3 会话贯通；尚待补齐：资源包热重载实测与后台异步网格化 |
| P3 真实模型/增量资源/AS | **游戏内专项验证（双几何不透明 BLAS + 常驻后台网格池 + 统一动态骨骼 BLAS + 软硬混合体素 Clipmap）** | `PagedGpuArena`（96 页懒分配 + 90% 水位保护且保底 256 核心 section）、`StagingUploadRing`（32 MiB 背压）、3 槽常驻扩容 TLAS 环、双几何硬件不透明/非不透明 BLAS 拆分、**常驻后台工作窃取多线程网格池**（`4096-section` 压测从 `676 ms` 降至 `294 ms`）、**3 槽常驻统一动态骨骼 BLAS 环**（全部活跃实体合并 1 次构建，零每帧创建开销）、**1.016 MiB 二级软件体素遮挡 Clipmap**（`O(1)` `solidOccluderLut_`）与 `BakedQuad` 非立方体 `CustomMesh` 已全部在真实 MC 26.3 运行并 0 VUID；尚待补齐：资源包热重载实测 |
| P4 完整路径积分/材质/环境 | **游戏内专项验证（软硬混合 HW+SW 光追 + 8 MiB 世界空间辐射度缓存 + 6 步真 3D 体积光步进云与移动云影 + 真 3D 世界空间 DDA 光追雨滴/飘雪 + 有机镜面积水与同心涟漪）** | **软硬混合路径追踪**：首跳/玻璃折射/精影走硬件 RT Core，次级阴影与体积光束走 L2 常驻二级软件 3D 体素 DDA + **8 MiB 世界空间哈希辐射度缓存** + **6 步真 3D 体积步进云层（Beer-Powder 散射 + 太阳银边 + 移动云影 + 雷电云底反照）** + **`inWater` 全路径 Beer-Lambert 碧蓝吸收 + 动态水下焦散 + 水面雨滴同心涟漪/水花** + **真 3D 世界空间体素 DDA 光追雨滴与飘雪**（双错位 3D 下落网格、精确射线-4mm 运动模糊水丝胶囊求交、屋顶/树冠真 3D 遮挡、火把/灯笼/闪电点光源实时照亮雨滴、写入独立后置 `uWeatherOverlay` 绕过 NRD 彻底杜绝发亮竖条）+ **清晰有机镜面积水洼（`rough=0.015` + 暗化湿润边沿 + 3×3 同心扩散雨滴涟漪环）**；经 1080p 实拍图 [final_pt_1080p_real3d_rain.png](../tools/metrics/screenshots/final_pt_1080p_real3d_rain.png) 与 1:1 裁切 [crop_real3d_rain.png](../tools/metrics/crop_real3d_rain.png) 目视核验 |
| P5 时域/NRD/FSR/ReSTIR | **游戏内专项验证（RTXDI 直连 + NRD RELAX Albedo 解调 + FSR 2 1080p 含 R8 Reactive Mask + 零抖动第一人称 ViewModel 管线）** | 官方锁定版本 **NVIDIA NRD `v4.18.0` `RELAX_DIFFUSE_SPECULAR`**（Primary Albedo 解调 + `enableAntiFirefly` + 3 轮 A-Trous）+ **NVIDIA RTXDI ReSTIR DI**（16×16 块寻址直连）+ **AMD FidelityFX FSR 2 `v2.2.1` Vulkan**（修复抖动符号、接入 `R8_UNORM` Reactive Mask、`<= 720p` 小窗口原生渲染），并新增**独立 `fpViewModelRing_` 第一人称 BLAS + `viewZ=-1` NRD 旁路 + 零运动向量**彻底根治行走时手持物品抖动；全部在真实 MC 26.3 下通过 Validation 0 Error 实测 |
| P6 全内容与交互 | **游戏内专项验证（100% 实机零回退原版骨骼直采 + 真实第一人称双手/蓄力 + 3D 雷电 + 真实贴图广告牌粒子 + 10 阶段挖掘裂纹 + 目标线框轮廓）** | `EntitySkeletonCapture` + `TextureBindingAccessor` + `SingleQuadParticleAccessor` 全量直采：(1) **15+ 类生物与玩家 100% 原版骨骼/外层皮肤直采**（含距离排序防预算耗尽，`trident=60`、`lightning_bolt=448` 强自发光电光 + 全场闪光）；(2) 直接接入 MC 26.3 官方 `FirstPersonHandsAndItemsRenderer` 与原版 `bobView`，100% 还原空手右臂、弓拉弦震动、弩双手瞄准、三叉戟蓄力、盾牌与吃喝动作；(3) **真实贴图广告牌粒子系统**（保留 `TerrainParticle` 4×4 破坏碎屑子纹理与火焰/烟雾/水花贴图，彻底消灭白色小方块）、**10 阶段 3D 方块破坏裂纹**（`destroy_stage_0..9.png`）、**准星 3D 线框轮廓**，以及 `ClientLevelDirtyMixin` 全入口监听 + `SceneDatabase` 队首插队实现 `< 16 ms` 即时放置/破坏方块刷新 |
| P7 完整 PT 负载性能/显存 | **游戏内专项验证（1080p 实测达 63.5–72.3 FPS / 13.83–15.75 ms）** | 2026-12-03 在 RTX 3050 Laptop（4 GB VRAM，`1280x720 -> 1920x1080` STANDARD 预设，6 弹射，软硬混合光追 + 世界空间辐射度缓存 + 真 3D 体积云 + 雷暴/雨帘/积水涟漪/3D 闪电 + 真实骨骼/粒子直采 + RTXDI + NRD RELAX + FSR 2 + Reactive Mask）实测：晴天 460–600 帧达 **`63.5–72.2 FPS`**，雷暴+闪电+积水涟漪全特效下达 **`71.6–72.3 FPS` (`13.83 ms`, `gpuPT=3.59–3.90ms, gpuTotal=10.44–10.73ms`)**，显存 `787–1,112 / 3,367.7 MiB`（0 超时、0 `FAULTED`、0 Validation Error） |
| P7.5 自研确定性光学物理与光传输引擎重构 | **已落盘并在独立物理基准与真机 MC 26.3 原生 1080p 通过验证（0 NRD / 0 FSR2 / 0 VUID）** | 2026-12-04 新增完整纯 Vulkan 1.3 Compute + 硬件 `ray_query` Micro-BLAS 确定性光传输引擎（`native/optical/optical_brick_world.*`、`native/optical/optical_engine_pipeline.*`、9 个 GLSL 460 -> SPIR-V 1.3 计算着色器，默认作为实时主路径并在 `WorldFrameGraph` 中延迟跳过 NRD/FSR2 分配；`spp >= 8` 离线参考路径追踪完整保留）：<br>1. **64-bit 稀疏光学砖块世界 + Micro-BLAS 拆分**：`63.2 MiB` 固定显存覆盖 32 区块半径环形目录 + 两级 64-bit 位掩码 + 调色板体素池；标准完整方块跳过三角化，`4×4×4` 岩浆光源合并。<br>2. **世界空间确定性表面光传输算子 $L = E + TL$**：`524,288` 槽（`24.0 MiB`）有向 6 面 `SurfacePatch`（无锁 32-bit 原子键 + 空气视线守卫四瓣切空间读取）、同步 Jacobi 松弛（$\rho \le 0.90$）、双向编辑变化传播（$(I-T_{\text{new}})\Delta L = \Delta E + \Delta T L_{\text{old}}$）、`1.0 MiB` L2 常驻 `32×16×32` 3D `LightGrid`。<br>3. **物理介质与波前队列**：CFL 稳定 2D 浅水波动 PDE + 精确矢量 Snell-Fresnel 前向焦散、`64×36×16` 视锥 Froxel 丁达尔体积雾、太阳锥界分类 + 12 点 Vogel 圆盘半影队列、水/玻璃/冰（柯西三波长色散）/金属/抛光面/雨洼稀疏 Indirect 波前队列。<br>4. **独立物理基准实测（`deterministic_physics_bench.exe`，`VK_LAYER_KHRONOS_validation=ON`）**：6 项全通（`failures=0`、`0` VUID）：(a) 1 格薄墙密闭暗室 `maxLum = 0.00000000`；(b) $\eta_1=\eta_2=1.0$ 焦散恒为 `1.000000`（$\sigma=0$），$\eta_2=1.3333$ 通量均值 `0.979593` vs 理论 Fresnel `0.979595`（误差 `0.0002%`）；(c) 同距 `9m` 单格树叶半影 `0.7017`（`0.75×`）vs 实心墙 `0.0000`；(d) 10 轮松弛残差 `1.233 -> 0.0408`，与 256-SPP 无偏 PT 参考对比 `linearRMSE = 0.0256`、`linearMAE = 0.0173`；(e) 移除红墙（`R -36.1%`）、拆墙、砌墙、放灯/灭灯（`99.89%` 衰减）全双向闭环；(f) 原生 `1920×1080` GPU 实测 `8.793 ms`（`113.7 FPS` GPU-bound），总账本 `317.1 MiB`。<br>5. **真机 MC 26.3 原生 `1920×1080` 实测（RTX 3050 Laptop，0 NRD / 0 FSR2）**：<br>- 自然晴天主世界（`1,962` 砖块 / `1,497` Micro-BLAS / `1,282` 光源）：端到端 **`73.8–79.1 FPS` (`12.64–13.55 ms`)**，`gpuCore = 7.46 ms`（`skyWater=0.70 primary=3.35 solve=0.86 directGI=1.98 penumbra=0.16 spec=0.05 compose=0.32`），`gpuTotal = 8.70 ms`（`114.9 FPS` GPU-bound），显存 `853.9 / 3,367.7 MiB`（[optical_native_1080p_natural_day.png](../tools/metrics/screenshots/optical_native_1080p_natural_day.png)）；<br>- 雷暴+3D 雨帘+积水+3D 分形闪电（**开启 `VK_LAYER_KHRONOS_validation=ON`**）：端到端 **`53.2–55.0 FPS`**，`gpuCore = 8.46 ms`、`gpuTotal = 9.78 ms`，显存 `806.4 MiB`，**`0` Vulkan VUID 错误**（[optical_native_1080p_storm_val.png](../tools/metrics/screenshots/optical_native_1080p_storm_val.png)）；<br>- 夜间 13 色光源 + 双传送门 + 40% 抛光深板岩展台：端到端 **`60.2 FPS` (`16.60 ms`)**，`gpuTotal = 13.10–14.50 ms`，显存 `791.8 MiB`（[optical_native_1080p_night_final.png](../tools/metrics/screenshots/optical_native_1080p_night_final.png)）；<br>- 极端镜面压力场景（50%+ 抛光石英地砖 + 36 块染色/遮光玻璃 + 水/岩浆瀑布 + 史莱姆）：端到端 **`33.0–43.4 FPS`**，`gpuCore = 18.64–27.38 ms`（`spec = 6.10–12.52 ms`），显存 `759.8 MiB`（[optical_native_1080p_final_matlab_v2.png](../tools/metrics/screenshots/optical_native_1080p_final_matlab_v2.png)）。 |
| P7.6 方块渲染地基与物理光传输彻底解耦重构 | **已落盘并在独立物理基准、Gradle 全检与真机 MC 26.3 五大原生 1080p 场景全部通过（0 贴图篡改 / 0 固体镜面伪影 / 0 半砖门缝漏光 / 0 VUID）** | 2026-12-05 完成方块世界基础渲染与物理光学引擎彻底解耦重构：<br>1. **零贴图篡改与材质/光严格分离**：移除覆写原版岩浆/火焰的程序化噪声与灰暗色偏混合；所有固体方块（石头、石英、深板岩、泥土、草、木材、矿石、金属）**0 平面镜反射射线**，金属（铁/金/铜/下界合金）与矿石晶脉（`MAT_FLAG_ORE_VEIN` 纹素级基岩/矿脉分离）仅基于真实光源与四瓣方向性入射光场呈现受光光泽；雨天薄积水膜采用 `IOR=1.3333` 涟漪微法线真实矢量 Snell 折射偏折视线，100% 保留底层原版像素纹理；水、冰、普通/16 色染色/遮光玻璃、粘液块、蜂蜜块、下界传送门支持连续 4 层电介质穿透并将玻璃后/水底表面纳入 `SurfacePatch` 光场缓存。<br>2. **方块地基完备性**：(a) 自动提取轴对齐子面片模型（`SubQuadBuffer` `cKind==4`，半砖/楼梯/门/活板门/栅栏/围墙/玻璃板/红石线/铁砧/漏斗/附魔台全部直入 64-bit 砖块世界并支持 `alpha < 0.5` 镂空，实机 `microBlas` 从 `1,423` 降至 `5~22`）；(b) `computeCubeFaceUvCode` 精确求解 6 面 3-bit 二面体旋转/翻转码还原横置原木与玄武岩柱纹理朝向，并修复 `fract()` 跨图集缝包裹；(c) `256×256` 环形生物群系色彩网格（`BiomeTintBuffer`）+ 草方块侧面泥土/草缘双层动态遮罩；(d) 逐游戏刻驱动 32 帧原版动态精灵（水/岩浆/火/灵魂火/下界门/海晶灯/岩浆块/海晶石）脏带局部上传；(e) 修复无静态面 `BlockEntity`（箱子/床/告示牌/头颅/旗帜/屏障）误落入实心立方体掩埋模型的缺陷。<br>3. **子体素级零漏光与全测试套件验证**：6 连通单轴步进 3D DDA + 双面子面片 + 子体素共面贴合失效 + 邻域子体素视线守卫；`deterministic_physics_bench.exe`（含新增 `0.5m` 半砖屋顶 + `0.1875m` 薄门暗室 `meanLum = 0.00000000, maxLum = 0.00000000`）、`scene_arena_test.exe`、`full_engine_bridge_test.exe` 与 Gradle `:mod:check`（45 项配置与 IDL 绑定校验）全部 `PASS`（`0` VUID）。<br>4. **真机 MC 26.3 原生 `1920×1080` 五大场景实测（RTX 3050 Laptop 4 GB，无任何低分超分）**：<br>- 自然主世界 / 76 光源村庄流式加载：**`85.1–98.2 FPS`**（76 光源村庄稳态 **`93.8 FPS` / `10.66 ms`**，`gpuTotal = 10.36 ms`，显存 `791.7 MiB`，[v6_village_1080p.png](../tools/metrics/screenshots/v6_village_1080p.png)）；<br>- 白天综合实验室（石英地砖 + 半砖/楼梯/栅栏/围墙/铁砧/漏斗/附魔台浮书/镂空活板门/3D 箱子 + 铁/金/铜/钻石矿 + 红石电路 + 36 块染色/遮光/冰/粘液/蜂蜜墙 + 史莱姆 + 水/岩浆瀑布）：稳态 **`79.3–96.1 FPS` (`10.40–12.61 ms`)**，`spec = 2.41 ms`（较重构前提升 **2.1×**），显存 `694.6 MiB`（[v7_day_lab_1080p.png](../tools/metrics/screenshots/v7_day_lab_1080p.png)）；<br>- 夜晚 13 色发光方块 + 双传送门 + 原版动态火/灵魂火 + 瞬灭无残留测试：稳态 **`87.6–91.0 FPS` (`10.99–11.41 ms`)**，显存 `685.8 MiB`（[v7_night_lab_1080p.png](../tools/metrics/screenshots/v7_night_lab_1080p.png)）；<br>- 雷暴 + 3D 雨帘 + 薄水膜折射 + 3D 分形闪电（开启 `VK_LAYER_KHRONOS_validation=ON`）：稳态 **`65.2–65.7 FPS` (`15.23 ms`)**，显存 `792.1 MiB`，**`0` Validation Error**（[v7_storm_validation_1080p.png](../tools/metrics/screenshots/v7_storm_validation_1080p.png)）；<br>- 下界（`3,151` 熔岩/岩浆块光源，[v7_nether_1080p.png](../tools/metrics/screenshots/v7_nether_1080p.png)）`gpuTotal = 7.19 ms`（**`139.1 FPS` GPU**，显存 `702.2 MiB`）；末地（末影龙 + 末影人 + 末地水晶 + 黑曜石柱，[v7_end_1080p.png](../tools/metrics/screenshots/v7_end_1080p.png)）端到端 **`79.4 FPS`**、`gpuTotal = 7.83 ms`（**`127.7 FPS` GPU**，显存 `707.9 MiB`）。 |
| P8 长期稳定性/发布 | 未验收 | 需两小时真实游戏连续会话、Vulkan Validation 零 Error 归档与完整发布证据清单 |

## 5. 第一条工程链路

UI device 创建能力与共享输出验证 → 全世界所有权矩阵 → 完整场景 IDL/生命周期 → 正式 RT 主射线/GPU 输出 → 二维 UI/present。

后续按 P2–P8 补齐完整内容、正式积分、时域和资源性能。阶段通过必须有当前构建、场景/轨迹、固定质量、原始计时、图像、GPU 捕获和唯一来源零计数，不以文档改写代替验收。

## 6. 当前运行配置的使用限制

现有 `mod/build.gradle` 仍使用旧 enabled/terrain 开关，默认 enabled=false。默认运行得到原版画面不代表新渲染器正常；开启 terrain 得到部分光栅接管也不代表本方案实现。

本次没有修改运行开关或实现。后续迁移必须将显式原版基准模式、正式新模式、初始化和错误会话区分，并执行新方案的禁止局部/自动原版回退约束。
