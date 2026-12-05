# M1 interop spike 报告

- 日期：2026-11-18
- 目的：验证 G0 决定的"自建 RT 设备 + external memory 互操作"路线在本机/驱动上可行。
- 结论：**PASS**。RT 设备可创建、external memory Win32 handle 可导出。ADR-001 的核心技术假设成立。

## 1. 实现

- 工程：`native/CMakeLists.txt`（Ninja + MSVC），`native/spike/interop_spike.cpp`。
- Vulkan headers：vendored `native/third_party/vulkan-headers/`（Khronos 官方，header v368）。
- 无 vulkan-1.lib：spike 用 `LoadLibrary("vulkan-1.dll")` + `vkGetInstanceProcAddr` 动态加载全部入口。
- 构建命令（需 MSVC vcvars 环境 + JAVA_HOME）：
  ```
  cmake -S native -B native/build -G Ninja -DCMAKE_MAKE_PROGRAM=<ninja>
  cmake --build native/build
  ```

## 2. 实测输出

```
[spike] Vulkan loader loaded (header v368)
[spike] instance created
[spike] physical devices: 2
[spike] GPU: NVIDIA GeForce RTX 3050 Laptop GPU | RT=YES external_memory_win32=YES
[spike] GPU: AMD Radeon(TM) Graphics | RT=YES external_memory_win32=YES
[spike] RT features: rayQuery=1 accelStruct=1
[spike] RT device created
[spike] exported Win32 memory handle OK: 0x...
[spike] RESULT: PASS
EXIT=0
```

## 3. 验证点

| 验证项 | 结果 |
|---|---|
| Vulkan 1.3 loader 可用 | ✓ |
| 枚举 GPU（RTX 3050 Laptop + AMD 核显） | ✓ 2 块 |
| `VK_KHR_acceleration_structure` / `VK_KHR_ray_query` 扩展存在 | ✓ 两块 GPU 都有 |
| 启用 RT features 创建 VkDevice | ✓ rayQuery=1, accelStruct=1 |
| 可导出 external memory buffer 的 Win32 handle | ✓ |

## 4. 意义与后续

- 用户最低显卡 RTX 2060+（Turing）的 RT 能力假设得到间接印证（本机 3050 为 Turing 后续架构，RT 扩展齐全）。
- M1 可继续实现 BLAS/TLAS 与路径追踪核心，无需担心设备层可用性。
- ~~尚未验证：跨设备导入~~ → 已在 M2.3 补齐（`docs/m2-external-import.md`）：同 GPU 双 VkDevice，image 经 Win32 handle 导入后读回逐字节一致。PASS。
- 清理阶段显式 destructor 在本机驱动上触发崩溃，已改为进程退出释放（spike 性质，不影响结论）。正式渲染器需实现正确的资源生命周期管理。
