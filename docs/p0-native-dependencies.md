# P0 Native 第三方依赖锁定与构建接入方案

日期：2026-12-02  
范围：`native/**`（C++ / Vulkan / Shader 工具链与正式算法库）  
依据：`方案.md §8–§9, §14`、`实施方案.md §4, §8–§9`、`docs/adr/0006-full-scene-rt-ownership.md`

本文锁定项目 Native 端所有正式图形、降噪、超分与采样依赖的具体源版本（Tag / Commit）、许可证、着色器编译链和 CMake 接入方式。任何第三方库严禁使用“最新版/main 浮动分支”作为构建依据，也不得以自写简化实现（如简易 A-Trous 或 CPU EASU）冒充正式算法接入。

---

## 1. 本地开发与目标基线环境事实

| 项目 | 当前开发机实测事实 | 正式发布/验收基线 |
|---|---|---|
| 操作系统 | Windows 64 位 | Windows 64 位 |
| GPU 与驱动 | NVIDIA GeForce RTX 3050 Laptop GPU（4096 MiB VRAM，驱动 `592.00`） | RTX 2060 级及以上（各测试卡单独归档） |
| 编译器与生成器 | MSVC `14.44.35207`（VS 2022 Community）、CMake `4.3.1`、VS 自带 Ninja | MSVC 2022 + Ninja，`Release` / `RelWithDebInfo` |
| 运行时 Vulkan Loader | `C:\Windows\System32\vulkan-1.dll`（动态加载，无 `.lib` 静态链接依赖） | 系统 Vulkan 1.3 Loader |
| Vulkan Validation Layer | **当前机器未检测到**（`VULKAN_SDK` 未设置，注册表 `ExplicitLayers` 为空） | 开发与 CI 需安装 LunarG Vulkan SDK 以启用 `VK_LAYER_KHRONOS_validation` |
| Java / Python | OpenJDK `25.0.2` / Python `3.13.12` | 与仓库配置一致 |

> [!IMPORTANT]
> 当前 `native/build` 缓存为 `Debug` 构建；正式性能、稳定性与双设备验证必须使用独立的 `Release` / `RelWithDebInfo` 构建目录（如 `native/build-release`）。  
> 在本机未安装 LunarG Vulkan SDK 前，离线测试程序必须明确报告 `validation_layer=UNAVAILABLE`，不得将未运行 Validation Layer 的测试宣称为“已通过 Vulkan Validation 校验”。

---

## 2. 锁定依赖总表

| 依赖 | 角色 | 上游仓库 / 位置 | 锁定 Tag | 锁定 Commit SHA | 许可证 | 引入阶段 |
|---|---|---|---|---|---|---|
| **Vulkan-Headers** | Vulkan C/C++ 头文件与规范注册表 | `native/third_party/vulkan-headers`（已 vendored） | `1.4.368`（`VK_HEADER_VERSION=368`） | 仓库内既有目录（`VK_API_VERSION_1_3` 运行时目标） | Apache-2.0 / MIT | P0（已就绪） |
| **Khronos glslang** | GLSL → SPIR-V 编译器（项目原生 RT shader + FSR 2 GLSL） | `tools/glslang/bin/glslang.exe`（已 vendored） | `16.6.0`（SPIR-V 1.6） | 仓库内既有二进制 | Apache-2.0 / BSD-3-Clause | P0（已就绪） |
| **Microsoft DXC** | HLSL → SPIR-V 编译器（NRD RELAX + RTXDI） | `https://github.com/microsoft/DirectXShaderCompiler`（待下载校验） | 锁定带 SPIR-V 后端的正式发布版（如 `v1.8.2505`；先校验本机 Windows SDK `10.0.26100.0` 自带 `dxc.exe` 是否支持 `-spirv`） | 随下载工具包归档 SHA-256 | University of Illinois / NCSA Open Source License | P5 前 |
| **NVIDIA NRD** | 正式时域/空域降噪（`RELAX_DIFFUSE_SPECULAR`） | `https://github.com/NVIDIA-RTX/NRD` | `v4.18.0` | `8f12a22fc90e6a3c7f5da4c9c3103633c842963a` | NVIDIA RTX SDKs License（`LICENSE.txt`） | P5 |
| **AMD FidelityFX FSR 2** | 正式 GPU/Vulkan 时域超分（720p → 1080p） | `https://github.com/GPUOpen-Effects/FidelityFX-FSR2` | `v2.2.1` | `1680d1edd5c034f88ebbbb793d8b88f8842cf804` | MIT License（`LICENSE.txt`） | P5 |
| **NVIDIA RTXDI** | 正式 ReSTIR DI / GI 采样模块 | `https://github.com/NVIDIA-RTX/RTXDI`（核心库 `NVIDIA-RTX/RTXDI-Library`） | `v3.2.0` | `fdbd9b36dc55827b67a03f926e78cfad9b1c1c57`（submodule 以 `v3.2.0` 指向 commit 锁定；当前参考 HEAD `b67f61cd0bfa6792acbf5429bb29a68ee5cdd808`） | NVIDIA RTX SDKs License（`LICENSE.txt`） | P5 |
| **LunarG Vulkan SDK（开发/验证）** | `VK_LAYER_KHRONOS_validation` 与 `spirv-val` | `https://vulkan.lunarg.com/sdk/home` | 建议 `1.4.309.0` 或与头文件兼容的 1.4.x SDK | 安装器校验记录入测试 manifest | Apache-2.0 | P1 验证前 |

