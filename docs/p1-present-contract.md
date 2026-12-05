# P1 独立 RT 设备与共享输出 Slot 跨端契约

日期：2026-12-02  
状态：P1 共享格式与扩展已与 Java 端实测对齐（参见 `docs/p0-ui-device-capabilities.md`），Native 侧 `present_bridge` 已通过离线双设备验证；待 Java 端接入游戏内提交点合流。  
依据：`方案.md §3, §5, §10`、`实施方案.md §3, §5`、`docs/adr/0006-full-scene-rt-ownership.md`

本文定义 **Native 硬件 RT 设备** 与 **游戏 Vulkan UI 设备** 之间的设备身份匹配、外部共享图像、Win32 外部信号量 `ready` / `released` 双向 Slot 协议、Epoch 缩放重建、超时诊断及 C ABI / JNI 接口边界。

---

## 1. 硬约束与职责边界

1. **同物理 GPU 强制校验**：RT 设备与游戏 UI 设备必须位于同一物理 GPU 且使用兼容驱动（通过 `VkPhysicalDeviceIDProperties` 的 `deviceUUID`、`driverUUID` 及有效时的 `deviceLUID` 精确校验）。不匹配时立即返回显式错误，禁止静默选第 0 张卡。
2. **UI 设备创建期能力前提（Java 端职责）**：
   - 游戏 UI `VkDevice` 必须在**创建期**（`VulkanFeatureSets`）启用以下两项设备扩展：
     - `VK_KHR_external_memory_win32`
     - `VK_KHR_external_semaphore_win32`
   - 不在游戏 UI 设备上启用硬件 RT 扩展；硬件 RT（`VK_KHR_acceleration_structure`、`VK_KHR_ray_query`、`VK_KHR_deferred_host_operations`、`bufferDeviceAddress`）由 Native 独立 RT 设备独占启用。
   - Java 端必须运行时核实后端为 Vulkan 且上述扩展已在逻辑设备上实际启用（仅函数指针非空不足以替代启用确认）。
3. **禁止事项**：
   - **严禁**对 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT` 调用 `vkGetMemoryWin32HandlePropertiesKHR`（违反 Vulkan **VUID-00666**）。
   - **严禁**以 `memoryTypeIndex = 0` 兜底导入。
   - **严禁**导入图像时使用 `initialLayout = VK_IMAGE_LAYOUT_GENERAL`（违反 **VUID-00993**，必须为 `VK_IMAGE_LAYOUT_UNDEFINED`）。
   - **严禁**世界颜色/深度经由 CPU staging 回读再上传。
   - **严禁**在正常帧热路径使用 `vkQueueWaitIdle` / `vkDeviceWaitIdle` 替代显式同步。
   - **严禁** Native 在任意回调中擅自向游戏正在并发使用的 `VkQueue` 裸插提交；UI 端对 `ready` / `released` 信号量的等待与发信号必须接入游戏渲染流程的合法命令提交边界。
   - **严禁**初始化或运行失败时静默切回原版世界渲染。

---

## 2. 物理设备身份与能力握手

### 2.1 物理设备身份结构（`PhysicalDeviceIdentity`）

由 Java 端在游戏 UI 设备初始化完成后查询（或由 Native 辅助函数直接从游戏 `VkInstance` + `VkPhysicalDevice` 查询）并传入：

```c
typedef struct PtPhysicalDeviceIdentity {
    uint32_t api_version;         // 物理设备 apiVersion
    uint32_t driver_version;      // 物理设备 driverVersion
    uint32_t vendor_id;           // 物理设备 vendorID
    uint32_t device_id;           // 物理设备 deviceID
    uint8_t  device_uuid[16];     // VkPhysicalDeviceIDProperties::deviceUUID
    uint8_t  driver_uuid[16];     // VkPhysicalDeviceIDProperties::driverUUID
    uint8_t  device_luid[8];      // VkPhysicalDeviceIDProperties::deviceLUID
    uint32_t device_luid_valid;   // VkPhysicalDeviceIDProperties::deviceLUIDValid (0/1)
    uint32_t reserved;
} PtPhysicalDeviceIdentity;
```

**匹配规则**：
1. 若 `device_luid_valid == 1`，候选物理设备必须同时满足 `deviceLUIDValid == VK_TRUE` 且 `memcmp(deviceLUID, ..., 8) == 0`；
2. 无论 LUID 是否有效，均强制校验 `memcmp(deviceUUID, ..., 16) == 0` 与 `memcmp(driverUUID, ..., 16) == 0`；
3. 若找不到同时满足物理身份 + 硬件 RT + Win32 外部内存/信号量能力的物理设备，初始化返回 `PT_ERR_DEVICE_NOT_MATCHED` 或 `PT_ERR_CAPABILITY_MISSING`，禁止退回任意其他 GPU。

### 2.2 共享格式与外部能力双端校验

在创建任何共享输出 Slot 之前，RT 端与 UI 端各自调用：
1. `vkGetPhysicalDeviceImageFormatProperties2`（挂接 `VkPhysicalDeviceExternalImageFormatInfo{ handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT }` 与 `VkExternalImageFormatProperties`）：
   - RT 端必须具备 `VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT`；
   - UI 端必须具备 `VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT`；
   - 双端 `compatibleHandleTypes` 均必须包含 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT`。
