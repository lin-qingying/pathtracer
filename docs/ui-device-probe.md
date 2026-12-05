# UI Device 能力探针与验证记录

日期：2026-12-02。Java/Fabric 独占范围；不修改 `native/**`、IDL、生成绑定或 JNI 声明。

## 1. 创建期能力与 Vulkan 依赖

`VulkanFeatureSetsMixin` 通过 MC 26.3 的 `VulkanFeatureSets.optionalFeatureSets()` 注入 `UI Shared World Output`：

- `VK_KHR_external_memory_win32`。
- `VK_KHR_external_semaphore_win32`。
- 不追加 RT、AS、ray query、deferred host operations 或 bufferDeviceAddress feature。

Vulkan 1.2 已包含 Vulkan 1.1 的 external memory/semaphore、external memory/semaphore capabilities、get_physical_device_properties2、get_memory_requirements2 和 dedicated allocation 功能。规范的 extension dependency 规则允许已晋升的 core 功能满足依赖；两个 Win32 扩展没有晋升，仍须显式列入逻辑设备创建参数。OPAQUE_WIN32 binary semaphore 不需要单独 feature bit。不得把游戏已有内部 timeline semaphore 推导为跨设备 timeline 已通过。

核对过的官方依据（2026-12-02 读取）：

- [Vulkan 1.4.328 Extension Dependencies](https://github.com/KhronosGroup/Vulkan-Docs/blob/v1.4.328/chapters/extensions.adoc#extension-dependencies)：解释已晋升 core 功能满足依赖的条件。
- [Vulkan-Headers SDK 1.4.328.1 vk.xml](https://github.com/KhronosGroup/Vulkan-Headers/blob/vulkan-sdk-1.4.328.1/registry/vk.xml)：`external_memory_win32` 依赖 `external_memory` 或 1.1；`external_semaphore_win32` 的元数据列出 `external_semaphore`，后者已晋升 1.1，须结合前述规范解释，不能只读 XML 名称断言还需显式启用 KHR 基础扩展。
- [external semaphore 的 Vulkan 1.1 promotion](https://github.com/KhronosGroup/Vulkan-Docs/blob/v1.2.203/appendices/VK_KHR_external_semaphore.txt)。
- [dedicated allocation 的 Vulkan 1.1 promotion](https://github.com/KhronosGroup/Vulkan-Docs/blob/v1.2.203/appendices/VK_KHR_dedicated_allocation.txt)。
- [OPAQUE_WIN32 semaphore 能力与句柄规则](https://github.com/KhronosGroup/Vulkan-Docs/blob/v1.2.203/chapters/capabilities.txt)。

可选 FeatureSet 不支持时，游戏可以继续运行**显式原版基准/专项会话**，不表示允许正式新模式降级。正式接管激活仍须独立核验设备能力、同 GPU、共享导入和同步；注册失败不再捕获并吞掉异常。

## 2. 证据采集位置

| 位置 | 实际采集 | 不能据此宣称 |
|---|---|---|
| `VulkanBackend.createDevice(FeatureSet,VulkanPhysicalDevice)` 的 `VK12.vkCreateDevice` 调用 | ppEnabledExtensionNames、pEnabledFeatures、pNext 全部 VkBool32、请求队列；在 MemoryStack 内复制，成功返回才关联 device 句柄 | 物理支持列表不等于 enabled；创建请求不等于成功 |
| 物理设备查询 | API/vendor/device、deviceUUID/driverUUID/LUID/driver、支持扩展、队列族、外部 image/semaphore 支持 | 只查询候选组合，尚未创建共享内存或完成双设备导入 |
| 首个 `GameRenderer.render` 与目标变化 | 实际 VulkanDevice、LWJGL capability 标志、三种实际队列句柄、主目标颜色/深度、交换链实际图像数 | LWJGL 标志不能替代成功创建证据；主目标深度不是新世界深度 |
| `VulkanGpuSurface.configure` 的 `vkCreateSwapchainKHR` | 格式/colorSpace/usage/extent/presentMode/sharingMode/minImageCount、VkResult | 不假定交换链恒为 TRANSFER_DST；旧 swapchain handle 不可继续用 |
| 首三个 present | `waitSemaphore/execute/signalSemaphore/submit/blit/present` 成功返回顺序 | 不代表 GPU 完成，不是 ready/released 双设备验证 |
| `VulkanDevice.close` RETURN | 游戏 UI 设备正常销毁返回 | 不代表已存在共享资源的双端销毁协议通过 |

只使用版本边界 Mixin 和 public LWJGL API；反射仅枚举 LWJGL 生成 feature 结构的无参 boolean getter，不反射 MC 内部实现。未知 pNext、创建参数与选中 FeatureSet 不一致、落盘失败均显式报错；不把缺失证据变成成功状态。

报告为 `docs/p0-ui-device-capabilities.md`，每次会话还在 `mod/run/pathtracer/<runId>/` 存档。前者是最新实测快照；后者及 manifest/log/class SHA-256 用于区别独立会话。

## 3. 实测结果与边界

三个成功启动的独立专项客户端均显式使用 `--graphicsBackend vulkan`、Java 25.0.2、Fabric Loader 0.20.1、Loom 1.19.4。`capabilitiesOnly` 在 ClientModInitializer 入口返回，不加载 Native DLL；旧 enabled/terrain/profiling 均为 false。

| 事项 | 证据 |
|---|---|
| GPU | NVIDIA GeForce RTX 3050 Laptop GPU，vendor `0x10de`，device `0x25a2` |
| API/driver | 物理 API 1.4.325；NVIDIA driver 592.00；游戏 LWJGL Vulkan12=true |
| UUID/LUID | deviceUUID `415bfb5035d68498c4808c9abeab403f`，driverUUID `20fa75333a7757ad83daa896e5e9542d`，LUIDValid=true，原始字节 `9ee4000000000000` |
| 创建期共享扩展 | vkCreateDevice=VK_SUCCESS；两个扩展出现在实际 ppEnabledExtensionNames、LWJGL 标志和启动日志 |
| 原有设备 features | 完整 enabled/disabled 位见生成报告；本次不追加任何 RT feature |
| 队列 | graphics family 0，compute family 2，transfer family 1；实际句柄与支持 flags 见报告 |
| 主目标 | 854×480，RGBA8_UNORM / D32_FLOAT |
| 交换链 | VkFormat 44（B8G8R8A8_UNORM）、colorSpace 0、usage 0x2（TRANSFER_DST）、IMMEDIATE、实际 3 张图像 |
| 契约首选图像 | Native 草案指定 VkFormat 37 / usage 0xd（STORAGE\|SAMPLED\|TRANSFER_SRC）；第二会话按**精确组合**查询成功，import/export=true、compatibleHandleTypes=0x2、dedicatedOnly=false |
| 协商 B8 候选 | VkFormat 44 / usage 0xd 查询成功；报告还列出 RGBA16F 和其他 usage 组合，不能将其自动定为输出格式 |
| OPAQUE_WIN32 binary semaphore | import/export=true，compatibleHandleTypes=0x2，exportFromImportedHandleTypes=0x2 |

查询 `dedicatedOnly=false` 只说明驱动没有强制该限制；Native 契约仍选择 shared image 一律 dedicated allocation，Java 导入时必须遵循同一约定。

第一会话 `ui-device-1796219661362`：2026-12-02 21:54:21 成功创建 UI device，随后真实进入原版基准世界。22:01:31 用户关闭窗口，22:02:03 报告 surface allowed extent 为 0×0，22:02:06 触发 `Client shutdown from window close callback` watchdog；服务器线程仍在保存/卸载区块，客户端在 disconnect/renderFrame 的 FramerateLimiter 等待。**窗口关闭未通过，不能认定为 Native 同步错误或擅自添加回退。** 原始 [manifest](../mod/run/pathtracer/ui-device-1796219661362/manifest.json)、[日志](../mod/run/pathtracer/ui-device-1796219661362/latest.log)、[线程转储](../mod/run/pathtracer/ui-device-1796219661362/crash-2026-12-02_22.02.06-client.txt) 已归档。用户用 Escape 停止 Computer Use 后，没有继续执行任何窗口输入。

第二会话 `ui-device-1796220350676`：2026-12-02 22:05:51 创建成功；主菜单资源加载结束后，专项参数请求 `Minecraft.stop()`，22:05:57 正常结束。报告记录 `VulkanDevice.close()` 正常返回，Gradle runClient 正常完成；未进入世界、未加载 Native。这只证明**无世界的游戏 UI 设备生命周期**，不撤销第一会话的窗口关闭失败。

目录迁移期间的启动检查在 22:15:07 失败：Mixin 配置根包误覆盖整个 `com.minecraftpathtracer.client`，使正常 PathTracerClient 入口触发 `IllegalClassLoadError`。已经改为独立 `minecraft-pathtracer.hook.mixins.json`，根包只包含 `hook.mixin`，旧配置继续只包含 `client.mixin`。[失败记录](../mod/run/pathtracer/ui-startup-failure-crash-2026-12-02_22.15.07-client/manifest.json) 保留；未将失败会话或上一会话报告记为本轮成功证据。

最终代码复验 `ui-device-1796221061793`：2026-12-02 22:17:43 创建 UI device 成功，22:18:09 正常结束并记录设备 close 返回。`hook/mixin/` 注册、精确格式/usage、编码器顺序和运行类文件指纹均重新采集；`:mod:check` 与 `:mod:runClient` 成功，IDL 生成绑定检查通过；项目没有 Java 测试源码，Gradle `test` 为 NO-SOURCE。完整 [manifest](../mod/run/pathtracer/ui-device-1796221061793/manifest.json)、[日志](../mod/run/pathtracer/ui-device-1796221061793/latest.log) 与 [能力快照](../mod/run/pathtracer/ui-device-1796221061793/p0-ui-device-capabilities.md) 已归档。当前 `p0-ui-device-capabilities.md` 对应这次最终代码运行。

未验证：Native/UI 身份实际握手、shared image allocate/export/import/bind、memoryType 与 dedicated requirements、EXTERNAL acquire/release、ready/released GPU 同步、格式/颜色空间合成、零回读、世界零绘制、缩放/最小化/交换链重建、带世界与在途共享资源的关闭。

## 4. 复现与归档

仅主菜单的能力专项会话：

```powershell
$env:JAVA_HOME = 'C:/Users/lin17/.jdks/openjdk-25.0.2'
$env:PYTHON = 'C:/Users/lin17/.workbuddy/binaries/python/versions/3.13.12/python.exe'
./gradlew.bat ':mod:runClient' '-Ppt.capabilitiesOnly=true' '-Ppt.enabled=false' '-Ppt.terrain=false' '-Ppt.profiling=false' '-Ppt.capabilitiesExitAfterPresents=120' --offline --console=plain
& $env:PYTHON 'mod/tools/archive_ui_device_run.py' --result 'UI shared extension and exact usage query verified; menu UI device closed normally' --exit-after-presents 120
```

自动结束参数只允许 capabilitiesOnly 专项会话；资源加载完成后才请求 stop。该参数控制测试会话结束，**不控制 RT 渲染频率**。生产路径不得采用此诊断退出策略。

Native 侧共享契约仍为 `docs/p1-present-contract.md` 草案，本次只读取并核对格式、usage、binary semaphore 与设备身份查询；不修改 C ABI/JNI/IDL。首个真正接管门仍须把设备、共享输出、全世界生产阻断和 UI 错误会话一起贯通。