---

## 3. 各依赖接入规范与 CMake 集成方式

### 3.1 Vulkan-Headers 与动态加载器（`native/device/`）

- 头文件继续从 `native/third_party/vulkan-headers/include` 引入，强制开启 `#define VK_USE_PLATFORM_WIN32_KHR` 与 `#define VK_NO_PROTOTYPES`（防止意外链接静态符号）。
- **彻底废弃全局函数指针表**：`native/device/` 实现按对象隔离的 `InstanceDispatch` 与 `DeviceDispatch` 结构体，所有 device 级核心函数与扩展函数均通过对应 `VkDevice` 的 `vkGetDeviceProcAddr` 解析。
- 运行时 `VkApplicationInfo::apiVersion` 设为 `VK_API_VERSION_1_3`；创建设备前校验物理设备 `apiVersion >= VK_API_VERSION_1_3`。

### 3.2 原生 GLSL Shader 构建（`native/shaders/`）

- 所有 `.comp` / `.rgen` 等原生 GLSL 着色器统一由 `tools/glslang/bin/glslang.exe -V --target-env vulkan1.3` 编译为 `.spv`。
- CMake 中建立统一的 `shader_assets` 目标，**所有依赖 SPIR-V 的 DLL 与测试可执行文件必须声明 `add_dependencies(<target> shader_assets)`**，消除旧 `CMakeLists.txt` 中部分目标漏依赖导致使用过期 `.spv` 的隐患。
- 构建输出附带 shader 源哈希清单，用于验收 manifest 溯源。

### 3.3 NVIDIA NRD（RELAX）接入方案（`native/temporal/`）

- **引入路径**：`native/third_party/nrd`（由 CMake `add_subdirectory` 或预设静态库接入，不修改上游算法逻辑）。
- **关键 CMake 选项**：
  - `NRD_EMBEDS_SPIRV_SHADERS=ON`：在构建期离线编译 RELAX SPIR-V 着色器并嵌入，避免运行时依赖 DXC。
  - `NRD_SUPPORTS_QUAD_INTRINSICS`：Vulkan 下开启此项需要设备支持 `VK_KHR_compute_shader_derivatives`（或 `VK_NV_compute_shader_derivatives`）；P1 `native/device/` 在探测能力时记录该扩展可用性，构建配置与运行时能力严格对齐（若目标基线未统一启用，则设为 `OFF`）。
  - 仅消费 NRD 核心库 API（`nrd::CreateInstance`、`nrd::GetLibraryDesc`、`nrd::GetInstanceDesc`、`nrd::GetComputeDispatches`），**不引入 NRI 替换项目自有 Vulkan 设备层**；由项目帧图依据 `GetLibraryDesc()` 返回的 SPIR-V register offset（`SPIRV_SREG_OFFSET` / `BREG` / `UREG` / `TREG`）绑定描述符并调度 compute dispatch。