2. `vkGetPhysicalDeviceExternalSemaphoreProperties`（`handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT`）：
   - 双端均必须同时具备 `VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT` 与 `VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT`。

---

## 3. 共享输出图像与外部内存规范

### 3.1 图像创建参数（双端必须完全一致）

为满足 Vulkan `OPAQUE_WIN32` 对 `OPTIMAL` 图像底层内存布局（含压缩元数据）一致性的要求，RT 导出端与 UI 导入端**必须**使用完全一致的 `VkImageCreateInfo` 参数：

| 字段 | 规范值 | 说明 |
|---|---|---|
| `pNext` | `VkExternalMemoryImageCreateInfo` | `handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT` |
| `flags` | `0` | 双端一致 |
| `imageType` | `VK_IMAGE_TYPE_2D` | 2D 呈现目标 |
| `format` | 默认 `VK_FORMAT_R8G8B8A8_UNORM`（可协商 `VK_FORMAT_B8G8R8A8_UNORM`） | 首选 `R8G8B8A8_UNORM`，需双端均支持 `STORAGE_BIT \| SAMPLED_BIT \| TRANSFER_SRC_BIT` |
| `extent` | `{ width, height, 1 }` | `1 <= width, height <= 8192` |
| `mipLevels` / `arrayLayers` | `1` / `1` | 单层无 mip |
| `samples` | `VK_SAMPLE_COUNT_1_BIT` | 非 MSAA |
| `tiling` | `VK_IMAGE_TILING_OPTIMAL` | 最优硬件布局 |
| `usage` | `VK_IMAGE_USAGE_STORAGE_BIT \| VK_IMAGE_USAGE_SAMPLED_BIT \| VK_IMAGE_USAGE_TRANSFER_SRC_BIT` | 覆盖 RT 写入、UI 采样合成或 Blit，**双端必须一致** |
| `sharingMode` | `VK_SHARING_MODE_EXCLUSIVE` | 配合 `VK_QUEUE_FAMILY_EXTERNAL` 所有权转移 |
| `initialLayout` | `VK_IMAGE_LAYOUT_UNDEFINED` | **严禁使用 `GENERAL`** |

### 3.2 Dedicated Allocation 与内存类型选择

1. **Dedicated Allocation**：
   - 导出端调用 `vkGetImageMemoryRequirements2` 查询 `VkMemoryDedicatedRequirements`。
   - 共享输出图像一律采用 Dedicated Allocation：导出端在 `VkMemoryAllocateInfo::pNext` 链入 `VkExportMemoryAllocateInfo{ OPAQUE_WIN32_BIT }` + `VkMemoryDedicatedAllocateInfo{ image = rtImage }`；导入端链入 `VkImportMemoryWin32HandleInfoKHR{ OPAQUE_WIN32_BIT, handle }` + `VkMemoryDedicatedAllocateInfo{ image = uiImage }`。
2. **内存类型校验（零非法查询、零硬编码兜底）**：
   - 导出端从 `rtMemReq.memoryTypeBits` 中选取带 `VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT` 的内存类型 `exportedMemoryTypeIndex`，记录 `allocationSize = rtMemReq.size`。
   - 导入端校验：
     - `uiMemReq.size <= exported.allocationSize`
     - `(uiMemReq.memoryTypeBits & (1u << exported.memoryTypeIndex)) != 0`
     - 若任一条件不满足，返回 `PT_ERR_MEMORY_INCOMPATIBLE`，**绝不回退到 `memoryTypeIndex = 0`**。
