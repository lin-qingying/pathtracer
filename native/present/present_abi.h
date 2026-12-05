// 跨端共享输出与独立 RT 设备的稳定 C ABI 数据结构与函数声明。
// 所有结构体均为定长 POD，布局与 docs/p1-present-contract.md 严格一致。
// 遵循无阶段号职责命名，不引入任何 Minecraft 或 JVM 特定类型。
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32)
#  if defined(MCPTRACER_PRESENT_BUILD_DLL)
#    define PT_PRESENT_API __declspec(dllexport)
#  elif defined(MCPTRACER_PRESENT_USE_DLL)
#    define PT_PRESENT_API __declspec(dllimport)
#  else
#    define PT_PRESENT_API
#  endif
#else
#  define PT_PRESENT_API
#endif

// ---------------------------------------------------------------------------
// 统一错误码（非负为非致命状态，负值为需要显式上报的错误）
// ---------------------------------------------------------------------------
typedef enum PtStatus {
    PT_OK                       = 0,
    PT_ERR_NO_FREE_SLOT         = 1,   // 无空闲 RT Slot（背压，等待 UI 归还）
    PT_ERR_NO_READY_FRAME       = 2,   // 尚无已提交可供 UI 消费的世界帧
    PT_ERR_EPOCH_STALE          = 3,   // 传入 epoch 已过期，需切换至最新 epoch

    PT_ERR_INVALID_ARG          = -1,  // 非法参数 / 空指针 / 越界分辨率
    PT_ERR_NOT_INITIALIZED      = -2,  // 设备或呈现会话未初始化
    PT_ERR_DEVICE_NOT_MATCHED   = -3,  // 找不到与 UI 设备同物理 GPU 的 RT 设备
    PT_ERR_CAPABILITY_MISSING   = -4,  // 缺少 RT / 外部内存 / 外部信号量 / 格式能力
    PT_ERR_MEMORY_INCOMPATIBLE  = -5,  // 导入端内存需求与导出分配信息不兼容
    PT_ERR_VULKAN_FAILED        = -6,  // Vulkan API 返回非 VK_SUCCESS 错误
    PT_ERR_GPU_TIMEOUT          = -7,  // GPU fence 限时等待超时（会话进入 FAULTED）
    PT_ERR_DEVICE_LOST          = -8,  // VK_ERROR_DEVICE_LOST（会话进入 FAULTED）
    PT_ERR_SESSION_FAULTED      = -9,  // 会话已故障，拒绝继续提交
    PT_ERR_INVALID_STATE        = -10  // Slot 状态机非法转换
} PtStatus;

// 呈现会话运行状态
typedef enum PtSessionState {
    PT_SESSION_UNINIT  = 0,
    PT_SESSION_READY   = 1,
    PT_SESSION_FAULTED = 2
} PtSessionState;

// 单个输出 Slot 的双向同步生命周期状态
typedef enum PtSlotState {
    PT_SLOT_FREE_INITIAL        = 0,  // 初始空闲（尚无待等待的 released 信号）
    PT_SLOT_RT_RECORDING        = 1,  // RT 端已获取，正在录制命令
    PT_SLOT_RT_IN_FLIGHT        = 2,  // RT 端已提交（将 signal ready），待 UI 认领
    PT_SLOT_UI_ACQUIRED         = 3,  // UI 端已认领，待提交 wait(ready)+signal(released)
    PT_SLOT_UI_RELEASED_PENDING = 4,  // UI 端已提交，RT 下一轮复用前必须 wait(released)
    PT_SLOT_RETIRED             = 5   // 所属 epoch 已过期，等待双端 GPU 完成证明后回收
} PtSlotState;

enum {
    PT_MAX_OUTPUT_SLOTS = 4,
    PT_DIAG_ERROR_CAPACITY = 256
};

// 物理设备身份：用于精确校验 RT 设备与游戏 UI 设备位于同一物理 GPU 与兼容驱动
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

