# M0 汇总与 G0 决策门

- 日期：2026-11-18
- 目的：汇总 M0.1–M0.5 结论，记录 G0 决策结果，判定是否进入 M1。

## 1. 各里程碑状态

| 阶段 | 状态 | 关键结论 | 证据 |
|---|---|---|---|
| M0.1 环境 | ✓ 完成 | MC 26.3 + Java 25 + Fabric Loom 1.19.4 构建通过；官方模板要求 Java 25（非 21） | `mod/build/libs/*.jar` |
| M0.2 探针 | ✓ 代码完成 | Mixin 注入 `GameRenderer.renderLevel` 成功；**进世界后的日志需人工确认**（沙箱无法自动进入） | `docs/m0-probe-notes.md` |
| M0.3 后端 | ✓ 完成（静态） | 原生 Vulkan（renderpearl）属实，设备/队列可反射共享；**但游戏 device 未启用 RT 扩展** | `docs/m0-backend-report.md`, ADR-001 |
| M0.4 拦截 | ✓ 完成（静态） | 9 个拦截点；P1/P2/P5/P7 可达；实体骨骼需 P8（高风险） | `docs/m0-intercept-points.md`, ADR-002 |
| M0.5 数据通道 | ✓ 完成 | C++/Java 均 180 B；分配 0.00068 B/帧；C++ 读取 4.59 ns；CI 守卫有效 | `docs/m0-data-channel-report.md`, ADR-004 |

## 2. 方案第 11 节 4 个问题的回答

| # | 问题 | 答案 | 状态 |
|---|---|---|---|
| 1 | Vulkan 设备/队列能否共享，交换链谁管理 | 能共享：`VulkanDevice.vkDevice()` 等 public；交换链由 `GpuSurface` 管理，可取 `acquireNextTexture` + `blitFromTexture`。**但无 RT 扩展** | ✓ 已答（ADR-001） |
| 2 | 提交点在哪里，能否无侵入拦截 | 提取式：`LevelExtractor.extract`（采集）+ `LevelRenderer.render`（总入口）。均可 Mixin 注入，不改原版源码 | ✓ 已答（ADR-002） |
| 3 | 最低档位 RTX 3060 还是 4070 | **已定：RTX 2060+**（都不选，用户自定义） | ✓ 已答（G0） |
| 4 | 第一版是否接受不支持模组实体 | **接受：仅原版** | ✓ 已答（G0） |

## 3. 新增的关键决策（相对原方案）

1. **数据契约**：FlatBuffers → 定长结构体 + 自研 struct IDL（ADR-004）。已实测验证。
2. **光追能力**：共享设备无硬件 RT。改为 compute 基线 + 评估自建 RT 设备（ADR-001）。**影响性能目标**。
3. **Java 版本**：25（原方案写 21/25 二选一）。
4. **实体骨骼**：`EntityRenderState` 无骨骼矩阵，M5 需 P8 spike 或代理体降级。

## 4. G0 决策结果（用户已拍板，2026-11-18）

| # | 决策项 | 结果 | 影响 |
|---|---|---|---|
| D1 | 光追路线 | **B：自建 RT 设备 + external memory 互操作**（否决 compute 基线与光栅化降级） | ADR-001 已反转；M1 早期须验证 interop |
| D2 | 最低显卡 | **RTX 2060+**（否决 1060 与 4070） | 有 RT core + Tensor core；性能目标下调 |
| D3 | 性能目标 | **1080p / 60 FPS**，内部约 960×540 | 原 1440p 目标下调 |
| D4 | 超分后端 | **FSR**（2060 上 DLSS 2.x 重新可用，M6 可重评） | 不依赖 Frame Gen |
| D5 | 模组实体范围 | **第一版仅原版**，模组走原管线深度合成 | M5 工作量收敛 |
| D6 | 实体骨骼 | **先代理体**（沿用 M0.4 建议，未反驳即默认） | M5 用 bbox/模型 ID；P8 spike 仍可选 |

**否决记录的理由**：
- 1060 → 2060：1060 无 RT core，无法支持 `VK_KHR_ray_query`，B 路线物理不可行。
- compute 基线 → 自建 RT：用户明确要求保住硬件光追，compute 性能上限不可接受。
- 1440p → 1080p：2060 算力不足支撑 1440p 路径追踪。

## 5. G0 判定

**判定：通过（Go）**，进入 M1。

前置条件：
1. ✓ ADR-001/002/004 已定稿；数据通道已实测。
2. ⏳ M0.2 进世界日志确认待人工执行（1 分钟，不影响 M1 编码）。
3. M1 早期必须加一个 **interop spike**：验证 external memory 在自建 RT 设备与游戏设备间可用；失败则回退 host staging 或重评路线。

## 6. M1 前置条件检查

| 条件 | 状态 |
|---|---|
| G0 通过 | ⏳ 待用户确认 D1 |
| 契约 v1 冻结 | ✓ IDL + 两端生成 + CI 校验 |
| 设备接入层 | ✓ ADR-001 确定路径 |
| 拦截点 | ✓ ADR-002 确定 P2+P1 |
| Java 环境 | ✓ Java 25 构建通过 |