3. **Win32 HANDLE 所有权规则**：
   - 按照 Vulkan 规范，导入 `VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT` 内存或 `VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT` 信号量**不会**向 Vulkan 转移 Win32 `HANDLE` 的关闭权。
   - **约定**：所有通过 `PtSlotExportInfo` 暴露给导入端的 `image_handle`、`ready_semaphore_handle`、`released_semaphore_handle` 均由 **Native `PresentSwapchain` 统一持有并在对应 Epoch 安全销毁时调用 `CloseHandle`**；导入端在完成 `vkAllocateMemory` / `vkImportSemaphoreWin32HandleKHR` 后**不得**自行 `CloseHandle`（避免跨端双重关闭），也**不得**在 Epoch 退休后继续使用该句柄。

---

## 4. `ready` / `released` 双向 Slot 状态机与同步协议

### 4.1 Slot 结构与缓冲数

- 默认 `slot_count = 2`（允许 `2` 或 `3`；在 RTX 3050 4 GB 上默认 `2`，1080p RGBA8 共享显存占用约 16 MiB）。
- 每个 Slot 归属于一个单调递增的 `uint64_t epoch`，并包含：
  - 1 张导出共享 `VkImage` + `VkDeviceMemory` + `VkImageView`
  - `ready_semaphore`（Win32 外部 Binary Semaphore）：RT → UI 方向（RT 渲染完成并释放所有权后 signal；UI 消费前 wait）
  - `released_semaphore`（Win32 外部 Binary Semaphore）：UI → RT 方向（UI 读完并释放所有权后 signal；RT 复用该 Slot 前 wait）
  - `rt_submit_fence`（RT 侧本地 `VkFence`）：证明 RT 侧上次提交的命令缓冲与 GPU 工作已完成，用于安全重录命令缓冲与延迟回收。

### 4.2 状态转移图

```text
                ┌────────────────────────────────────────────────────┐
                │                                                    │
                ▼                                                    │
         [FREE_INITIAL] ──(RT acquire: 无 released wait)──► [RT_RECORDING]
                                                                     │
                                              RT submit (signal ready, rtFence)
                                                                     │
                                                                     ▼
                                                             [RT_IN_FLIGHT]
                                                                     │
                                                   UI acquire (获取最新已提交 slot)
                                                                     │
                                                                     ▼
                                                             [UI_ACQUIRED]
                                                                     │
                                              UI submit (wait ready, signal released)
                                                                     │
                                                                     ▼
                                                          [UI_RELEASED_PENDING]
                                                                     │
                ┌───(RT acquire: 限时等 rtFence, submit 时 GPU-wait released)───┘
                │
                ▼
         [RT_RECORDING]  ───(任一状态遇 Resize/Shutdown)───► [RETIRED] ──(双端完成证明)──► Destroy
```

### 4.3 跨设备布局与外部队列所有权转移（QFOT）

双端统一以 **`VK_IMAGE_LAYOUT_GENERAL`** 作为跨设备交接布局，避免双端 `oldLayout/newLayout` 不一致引发 VUID 错误，同时支持 UI 端直接采样或 `vkCmdBlitImage`：

1. **RT 首帧（`FREE_INITIAL` → `RT_IN_FLIGHT`）**：
   - Barrier 1（RT 内部）：`UNDEFINED -> GENERAL`，`srcStage = TOP_OF_PIPE`, `srcAccess = 0`, `dstStage = COMPUTE_SHADER`, `dstAccess = SHADER_WRITE`, `src/dstQueueFamily = IGNORED`。
   - 执行 RT 渲染写入 `slot.image`。
   - Barrier 2（RT → EXTERNAL 释放）：`GENERAL -> GENERAL`，`srcStage = COMPUTE_SHADER`, `srcAccess = SHADER_WRITE`, `dstStage = BOTTOM_OF_PIPE`, `dstAccess = 0`, `srcQueueFamily = rtQueueFamily`, `dstQueueFamily = VK_QUEUE_FAMILY_EXTERNAL`。
   - `vkQueueSubmit`：无 wait semaphore，**signal `ready_semaphore`**，附带 `rt_submit_fence`。
