# M0.3 渲染后端探查报告

- 日期：2026-11-18
- 方法：对 MC 26.3 的 mapped client jar（`minecraft-client-only.jar`）逐类 javap + 常量池字符串提取。全程静态证据，未猜测。
- 结论一句话：**原生 Vulkan 后端的设备/队列/交换链可共享（证实方案假设）；但游戏未启用硬件光追扩展，路径追踪必须走"共享设备 + 自建 RT 管线"路线，需自行启用扩展或改用软件/计算着色器方案。**

## 1. 后端是什么

- MC 26.3 使用 `com.mojang.renderpearl` 作为渲染抽象层，**抽象后端为 Vulkan 与 OpenGL 二选一**。
  - 存在 `com.mojang.renderpearl.backend.vulkan.*` 与 `...backend.opengl.*` 两套实现。
  - `GpuBackend.getName()`/`createDevice(GpuDebugOptions)` 决定实际后端。
- `DeviceInfo.backendName()` 在运行时返回实际后端字符串；`DeviceInfo.type()` 返回 `INTEGRATED/DISCRETE/VIRTUAL/CPU`。
- 关键 API 均为 Java 接口：`GpuDevice`、`GpuSurface`、`CommandEncoder`、`RenderPass`、`GpuTexture(View)`、`GpuBuffer`。风格接近 WebGPU。

## 2. 设备/队列/交换链能否共享 —— 能

静态证据（均为 public 成员，非私有 hack）：

| 目标 | 路径 | 可见性 |
|---|---|---|
| VkInstance | `VulkanInstance.vkInstance()` | public |
| VkDevice | `VulkanDevice.vkDevice()` | public |
| 图形队列 | `VulkanDevice.graphicsQueue()` → `VulkanQueue.vkQueue()` | public |
| 计算队列 | `VulkanDevice.computeQueue()` | public |
| 传输队列 | `VulkanDevice.transferQueue()` | public |
| 显存分配器 | `VulkanDevice.vma()` (VMA allocator handle) | public |
| 物理设备 | `VulkanPhysicalDevice.vkPhysicalDevice()` | public |
| 交换链 | `VulkanGpuSurface` 持有 surface 与 swapchain 资源 | 实现类可达 |

**可达链（反射）**：
```
Minecraft.windowSurface()                       -> GpuSurface (FrontendGpuSurface)
  .backend                                       -> GpuSurfaceBackend (VulkanGpuSurface)
  ... -> VulkanDevice
        .vkDevice() / .graphicsQueue() / .vma() / .instance()
```
`FrontendGpuDevice.backend` 同样指向 `VulkanDevice`（`GpuDeviceBackend`）。两条路径均可拿到 `VkDevice`。

**接口层另有一条不依赖反射的接入途径**：
- `GpuSurface.acquireNextTexture()` 获取下一帧交换链纹理；
- `GpuSurface.blitFromTexture(CommandEncoder, GpuTextureView)` 把任意纹理 blit 到交换链；
- 即渲染器可先把结果画到自己的 `GpuTextureView`，再由游戏 API blit 上屏 —— **无需直接碰 swapchain 同步**。

ADR-001 建议两条都保留：反射直连用于高性能路径，blit 用于回退。

## 3. 致命约束 —— 游戏未启用硬件光追

`DeviceInfo.features()` 的 `DeviceFeatures` 仅含：
`wireframeFillMode`, `shaderDrawParameters`, `multiDrawDirectInterleaved/Separate`, `multiDrawIndirect`, `drawIndirect`, `nonZeroFirstInstance`, `persistentMapping`。
**无任何 ray tracing / acceleration structure 字段。**

`VulkanFeatureSets` 常量池中的扩展全集：
```
VK_KHR_dynamic_rendering, VK_KHR_push_descriptor, VK_KHR_synchronization2,
VK_KHR_swapchain, VK_KHR_portability_subset,
VK_EXT_multi_draw, VK_EXT_vertex_attribute_divisor, VK_EXT_calibrated_timestamps,
VK_NV_device_diagnostic_checkpoints
```
**缺 `VK_KHR_acceleration_structure` 与 `VK_KHR_ray_query`。**
jar 内也无任何 RayTracing/RayQuery/AccelerationStructure 相关类。

含义：
- 复用游戏的 `VkDevice` 时，**不能**直接调用 vkCmdTraceRaysKHR / rayQuery —— device 创建时未开启这两项 feature/extension。
- 方案第 5 节（ReSTIR DI/GI/PT + 硬件 BVH 遍历）依赖的能力在当前 device 上不可用。

## 4. 可选路线（按推荐度）

| 路线 | 做法 | 代价 / 风险 |
|---|---|---|
| **A. 自建 RT 设备 + 外部内存** | Native 自建启用 RT 的 VkDevice；场景几何/blit 结果用 `VK_KHR_external_memory` 与游戏设备互操作 | 回到早期方案的互操作复杂度；跨设备同步；显存双份。但保住硬件 RT |
| **B. 共享设备 + 计算着色器路径追踪** | 用游戏 VkDevice，纯 compute shader 手写 BVH 遍历 / ray query 模拟（无硬件 RT 单元） | 性能远低于硬件 RT；60 FPS 目标基本不可达；但集成最简单、无互操作 |
| **C. 共享设备 + Shader 扩展** | 尝试给游戏 device 追加 RT 扩展（需改 FeatureSet/重建 device） | 侵入 MC 初始化，版本适配高风险；需要 MC 内部支持，未证实 |
| **D. 降级为混合光栅化** | 保留 MC 光栅化，只做屏幕空间/探针式间接光 | 放弃"唯一着色来源"目标，画面一致性下降 |

**推荐**：先落地 B 作为可运行基线（验证集成、降噪、数据通道），同时评估 A 作为性能路线。是否追求 60 FPS 硬件 RT 取决于用户优先级——这已超出 M0 静探查范围，需决策。

## 5. 对方案文档的影响

- `方案.md` 第 1 节"平台假设"：Vulkan 1.3 + `VK_KHR_ray_query` + `VK_KHR_acceleration_structure` —— **游戏创建的 device 不满足**，须改为"自建 RT device 或计算模拟"。
- `方案.md` 第 2 节"直接共享游戏 Vulkan 设备、队列和交换链" —— 共享可行，但**不足以支撑硬件 RT**，需注明路线选择。
- `实施方案.md` M0.3 验收三选一：结论为 **"可共享（但 RT 扩展缺失）"**，对应第四种情况，已超出原三选一框架。

## 6. 仍需运行时确认（沙箱无法完成）

- `DeviceInfo.underlyingExtensions()` 实际返回的扩展集合（静态推断如上，运行时确认）。
- 显卡是否支持 `VK_KHR_ray_query`（RTX 30+ 应支持，但未在游戏 device 中启用）。
- 反射拿 `VulkanDevice` 的路径在该 JVM/模块系统下是否可用（renderpearl 类可能被强封装，需 `--add-opens` 或 Mixin 注入字段访问）。