// 单个输出 Slot 的规范化导出元数据。
// Win32 HANDLE 所有权规则：所有 OPAQUE_WIN32 句柄均由 Native 持有并在对应 Epoch
// 安全回收时 CloseHandle；导入端仅使用句柄完成导入，不得自行关闭句柄。
typedef struct PtSlotExportInfo {
    uint64_t epoch;                     // 所属重建代次
    uint32_t slot_index;                // [0, slot_count)
    uint32_t width;
    uint32_t height;
    uint32_t vk_format;                 // VkFormat 数值（如 VK_FORMAT_R8G8B8A8_UNORM = 37）
    uint32_t vk_usage;                  // VkImageUsageFlags（双端必须完全一致）
    uint32_t vk_tiling;                 // VK_IMAGE_TILING_OPTIMAL = 0
    uint32_t memory_type_index;         // 导出端已选内存类型索引（导入端校验后复用）
    uint64_t allocation_size;           // 导出端 VkMemoryRequirements::size
    uint32_t dedicated_allocation;      // 1 = 必须使用 VkMemoryDedicatedAllocateInfo
    uint32_t reserved;
    uint64_t image_handle;              // Win32 HANDLE (OPAQUE_WIN32)
    uint64_t ready_semaphore_handle;    // Win32 HANDLE (OPAQUE_WIN32)，RT signal / UI wait
    uint64_t released_semaphore_handle; // Win32 HANDLE (OPAQUE_WIN32)，UI signal / RT wait
} PtSlotExportInfo;

// UI 端认领一帧世界输出后返回的帧描述
typedef struct PtPresentedFrameInfo {
    uint64_t epoch;
    uint64_t frame_sequence;            // 单调递增世界帧号
    uint32_t slot_index;
    uint32_t width;
    uint32_t height;
} PtPresentedFrameInfo;

// 结构化诊断快照（含同步状态、显存预算与校验层状态）
typedef struct PtPresentDiagnostics {
    uint64_t current_epoch;
    uint64_t retired_epoch_count;
    uint64_t submitted_frames;
    uint64_t consumed_frames;
    int32_t  session_state;                    // PtSessionState
    int32_t  last_vk_result;                   // 最近一次异常 VkResult（0 = VK_SUCCESS）
    uint32_t validation_layer_active;          // 1=已启用 VK_LAYER_KHRONOS_validation
    uint32_t slot_count;
    uint32_t slot_states[PT_MAX_OUTPUT_SLOTS]; // 每个 slot 当前 PtSlotState
    uint64_t vram_usage_bytes;                 // VK_EXT_memory_budget 用量（0 表示不可用）
    uint64_t vram_budget_bytes;                // VK_EXT_memory_budget 预算
    char     last_error[PT_DIAG_ERROR_CAPACITY];
} PtPresentDiagnostics;

#ifdef __cplusplus
static_assert(sizeof(PtPhysicalDeviceIdentity) == 64, "PtPhysicalDeviceIdentity layout mismatch");
static_assert(sizeof(PtSlotExportInfo) == 80, "PtSlotExportInfo layout mismatch");
static_assert(sizeof(PtPresentedFrameInfo) == 32, "PtPresentedFrameInfo layout mismatch");
#endif

// ---------------------------------------------------------------------------
// C ABI 导出函数（RT 侧设备与共享输出槽生命周期）
// ---------------------------------------------------------------------------

// 直接从游戏 UI 侧 VkInstance + VkPhysicalDevice 读取物理设备身份；不创建任何 Vulkan 对象。
PT_PRESENT_API int32_t ptPresentQueryPhysicalDeviceIdentity(
    uint64_t vk_instance,
    uint64_t vk_physical_device,
    PtPhysicalDeviceIdentity* out_identity);

// 初始化独立 RT 设备与共享输出槽池（严格匹配 target_identity 对应的物理 GPU）。
// vk_format = 0 表示自动协商首选格式（VK_FORMAT_R8G8B8A8_UNORM）。
PT_PRESENT_API int32_t ptPresentInit(
    const PtPhysicalDeviceIdentity* target_identity,
    uint32_t width,
    uint32_t height,
    uint32_t vk_format,
    uint32_t slot_count,
    uint32_t fence_timeout_ms,
    uint32_t enable_validation);

// 窗口缩放或交换链重建：生成新 epoch 的共享输出槽，旧 epoch 转入延迟回收队列。
PT_PRESENT_API int32_t ptPresentResize(
    uint32_t width,
    uint32_t height,
    uint32_t vk_format,
    uint64_t* out_new_epoch);