2. **UI 消费帧（`RT_IN_FLIGHT` → `UI_ACQUIRED` → `UI_RELEASED_PENDING`）**：
   - 在 UI 端合法命令缓冲中：
     - Barrier 1（EXTERNAL → UI 获取）：`GENERAL -> GENERAL`，`srcStage = TOP_OF_PIPE`, `srcAccess = 0`, `dstStage = FRAGMENT_SHADER | TRANSFER`, `dstAccess = SHADER_READ | TRANSFER_READ`, `srcQueueFamily = VK_QUEUE_FAMILY_EXTERNAL`, `dstQueueFamily = uiQueueFamily`。
     - 执行世界图像合成（采样全屏四边形或 `vkCmdBlitImage` 到渲染目标），随后原版二维 UI/HUD 在该目标之上正常绘制。
     - Barrier 2（UI → EXTERNAL 释放）：`GENERAL -> GENERAL`，`srcStage = FRAGMENT_SHADER | TRANSFER`, `srcAccess = SHADER_READ | TRANSFER_READ`, `dstStage = BOTTOM_OF_PIPE`, `dstAccess = 0`, `srcQueueFamily = uiQueueFamily`, `dstQueueFamily = VK_QUEUE_FAMILY_EXTERNAL`。
   - UI 端 `vkQueueSubmit`：
     - **wait `ready_semaphore`**（`waitDstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT`）
     - **signal `released_semaphore`**
     - 保留游戏自身原有 swapchain acquire/present 信号量；不得引入 RT 等待 UI Present、UI 等待 RT 下一帧的等待环。
3. **RT 复用帧（`UI_RELEASED_PENDING` → `RT_IN_FLIGHT`）**：
   - CPU 限时等待 `rt_submit_fence`（超时返回 `PT_ERR_GPU_TIMEOUT`）以确保本 Slot 的命令缓冲可安全重置。
   - Barrier 1（EXTERNAL → RT 获取）：`GENERAL -> GENERAL`，`srcStage = TOP_OF_PIPE`, `srcAccess = 0`, `dstStage = COMPUTE_SHADER`, `dstAccess = SHADER_WRITE`, `srcQueueFamily = VK_QUEUE_FAMILY_EXTERNAL`, `dstQueueFamily = rtQueueFamily`。
   - 执行 RT 渲染写入。
   - Barrier 2（RT → EXTERNAL 释放）：同首帧 Barrier 2。
   - `vkQueueSubmit`：**wait `released_semaphore`**（`waitDstStageMask = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT`），**signal `ready_semaphore`**，附带 `rt_submit_fence`。

### 4.4 无等待环证明与背压行为

- **单向依赖环检查**：
  - 同一帧 $k$ 的数据流严格单向：$\text{RT}(k) \xrightarrow{\text{ready}} \text{UI}(k) \xrightarrow{\text{released}} \text{RT}(k + N)$（$N \ge 2$）。
  - UI 提交帧 $k$ 绝不依赖 $\text{RT}(k+1)$；RT 提交帧 $k+1$（使用另一空闲 Slot）绝不依赖 $\text{UI}(k)$ 完成。
- **RT 无可用 Slot 时的显式背压**：
  - 若全部 $N$ 个 Slot 均处于 `RT_IN_FLIGHT` 或 `UI_ACQUIRED`（即 UI 尚未消费或尚未归还任何 Slot），`ptPresentAcquireRtSlot` 返回 `PT_ERR_NO_FREE_SLOT`（非致命状态码），由调度层决定等待 UI 推进或记录背压计数，**绝不强行覆盖在途 Slot**。
- **UI 无新完成帧时的行为**：
  - 若尚无处于 `RT_IN_FLIGHT` 的新 Slot，`ptPresentAcquireUiSlot` 返回 `PT_ERR_NO_READY_FRAME`；初始化阶段 UI 显示初始化界面，**严禁退回原版世界渲染**。

---

## 5. Epoch 重建、延迟回收与超时诊断

### 5.1 窗口缩放 / 交换链重建（Epoch 切换）

1. 当窗口分辨率或输出格式变更时，调用 `ptPresentResize(width, height, format)`：
   - Native 递增 `epoch = current_epoch + 1`，分配新 Epoch 的 $N$ 张共享图像与 $2N$ 个外部信号量。
   - 旧 Epoch 的所有 Slot 立即标记为 `RETIRED`，移入 `retired_epochs_` 队列；**不调用 `vkDeviceWaitIdle`，不立即销毁旧资源**。
2. Java/UI 端检测到 `epoch` 变化后：
   - 立即对新 Epoch 的所有 Slot 执行导入（通过 `ptPresentGetSlotExportInfo`）；
   - 待 UI 端所有引用旧 Epoch 的命令提交在 GPU 完成后，销毁 UI 端旧 Epoch 的 `VkImageView` / `VkImage` / `VkDeviceMemory` / `VkSemaphore`，然后调用 `ptPresentReleaseUiEpoch(oldEpoch)` 通知 Native。
