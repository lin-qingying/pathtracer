# M2.3 · 跨设备 external memory 导入（2026-11-19）

## 目的

compose 链路的核心前提：**自建 RT 设备渲染的画面如何交给游戏 device**。G0 路线（ADR-001）依赖 external memory Win32 handle 的双向能力——M1 interop spike 只验证了导出端，本步补齐导入端。

## 方法

同一块 GPU 上创建两个 VkDevice（真实游戏场景的近似：renderpearl device 与自建 device 都在主 GPU 上）：

```
devA（自建 RT） ──渲染──> exportable image
                          │ vkGetMemoryWin32HandleKHR（OPAQUE_WIN32）
                          ▼
                     Win32 HANDLE
                          │ VkImportMemoryWin32HandleInfoKHR
                          ▼
devB（模拟游戏） ──导入──> image(GENERAL) → barrier → copyImageToBuffer → 读回
```

`m3_spike`：devA 渲染草地+石柱场景（128×128），导出 handle；devB 导入 → 读回 → 与 devA 逐字节比对。

## 结果：PASS（EXIT=0）

```
[m3-spike] same-GPU double device: OK
[m3-spike] devA render: grass=9926 stone=533 wood=0 sky=5868
[m3-spike] exported Win32 handle: 0x...
[m3-spike] imported image on deviceB: OK
[m3-spike] cross-device readback: 0/65536 bytes differ
[m3-spike] devB readback: grass=9926 stone=533 wood=0 sky=5868
[m3-spike] RESULT: PASS
```

导入端像素与导出端 **逐字节一致**（65536/65536），色彩分类完全相同。

## 交付

| 文件 | 内容 |
|---|---|
| `native/include/mcptracer/rt_core.h` + `rt/rt_core.cpp` | `Buffer::createExportable/exportWin32/importWin32`；新 `ExternalImage`（createExportable / exportWin32 / importFrom）；`Context::init(appName, gpuIndex)` 支持同 GPU 多设备 |
| `native/rt/vk_loader.cpp` | Win32 函数改 device-dispatch 加载（`LOAD_DEV_DEVICE`） |
| `native/render/pt_renderer.{h,cpp}` | 内部 target image 统一走 exportable `ExternalImage`，新增 `exportImageHandle()` |
| `native/spike/m3_spike.cpp` | 双 device 跨设备导入 + 像素比对 |

## 关键事实与坑

1. **`vkGetMemoryWin32HandlePropertiesKHR` 在导入端返回 `-3`（INITIALIZATION_FAILED）**，即使换成 vkGetDeviceProcAddr 直载也如此（NVIDIA 3050，驱动此版本对该调用的跨 instance handle 查询存在 quirk）。**兜底**：同 GPU 两端 memory type 布局一致，直接用导出端 `VkMemoryRequirements.memoryTypeBits` 选 type——import allocate 成功且数据正确。真实场景（游戏 device 与自建 device 同 GPU）恒成立；未来若做跨 GPU 需重新评估该查询。
2. 导入端 image 的 `initialLayout` 设为 GENERAL，导入后本地 barrier `GENERAL → TRANSFER_SRC_OPTIMAL` 再 copy——layout 是各 device 侧 image 对象的本地状态，独立管理。
3. 导出/导入的 handle 类型统一 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT`；导出侧 image usage（STORAGE|TRANSFER_SRC）覆盖导入侧需求（TRANSFER_SRC）。
4. HANDLE 所有权归导出侧，用完 `CloseHandle`。

## 对 compose 路线的意义

「自建 RT 设备渲染 → 游戏 device 上屏」的内存共享已全链路验证：**导出（M1 interop）→ 渲染内容正确（M1 pt/world）→ 跨 VkDevice 导入并逐像素一致（本步）**。剩余未验证项：游戏 renderpearl device 侧的实际导入（需运行时 hook，用 Vulkan/D3D 层观测确认其 API 版本与 handle 类型约束）与真实 swapchain blit（P9 `blitFromTexture` 路径）。

## 下一步

- M3 增量优化：dirty-only mesh、BLAS 部分更新、动态 palette 同步
- 游戏内 compose 集成：Mixin 接管渲染（P1）+ 导入 image blit 到 swapchain（需运行时验证 renderpearl 的 surface/format 兼容性）