- **数据契约前置要求（P4 帧图必须满足）**：
  - 线性 view-space Z（非射线参数 `t`）；
  - 世界空间法线 + 线性 roughness（使用 `NRD.hlsli` 的 `NRD_FrontEnd_PackNormalAndRoughness`）；
  - 完整动态 3D/2D 运动向量（覆盖相机、刚体实体、蒙皮、粒子与第一人称投影）；
  - 分离的 diffuse / specular radiance 及各自规范化 hit distance（使用 `RELAX_FrontEnd_Pack*` / `BackEnd_Unpack*`）。
- **许可义务**：保留 `native/third_party/nrd/LICENSE.txt`，并在发布归档的第三方许可清单中声明 NVIDIA RTX SDKs License。

### 3.4 AMD FidelityFX FSR 2（Vulkan 后端）接入方案（`native/temporal/`）

- **引入路径**：`native/third_party/fsr2`（集成 `src/ffx-fsr2-api` 与 `src/ffx-fsr2-api/vk`）。
- **着色器编译**：FSR 2 Vulkan 后端使用 GLSL 着色器（`ffx_fsr2_*_pass.glsl`），直接由仓库已有 `tools/glslang/bin/glslang.exe`（`-DFFX_GLSL=1 --target-env vulkan1.1`）在 CMake 构建期编译为 SPIR-V，无需额外编译器。
- **执行位置与显存边界**：
  - 在 Native RT device 内部执行：720p 线性 HDR 降噪后颜色 + 深度 + motion vector + jitter + reactive/transparency mask → 1080p（或窗口目标分辨率）重建颜色 → 后处理与色调映射 → 写入 P1 共享输出 slot。
  - **NRD 与 FSR 2 历史严格分离**；相机瞬移、维度切换、资源包重载、窗口分辨率变更时按各自 API 触发历史重置（`reset = true`）。
  - 二维 UI 绝对不进入 FSR 2 或 NRD 管线。
- **许可义务**：保留 `LICENSE.txt`（MIT）。

### 3.5 NVIDIA RTXDI（ReSTIR DI / GI）接入方案（`native/render/`）

- **引入路径**：`native/third_party/rtxdi`（仅接入 `Libraries/Rtxdi` 运行时头文件与 C++ host 辅助代码，不编译其示例应用和 Donut 框架）。
- **接入范围**：
  - 正式接入 `Include/Rtxdi/DI/`（ReSTIR DI）与 `Include/Rtxdi/GI/`（ReSTIR GI），在 P4 完整基础路径积分（BSDF / NEE / MIS / RR）校验通过后叠加验证；
  - `Include/Rtxdi/PT/`（ReSTIR PT）不纳入默认里程碑承诺，如需探索须单独验证并归档证据。
- **着色器编译**：使用锁定的 DXC（`-T cs_6_6 -spirv -fspv-target-env=vulkan1.3`）编译 HLSL 采样着色器为 SPIR-V，接入项目统一 `shader_assets` 构建目标。
- **许可义务**：保留 `LICENSE.txt`（NVIDIA RTX SDKs License）。

---

## 4. 构建配置与显存预算约束

1. **构建模式**：
   - `native/build-release`（`-DCMAKE_BUILD_TYPE=Release` 或 `RelWithDebInfo`）：用于所有 P1+ 验证、性能测量与供 Java Mod 加载的 DLL 产物。
   - 启用 `/W4` 警告级别（第三方目录单独关闭警告干扰），强制开启 `static_assert` 布局检查。
2. **4 GB VRAM 显存账本约束（RTX 3050 Laptop 诊断环境）**：
   - Native 在 `native/diagnostics/` 中建立显存账本，查询 `VK_EXT_memory_budget`（若可用）并逐类追踪：
     - 共享输出 slot 图像（双缓冲 1080p RGBA8 ≈ 16 MiB）
     - 场景几何分页 arena（顶点 / 索引 / 材质表 / 纹理）
     - BLAS / TLAS 持久缓冲与**共享复用型** AS scratch pool（禁止每 section 持有永久独立 scratch）
     - NRD RELAX 历史缓冲与 FSR 2 历史缓冲
   - 必须控制单个 `VkDevice` 的 `vkAllocateMemory` 次数远低于 `maxMemoryAllocationCount`（通常为 4096），严禁像旧 `SectionManager` 那样为每个 section 分配独立内存块。