3. Native 在每次 `ptPresentPollReclaim()`（以及正常帧循环内自动调用）中检查 `retired_epochs_`：
   - 当某旧 Epoch 同时满足 **(a) UI 端已调用 `ReleaseUiEpoch(oldEpoch)`** 且 **(b) RT 侧该 Epoch 所有 `rt_submit_fence` 均 `VK_SUCCESS`（已 signaled）** 时，安全销毁全部 RT 侧 Vulkan 对象并关闭 Win32 HANDLE。

### 5.2 限时等待与超时诊断

- 所有 CPU 侧 fence 等待均采用有限超时（默认 `2000 ms`，可通过配置调整，严禁 `UINT64_MAX`）。
- 发生超时（`VK_TIMEOUT`）或设备丢失（`VK_ERROR_DEVICE_LOST`）时：
  - 返回 `PT_ERR_GPU_TIMEOUT` / `PT_ERR_DEVICE_LOST`；
  - 将呈现会话状态置为 `PT_SESSION_FAULTED`（后续渲染调用直接拒绝，防止继续提交损坏状态）；
  - 冻结并输出结构化诊断信息 `PtPresentDiagnostics`（含当前 `epoch`、各 Slot 状态、各 Slot `frame_sequence`、最近 `VkResult`、VRAM 使用量/预算、Validation Layer 状态、最后错误信息），供 Java UI 显示错误并归档日志。
- **边界说明**（遵循 `实施方案.md §5.8`）：超时等待仅针对 `vkWaitForFences` 等可等待对象；若显卡驱动在内核态挂死导致某次 Vulkan API 调用本身永不返回，则依赖外部线程栈抓取与驱动崩溃转储分析，不承诺靠 `finally` 自动恢复。

---

## 6. 稳定 C ABI 与 JNI 接口定义

### 6.1 错误码约定（`PtStatus`）

| 枚举名 | 数值 | 语义 | 是否致命 |
|---|---:|---|---|
| `PT_OK` | `0` | 成功 | 否 |
| `PT_ERR_NO_FREE_SLOT` | `1` | 无空闲 RT Slot（背压，需等待 UI 归还） | 否 |
| `PT_ERR_NO_READY_FRAME` | `2` | 尚无已提交可供 UI 消费的世界帧 | 否 |
| `PT_ERR_EPOCH_STALE` | `3` | 传入的 epoch 已过期（需切换到新 epoch） | 否（触发重建同步） |
| `PT_ERR_INVALID_ARG` | `-1` | 非法参数 / 空指针 / 越界分辨率 | 是 |
| `PT_ERR_NOT_INITIALIZED` | `-2` | 设备或呈现会话未初始化 | 是 |
| `PT_ERR_DEVICE_NOT_MATCHED` | `-3` | 找不到与 UI 设备同物理 GPU 的 RT 设备 | 是 |
| `PT_ERR_CAPABILITY_MISSING` | `-4` | 缺少 RT / 外部内存 / 外部信号量 / 格式能力 | 是 |
| `PT_ERR_MEMORY_INCOMPATIBLE` | `-5` | 导入端内存需求与导出分配信息不兼容 | 是 |
| `PT_ERR_VULKAN_FAILED` | `-6` | Vulkan API 返回非 `VK_SUCCESS` 错误 | 是 |
| `PT_ERR_GPU_TIMEOUT` | `-7` | GPU fence 限时等待超时 | 是（进入 FAULTED） |
| `PT_ERR_DEVICE_LOST` | `-8` | `VK_ERROR_DEVICE_LOST` | 是（进入 FAULTED） |
| `PT_ERR_SESSION_FAULTED` | `-9` | 会话已处于故障态，拒绝继续提交 | 是 |
| `PT_ERR_INVALID_STATE` | `-10` | Slot 状态机非法转换（例如重复释放或未 acquire 就 submit） | 是 |

### 6.2 导出数据结构（C ABI POD）

