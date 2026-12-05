# P2/P3 场景契约（IDL v3）与 Native 增量分页资源架构草案

日期：2026-12-02  
状态：草案（供 Native 与 Java 会话协同冻结，待确认后升级 `bridge/frame.idl`）  
依据：`方案.md §6–§7`、`实施方案.md §6–§7`、`docs/adr/0006-full-scene-rt-ownership.md`

本文定义新一代定长 POD 场景契约（`bridge/frame.idl` v3 草案）以及 Native 侧 `scene/`、`geometry/`、`resource/`、`acceleration/` 的增量分页 GPU Arena 与延迟回收架构，用于在 P1 共享输出闭环后无缝推进 P2/P3，并为 P4 完整路径积分与 P5 NRD/FSR 时域数据提前冻结所需字段。

---

## 1. 淘汰旧协议缺陷清单

| 旧 IDL v2 / 旧实现缺陷 | 新契约（v3）强制规则 |
|---|---|
| `SectionFull` 使用 `u8 blocks[4096]`，128 槽溢出共享 `UNKNOWN=127` | 全面升级为 **`u32`** 的 `blockstate_id` / `model_id` / `material_id` / `texture_id` |
| `section_x/y/z` 在 Java/Native 间时而为 section 单位、时而为方块原点 | 协议内一律使用**有符号 section 单位**；Native 在单一边界 `origin = sec * 16` 转换 |
| 无 `world_epoch` / `resource_epoch` / `generation` / 删除事件 | 所有消息携带双 epoch 与版本序号；`SectionUnload`、`EntityDelete`、`SessionReset` 为正式消息 |
| 大对象截断（64 槽 delta）或全量 CPU 拷贝 | 定长分页事务（`PageHeader` + 固定槽数组 + `TransactionCommit` 原子发布 + 显式反压） |
| 缺少上一帧相机、抖动、第一人称投影与实体上一帧变换 | P2 即冻结当前/上一帧相机、抖动、曝光、第一人称视图与实体当前/上一帧矩阵 |
| 旧 `SectionManager` 每 section 持有独立 `blasScratch`（>4096 次分配 OOM） | 统一分页 GPU Arena + 共享复用型 AS Scratch Pool + Timeline 完成序号延迟回收 |

---

## 2. `bridge/frame.idl` v3 核心结构草案

继续沿用单一 `bridge/frame.idl` + `tools/gen_structs.py` 生成 C++ / Java 等价偏移与 `static_assert`（版本升至 `version 3`，保留 `magic 0x4D435054`）：

### 2.1 基础身份与事务页头

```text
struct ObjectHandle {
  u32 index;
  u32 generation;
}

struct PageHeader {
  u32 magic;
  u32 version;
  u32 payload_type;      // 1=SectionFullPage, 2=SectionDeltaPage, 3=SectionUnloadBatch,
                         // 4=ModelVertexPage, 5=ModelIndexPage, 6=MaterialDefPage,
                         // 7=EntityUpdatePage, 8=EntityDeletePage, 9=ParticlePage,
                         // 10=LightEnvSnapshot, 11=TransactionCommit, 12=EpochReset
  u32 record_count;      // 本页有效记录数（严格校验 <= 本结构最大容量）
  u64 world_epoch;       // 维度/世界会话代次
  u64 resource_epoch;    // 资源包/模型/纹理重载代次
  u64 transaction_id;    // 所属分块事务 ID（0 表示单页独立消息）
  u32 page_index;        // [0, total_pages)
  u32 total_pages;       // 事务总页数（>=1）
  u64 object_revision;   // 生产者单调递增修订号
}
```

### 2.2 帧快照与时域相机契约（直通 P5 NRD / FSR 2）

```text
struct CameraPose {
  Mat4 view;
  Mat4 projection;
  Mat4 inv_view;
  Mat4 inv_projection;
  Vec3 position;
  f32  tan_half_fov_y;
  f32  near_plane;
  f32  far_plane;
  f32  jitter_x;          // 像素空间亚像素抖动（供 FSR 2 / NRD 显式消费）
  f32  jitter_y;
}

struct FirstPersonView {
  Mat4 view;
  Mat4 projection;
  Mat4 prev_view;
  Mat4 prev_projection;
  u32  visible;
  u32  flags;
}

struct FrameSnapshot {
  PageHeader header;
  u64 frame_sequence;
  CameraPose current_camera;
  CameraPose previous_camera;
  FirstPersonView first_person;
  Vec3 sun_direction;
  f32  exposure;
  Vec3 sky_zenith;
  f32  game_time;
  Vec3 sky_horizon;
  u32  weather_flags;
  u32  history_reset_flags; // bit0=相机瞬移/切视角, bit1=换维度, bit2=资源重载, bit3=分辨率变化
  u32  render_width;
  u32  render_height;
  u32  output_width;
  u32  output_height;
}
```

