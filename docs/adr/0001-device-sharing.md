# ADR-001: 设备共享方式与光追能力路线

- 状态：Superseded（2026-12-02，由 ADR-006 替代）
- 日期：2026-11-18（G0 用户决策后定稿）
- 依赖证据：`docs/m0-backend-report.md`, `docs/m0-summary.md`
- 修订：初稿推荐 compute 基线；G0 用户拍板后改为自建 RT 设备路线（见"决策变更"）。

> 本文件保留历史决策与当时证据。设备/输出主线以 `0006-full-scene-rt-ownership.md` 为准；原版覆盖、host 输出中转和旧性能判断不再生效。以下历史记录不构成当前实现或驱动能力的认证。

## 背景

方案假设 MC 26.x 原生 Vulkan 后端，可直接共享游戏的设备/队列/交换链来跑路径追踪。M0.3 静态探查证实了一半，也推翻了一半。

## 证据摘要

**成立部分**：
- 后端为 `com.mojang.renderpearl`，Vulkan 实现完整（`VulkanDevice` / `VulkanQueue` / `VulkanInstance` / `VulkanGpuSurface`）。
- `VulkanDevice.vkDevice()`、`graphicsQueue()`、`computeQueue()`、`vma()`、`instance()` 均为 public。
- 反射链可达：`Minecraft.windowSurface()` → `FrontendGpuSurface.backend` → `VulkanGpuSurface` → `VulkanDevice`。
- 另有非反射集成点：`GpuSurface.acquireNextTexture()` + `blitFromTexture(...)`。

**推翻部分**：
- 游戏 device 未启用 `VK_KHR_acceleration_structure` 与 `VK_KHR_ray_query`。
- 已启用扩展：dynamic_rendering / push_descriptor / synchronization2 / swapchain / portability_subset / multi_draw / vertex_attribute_divisor / calibrated_timestamps / NV_checkpoints。
- `DeviceFeatures` 无任何 RT 字段。

## G0 用户决策（输入条件）

- **最低显卡改为 RTX 2060+**（Turing，有 RT core 与 Tensor core）。原 1060 选项因无 RT core 被否决。
- **性能目标**：1080p / 60 FPS，内部约 720p + 超分。
- **光追路线**：选 B —— 自建 RT 设备 + external memory，保住硬件光追。
- **超分**：FSR（在 1060 前提下选定；2060 上 DLSS 2.x 重新可用，M6 可重评）。
- **模组范围**：第一版仅原版实体。

## 决策

1. **渲染设备**：Native 渲染器**自建一个启用 RT 的 VkDevice**（`VK_KHR_acceleration_structure` + `VK_KHR_ray_query` + `VK_KHR_external_memory`），独占执行路径追踪。不使用游戏 device 做 RT。
2. **与游戏的桥接**：
   - 几何/纹理输入：游戏侧数据经 `VK_KHR_external_memory`（或 host 可见 staging）导入自建设备。
   - 上屏：PT 结果写回一张可被游戏访问的纹理，经 P9 `GpuSurface.blitFromTexture(CommandEncoder, GpuTextureView)` 呈现；必要时用 external memory 把自建设备的图像共享给游戏设备。
   - 游戏 `VkDevice` 句柄仍通过反射获取，仅用于互操作与同步，不用于 RT 计算。
3. **上屏回退**：保留 `GpuSurface.blitFromTexture` 路径；interop 失败时可退回"PT 结果作为普通纹理上传"的慢速路径。
4. **不采用**：给游戏 device 追加 RT 扩展（侵入 MC device 初始化，版本适配风险高）；compute 手写 BVH 基线（性能上限低，用户已否决）。

## 决策变更记录

| 版本 | 决策 | 原因 |
|---|---|---|
| 初稿 | 阶段 1 compute 基线，阶段 2 视性能上自建 RT | 无用户硬件约束时的保守排序 |
| G0 定稿 | 直接自建 RT 设备 | 用户将最低显卡提到 RTX 2060+，硬件 RT 可用；compute 基线性能不达标，失去过渡价值 |

## 后果

**正面**
- 硬件 RT 可用，1080p/60 FPS 目标保留可行性。
- 渲染器拥有独立设备，不依赖 MC 内部 FeatureSet，版本升级时 RT 部分稳定。
- 用户硬件基线明确（RTX 2060+），降级策略可据此收敛。

**负面 / 风险**
- **跨设备互操作成为核心复杂度**：external memory 导入/导出、跨设备同步、显存双份占用，均需在 M1 早期验证。
- 游戏与渲染器分属两个 VkDevice，`blitFromTexture` 要求纹理属于游戏设备 → 需图像跨设备共享，或用 host 中转（慢）。
- 反射访问 `VulkanDevice` 在模块系统下可能需要 `add-opens`；运行时未验证。
- RTX 2060 仅 6GB 显存，场景规模与 BLAS 数量受限；需 LOD 与区块半径控制（M8）。

## 备选（已否决）

- **共享设备 + compute 手写 BVH**：1060/2060 上都可实现，但性能上限低，用户明确否决。
- **纯共享设备 + 硬件 RT**：device 无 RT 扩展，技术上不可行。
- **直接改 MC FeatureSet 重建 device**：侵入性过强，版本升级必碎。
- **降级为屏幕空间方案**：违背项目核心目标。

## 待运行时确认（M1 早期）

- `DeviceInfo.underlyingExtensions()` 实际内容。
- 反射链可用性；若不可行，改用 Mixin 注入暴露句柄。
- external memory 在两个 device 间的实际带宽与同步开销。
- RTX 2060 上 `VK_KHR_ray_query` 的驱动支持情况。