```c
typedef struct PtSlotExportInfo {
    uint64_t epoch;                    // 所属重建代次
    uint32_t slot_index;               // [0, slot_count)
    uint32_t width;
    uint32_t height;
    uint32_t vk_format;                // VkFormat 数值（如 VK_FORMAT_R8G8B8A8_UNORM = 37）
    uint32_t vk_usage;                 // VkImageUsageFlags（双端一致）
    uint32_t vk_tiling;                // VK_IMAGE_TILING_OPTIMAL = 0
    uint32_t memory_type_index;        // 导出端已选内存类型索引（导入端校验后复用）
    uint64_t allocation_size;          // 导出端 VkMemoryRequirements::size
    uint32_t dedicated_allocation;     // 1 = 必须使用 VkMemoryDedicatedAllocateInfo
    uint32_t reserved;
    uint64_t image_handle;             // Win32 HANDLE (OPAQUE_WIN32)，由 Native 负责 CloseHandle
    uint64_t ready_semaphore_handle;   // Win32 HANDLE (OPAQUE_WIN32)，由 Native 负责 CloseHandle
    uint64_t released_semaphore_handle;// Win32 HANDLE (OPAQUE_WIN32)，由 Native 负责 CloseHandle
} PtSlotExportInfo;

typedef struct PtPresentedFrameInfo {
    uint64_t epoch;
    uint64_t frame_sequence;           // 单调递增世界帧号
    uint32_t slot_index;
    uint32_t width;
    uint32_t height;
} PtPresentedFrameInfo;

typedef struct PtPresentDiagnostics {
    uint64_t current_epoch;
    uint64_t retired_epoch_count;
    uint64_t submitted_frames;
    uint64_t consumed_frames;
    int32_t  session_state;            // 0=UNINIT, 1=READY, 2=FAULTED
    int32_t  last_vk_result;
    uint32_t validation_layer_active;  // 1=已启用 VK_LAYER_KHRONOS_validation, 0=未启用/不可用
    uint32_t slot_count;
    uint32_t slot_states[4];           // 每个 slot 当前状态枚举
    uint64_t vram_usage_bytes;         // VK_EXT_memory_budget 当前用量（0 表示驱动未提供）
    uint64_t vram_budget_bytes;        // VK_EXT_memory_budget 当前预算
    char     last_error[256];          // UTF-8 诊断描述
} PtPresentDiagnostics;
```

### 6.3 C ABI 导出函数（`native/present/`）

```c
// ---- 1. 设备查询与会话生命周期 ----

// 辅助函数：直接从游戏 UI 侧 VkInstance + VkPhysicalDevice 读取物理设备身份与外部能力
// 供 Java 侧免手写复杂结构体查询；不创建任何 Vulkan 对象。
int32_t ptPresentQueryPhysicalDeviceIdentity(
    uint64_t vk_instance,
    uint64_t vk_physical_device,
    PtPhysicalDeviceIdentity* out_identity);

// 初始化独立 RT 设备与呈现输出池（严格匹配 target_identity 对应的物理 GPU）
// slot_count: 2 或 3；vk_format: 0 表示自动协商首选格式（R8G8B8A8_UNORM）
// enable_validation: 1 请求启用校验层（若环境不可用会在诊断信息中如实标记）
int32_t ptPresentInit(
    const PtPhysicalDeviceIdentity* target_identity,
    uint32_t width,
    uint32_t height,
    uint32_t vk_format,
    uint32_t slot_count,
    uint32_t fence_timeout_ms,
    uint32_t enable_validation);

// 窗口缩放或交换链重建：创建新 epoch 输出 slot，旧 epoch 转入延迟回收
int32_t ptPresentResize(
    uint32_t width,
    uint32_t height,
    uint32_t vk_format,
    uint64_t* out_new_epoch);

// 查询指定 epoch 与 slot 的导出元数据（仅在初始化和每次 epoch 变化时调用）
int32_t ptPresentGetSlotExportInfo(
    uint64_t epoch,
    uint32_t slot_index,
    PtSlotExportInfo* out_info);

// ---- 2. 逐帧同步接口（零回读、零队列阻塞） ----

// RT 侧触发一帧诊断/正式光追渲染并提交到空闲 slot（内部完成 acquire/render/release/signal ready）
// （后续 P2+ 将由正式帧提交入口替代诊断相机参数）
int32_t ptPresentSubmitDiagnosticFrame(
    uint64_t frame_sequence,
    uint64_t* out_epoch,
    uint32_t* out_slot_index);

// UI 侧认领最新已就绪的世界帧（将 slot 状态由 RT_IN_FLIGHT -> UI_ACQUIRED）
// 若无新帧返回 PT_ERR_NO_READY_FRAME；不阻塞等待 GPU。
int32_t ptPresentAcquireUiFrame(PtPresentedFrameInfo* out_frame);

// UI 侧在向游戏队列提交了 [wait ready -> 读取合成 -> signal released] 之后调用，
// 将 slot 状态推进至 UI_RELEASED_PENDING，供 RT 后续帧通过 GPU wait released 复用。
int32_t ptPresentMarkUiSubmitted(uint64_t epoch, uint32_t slot_index);

// ---- 3. Epoch 延迟回收、诊断与关闭 ----

// UI 侧确认已等待旧 epoch GPU 读完并销毁其导入对象后通知 Native 允许释放旧 epoch
int32_t ptPresentReleaseUiEpoch(uint64_t old_epoch);

// 轮询回收已满足双端完成条件的旧 epoch 资源（返回本次回收数量 >= 0）
int32_t ptPresentPollReclaim(void);

// 读取结构化诊断快照
int32_t ptPresentGetDiagnostics(PtPresentDiagnostics* out_diag);

// 安全关闭：限时等待所有在途 RT fence，销毁所有 epoch 与 RT 设备
int32_t ptPresentShutdown(void);
```

