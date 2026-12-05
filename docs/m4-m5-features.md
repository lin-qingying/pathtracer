# M4 / M5 / M7 · 材质、实体代理与采样升级

日期：2026-11-19　状态：**PASS（离线全验证）**

## M4 · 透明材质

- `world.comp` 的 `opt.w` 开关启用透明段循环（最多 4 段）：blockId=5（玻璃）命中后按 `(0.72, 0.90, 1.0)` 透射衰减，从命中点后方继续追踪，最终叠加到不透明面/天空
- `opt.w=0` 时循环只跑一段 → 与既有确定性回归逐字节一致
- 验证（features_spike）：玻璃墙遮挡时 sky=13465 像素；开启透射后 sky=5856、grass=7971（墙后草地透过玻璃可见），像素变化 >1000

## M5 · 实体代理体（TLAS 动态实例）

- `Tlas::build` 增加可选 `transforms`（row-major 3×4，每实例一个变换矩阵）
- `SectionManager::blasAt` / `slotOffsetAt` 暴露 section BLAS 与顶点偏移，允许自建 TLAS 复制已有 BLAS 作为实体代理
- 验证（features_spike）：把柱所在 section 的 BLAS 作为代理实例，逐帧平移 0/4/8 格并重编 TLAS → 连续帧像素差 836 / 843，动画生效
- 这是方案约定的「实体骨骼先代理体」实现；真实模型/骨骼（P8）仍列为版本脆弱点，不在第一版范围

## M7 · 采样升级

- 单弹射余弦加权 GI（world.comp `opt.y`）：Lambert 解析 `f·cosθ/pdf = albedo`，bounce 面复用完整直射着色（阴影 + NEE）
- 已集成于 denoise_spike 的随机采样模式；features_spike 中开关对照：关闭 GI 平均亮度 170.2 → 开启 GI 194.96（间接光生效）
- A-Trous 空间降噪（M3）与时域累积（M3）是采样升级的配套基础
- 后续增强（未在 G0 范围）：firefly clamp、方差自适应采样、area light 采样（替代点光源 NEE）

## 全量回归

features_spike PASS；m2_spike / incr_spike / m3_spike / light_spike / denoise_spike / fsr_spike / SectionBridgeTest 全部 PASS，数值与既有基准一致。

## 已知限制

- 透明材质仅单色透射（无折射/粗糙度），blockId 固定 5；与 Java BlockPalette 的实际玻璃 id 需在运行时同步
- 实体代理是 section BLAS 的复制实例（非独立模型），骨骼精度受限
- GI 只有 1 bounce，天空照明是灰度环境光近似（蓝色 GI 由天空色在 bounce 中部分恢复）
