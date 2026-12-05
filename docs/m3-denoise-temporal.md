# M3 · 降噪与时域累积

日期：2026-11-19　状态：**PASS（离线全验证）**

## 目标

随机采样路径追踪（1 spp）在单帧内噪声过大，需要时域累积 + 空间降噪才能达到可交互画质。本步为 M3 核心：G-buffer、相机重投影时域累积、A-Trous 边缘保持降噪。

## 实现

### 渲染侧（world.comp + Renderer）

- **G-buffer 输出**（binding 6，rgba16f）：xyz = 世界空间法线，w = 主射线 t（天空 = -1）。`Renderer::renderEx` 双图像回读，两图均以 GENERAL 布局交付给后级。
- **随机采样模式**（`opt` UBO 行，默认全关 → 确定性回归路径逐字节不变）：
  - 主射线亚像素抖动（PCG hash RNG，per-pixel × per-frame seed）→ 时域 AA
  - 单弹射余弦加权 GI bounce（Lambert 下 f·cosθ/pdf = albedo，无偏差）
  - bounce 命中面复用完整直射着色（含阴影射线与 NEE）
- **顶点取址**：抽出 `traceRay()`（closest-hit + 顶点 fetch），供主射线与 bounce 复用。

### PostFX（native/render/post_fx.{h,cpp} + accum.comp / denoise.comp）

- **时域累积**（accum.comp）：G-buffer 深度+法线引导的相机重投影
  - 几何：worldPos → 上一帧相机 → 像素坐标；深度容差 `|t_prev − |wp−prevPos|| < 8%·t`，法线点积 > 0.85
  - 天空：方向直接重投影（无穷远），上一帧同像素也须是天空
  - 无效历史 → alpha=1（拒绝），有效 → `mix(hist, cur, α)`，渐进均值 α=1/(N+1)
  - 历史滚动：accumOut→hist、renderer G-buffer→prevGbuf（同一 cmd buffer，GENERAL 布局 copy）
- **A-Trous 降噪**（denoise.comp）：5×5 核心，步长 1/2/4 三次迭代；权重 = B3 样条 × 法线 × 深度 × 亮度；天空像素直通；ping-pong 双 set
- 全程 GPU 侧图像直连（renderer 与 PostFX 同 device，热路径零拷贝）

## 验证（denoise_spike，128²，草地+石柱，抖动+bounce 开启）

| 项 | 结果 |
|---|---|
| 单帧噪声基线 | 35.32 dB（vs 256 帧参考） |
| A-Trous 降噪单帧 | **39.48 dB（+4.16 dB）** |
| 时域收敛 1/4/16/64 帧 | 35.32 → 38.64 → 39.72 → **41.45 dB**，严格单调 |
| 输出 | `build/denoise_{noisy,denoised,ref}.bmp`，视觉确认干净 |

**全量回归 PASS**：m2_spike / incr_spike / m3_spike / light_spike / SectionBridgeTest（Java→JNI）数字与基准一致（确定性路径 opt=0 未受影响）。

## 过程中发现并修复

1. **时域深度容差量纲错误**：`gp.a`（射线 t）与视轴距离 zc 直接比较，偏离中心的像素静态相机也超容差 → 历史全失效、每帧独立。改为比较同量纲（wp 到上一帧相机的距离 vs 上一帧 t）。
2. **prevBZ.w 未存 tanHalfFov**（memcpy basisZ，其 w=0）→ 除零 → 重投影全无效。同为时域失效根因。
3. **NVIDIA 驱动 quirk**：单次 `vkAllocateDescriptorSets` 分配 2 个 set 后写入第 2 个 set 时驱动内崩溃（句柄均有效）。改为逐 set 分配规避。
4. **saveBmp 垂直方向**：shader 行 0 指向下方（ndc.y=−1），BMP 行序翻转后显示上下颠倒。修正行序（仅影响调试 BMP，不影响断言/比较）。
5. glslang 的 ray t 函数名为 `rayQueryGetIntersectionTEXT`（非 spec 的 `...TKHR`）。

## 已知限制（后续里程碑）

- 重投影用 nearest 采样（无双线性/joint bilateral upsample），斜线边缘可能有轻微走样 → M7 采样升级
- A-Trous 亮度 sigma 固定（0.25×step 缩放），未做 firefly clamp → M7
- 运动向量仅由相机重投影隐式推导；实体运动（M5）需显式 motion vector
- alpha 固定渐进均值，无方差自适应 → M7

## 下一步

M6 超分（FSR EASU+RCAS）→ 游戏内 compose 集成。
