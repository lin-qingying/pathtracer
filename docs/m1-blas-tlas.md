# M1 BLAS/TLAS 构建报告

- 日期：2026-11-18
- 目标：实现可复用的 Vulkan 光追加速结构模块，从三角形网格构建 BLAS，组装为 TLAS。
- 结论：**PASS**。2 个 BLAS + 1 个 TLAS 在本机 RTX 3050 Laptop 上构建成功。

## 1. 模块结构

| 文件 | 作用 |
|---|---|
| `native/include/mcptracer/vk_loader.h`, `native/rt/vk_loader.cpp` | 动态 Vulkan loader（`LoadLibrary` + `vkGetInstanceProcAddr`），无 vulkan-1.lib |
| `native/include/mcptracer/rt_core.h`, `native/rt/rt_core.cpp` | Context（RT 设备）、Buffer、Blas、Tlas |
| `native/spike/as_spike.cpp` | 端到端验证：2 个四边形 BLAS + TLAS |
| `native/CMakeLists.txt` | 新增 `rt_core` 静态库 + `as_spike` 目标 |

## 2. 关键实现点

- **设备**：选第一块支持 `VK_KHR_acceleration_structure` / `VK_KHR_ray_query` 的 GPU；启用 features 创建 VkDevice + compute queue + command pool。
- **AS 内存**：header v368 已移除 KHR 版 `vkBindAccelerationStructureMemoryKHR`；现代做法是把 AS 直接建在一块 `VkBuffer` 上（`VkAccelerationStructureCreateInfoKHR::buffer`）。BLAS/TLAS 均用 `Buffer backing` 承载。
- **BLAS**：顶点上传（HOST_VISIBLE）→ `getBuildSizes` → backing buffer + scratch → `vkCmdBuildAccelerationStructuresKHR` → queue submit + wait。
- **TLAS**：构造 64 字节 `VkAccelerationStructureInstanceKHR`（identity 变换、instanceId、BLAS device address）→ upload → build。
- **device address**：全链路用 `VK_KHR_buffer_device_address`，ray query 可直接访问 AS 与实例数组。

## 3. 实测输出

```
[rt] device: NVIDIA GeForce RTX 3050 Laptop GPU (api 1.4)
[as-spike] BLAS A built, address=0x6fc0000
[as-spike] BLAS B built, address=0xb520000
[as-spike] TLAS built with 2 instances, address=0xb560000
[as-spike] RESULT: PASS - BLAS x2 + TLAS built
```

## 4. 过程中修复的问题

| 问题 | 原因 | 修复 |
|---|---|---|
| 编译期 `VkBindAccelerationStructureMemoryInfoKHR` 未定义 | header v368 移除了 KHR 内存绑定 API | 改用 buffer-based AS（现代做法） |
| as_spike 段错误 | loader 宏 `#fn` 字符串化的是变量名（fpXxx）而非 Vulkan 名（vkXxx），函数指针全为 NULL | 宏改为双参数显式传 Vulkan 函数名 |
| C++ 句柄类型不匹配 | `VK_NULL_HANDLE` 不能隐式转强类型句柄 | 用 `nullptr` |

## 5. 与 M1 后续的关系

- `rt_core` 已可直接用于世界 section 几何 → BLAS。下一步：
  1. GLSL ray query 着色器（主射线 + Lambert + 1 spp）。
  2. 把 `FrameData` 的相机矩阵传入，对 TLAS 做 trace，输出颜色到 image。
  3. 接到 M0.2 的 P2/P1 拦截点（Java 侧写 buffer → JNI → native 渲染）。
- 本 spike 未验证 ray query 着色本身，仅验证 AS 构建链路。
