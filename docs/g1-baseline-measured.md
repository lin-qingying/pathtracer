# G1 基线实测（2026-11-20 修订，实测取代假设）

> **历史记录（2026-12-02 标记）**：原文保留实验与测量条件，包含已撤回或未重新核验的判断。下述计划/完成表述不再作为现行依据；以 `../方案.md`、`../实施方案.md`、`adr/0006-full-scene-rt-ownership.md` 和 `final-status.md` 为准。历史地形光栅/缓存帧率不能认证完整场景 RT 渲染器已经完成或达标。

## 结论

**原版 Vulkan 在视距 32 / 模拟 32、静止固定视角、世界加载完成后的稳态基线是
p50 = 7.17 ms ≈ 139 FPS**（样本窗口 3–9，median），avg 7.1–7.9 ms，
1% low 14–18 ms（56–70 FPS）。

**G1 的 2× 是下限，没有上限**：判定门槛为 **≥ 2× 基线**，即 **p50 ≤ 3.6 ms（≥278 FPS）**。
超过多少都属于达标且更好——不作为上限约束。

> 先前文档假设"原版 ≈200 FPS → 目标 ≥400 FPS（≤2.5 ms）"**已被本实测取代**。

## 测量方法（可复现）

新增 `FrameProfiler` + `FrameTimingMixin`，包住 `Minecraft.renderFrame(boolean)` ——
覆盖 extract → 世界渲染 → GUI → present 的**完整一帧**。开销为每帧两次 `nanoTime()`，
无分配，不改变被测预算。

复现命令（A/B 使用同一采样器）：

```powershell
# 基线（接管关闭）
.\gradlew.bat --offline :mod:runClient "-Ppt.enabled=false" "-Ppt.profiling=true"
# 接管（同一采样器）
.\gradlew.bat --offline :mod:runClient "-Ppt.enabled=true"  "-Ppt.profiling=true"
```

输出（`latest.log`，可直接抓取）：

```
[G1PERF] window frames=1200 window=9.30s avg=7.361ms (135.8 FPS) \
         p50=7.022ms (142.4 FPS) p95=9.608ms 1%low=14.799ms (67.6 FPS) total=9000
```

## 测量污染与排除（重要教训）

| 污染源 | 现象 | 排除方式 |
|---|---|---|
| `inactivityFpsLimit:"afk"` | p50 被钉死在 **16.567 ms**（60 Hz 周期），avg 59 FPS | 改为 `"minimized"`；采样器现在会打 `CAPPED-60HZ(INVALID-FOR-AB)` 并告警 |
| 世界加载/区块网格化 | 前几个窗口 avg 被拉到 40–60 FPS | 丢弃前 600 帧（`WARMUP_FRAMES`）；等 `Can't keep up` 消失再采样 |
| 窗口失焦 | 帧率被人为压低 | `pauseOnLostFocus:false` + 采样期间保持聚焦 |
| 垂直同步 | 帧率被量化到刷新率 | 已确认 `enableVsync:false` |

**没有排除上述污染时测到的数字全部不可用于 A/B**——第一版实测就因为 60 Hz 上限
得到"基线 100 FPS"的错误结论。

## 实测数据

### 干净基线（`run-baseline2.log`，无 AFK 限制）

| 窗口 | total | p50 | avg | p95 | 1% low |
|---|---:|---:|---:|---:|---:|
| #1 | 1800 | 5.460 ms (183) | 6.049 ms | 9.726 ms | 29.4 ms (34) |
| #2 | 3000 | 7.127 ms (140) | 7.690 ms | 12.608 ms | 38.2 ms (26) |
| #3 | 4200 | 7.765 ms (129) | 7.938 ms | 9.034 ms | 15.6 ms (64) |
| #4 | 5400 | 7.381 ms (136) | 7.479 ms | 8.889 ms | 14.5 ms (69) |
| #5 | 6600 | 7.173 ms (139) | 7.624 ms | 10.249 ms | 17.8 ms (56) |
| #6 | 7800 | 6.924 ms (144) | 7.130 ms | 9.088 ms | 14.7 ms (68) |
| #7 | 9000 | 7.022 ms (142) | 7.361 ms | 9.608 ms | 14.8 ms (68) |
| #8 | 10200 | 6.912 ms (145) | 7.118 ms | 8.887 ms | 14.1 ms (71) |
| #9 | 11400 | 7.167 ms (140) | 7.397 ms | 9.034 ms | 14.5 ms (69) |
| #10 | 12600 | 7.269 ms (138) | 8.351 ms | 11.833 ms | 16.7 ms (60) |

**稳态（#3–#9）p50 中位数 = 7.173 ms ≈ 139 FPS。** #1–#2 仍在加载尾部，#10 起
出现环境抖动（系统负载/后台进程），不作为基线。

### 被污染数据（`run-baseline.log`，AFK 限制生效，仅作反例）

前 4 窗口 avg 39–60 FPS、p50 16.6 ms —— **全部是 60 Hz 上限的量化结果，不可用**。

## 对 G1 目标的影响

| 项目 | 值 |
|---|---|
| 原版基线（实测） | **p50 7.17 ms ≈ 139 FPS** |
| G1 门槛（2× 下限） | **p50 ≤ 3.6 ms ≈ ≥278 FPS** |
| 上限 | **无**——越高越好 |
| 1% low 参考 | 基线 56–70 FPS；接管侧不应明显劣化 |

`方案.md` / `实施方案.md` / `docs/g1-goal-revision.md` 中的性能表述以本文件为准。

## 复现注意事项

- 必须带 `--graphicsBackend vulkan`（已在 `build.gradle` 固定），否则走 OpenGL 后端。
- 硬件：NVIDIA GeForce RTX 3050 Laptop（4 GB），AMD 核显同时在列。
- 采样前等待进入世界约 60–90 s，确认 `Can't keep up` 消失。
- 空载新世界（`新的世界`）。真实存档（红石/实体/复杂地形）基线更低，需重测。