### 6.4 UI 侧辅助导入接口（可选复用，同属 `native/present/`）

为减少 Java/LWJGL 侧重复编写易错的 `VkMemoryDedicatedAllocateInfo` 与 QFOT barrier 样板代码，Native 同时提供**无副作用、不私自提交队列**的 UI 端导入与录制辅助函数（仅在 Java 侧传入合法 `VkDevice` / `VkCommandBuffer` 时执行）：

```c
// 在 UI VkDevice 上按规范导入一个 epoch 的全部 slot（校验 UUID/LUID、格式能力、memoryTypeBits、dedicated）
int32_t ptUiImporterAttachEpoch(
    uint64_t ui_instance,
    uint64_t ui_physical_device,
    uint64_t ui_device,
    uint32_t ui_queue_family,
    uint64_t epoch,
    uint32_t slot_count,
    const PtSlotExportInfo* slots);

// 查询 UI 侧已导入的 VkImage / VkImageView / readySemaphore / releasedSemaphore 句柄，
// 供 Java 侧直接挂入 renderpearl 的命令录制与 VkSubmitInfo
int32_t ptUiImporterGetHandles(
    uint64_t epoch,
    uint32_t slot_index,
    uint64_t* out_vk_image,
    uint64_t* out_vk_image_view,
    uint64_t* out_ready_semaphore,
    uint64_t* out_released_semaphore);

// 录制标准 EXTERNAL -> uiQueueFamily acquire barrier 到调用方提供的 command buffer
int32_t ptUiImporterCmdAcquire(
    uint64_t ui_cmd_buffer,
    uint64_t epoch,
    uint32_t slot_index);

// 录制标准 uiQueueFamily -> EXTERNAL release barrier 到调用方提供的 command buffer
int32_t ptUiImporterCmdRelease(
    uint64_t ui_cmd_buffer,
    uint64_t epoch,
    uint32_t slot_index);

// 销毁 UI 侧已确认 GPU 空闲的旧 epoch 导入对象（随后自动/配合调用 ptPresentReleaseUiEpoch）
int32_t ptUiImporterDestroyEpoch(uint64_t epoch);
```

### 6.5 Java JNI 类映射提案（`com.minecraftpathtracer.bridge.PresentBridge`）

供 Java 会话对齐并创建对应类（替代旧 `ComposeBridge`，不带阶段号）：

