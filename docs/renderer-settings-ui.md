# 渲染器独立配置页

日期：2026-12-02。范围：Java/Fabric UI 与本地配置；未修改 Native、JNI 或 IDL。

## 入口与版本边界

游戏路径：**选项 → 视频设置 → Path Tracer 渲染器设置**。入口位于视频选项列表顶部；主菜单和世界内的同一个视频设置类均可访问。

MC 26.3 的 `OptionsSubScreen.addContents()` 先创建 `OptionsList`，再调用 `addOptions()`。`hook/mixin/VideoSettingsScreenMixin` 在 `VideoSettingsScreen.addOptions()` 的 HEAD 添加标题与入口，不替换原版视频选项。页面切换使用本版本实际的 `Minecraft.gui.setScreen(Screen)`，不使用旧版 `Minecraft.setScreen`。

页面使用原生 `OptionsList`、Button、Slider、Tooltip、ConfirmScreen 和 HeaderAndFooterLayout，保留鼠标、键盘导航、朗读、滚动与原生缩放。重建布局前清除旧布局元素；草稿仍保留。二维页面不执行世界绘制，也不启用旧地形或 CPU 像素合成原型。

本版本的 `Screen.init(int,int)` 在页面已经初始化时只调用 `repositionElements()`；`Gui.setScreen` 每次先调用 `Screen.added()`。因此已初始化页面在 `added()` 中根据当前草稿重建控件，统一处理确认框返回、磁盘重载和默认值恢复，避免数据已改变而控件仍显示旧值。

## 页面内容

| 页签 | 内容 | 当前效果 |
|---|---|---|
| 概览 | 会话来源、渲染器就绪状态、真实后端/GPU/驱动、UI 共享扩展状态、画质预设与界面偏好 | 显示本次运行快照；未就绪的新渲染器启用按钮禁用 |
| 画质 | 标准/高画质/参考预设、内部尺寸比例、每像素采样、最大弹射 | 编辑并保存未来新渲染器会话参数；不修改当前原版画面 |
| 后处理 | 曝光补偿、锐化；NRD RELAX、FSR 2、RTXDI 集成状态 | 曝光/锐化可保存；未完成的 GPU 模块明确标注并禁用 |
| 诊断 | 自动设备报告、手动导出、重新加载配置、设备 UUID/LUID 详情、配置路径 | 保存后的自动报告开关接入真实探针；主动导出不受该开关影响 |

预设只循环三个实际方案；“自定义”是实际参数的识别结果，不是空预设，不能使循环卡在参考方案。标准参数为内部 2/3 比例、1 spp、6 弹射、0 EV、20% 锐化。原版二维 UI 不参与内部尺寸缩放。

当前未实现正式世界会话和共享呈现闭环，因此 UI 只保存画质请求。设备扩展就绪不代表世界渲染器已激活；不能通过此页让旧原型冒充正式模式。真正生效仍须后续会话能力/共享输出/场景所有权校验以及 Native 参数接口对齐。

## 配置所有权与失败处理

独立文件：游戏目录的 `config/minecraft-pathtracer.properties`。

`config/RendererSettings` 是不可变快照；`RendererSettingsStore` 为唯一文件所有者，版本为 1。不存在文件时使用明确的首次运行默认值，读取不自动创建文件。文件存在时严格检查 UTF-8、字段集合、版本、枚举、有限数值范围与布尔值。

- 修改只进入页面草稿，页签切换、窗口缩放、确认框返回都不自动保存。
- 保存使用同目录暂存文件与 `ATOMIC_MOVE + REPLACE_EXISTING`；不支持原子替换时显式报错，不采用普通覆盖兜底。
- 编辑版本和文件 SHA-256 一起检测页面外修改；冲突要求重新加载，不能覆盖更新的文件。
- 无效配置保留原字节、显示错误、禁止普通保存；只有用户明确恢复默认值后才允许重建。
- 恢复默认值在正常页面只修改草稿；仍须保存。修复损坏文件则明确确认后重建。
- 离开或重新加载会丢弃草稿时显示确认框；继续编辑保留草稿。
- 保存失败、手动导出失败都有页面消息与日志。此页不写原版 `Options`。

共享给诊断线程的配置状态为 volatile 不可变快照。自动报告关掉不会关闭设备能力查询；能力专项测试仍强制落盘。

## 验证

构建命令：

```powershell
$env:JAVA_HOME = 'C:/Users/lin17/.jdks/openjdk-25.0.2'
$env:PYTHON = 'C:/Users/lin17/.workbuddy/binaries/python/versions/3.13.12/python.exe'
./gradlew.bat :mod:check --offline --console=plain
```

`verifyRendererSettings` 是独立 Java 检查入口，已通过 34 项检查，包含 UTF-8 写入、固定格式样本、版本/字段/数值/布尔拒绝、非法编码保留、外部文件修改、旧编辑版本、显式修复、预设多轮循环和零尺寸处理。结果见 `mod/build/reports/renderer-settings/checks.txt`。IDL 生成绑定检查通过；未新增 Native 调用。

游戏专项使用显式 Vulkan 后端、原版基准模式、关闭旧 enabled/terrain/profiling 开关。基准模式启动不加载 Native DLL。

已观察并验证：视频页顶部入口、返回视频页、四页签、画质与曝光草稿、可滚动内容、未保存确认与继续编辑、窗口最大化后布局和草稿保留、世界内视频页入口、保存世界后回主菜单正常退出。最终配置保存/重新读取、默认恢复、手动诊断导出与最终代码截图在完成游戏专项后追加记录。

本交付是独立配置 UI，不表示全场景接管、正式 PT、NRD/FSR 集成、共享 GPU 输出或性能验收完成。
