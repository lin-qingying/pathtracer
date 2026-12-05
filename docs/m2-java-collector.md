# M2.2 · Java 采集侧（2026-11-19）

## 目的

打通 Java → native 的世界数据通道：**Mixin 捕获变更 → 读 PalettedContainer → IDL SectionFull/SectionDelta → JNI → SectionManager → 渲染**。这是 P5 拦截点（`LevelExtractor.blockChanged` / `setSectionDirty`）的消费端落地。

## 结果：PASS（EXIT=0）

离线端到端测试 `tools/SectionBridgeTest.java`（Java 写 IDL 缓冲区 → JNI → native 三帧增量渲染）：

```
[m2.2-test] frame1: grass=9926 stone=533 wood=0 sky=5868   (石柱=stone)
[m2.2-test] frame2: grass=9926 stone=0   wood=12 sky=5856  (delta: 柱→木)
[m2.2-test] frame3: grass=10223 stone=0  wood=0  sky=6104  (delta: 柱移除)
[m2.2-test] RESULT: PASS - Java IDL buffers consumed correctly by native pipeline
```

像素分类与 m2_spike 基准逐帧一致（9926/533/0/5868 等），证明 **Java 写入布局 ≡ native 解析布局**（frame.idl v2 三件套 + JNI 直传零拷贝）。

## 交付

| 文件 | 内容 |
|---|---|
| `bridge/frame.idl` (v2) | 新增 `SectionFull`（4108B：sx/sy/sz + 4096 块 y-major），初始同步用；`SectionDelta`（528B，≤64 BlockUpdate）不变 |
| `native/render/pt_renderer.{h,cpp}` | 从 m2_spike 抽取的共享 Renderer（尺寸参数化）+ classify + saveBmp |
| `native/bridge/section_bridge.cpp` → `section_bridge.dll` | C ABI（ptInit/ptSetSectionFull/ptApplySectionDelta/ptRebuild/ptRenderFrame/ptRenderStats/ptSaveBmp）+ JNI 导出；持有每 section 副本以应用增量 |
| `mod/.../bridge/SectionBridge.java` | JNI 声明（loadLibrary "section_bridge"） |
| `mod/.../bridge/SectionWriters.java` | 零分配 IDL 写入器（复用 FrameLayout 偏移） |
| `mod/.../client/BlockPalette.java` | BlockState → palette id（1=grass 2=stone 3=wood，未知实心块回退 stone） |
| `mod/.../client/WorldCollector.java` | P5 hooks 记录 dirty → sync()：首帧全量扫描（视距内非空 section 逐个 SectionFull），之后 drain pending（≤64 变化走 delta，超限/未知 section 降级 full；native 返回 -3 时自动补发 full） |
| `mod/.../client/mixin/LevelExtractorMixin.java` | TAIL 注入 `blockChanged` / `setSectionDirty` / `setSectionDirtyWithNeighbors`，只读 |
| `mod/.../client/mixin/GameRendererProbeMixin.java` | renderLevel HEAD 增加 `WorldCollector.sync()` 入口 |
| `tools/SectionBridgeTest.java` | 离线端到端测试（不启动 MC） |

## 关键设计

1. **全量 vs 增量**：`SectionDelta` 只能描述已知 section 的 ≤64 处变化，初始同步必须有全量结构 → IDL v2 加 `SectionFull`。blockChanged hook 提供精确 localIndex+blockId → 走 delta；setSectionDirty 无块信息 → 重读整段发 full（M3 再做 Java 侧镜像 diff）。
2. **y-major 布局零重排**：`blocks[x + 16*z + 256*y]` 与 MC section 顺序一致，`readSection` 直读直发。
3. **降级策略**：任何 native 拒绝（未知 section/-3、变化超限）都降级为 SectionFull，正确性优先。
4. **空 section 不入 native**：`hasOnlyAir` 跳过，native 副本与 TLAS 都不含空气段。

## 过程中修复

- IDL 解析器只认 `#` 注释（`//` 报 parse error）
- 26.3 `ChunkPos` 是 record：`.x/.z` 字段 private → `.x()/.z()`
- `checkStructBindings` 在 PowerShell 下命中 WindowsApps python stub（exit 9009）→ build.gradle 支持 `PYTHON` 环境变量覆盖

## 已知限制 / 下一步

1. **Java 25 native access**：`System.loadLibrary` 触发 restricted method 警告（未来版本将拒绝）。游戏内运行需给 JVM 加 `--enable-native-access=ALL-UNNAMED`（M3 接入 swapchain 时进 run config）。
2. **动态 palette**：当前静态 3 色 + 未知回退。M3 做动态 palette 同步（native 上传 vec3 数组到 shader）。
3. **运行时游戏验证**：mod 编译已过（compileClientJava + checkStructBindings），进世界实测待手动运行（采集量、脏区频率、JNI 稳定性）。
4. `LevelExtractor.blockChanged` 的第 2 参数（int）语义未确认，hook 只用了 BlockPos。
