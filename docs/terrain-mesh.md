# 自有几何：native section mesh → 游戏 device

> **历史记录（2026-12-02 标记）**：原文保留实验与测量条件，包含已撤回或未重新核验的判断。下述计划/完成表述不再作为现行依据；以 `../方案.md`、`../实施方案.md`、`adr/0006-full-scene-rt-ownership.md` 和 `final-status.md` 为准。历史地形光栅/缓存帧率不能认证完整场景 RT 渲染器已经完成或达标。

日期：2026-12-02（重写：贪心合并 + 自有顶点格式）
状态：几何层完成并离线验证；绘制仍走原版 pipeline，下一步是自有 shader/pipeline

## 一句话现状

native 现在产出**贪心合并后的四边形**，顶点格式换成我们自己的 36 字节布局；
合并比例与面剔除正确性由离线测试逐面比对（不依赖进游戏）。
但**绘制仍然复用原版 terrain pipeline**，要真正消费这套几何，还差自有
shader + pipeline 这一步。

## 为什么放弃 DefaultVertexFormat.BLOCK

上一版让 native 直接产出 `DefaultVertexFormat.BLOCK`（28 字节），好处是原版
pipeline 能原样消费。代价是**没法合并**：原版 terrain shader 的 UV 只覆盖
一个方块，合并后的四边形无法让贴图平铺。

而合并是刚需。修复前测到的全视距世界约 3700 万个暴露面（其中相当一部分
是下文那个负坐标剔除 bug 造成的虚假几何，真实值待游戏内复测），一面一 quad
就是 1.49 亿顶点（3976 MiB），超过单个 vertex buffer 的上限，根本传不上去。

因此顶点格式归我们自己的 shader 定义：

| 元素 | 格式 | 字节 | 说明 |
|---|---|---:|---|
| Position | RGB32_FLOAT | 12 | 世界坐标 |
| UV | RG32_FLOAT | 8 | **tile 空间**，0..tiles，shader 取 `fract()` |
| Rect | RGBA16_UNORM | 8 | sprite 在 atlas 里的矩形 (u0,v0,u1,v1) |
| Color | RGBA8_UNORM | 4 | 平铺 albedo（PT / debug 用） |
| Light | RG16_SINT | 4 | block / sky light（0..240，当前固定全亮） |
| **合计** | | **36** | 正好 9 个 float，JNI 导出仍是整块 memcpy |

shader 侧取色：

```glsl
vec2 t = fract(inUv);                       // 方块内 0..1
vec2 auv = mix(rect.xy, rect.zw, t);        // 落回 atlas
color = texture(Sampler0, auv) * vertexColor;
```

## 贪心合并

按面方向 6 遍，每遍按切片（slice）建 16×16 的"面掩码"，再逐行做最大矩形
扩张。合并键当前是 block id：一个 palette id 就是一个 blockstate，一个
blockstate 每面只有一张 sprite，所以同 id 同面必然同贴图。

- 掩码在 **UV 平面**里建，`FaceBasis`（origin / uDir / vDir）由
  `kCorners` + `kCornerUv` 反推得到，不是手写常量。这样 1×1（不合并）时
  顶点位置和 UV 与旧的一face一quad 实现逐位一致，镜像面也不会翻。
- 每顶点带 `tiles = (w, h)`，合并后的四边形只占一条 quad 记录。
- 光照进合并键是**必须**的（不同亮度不能共用 quad）；当前光照恒定，所以
  键只有 id，等 section 通道开始带 light 时补上即可。

### 正确性怎么证明

`native/test/mesh_test.cpp`（`mesh_test` 目标，无需 GPU）：

1. **覆盖完全一致**：用独立的 oracle（直接查 `SectionManager` 枚举暴露面）
   与"把合并 quad 展开回单位面"的结果做集合比对，逐面相等，无遗漏无重复；
2. **绕序朝外**：每个 quad 的几何法线方向必须是空气侧、背后必须是实体，
   内翻会立刻失败；
3. **合并有效**：16×16 平板每面塌成 1 个 quad（576 面 → 6 quad）；
4. **剔除有效**：被实体包围的 section 输出 0 顶点；
5. **平移不变**：同一地形放在正坐标和负坐标，面数/quad 数必须一致；
6. **三角化绕序**：PT 用 `triangulateQuads()` 展开成 6 顶点/quad，法线方向
   必须与 quad 一致。

```
[flat 16x16 slab]          576 faces -> 6 quads
[terrain region, positive] faces 22622, quads 8989, merge 2.52x
[terrain region, negative] faces 22622, quads 8989, merge 2.52x
mesh test: all checks passed
```

（2.52× 是刻意做得很碎的地形：正弦起伏 + 洞穴 + 树 + 水，几乎没有大片平面。
真实主世界的地表比这更平，合并率会更高。）

## 顺手修掉的两个真 bug

### 1. 负坐标方块查询（面数虚高的根因）

```cpp
if (x < 0 || y < 0 || z < 0) return 0;              // 旧代码
sections_.find(packSec((x / kSec) * kSec, ...));    // C 截断除法
```

- 世界 y 从 -64 起，**所有 y<0 的方块都当空气**；
- x/z 为负时 `/16` 向零截断，`-1..-15` 全落到 section 0，`lx` 变负 →
  越界读，返回垃圾。

后果：整个负半轴（x<0、z<0、y<0）的跨段面全部被判定为"邻接空气"，
每个 section 白白多出最多 6×256 个面。这正好解释了 30784 个 section
平均 1210 面/section（离线合成地形只有约 360 面/section）的异常。