```java
package com.minecraftpathtracer.bridge;

import java.nio.ByteBuffer;

public final class PresentBridge {
    // 1. 查询游戏物理设备身份（写入直接 ByteBuffer，布局对应 PtPhysicalDeviceIdentity）
    public static native int nativeQueryPhysicalDeviceIdentity(
            long vkInstance, long vkPhysicalDevice, ByteBuffer outIdentity);

    // 2. 初始化独立 RT 设备与共享输出槽
    public static native int nativeInit(
            ByteBuffer targetIdentity, int width, int height,
            int vkFormat, int slotCount, int fenceTimeoutMs, boolean enableValidation);

    // 3. 缩放 / 交换链重建（outNewEpoch 长度 >= 1）
    public static native int nativeResize(int width, int height, int vkFormat, long[] outNewEpoch);

    // 4. 获取导出槽元数据（写入直接 ByteBuffer，布局对应 PtSlotExportInfo）
    public static native int nativeGetSlotExportInfo(long epoch, int slotIndex, ByteBuffer outSlotInfo);

    // 5. 提交诊断/世界 RT 帧（outEpochAndSlot: [0]=epoch, [1]=slotIndex）
    public static native int nativeSubmitDiagnosticFrame(long frameSequence, long[] outEpochAndSlot);

    // 6. UI 侧认领已就绪帧（outFrameInfo: [0]=epoch, [1]=frameSeq, [2]=slotIndex, [3]=width, [4]=height）
    public static native int nativeAcquireUiFrame(long[] outFrameInfo);

    // 7. UI 侧在合法提交点提交 wait(ready) + signal(released) 后通知状态机
    public static native int nativeMarkUiSubmitted(long epoch, int slotIndex);

    // 8. UI 侧确认旧 epoch GPU 读完并销毁导入对象后归还
    public static native int nativeReleaseUiEpoch(long oldEpoch);

    // 9. 轮询回收旧 epoch 资源
    public static native int nativePollReclaim();

    // 10. 读取诊断信息（outTextBuf 接收 UTF-8 摘要，outCounters 接收关键数值）
    public static native int nativeGetDiagnostics(long[] outCounters, byte[] outErrorUtf8);

    // 11. 安全关闭
    public static native int nativeShutdown();

    // ---- 可选：UI 侧规范导入辅助（免去 Java 侧重复实现外部内存/信号量导入） ----
    public static native int nativeUiAttachEpoch(
            long uiInstance, long uiPhysicalDevice, long uiDevice, int uiQueueFamily,
            long epoch, int slotCount);

    // outHandles: [0]=VkImage, [1]=VkImageView, [2]=readySemaphore, [3]=releasedSemaphore
    public static native int nativeUiGetHandles(long epoch, int slotIndex, long[] outHandles);

    public static native int nativeUiCmdAcquire(long uiCmdBuffer, long epoch, int slotIndex);

    public static native int nativeUiCmdRelease(long uiCmdBuffer, long epoch, int slotIndex);

    public static native int nativeUiDestroyEpoch(long epoch);
}
```

---

## 7. P1 独立离线双设备验证标准

在接入真实游戏前，Native 侧提供独立可执行验证程序（`dual_device_present_test`，位于 `native/test/`，在 `Release` 构建下运行），覆盖以下验证项：

1. **同物理 GPU 双设备创建**：模拟 UI `VkDevice`（仅启用核心 Vulkan 1.3 + `VK_KHR_external_memory_win32` + `VK_KHR_external_semaphore_win32`，**不启用任何 RT 扩展**）与 Native RT `VkDevice`（经 `PtPhysicalDeviceIdentity` 匹配同物理 GPU，启用全部硬件 RT + 外部内存/信号量扩展）。
2. **规范能力校验**：验证双端 `vkGetPhysicalDeviceImageFormatProperties2`、dedicated allocation、内存类型兼容校验、外部信号量能力，**全程零 `vkGetMemoryWin32HandlePropertiesKHR` 调用、零 `memoryTypeIndex = 0` 兜底、零 `initialLayout = GENERAL`**。
3. **硬件 RT 主射线渲染 + 双向外部信号量循环**：RT 设备执行真实硬件 `rayQueryEXT`（构建真实 BLAS/TLAS 三角形几何，重心插值求真实命中点与法线），渲染写入共享输出 Slot → release → signal `ready`；模拟 UI 设备 wait `ready` → acquire → 读取共享图像（仅在离线测试校验点抽样验证像素内容随帧序号变化且逐像素正确，正常热路径不回读）→ release → signal `released`；连续运行多轮（如 120 帧）确认无死锁、无撕裂、无提前复用。
4. **窗口缩放 / Epoch 重建与延迟回收压测**：在运行中多次触发 `Resize`（如 `640x360 -> 1280x720 -> 1920x1080 -> 800x600`），验证旧 Epoch 在未收到 `ReleaseUiEpoch` 前不会被提前销毁，收到且 RT fence 完成后自动全部回收，退出时无资源或句柄泄漏。
5. **故障路径与边界测试**：验证错误 `deviceUUID` 拒绝初始化、越界分辨率拒绝、超时诊断快照正确输出。
6. **Validation Layer 校验**：如实报告 `VK_LAYER_KHRONOS_validation` 是否可用；可用时要求 0 Error；不可用时在输出报告中明确标示为“离线验证（无 Validation Layer）”，待安装 Vulkan SDK 后补跑归档。