### 2.3 `u32` Section 完整数据、增量与卸载

为避免单页过大同时彻底消除 `u8` 128 槽上限，一个 16³（4096 格）Section 由 4 页定长 `SectionFullPage`（每页 1024 个 `u32 blockstate_id`）通过同一 `transaction_id` 原子提交：

```text
struct SectionCoord {
  i32 sec_x;             // 有符号 section 坐标（非方块坐标）
  i32 sec_y;
  i32 sec_z;
  u32 flags;             // bit0=含流体, bit1=含透明/cutout, bit2=含自发光
}

struct SectionFullPage {
  PageHeader header;     // total_pages = 4, page_index = 0..3
  SectionCoord coord;
  u32 offset;            // page_index * 1024
  u32 count;             // <= 1024
  u32 blockstate_ids[1024];
}

struct BlockStateDelta {
  u32 local_index;       // [0, 4095], x + 16*z + 256*y
  u32 blockstate_id;
}

struct SectionDeltaPage {
  PageHeader header;
  SectionCoord coord;
  BlockStateDelta updates[256];
}

struct SectionUnloadBatch {
  PageHeader header;
  SectionCoord coords[128];
}
```

### 2.4 真实模型、材质与动态实例（实体 / 方块实体 / 粒子）

- **真实模型几何页**：`ModelMeta`（`model_id: u32`, `occlusion_mask: u8`, `part_flags`, `vertex_count`, `index_count`）+ 分页 `ModelVertex`（`pos3f`, `normal3f`, `uv2f`, `material_id: u32`, `tint_channel: u32`, `geom_flags: u32`）与 `ModelIndex` 页；完整支持台阶、楼梯、栅栏、植物、流体角点高度与双面/cutout 语义。
- **材质定义页**：`MaterialDef` 包含 `material_id: u32`、`albedo_tex_id`、`normal_tex_id`、`pbr_tex_id`、`base_color_rgba`、`emissive_rgb`、`roughness`、`metallic`、`ior`、`absorption_rgb`、`alpha_mode`（opaque / cutout / transmissive）、`double_sided`。
- **动态实例页**：`EntityInstance` 携带 `ObjectHandle`（`id + generation`）、`model_id`、`material_override_id`、`Mat4 current_transform`、`Mat4 previous_transform`、`pose_buffer_offset`、`visibility_flags`；配套 `EntityDeletePage` 显式删除，避免队列背压丢删。

---

## 3. Native 增量分页 GPU Arena 与加速结构设计（P3）

为满足 RTX 3050 Laptop（4 GB VRAM）与 RTX 2060 级基线的显存和 `maxMemoryAllocationCount` 约束：

1. **分页 Device-Local GPU Arena（`native/resource/`）**：
   - 顶点、索引、逐 primitive 材质元数据、纹理图集均按固定大页（如 16 MiB / 页）向 Vulkan 申请 `VkDeviceMemory`，内部以 free-list 子分配器为每个 section / 模型分配 **Stable Slot（稳定页内偏移与容量）**。
   - 彻底消除 30,000 次独立 `vkAllocateMemory`；单方块改动仅重建当前 section 及实际受边界影响的邻居（最多 6 个），经由环形 Staging Ring Buffer 执行局部 `vkCmdCopyBuffer` 上传，零整世界重传。
2. **共享复用型 AS Scratch Pool（`native/acceleration/`）**：
   - 全局维护固定容量（如 16–32 MiB）的设备本地 Scratch Ring Buffer，按帧内命令缓冲显式 `VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR` 屏障复用；彻底移除旧 `Sec::blasScratch` 永久驻留设计。
   - 静态完整模型（实体/方块实体/复杂非立方体模板）按 `model_id` 复用 BLAS；地形 Section BLAS 仅在脏且拓扑变化时重建，未变化 Section BLAS 保持不变。
3. **Timeline Semaphore 完成序号延迟回收**：
   - RT 设备已启用 Vulkan 1.2 `timelineSemaphore`；每次 RT 提交单调递增 `uint64_t gpuSerial`；
   - 所有被替换的旧 Slot、旧 BLAS、旧 Arena 页与旧 Epoch 资产统一入队 `DeferredReclaimQueue(retireSerial = lastReadSerial)`，待 `vkGetSemaphoreCounterValue >= retireSerial` 时才真正归还子分配器或 `vkFreeMemory`，绝不使用“等一帧”或 `vkQueueWaitIdle`。
