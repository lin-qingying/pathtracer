# M0.2 探针记录 / M0.3 线索

## M0.2 状态：代码完成，运行时日志待人工确认

### 已验证
- Fabric 模组在 MC 26.3 + Java 25 下加载成功（日志出现 `[M0.1] PathTracer client mod loaded`）。
- `./gradlew :mod:build` 成功；Mixin 配置无 apply 错误。
- Mixin 注入点 `GameRenderer.renderLevel()` 在 26.3 映射中存在（`public void renderLevel()`）。
- 探针代码编译通过，读取 `GameRenderState.levelRenderState` 下的相机、时间、天气、天空状态。

### 待人工确认（沙箱无法自动进入世界）
- 启动游戏并进入任意世界后，日志应出现（首帧强制输出一次，之后每 120 帧）：
  - `[M0.2][camera] pos=(...) rot=(...) proj=[...] viewRot=[...]`
  - `[M0.2][env] gameTime=... dimension=... skybox=... sunAngle=... weather=...`
- 验证命令：`./gradlew :mod:runClient`，进入世界后查看控制台或 `run/logs/latest.log`。

### 26.3 渲染架构关键发现（影响后续接入）
- 26.3 采用**提取式渲染状态**：`GameRenderer.gameRenderState()` 返回的 `GameRenderState` 一帧聚合了
  `levelRenderState`（相机、时间、天气、天空、实体/区块/粒子列表）。这使 M0.2/M1 的数据采集
  可集中在单一对象，无需分头 hook 多个提交点。
- 相机矩阵使用 **JOML**（`org.joml.Matrix4f`），不是 MC 自有矩阵类。
  - `CameraRenderState.projectionMatrix` / `viewRotationMatrix` 可直接读出 16 个 float。
- 原生渲染后端为 **com.mojang.renderpearl**（不是 OpenGL，也不是外部 Vulkan 互操作）。
  - `Minecraft.windowSurface()` 返回 `com.mojang.renderpearl.api.device.GpuSurface`。
  - `GpuSurface` 提供 `acquireNextTexture()` / `blitFromTexture(CommandEncoder, GpuTextureView)` / `present()`。
  - 关键接口 `GpuDevice`、`DeviceInfo`、`DeviceFeatures`、`GpuBackend`、`DeviceType` 均在
    `com.mojang.renderpearl.api.device` 包。
  - 这直接支撑 `方案.md` 的假设：26.x 原生 GPU 后端，可共享设备/交换链。
- 上述发现供 M0.3（渲染后端探查）与 M0.4（拦截点测绘）使用。