// 查询指定 epoch 与 slot 的导出元数据（仅在初始化和每次 epoch 变更时调用）。
PT_PRESENT_API int32_t ptPresentGetSlotExportInfo(
    uint64_t epoch,
    uint32_t slot_index,
    PtSlotExportInfo* out_info);

// 提交一帧硬件 ray-query 诊断渲染至空闲输出槽并 signal ready。
PT_PRESENT_API int32_t ptPresentSubmitDiagnosticFrame(
    uint64_t frame_sequence,
    uint64_t* out_epoch,
    uint32_t* out_slot_index);

// UI 侧认领最新已就绪的世界帧（RT_IN_FLIGHT -> UI_ACQUIRED），不阻塞 GPU。
PT_PRESENT_API int32_t ptPresentAcquireUiFrame(PtPresentedFrameInfo* out_frame);

// UI 侧向合法游戏队列提交 [wait(ready) -> 合成 -> signal(released)] 后推进槽状态。
PT_PRESENT_API int32_t ptPresentMarkUiSubmitted(uint64_t epoch, uint32_t slot_index);

// UI 侧确认旧 epoch 已在 UI 端 GPU 完成并销毁导入对象后归还。
PT_PRESENT_API int32_t ptPresentReleaseUiEpoch(uint64_t old_epoch);

// 轮询回收已满足双端完成条件的旧 epoch 资源；返回本次回收的 epoch 数量（>=0）或负错误码。
PT_PRESENT_API int32_t ptPresentPollReclaim(void);

// 读取结构化诊断快照。
PT_PRESENT_API int32_t ptPresentGetDiagnostics(PtPresentDiagnostics* out_diag);

// 安全关闭：限时等待在途 RT fence，销毁所有 epoch、诊断管线与独立 RT 设备。
PT_PRESENT_API int32_t ptPresentShutdown(void);

// ---------------------------------------------------------------------------
// 可选 UI 侧规范导入辅助（不私自 submit 游戏队列，不调用 vkQueueWaitIdle）
// ---------------------------------------------------------------------------

// 在 UI VkDevice 上按规范校验并导入指定 epoch 的全部共享图像与外部信号量。
PT_PRESENT_API int32_t ptUiImporterAttachEpoch(
    uint64_t ui_instance,
    uint64_t ui_physical_device,
    uint64_t ui_device,
    uint32_t ui_queue_family,
    uint64_t epoch,
    uint32_t slot_count,
    const PtSlotExportInfo* slots);

// 读取 UI 侧导入后的 VkImage / VkImageView / readySemaphore / releasedSemaphore 句柄。
PT_PRESENT_API int32_t ptUiImporterGetHandles(
    uint64_t epoch,
    uint32_t slot_index,
    uint64_t* out_vk_image,
    uint64_t* out_vk_image_view,
    uint64_t* out_ready_semaphore,
    uint64_t* out_released_semaphore);

// 向调用方提供的 UI VkCommandBuffer 录制 EXTERNAL -> uiQueueFamily 所有权获取屏障。
PT_PRESENT_API int32_t ptUiImporterCmdAcquire(
    uint64_t ui_cmd_buffer,
    uint64_t epoch,
    uint32_t slot_index);

// 向调用方提供的 UI VkCommandBuffer 录制 uiQueueFamily -> EXTERNAL 所有权释放屏障。
PT_PRESENT_API int32_t ptUiImporterCmdRelease(
    uint64_t ui_cmd_buffer,
    uint64_t epoch,
    uint32_t slot_index);

// 销毁 UI 侧已确认 GPU 空闲的旧 epoch 导入对象。
PT_PRESENT_API int32_t ptUiImporterDestroyEpoch(uint64_t epoch);

// ---------------------------------------------------------------------------
// 正式世界场景与统一帧图接口（IDL v3 POD，PT + NRD RELAX + FSR 2 -> SharedOutputSlot）
// ---------------------------------------------------------------------------

// 切换世界/维度代次（清空所有旧 section 与延迟回收旧 GPU/AS 资源）。
PT_PRESENT_API int32_t ptSceneSetWorldEpoch(uint64_t world_epoch);

// 切换资源包代次（触发材质/模型重载与全量标脏）。
PT_PRESENT_API int32_t ptSceneSetResourceEpoch(uint64_t resource_epoch);

