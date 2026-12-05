# M2 · 光源与天空（第一阶段：太阳直射 + 阴影 + emissive + 日夜）

日期：2026-11-19 · 状态：**PASS**

## 本阶段范围

M2「光源与天空」的第一阶段：可离线验证的渲染核心部分。
天空解析（MC 真实天空纹理/光照图）与 light BVH 留待后续阶段。

## 实现

**Shader（`native/shaders/world.comp` 重写）**
- Camera UBO 扩展至 9 个 vec4：`lightDir` / `sun`（xyz 太阳辐照度）/
  `skyZen`（天顶色）/ `skyHor`（地平色）
- **太阳直射 + 阴影**：hit 点发射 shadow ray
  （`gl_RayFlagsTerminateOnFirstHitEXT`），未遮挡才叠加 `alb * sun * NdotL`
- **环境光**：天空平均亮度灰度化 × 0.5（蓝色 GI 留给 M3 全局光照）
- **emissive 表**（binding 4，vec4[8]）：blockId → 自发光辐照度，
  自发光面不受光照
- **点光源 NEE**（binding 5，plPos/plColor 各 vec4[8]）：每个发光方块
  一个点光（置于方块上方），hit 点逐光源 shadow ray + 距离衰减
  `1/(1+0.15·d²)`——夜间发光方块能照亮周围

**顶点带 blockId（`voxel_mesh.{h,cpp}`）**
- `VoxelVertex` 增加 `blockId`（float 存储，stride 36→40B），shader 按
  `vertexData[v0+9]` 读取，供 emissive 匹配

**Renderer（`pt_renderer.{h,cpp}`）**
- `CameraUbo` 扩展 + `applyDaySky()` 白天默认日照参数
- 新增 `emissiveBuf` / `pointLightBuf`（各 8 槽）与 binding 4/5
- `setEmissive()` / `setPointLights()` API

**TLAS customIndex 修复（`rt_core.cpp`，关键 bug）**
- `VkAccelerationStructureInstanceKHR` 的第一个 word 低 24 位是
  **instanceCustomIndex**（shader 经
  `rayQueryGetIntersectionInstanceCustomIndexEXT` 读取），而 C++ 位域
  `instanceId:24` 恰好落在该位置——原实现把 instance 序号写进
  customIndex、把顶点偏移写进了 SBT offset 位（无人使用）
- 修复前所有多 section 场景的顶点寻址都是**从 buffer 头读**，此前
  测试全部通过纯属巧合（非草方块恰好都在 offset 0 的 section，其余
  section mesh 内容相同错位无感）；glow 场景中 section(0,0,0) mesh
  增长后 append 到 offset 13152，错位立刻显形
- 修复后 `instanceCustomIndex = slotOffset`（section 顶点偏移），
  shader `v0 = (instCustom + primIdx*3) * 10` 正确寻址

** 日照标定**（`applyDaySky`，断言链路可分类）
- `sun = (1.0, 0.95, 0.85)`，环境光系数 0.5；stone 直射面 ≈0.63、
  阴影面 ≈0.17，均落入 classify 灰度判据
- `classify` 的 stone 分支改为**低饱和度 + 亮度区间**判据
  （蓝色天空照明会染灰阴影，hue 判据失效）

## 验证（`native/spike/light_spike.cpp`）

| 断言 | 实测 | 结果 |
|---|---|---|
| 阴影区与受光区草地同时存在 | 亮 9882 px / 暗 101 px | OK |
| 受光草地 ≥ 1.8× 阴影草地 | 0.754 vs 0.184（**4.1×**） | OK |
| glowstone 表面全辐照度渲染 | 562 个白像素 | OK |
| 日夜 6 步亮度严格递减 | 184.9 → 38.0 单调 | OK |
| 相邻时间步无亮度跳变 | 步进差 27.2~30.6 恒定 | OK |
| 夜间发光方块照亮附近草地 | 近 0.199 vs 远 0.043（**4.6×**） | OK |

**全量回归 PASS**（数字与既有基准完全一致）：m2_spike、incr_spike、
m3_spike（跨设备导入）、SectionBridgeTest（Java→JNI）。

## 已知限制（后续迭代）

- 点光源近似：光点在方块上方 0.25 处，紧贴光源方块正下方的表面会被
  自身遮挡产生暗斑；正确做法是 area light 采样（M2 后续）
- emissive 表 / 点光表各 8 槽：真实场景发光方块可能数百，需要
  light BVH 或分簇采样（M2 规划项）
- 环境光为灰度常数：无天空环境反射/蓝色 GI（M3 NRD 时随 G-buffer 做）
- 日夜由 CPU 侧 `day` 因子线性缩放 sun/sky，未接 MC 真实时间→太阳角度

## 下一步

MC 真实天空/光照图解析（`DimensionData`/昼夜角度）→ P1 游戏内渲染接管
compose 链路，或 M3 降噪时域（G-buffer: normal/depth/motion）。
