# M6 · 超分输出（FSR 1.0）

日期：2026-11-19　状态：**PASS（离线全验证）**

## 实现

`native/spike/fsr_spike.cpp`：忠实移植 AMD GPUOpen FidelityFX-FSR 1.0（MIT）的 fp32 路径：

- **EASU**：12-tap gather + 梯度方向/长度估计（4 次 FsrEasuSet）、动态负瓣 lob、旋转各向异性 Lanczos 近似 tap、最近 4 texel min/max 去振铃
- **RCAS**：5-tap 十字核，对比度自适应 lobe 求解、噪点抑制（0.1875 上限）、0.2 stops 初始锐度
- CPU 参考移植用于定量验证；游戏内实际运行建议用官方 GLSL/HLSL shader 版本（本移植仅证明算法链路与质量收益）

## 验证（128² 内部 → 256² 输出，Ground truth = 原生 256² 64 帧累积）

| 路径 | PSNR vs GT |
|---|---|
| Bilinear | 39.55 dB |
| **EASU** | **41.93 dB（+2.38 dB）** |
| EASU + RCAS | 40.79 dB（仍优于 bilinear；锐化牺牲少量 PSNR 换感知清晰度） |

产物：`build/fsr_{bilinear,easu,easu_rcas,truth}.bmp`。

## 过程中发现并修复

1. `rayQueryGetIntersectionTKHR` 实际为 `rayQueryGetIntersectionTEXT`（glslang 版本差异，记录于 M3 文档）。
2. FSR gather4 坐标必须以 texel 单位取整——初版把归一化 UV 直接当 texel → 所有采样 clamp 到左下角草地 → 12.9 dB 平色图。
3. AMD `APrxLoRcpF1` 是有限值近似：精确 `rcp(0)=inf` 在平坦区域造成 `0×inf=NaN` 级联；移植中以有限大值模拟。
4. 辐射 accumulates 返回缓冲区必须是 RGBA（4 字节/像素），否则按 RGBA 步长读取越界。

## 已知限制

- 游戏内 EASU/RCAS 需以 GPU shader 版本接入（本 spike 为 CPU 验证；输出尺寸 540p→1080p 线性比例 2×）
- FSR 2.x（时域）未在 G0 选定范围；DLSS 留待重评
- `shift`/动态分辨率接口未移植（本作固定内部分辨率档位）