// 注册或更新一个 u32 材质定义（传入 frame_generated.h 中的 MaterialRecord 字节缓冲）。
PT_PRESENT_API int32_t ptSceneRegisterMaterial(const void* material_record_bytes, uint32_t byte_size);

// 注册或更新一个 u32 方块模型定义（FullCube / Fluid，face_materials 为 6 面 u32 materialId）。
PT_PRESENT_API int32_t ptSceneRegisterBlockCube(
    uint32_t blockstate_id,
    const uint32_t* face_materials_6,
    uint32_t occlusion_mask,
    uint32_t model_kind,
    float fluid_height);

// 注册或更新一个 u32 非立方体精确网格方块模型（楼梯/半砖/花草/火把/栅栏等 BakedQuad 几何）。
// tri_data 按紧致布局每三角形 80 字节：p0(3f), p1(3f), p2(3f), normal(3f), uv0(2f), uv1(2f), uv2(2f), materialId(u32), tintRgba(u32)。
PT_PRESENT_API int32_t ptSceneRegisterBlockCustomMesh(
    uint32_t blockstate_id,
    uint32_t occlusion_mask,
    uint32_t triangle_count,
    const void* tri_data,
    uint32_t byte_size);

// 同步当帧活跃动态实体快照（含当帧与上一帧 3x4 世界变换，用于可复用 BLAS 实例与精确刚体 Motion Vector）。
// entity_data 按紧致布局每实体 112 字节：entityId(u32), modelId(u32), materialOverrideId(u32), flags(u32), currMat(12f), prevMat(12f)。
PT_PRESENT_API int32_t ptSceneSyncEntities(
    uint32_t entity_count,
    const void* entity_data,
    uint32_t byte_size);

// 向 Native 纹理图集写入一块 RGBA8 子纹理并注册 u32 tex_id。
PT_PRESENT_API int32_t ptSceneUploadAtlasSubImage(
    uint32_t tex_id,
    uint32_t dst_x,
    uint32_t dst_y,
    uint32_t sub_w,
    uint32_t sub_h,
    const uint8_t* rgba8_bytes,
    uint32_t byte_size);

// 提交一页 IDL v3 SectionFullPage（4x1024 u32 分页事务，齐页后原子提交）。
PT_PRESENT_API int32_t ptSceneSubmitSectionFullPage(const void* page_bytes, uint32_t byte_size);

// 提交一页 IDL v3 SectionDeltaPage（单/多方块增量修改 + 6 邻接边界脏扩散）。
PT_PRESENT_API int32_t ptSceneSubmitSectionDeltaPage(const void* page_bytes, uint32_t byte_size);

// 提交一批 IDL v3 SectionUnloadBatch（显式卸载 section 并延迟回收 GPU 槽/BLAS）。
PT_PRESENT_API int32_t ptSceneSubmitSectionUnloadBatch(const void* batch_bytes, uint32_t byte_size);

// 零分页开销整块提交单个 16x16x16 section（4096 个 u32 blockstateId，flags bit0=高优玩家编辑）。
PT_PRESENT_API int32_t ptSceneSubmitSectionDirect(
    int32_t sec_x, int32_t sec_y, int32_t sec_z, uint32_t flags, const uint32_t* blocks_4096);

// 更新单个区块（16x16）的 4x4 柱状生物群系色彩表（48 个 u32：按 z=0..3, x=0..3 排列的 [grass, foliage, water] 0xRRGGBB）。
PT_PRESENT_API int32_t ptSceneUpdateBiomeChunk(
    int32_t chunk_x, int32_t chunk_z, const uint32_t* rgb_triplets_48);

// 执行完整正式世界帧（增量 AS -> 多弹射 PT -> 官方 NRD RELAX -> 官方 FSR 2 Vulkan -> ToneMap -> 共享输出槽）。
PT_PRESENT_API int32_t ptSceneSubmitWorldFrame(
    const void* frame_snapshot_bytes,
    uint32_t byte_size,
    uint32_t max_bounces,
    uint32_t spp,
    float sharpness,
    uint64_t* out_epoch,
    uint32_t* out_slot_index);

// 显式诊断截屏（仅在验收/调试显式触发单帧落盘，正常热路径绝不执行回读）。
PT_PRESENT_API int32_t ptPresentRequestDiagnosticCapture(const char* out_bmp_path);

#ifdef __cplusplus
}  // extern "C"
#endif
