# M1 · Ray Query 着色器与渲染管线（2026-11-19）

## 目的

验证 M1 核心链路：**加速结构 → ray query 追踪 → 图像输出 → 读回校验**。
这是"硬件 RT 路线"（ADR-001 决策 B）的第一次端到端渲染。

## 结果：PASS（EXIT=0）

```
[rt] device: NVIDIA GeForce RTX 3050 Laptop GPU (api 1.4)
[pt-spike] TLAS built
[pt-spike] dispatched and copied back
[pt-spike] ground px = (0.125, 0.714, 0.169) OK
[pt-spike] wall   px = (0.251, 0.055, 0.043) OK
[pt-spike] sky    px = (0.427, 0.627, 0.957) OK
[pt-spike] RESULT: PASS
```

## 实测像素 vs 理论值

着色器为单次弹射 Lambert：`color = instanceColor * max(dot(N, L), 0.15)`，
L = normalize(0.5, 0.9, 0.3) ≈ (0.464, 0.836, 0.279)。

| 验证点 | 射线命中 | 期望 | 实测 | 判定 |
|---|---|---|---|---|
| (32,16) | 地面 (N=+Y)，shade=0.836 | g≈0.71，g 最大 | (0.125, **0.714**, 0.169) | ✓ |
| (32,32) | 墙 (N=+Z)，shade=0.279 | r≈0.25，r 最大 | (**0.251**, 0.055, 0.043) | ✓ |
| (32,48) | 未命中 → 天空渐变 | b 最大 | (0.427, 0.627, **0.957**) | ✓ |

实测与手算理论值误差 < 0.005（量化噪声），物理正确。

## 场景

- BLAS 0：地面 quad y=0，x/z ∈ [-6,6]，instance 0（绿，N=+Y）
- BLAS 1：墙 quad z=-1，x/y ∈ [-1,1]，instance 1（红，N=+Z）
- 相机 (0, 0.6, 3.5)，fov 60°，透视投影，64×64 RGBA8

## 交付

| 文件 | 内容 |
|---|---|
| `native/shaders/pt.comp` | ray query compute shader（主射线 + Lambert + 1 spp） |
| `native/shaders/pt.comp.spv` | 编译产物（glslang 16.6.0，vulkan1.3 target） |
| `native/spike/pt_spike.cpp` | 完整 compute 管线：image/descriptor/pipeline/dispatch/readback |
| `tools/glslang/` | vendored glslang（GitHub release 二进制，无需 Vulkan SDK） |
| `native/CMakeLists.txt` | `compile_shaders` 自定义目标，pt_spike 自动依赖 |

## 关键事实

1. **compute + ray query 路线成立**：无需 `VK_KHR_ray_tracing_pipeline`，一个 compute shader 即可对 TLAS 追踪。M1 主线沿用此形态。
2. glslang 编译注意点：`rayQueryEXT` 类型名、`rayQueryGetIntersectionTEXT`（不是 `...TRayQuery...`）、GLSL 无 `(void)x` cast。
3. Vulkan 1.3 的 `VkDescriptorSetAllocateInfo` 字段是 `descriptorSetCount`（v368 header）。
4. C++ 侧 `vk` 是嵌套 namespace，全局作用域需 `namespace vk = mcptracer::vk;` 别名（`using namespace` 不引入名字本身）。

## 已知问题

- **`vkDestroyInstance` 经手动 LoadLibrary 的 trampoline 会段错误**（interop_spike 亦然）。
  已在 `Context::shutdown()` 跳过（进程退出回收），TODO：集成 volk 正式加载器后恢复。
  device/commandPool 级销毁均正常，此 workaround 影响仅限实例对象。

## 下一步

- M1 剩余：方块 section 几何 → BLAS 批量构建（世界数据源）、帧循环（多帧连续 dispatch + 时间步）、输出对接 `GpuSurface.blitFromTexture`。
