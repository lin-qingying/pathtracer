# G1-M1 游戏内验证报告（2026-11-19）

> **历史记录（2026-12-02 标记）**：原文保留实验与测量条件，包含已撤回或未重新核验的判断。下述计划/完成表述不再作为现行依据；以 `../方案.md`、`../实施方案.md`、`adr/0006-full-scene-rt-ownership.md` 和 `final-status.md` 为准。历史地形光栅/缓存帧率不能认证完整场景 RT 渲染器已经完成或达标。

## 结论

**「零回读 + renderpearl 公共管线直绘」端到端在游戏内跑通**：世界网格成功采集、
导出、上传到游戏 device 并在游戏自己的 level RenderPass 中绘制；原版区块组绘制被取消；
无崩溃、无挂死、无 GPU 回读、无跨设备同步。G1-M1 的「完全接管不挂死」在架构与实测上均成立。

**性能尚未达标**：稳态 p50 ≈ 8.2 ms（122 FPS），与原版基线（139 FPS）持平，
距离 G1 门槛（≤3.6 ms / ≥278 FPS）仍有约 2.3× 差距。

## 复现

```powershell
# Windows 保持前台焦点：用 gui_helper.ps1 / g1_run.ps1（C:\Users\lin17\AppData\Local\Temp\opencode）
& .\gradlew.bat --offline :mod:runClient "-Ppt.enabled=true" "-Ppt.g1=true" "-Ppt.profiling=true"
```

进世界后日志关键行（`run-g1-auto3.log`）：

```
[G1] world full-sync: 27 sections after 1 attempts
[G1] first mesh export: 120708 vertices (27 sections)
[G1] drew 120708 vertices into the game's level RenderPass (vanilla terrain cancelled)
```

## 实测帧率（视距 32/32，静止，自动保持聚焦）

| 窗口（稳态） | p50 | FPS | p95 | 1% low |
|---|---:|---:|---:|---:|
| #1 | 6.09 ms | 164 | 8.47 ms | 23.8 ms |
| #2 | 8.93 ms | 112 | 11.3 ms | 27.5 ms |
| #3 | 6.64 ms | 151 | 7.25 ms | 16.0 ms |
| #4 | 6.35 ms | 157 | 7.11 ms | 15.1 ms |
| #5 | 5.63 ms | 178 | 6.66 ms | 12.2 ms |
| #6–#12 | ~8.2 ms | ~122 | ~9.2 ms | ~13–14 ms |

稳态中位数约 **p50 8.2 ms / 122 FPS**。样本含区块加载抖动（`Can't keep up`），
但末段 7 个窗口已收敛，结论稳定。

## 已修复的关键问题（本轮）

1. **section 坐标混用**（致命）：`getMinSectionY()` 返回方块坐标 -64，被当作 section
   坐标用 → 全部 section 被过滤 → 0 顶点。改为 `SectionPos.blockToSectionCoord()`；
   `pushFull`/delta 传给 native 时 ×16（native 用方块空间原点作为键，与 spike 一致）。
2. **JNI memcpy 不推进 ByteBuffer 位置**：`meshScratch.flip()` 把 limit 设为 0 →
   `IndexOutOfBoundsException` → 渲染器禁用。去掉 flip。
3. **采集无界膨胀**：`onSectionDirty` 在视距 32 下上报上千 section，产生数百 MB 网格，
   触发驱动崩溃（NTSTATUS 0xCFFFFFFF）。加 near-field 半径守卫。
4. **每帧自建设备 BLAS + GPU 回读**：改用 `nativeRebuildG1Mesh`（CPU-only）+
   映射缓冲直写（无 submit），消除命令调度冲突。
5. **日志刷屏**：`loggedHook` 改 static。

## 剩余瓶颈（G1-M2）

- 当前只取消了 terrain 绘制，framegraph、`prepareChunkRenders`（全视距 32 剔除）、
  区块网格化、天空/实体/UI 等原版开销仍在 → 帧率无提升。
- 采集仍是 near-field 27 sections（3×3×3），画面不完整。
- 下一步：扩大采集到视距 32 + frustum culling/LOD + 增量流式上传；
  在 framegraph 层取消更多原版世界 pass，而非只在 `renderGroup` 层。
- 2× 门槛（≤3.6 ms）需要对上述原版开销做系统性裁剪，不是单靠替换 terrain draw 可达。