修法：floor 除法 + 局部坐标边界检查。

### 2. JNI 里 `jint[]` 传给 `int*`

`section_bridge.cpp` 的 `nativeStats` / `nativeSize` 把 `jint[4]` 直接当
`int*` 传。Windows 上 `jint` 是 `long`，C++ 不允许隐式转换——这个 DLL 其实
一直没在当前配置下编译成功。已加 `static_assert(sizeof(jint)==sizeof(int))`
并显式转换。

## 数据通路

```
Java 采样方块 + 每面 sprite
  → BlockPalette.idOf / nativeSetBlockFaceUv        (UV 表进 native Palette)
  → WorldCollector.pushFull(SectionFull)            (4096 方块)
  → SectionManager.setSection → rebuildMeshOnly     (贪心合并，4 顶点/quad)
  → nativeTerrainMeshRevision 变化
  → nativeCopyTerrainMesh(ByteBuffer)               (36 B/顶点，零读回)
  → RenderSystem.getDevice().createBuffer(VERTEX)
```

上传时日志会打印真实的面/quad/顶点与合并比：

```
[terrain] mesh upload #1: <faces> faces -> <quads> quads (x.xx), <verts> vertices, <MiB> MiB
```

## 自有 pipeline

合并后的几何原版 pipeline 消费不了（36 B 顶点格式、一个 quad 要平铺多次贴图），
所以地形有了自己的 pipeline 和 shader：

| 组件 | 位置 |
|---|---|
| 顶点格式 | `TerrainPipeline.VERTEX_FORMAT`：Position RGB32F / UV0 RG32F / UV1 RGBA16_UNORM（atlas rect）/ Color RGBA8 / UV2 RG16_SINT |
| shader | `assets/minecraft-pathtracer/shaders/core/terrain.{vsh,fsh}` |
| pipeline | `TerrainPipeline`，颜色/深度/剔除状态**从 `RenderPipelines.SOLID_TERRAIN` 复制**（那是关卡 pass 的属性，不是本渲染器的属性） |
| 注册 | `TerrainPipelinesMixin` 把 pipeline 追加到 `RenderPipelines.requiredPipelines()`，交给原版 shader reload 一起编译、一起热重载 |
| 绘制 | `TerrainRenderer`：一个 vertex buffer + 一个 `drawIndexed`，quad→三角形走原版共享的 sequential index buffer |

三个必须自己处理的点：

1. **平铺**：`uv = rect.xy + fract(tileUv) * rectSize`。原版 shader 的 UV 只覆盖一个方块。
2. **mip 选择**：`fract()` 在方块接缝处会产生巨大导数，直接 `dFdx(uv)` 会把 mip 拉到最小层、
   接缝糊成一片。导数取自**未取模**的 `tileUv`，再用 `textureGrad` 采样。
3. **面明暗**：原版在烘焙时写入每面 shade（顶 1.0 / 底 0.5 / ±Z 0.8 / ±X 0.6）。
   网格不存法线，所以由屏幕空间导数还原四边形法线并用视线定号（背面已剔除，法线必朝相机）。

半透明方块（水、玻璃、冰）**不**进本网格：它们在 `BlockPalette` 里被标记 hidden，
交给原版 OIT pass，观感和排序与原版一致；hidden 的方块同时不再遮挡邻居，所以水下
地形会正常出面。cutout（树叶、植物）留在本网格里，fragment shader 做 `alpha < 0.5`
的硬裁剪，等价于原版 cutout 层。

## 已验证 / 未验证

| 项 | 状态 |
|---|---|
| 贪心合并（覆盖 / 绕序 / 剔除 / 平移不变） | ✅ 离线逐面比对通过 |
| 负坐标方块查询 | ✅ 修复，平移不变性测试守护 |
| 顶点导出格式 36 B / 9 floats | ✅ `static_assert` + Java `VERTEX_BYTES` 对齐 |
| 自有 shader/pipeline 编译 | ✅ 随原版 shader reload 编译，无报错 |
| 用自己的 buffer 绘制 | ✅ `world drawn by own pipeline: N vertices in 1 draw` |
| 视距 32 全量网格的顶点数/显存 | ✅ 实测 2451 万顶点 / 841 MiB（含水下地形） |
| 贴图 / lightmap / fog | ✅ 走原版 atlas + lightmap + 雾参数 |
| biome tint / AO | ❌ 顶点色是 MapColor 反照率，未做染色与 AO |
| 非立方体模型（台阶/楼梯/植物） | ❌ 仍按立方体处理 |
| 增量上传（改一个方块不重传整块） | ❌ 仍是整块重建 buffer |
| 视锥剔除 / LOD | ❌ 全量绘制 |

## 下一步

1. section slot + `GpuBuffer.map` 增量上传：现在任意一个 section 变化都会重导
   2451 万顶点、重建 841 MiB buffer，走动时每秒数次，是当前最大的帧时间尖峰；
2. 视锥剔除（按 section 包围盒 + 相机朝向）：全量绘制 452 万 quad 是 2× 的主要障碍；
3. biome tint / AO / 真实 sky light（`light` 现在固定 240）；
4. 然后才是 G1-M2 的 2× 帧率验收。

## 命名约定

阶段编号（M/G 系列）只用于计划文档与里程碑 tag，**不进代码标识符**：
包名 `client.terrain`，类名按行为描述（`TerrainRenderer` / `TerrainMesh`），
日志前缀 `[terrain]`，系统属性 `pathtracer.terrain.*`。
