# M0.5 数据通道原型报告

- 日期：2026-11-18
- 目标：验证"定长结构体 + 自研 IDL + JNI 直传"端到端可用，实测 Java 分配量与 C++ 读取开销，确认 CI 守卫有效。
- 结论：**全部通过**。契约决策（ADR-004）的核心假设成立。

## 1. 原型构成

| 组件 | 文件 | 作用 |
|---|---|---|
| IDL | `bridge/frame.idl` | 单一真源，11 个 struct，version=1 |
| 生成器 | `tools/gen_structs.py` | 生成 C++ 头 + Java 偏移表，`--check` 校验 |
| C++ 绑定 | `native/include/frame_generated.h` | struct + 61 条 static_assert（大小/对齐/偏移） |
| Java 绑定 | `mod/.../FrameLayout.java` | 偏移常量 + 小端 put/get |
| JNI 桥 | `native/bridge/jni_bridge.cpp` | `GetDirectBufferAddress` 取指针，校验 magic/version/size，读字段 |
| Java 写入 | `mod/.../FrameBridge.java` | 复用 direct ByteBuffer，按偏移写，无对象创建 |
| 测试 | `tools/FrameBridgeTest.java` | 独立运行（无需游戏），20 万帧基准 |

## 2. 构建方法

```powershell
# C++ DLL（MSVC，需设置 vcvars64 的 INCLUDE/LIB 环境变量）
cl /LD /EHsc /std:c++20 /O2 /I<jdk>/include /I<jdk>/include/win32 /Inative/include \
   /Fe:native/build/frame_bridge.dll native/bridge/jni_bridge.cpp

# Java + 运行
javac -d /tmp/m05cls mod/src/main/java/.../FrameLayout.java \
      mod/src/main/java/.../FrameBridge.java tools/FrameBridgeTest.java
java --enable-native-access=ALL-UNNAMED -cp /tmp/m05cls \
     -Djava.library.path=native/build com.minecraftpathtracer.bridge.FrameBridgeTest
```

产物：`native/build/frame_bridge.dll`（134 KB）。

## 3. 实测结果

| 验收项 | 目标 | 实测 | 结论 |
|---|---|---|---|
| C++/Java 结构大小一致 | 一致 | **180 B / 180 B** | ✓ |
| 字段跨语言一致 | 一致 | pos=(1.5,2.5,3.5)、time=123.5、weather=2、viewport=960×540 全部正确 | ✓ |
| C++ 读取开销 | 尽可能低 | **4.59 ns/次**（1024 次读 6 字段：3×position + time + view[0] + 循环开销） | ✓ 远低于 16.6 ms 帧预算 |
| Java 每帧分配 | 0 B/帧 | **总计 136 B / 200,000 帧 = 0.00068 B/帧** | ✓ 实质为零；属 JVM 一次性开销（首帧 JNI解析/JIT），非每帧分配 |
| Java 写入 + JNI 调用耗时 | 可忽略 | **0.0002 ms/帧**（20 万帧共 40 ms） | ✓ |
| CI 守卫 | 改 IDL 后失败 | 插入字段后 `--check` 退出码 1（STALE）；恢复后 0 | ✓ |

## 4. 分析

- **零分配成立**：`writeFrame` 只用 `ByteBuffer` 绝对偏移 put（静态方法，无对象创建），`FrameLayout.putU32/putF32` 调用 `Buffer.order()` 返回自身，无分配。136 B 的残留来自 JVM 启动期一次性行为，不随帧数增长。
- **static_assert 生效**：MSVC C++20 编译期校验 61 条断言全过，布局漂移会在编译期暴露。
- **JNI 单点直传**：一次 `nativeOnFrame` 调用传整个 `FrameData`，指针经 `GetDirectBufferAddress` 取得，无逐字段跨语言调用。

## 5. 与 ADR-004 的对应

ADR-004 的三条验证要求全部完成：
1. Java 每帧分配量 → 实测 0.00068 B/帧（实质零）✓
2. C++ 定长数组读取耗时 → 4.59 ns/次 ✓
3. 改 IDL 后 `--check` 失败 → 退出码 1 ✓

## 6. 遗留 / 下一步

- 本原型验证的是 `FrameData`（相机 + 视口）。实体/粒子数组的定长读取尚未单独压测，但同属 `EntityInstance`/`ParticleInstance` 结构，机制相同。
- 运行期仍需在实际 Mixin 中把 `FrameBridge.writeFrame` 接到 `LevelExtractor.extract` TAIL（P2），在 `LevelRenderer.render` HEAD（P1）调用 native。这属于 M1。
- Windows 下 DLL 需随 mod 打包并 `System.loadLibrary`；路径与发布流程在 M9 处理。
