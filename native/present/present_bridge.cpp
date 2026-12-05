// 独立 RT 设备与共享输出槽的 C ABI 与 JNI 导出层（present_bridge.dll）。
// 严格遵循 docs/p1-present-contract.md：
// - 零世界颜色/深度回读；
// - 零热路径 vkQueueWaitIdle / vkDeviceWaitIdle；
// - 绝不私自 submit 游戏 UI 队列；
// - 异常或能力不足立即返回显式错误码，不自动回退。
#define MCPTRACER_PRESENT_BUILD_DLL
#include "present/present_abi.h"

#include "device/rt_device.h"
#include "diagnostics/diagnostics.h"
#include "frame_generated.h"
#include "present/diagnostic_rt_pass.h"
#include "present/shared_output_pool.h"
#include "present/ui_importer.h"
#include "present/world_frame_graph.h"

#include <jni.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using mcptracer::device::RtDevice;
using mcptracer::device::RtDeviceCreateOptions;
using mcptracer::present::DiagnosticRtPass;
using mcptracer::present::RtSlotAcquire;
using mcptracer::present::SharedOutputPool;
using mcptracer::present::UiImporter;
using mcptracer::present::WorldFrameGraph;

struct PresentSession {
    RtDevice rtDevice;
    SharedOutputPool pool;
    DiagnosticRtPass diagPass;
    WorldFrameGraph worldGraph;
    UiImporter uiImporter;
    std::string lastError;
    bool initialized = false;
};

std::mutex gSessionMutex;
std::unique_ptr<PresentSession> gSession;

PresentSession& ensureUiSessionContainer() {
    if (!gSession) {
        gSession = std::make_unique<PresentSession>();
    }
    return *gSession;
}

}  // namespace

// ---------------------------------------------------------------------------
// C ABI 实现
// ---------------------------------------------------------------------------

extern "C" {

PT_PRESENT_API int32_t ptPresentQueryPhysicalDeviceIdentity(
    uint64_t vk_instance,
    uint64_t vk_physical_device,
    PtPhysicalDeviceIdentity* out_identity) {
    if (!vk_instance || !vk_physical_device || !out_identity) {
        return PT_ERR_INVALID_ARG;
    }
    std::string err;
    const bool ok = mcptracer::device::queryPhysicalDeviceIdentity(
        reinterpret_cast<VkInstance>(vk_instance),
        reinterpret_cast<VkPhysicalDevice>(vk_physical_device),
        out_identity,
        &err);
    if (!ok) {
        mcptracer::diagnostics::logError("present", "查询物理设备身份失败: %s", err.c_str());
        return PT_ERR_VULKAN_FAILED;
    }
    return PT_OK;
}

PT_PRESENT_API int32_t ptPresentInit(
    const PtPhysicalDeviceIdentity* target_identity,
    uint32_t width,
    uint32_t height,
    uint32_t vk_format,
    uint32_t slot_count,
    uint32_t fence_timeout_ms,
    uint32_t enable_validation) {
    if (width == 0 || height == 0 ||
        width > mcptracer::present::kMaxOutputDimension ||
        height > mcptracer::present::kMaxOutputDimension ||
        slot_count < 2 || slot_count > PT_MAX_OUTPUT_SLOTS) {
        return PT_ERR_INVALID_ARG;
    }
    std::lock_guard<std::mutex> lock(gSessionMutex);

    if (gSession && gSession->initialized) {
        gSession->worldGraph.shutdown();
        gSession->diagPass.shutdown();
        gSession->pool.shutdown();
        gSession->uiImporter.destroyAll();
        gSession->rtDevice.shutdown();
        gSession->initialized = false;
    }
    PresentSession& s = ensureUiSessionContainer();
    s.lastError.clear();

    RtDeviceCreateOptions opts{};
    opts.appName = "mcptracer-rt-device";
    opts.targetIdentity = target_identity;
    opts.enableValidation = (enable_validation != 0);

    std::string err;
    PtStatus st = s.rtDevice.init(opts, &err);
    if (st != PT_OK) {
        s.lastError = err;
        mcptracer::diagnostics::logError("present", "RT 设备初始化失败 (%d): %s", int(st), err.c_str());
        return st;
    }

    st = s.pool.init(s.rtDevice,
                     width,
                     height,
                     static_cast<VkFormat>(vk_format),
                     slot_count,
                     fence_timeout_ms);
    if (st != PT_OK) {
        s.lastError = s.pool.lastError();
        s.rtDevice.shutdown();
        return st;
    }

    st = s.diagPass.init(s.rtDevice, slot_count, &err);
    if (st != PT_OK) {
        s.lastError = err;
        s.pool.shutdown();
        s.rtDevice.shutdown();
        return st;
    }
    s.pool.setOnEpochDestroyed([&s](uint64_t destroyedEpoch) {
        s.diagPass.releaseEpoch(destroyedEpoch);
    });

    s.initialized = true;
    return PT_OK;
}

PT_PRESENT_API int32_t ptPresentResize(
    uint32_t width,
    uint32_t height,
    uint32_t vk_format,
    uint64_t* out_new_epoch) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    return gSession->pool.resize(width, height, static_cast<VkFormat>(vk_format), out_new_epoch);
}

PT_PRESENT_API int32_t ptPresentGetSlotExportInfo(
    uint64_t epoch,
    uint32_t slot_index,
    PtSlotExportInfo* out_info) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    return gSession->pool.getSlotExportInfo(epoch, slot_index, out_info);
}

PT_PRESENT_API int32_t ptPresentSubmitDiagnosticFrame(
    uint64_t frame_sequence,
    uint64_t* out_epoch,
    uint32_t* out_slot_index) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;

    RtSlotAcquire acq{};
    PtStatus st = gSession->pool.acquireRtSlot(frame_sequence, acq);
    if (st != PT_OK) return st;

    gSession->pool.cmdBarrierBeforeRtWrite(acq);
    st = gSession->diagPass.record(acq, frame_sequence);
    if (st != PT_OK) {
        gSession->pool.abortRtSlot(acq);
        return st;
    }
    gSession->pool.cmdBarrierAfterRtWrite(acq);

    st = gSession->pool.submitRtSlot(acq);
    if (st != PT_OK) return st;

    if (out_epoch) *out_epoch = acq.epoch;
    if (out_slot_index) *out_slot_index = acq.slotIndex;
    return PT_OK;
}

PT_PRESENT_API int32_t ptPresentAcquireUiFrame(PtPresentedFrameInfo* out_frame) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    return gSession->pool.acquireUiFrame(out_frame);
}

PT_PRESENT_API int32_t ptPresentMarkUiSubmitted(uint64_t epoch, uint32_t slot_index) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    return gSession->pool.markUiSubmitted(epoch, slot_index);
}

PT_PRESENT_API int32_t ptPresentReleaseUiEpoch(uint64_t old_epoch) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    return gSession->pool.releaseUiEpoch(old_epoch);
}

PT_PRESENT_API int32_t ptPresentPollReclaim(void) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    return gSession->pool.pollReclaim();
}

PT_PRESENT_API int32_t ptPresentGetDiagnostics(PtPresentDiagnostics* out_diag) {
    if (!out_diag) return PT_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession) {
        std::memset(out_diag, 0, sizeof(*out_diag));
        out_diag->session_state = PT_SESSION_UNINIT;
        return PT_OK;
    }
    gSession->pool.fillDiagnostics(out_diag);
    if (out_diag->last_error[0] == '\0' && !gSession->lastError.empty()) {
        std::snprintf(out_diag->last_error, PT_DIAG_ERROR_CAPACITY, "%s",
                      gSession->lastError.c_str());
    }
    return PT_OK;
}

PT_PRESENT_API int32_t ptPresentShutdown(void) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession) return PT_OK;
    gSession->uiImporter.destroyAll();
    // 先等待并回收 SharedOutputPool 中所有在途命令缓冲的 Fence，再销毁 WorldFrameGraph / DiagnosticRtPass 的管线与描述符池（满足 VUID-00303 / VUID-00765）
    PtStatus st = gSession->pool.shutdown();
    gSession->worldGraph.shutdown();
    gSession->diagPass.shutdown();
    gSession->rtDevice.shutdown();
    gSession->initialized = false;
    gSession.reset();
    return st;
}

// ---- UI 侧规范导入辅助 ----

PT_PRESENT_API int32_t ptUiImporterAttachEpoch(
    uint64_t ui_instance,
    uint64_t ui_physical_device,
    uint64_t ui_device,
    uint32_t ui_queue_family,
    uint64_t epoch,
    uint32_t slot_count,
    const PtSlotExportInfo* slots) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    PresentSession& s = ensureUiSessionContainer();
    const PtPhysicalDeviceIdentity* expectedId =
        s.rtDevice.initialized() ? &s.rtDevice.identity() : nullptr;
    std::string err;
    PtStatus st = s.uiImporter.attachEpoch(
        reinterpret_cast<VkInstance>(ui_instance),
        reinterpret_cast<VkPhysicalDevice>(ui_physical_device),
        reinterpret_cast<VkDevice>(ui_device),
        ui_queue_family,
        expectedId,
        epoch,
        slot_count,
        slots,
        &err);
    if (st != PT_OK) {
        s.lastError = err;
    }
    return st;
}

PT_PRESENT_API int32_t ptUiImporterGetHandles(
    uint64_t epoch,
    uint32_t slot_index,
    uint64_t* out_vk_image,
    uint64_t* out_vk_image_view,
    uint64_t* out_ready_semaphore,
    uint64_t* out_released_semaphore) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession) return PT_ERR_NOT_INITIALIZED;
    VkImage img = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSemaphore ready = VK_NULL_HANDLE;
    VkSemaphore released = VK_NULL_HANDLE;
    PtStatus st = gSession->uiImporter.getHandles(
        epoch, slot_index, &img, &view, &ready, &released);
    if (st != PT_OK) return st;
    if (out_vk_image) *out_vk_image = reinterpret_cast<uint64_t>(img);
    if (out_vk_image_view) *out_vk_image_view = reinterpret_cast<uint64_t>(view);
    if (out_ready_semaphore) *out_ready_semaphore = reinterpret_cast<uint64_t>(ready);
    if (out_released_semaphore) *out_released_semaphore = reinterpret_cast<uint64_t>(released);
    return PT_OK;
}

PT_PRESENT_API int32_t ptUiImporterCmdAcquire(
    uint64_t ui_cmd_buffer,
    uint64_t epoch,
    uint32_t slot_index) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession) return PT_ERR_NOT_INITIALIZED;
    return gSession->uiImporter.cmdAcquire(
        reinterpret_cast<VkCommandBuffer>(ui_cmd_buffer), epoch, slot_index);
}

PT_PRESENT_API int32_t ptUiImporterCmdRelease(
    uint64_t ui_cmd_buffer,
    uint64_t epoch,
    uint32_t slot_index) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession) return PT_ERR_NOT_INITIALIZED;
    return gSession->uiImporter.cmdRelease(
        reinterpret_cast<VkCommandBuffer>(ui_cmd_buffer), epoch, slot_index);
}

PT_PRESENT_API int32_t ptUiImporterDestroyEpoch(uint64_t epoch) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession) return PT_OK;
    return gSession->uiImporter.destroyEpoch(epoch);
}

// ---------------------------------------------------------------------------
// 正式世界场景与统一帧图 C ABI 实现
// ---------------------------------------------------------------------------

namespace {
bool ensureWorldGraphReady(PresentSession& s, uint32_t renderW, uint32_t renderH,
                           uint32_t displayW, uint32_t displayH) {
    if (s.worldGraph.initialized()) return true;
    std::string err;
    if (!s.worldGraph.init(s.rtDevice, renderW, renderH, displayW, displayH, &err)) {
        s.lastError = err;
        mcptracer::diagnostics::logError("present", "WorldFrameGraph 懒初始化失败: %s", err.c_str());
        return false;
    }
    return true;
}
}  // namespace

PT_PRESENT_API int32_t ptSceneSetWorldEpoch(uint64_t world_epoch) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    gSession->worldGraph.setWorldEpoch(world_epoch);
    return PT_OK;
}

PT_PRESENT_API int32_t ptSceneSetResourceEpoch(uint64_t resource_epoch) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    gSession->worldGraph.setResourceEpoch(resource_epoch);
    return PT_OK;
}

PT_PRESENT_API int32_t ptSceneRegisterMaterial(const void* material_record_bytes, uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!material_record_bytes || byte_size < sizeof(mcptracer::MaterialRecord)) return PT_ERR_INVALID_ARG;
    const auto* rec = static_cast<const mcptracer::MaterialRecord*>(material_record_bytes);
    gSession->worldGraph.setMaterial(*rec);
    return PT_OK;
}

PT_PRESENT_API int32_t ptSceneRegisterBlockCube(
    uint32_t blockstate_id,
    const uint32_t* face_materials_6,
    uint32_t occlusion_mask,
    uint32_t model_kind,
    float fluid_height) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!face_materials_6) return PT_ERR_INVALID_ARG;
    gSession->worldGraph.setBlockCube(
        blockstate_id, face_materials_6,
        occlusion_mask, model_kind, fluid_height);
    return PT_OK;
}

PT_PRESENT_API int32_t ptSceneRegisterBlockCustomMesh(
    uint32_t blockstate_id,
    uint32_t occlusion_mask,
    uint32_t triangle_count,
    const void* tri_data,
    uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (triangle_count > 0u && (!tri_data || byte_size < triangle_count * 80u)) {
        return PT_ERR_INVALID_ARG;
    }
    return gSession->worldGraph.setBlockCustomMesh(
               blockstate_id, static_cast<uint8_t>(occlusion_mask & 0x3Fu),
               tri_data, triangle_count)
               ? PT_OK
               : PT_ERR_INVALID_ARG;
}

PT_PRESENT_API int32_t ptSceneSyncEntities(
    uint32_t entity_count,
    const void* entity_data,
    uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (entity_count > 0u && (!entity_data || byte_size < entity_count * 112u)) {
        return PT_ERR_INVALID_ARG;
    }
    return gSession->worldGraph.syncEntities(entity_data, entity_count)
               ? PT_OK
               : PT_ERR_INVALID_ARG;
}

PT_PRESENT_API int32_t ptSceneUploadAtlasSubImage(
    uint32_t tex_id,
    uint32_t dst_x,
    uint32_t dst_y,
    uint32_t sub_w,
    uint32_t sub_h,
    const uint8_t* rgba8_bytes,
    uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!rgba8_bytes || byte_size < sub_w * sub_h * 4u) return PT_ERR_INVALID_ARG;
    const uint32_t dw = gSession->pool.activeWidth();
    const uint32_t dh = gSession->pool.activeHeight();
    if (!ensureWorldGraphReady(*gSession, (dw * 2u + 2u) / 3u, (dh * 2u + 2u) / 3u, dw, dh)) {
        return PT_ERR_VULKAN_FAILED;
    }
    return gSession->worldGraph.setAtlasSubImage(tex_id, dst_x, dst_y, sub_w, sub_h, rgba8_bytes)
               ? PT_OK
               : PT_ERR_INVALID_ARG;
}

PT_PRESENT_API int32_t ptSceneSubmitSectionFullPage(const void* page_bytes, uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!page_bytes || byte_size < sizeof(mcptracer::SectionFullPage)) return PT_ERR_INVALID_ARG;
    const auto* page = static_cast<const mcptracer::SectionFullPage*>(page_bytes);
    return gSession->worldGraph.submitSectionFullPage(*page) ? PT_OK : PT_ERR_INVALID_ARG;
}

PT_PRESENT_API int32_t ptSceneSubmitSectionDeltaPage(const void* page_bytes, uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!page_bytes || byte_size < sizeof(mcptracer::SectionDeltaPage)) return PT_ERR_INVALID_ARG;
    const auto* page = static_cast<const mcptracer::SectionDeltaPage*>(page_bytes);
    return gSession->worldGraph.submitSectionDeltaPage(*page) ? PT_OK : PT_ERR_INVALID_ARG;
}

PT_PRESENT_API int32_t ptSceneSubmitSectionUnloadBatch(const void* batch_bytes, uint32_t byte_size) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!batch_bytes || byte_size < sizeof(mcptracer::SectionUnloadBatch)) return PT_ERR_INVALID_ARG;
    const auto* batch = static_cast<const mcptracer::SectionUnloadBatch*>(batch_bytes);
    return gSession->worldGraph.submitSectionUnloadBatch(*batch) ? PT_OK : PT_ERR_INVALID_ARG;
}

PT_PRESENT_API int32_t ptSceneSubmitSectionDirect(
    int32_t sec_x, int32_t sec_y, int32_t sec_z, uint32_t flags, const uint32_t* blocks_4096) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!blocks_4096) return PT_ERR_INVALID_ARG;
    gSession->worldGraph.submitSectionDirect(sec_x, sec_y, sec_z, flags, blocks_4096);
    return PT_OK;
}

PT_PRESENT_API int32_t ptSceneUpdateBiomeChunk(
    int32_t chunk_x, int32_t chunk_z, const uint32_t* rgb_triplets_48) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!rgb_triplets_48) return PT_ERR_INVALID_ARG;
    gSession->worldGraph.updateBiomeChunk(chunk_x, chunk_z, rgb_triplets_48);
    return PT_OK;
}

PT_PRESENT_API int32_t ptSceneSubmitWorldFrame(
    const void* frame_snapshot_bytes,
    uint32_t byte_size,
    uint32_t max_bounces,
    uint32_t spp,
    float sharpness,
    uint64_t* out_epoch,
    uint32_t* out_slot_index) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!frame_snapshot_bytes || byte_size < sizeof(mcptracer::FrameSnapshot)) return PT_ERR_INVALID_ARG;
    const auto* snap = static_cast<const mcptracer::FrameSnapshot*>(frame_snapshot_bytes);

    const uint32_t dw = (snap->output_width > 0u) ? snap->output_width : gSession->pool.activeWidth();
    const uint32_t dh = (snap->output_height > 0u) ? snap->output_height : gSession->pool.activeHeight();
    const uint32_t rw = (snap->render_width > 0u) ? snap->render_width : dw;
    const uint32_t rh = (snap->render_height > 0u) ? snap->render_height : dh;

    if (!ensureWorldGraphReady(*gSession, rw, rh, dw, dh)) {
        return PT_ERR_VULKAN_FAILED;
    }

    std::string err;
    PtStatus st = gSession->worldGraph.renderAndSubmitWorldFrame(
        gSession->pool, *snap, max_bounces, spp, sharpness, out_epoch, out_slot_index, &err);
    if (st != PT_OK && !err.empty()) {
        gSession->lastError = err;
    }
    return st;
}

PT_PRESENT_API int32_t ptPresentRequestDiagnosticCapture(const char* out_bmp_path) {
    std::lock_guard<std::mutex> lock(gSessionMutex);
    if (!gSession || !gSession->initialized) return PT_ERR_NOT_INITIALIZED;
    if (!out_bmp_path || out_bmp_path[0] == '\0') return PT_ERR_INVALID_ARG;
    gSession->worldGraph.requestDiagnosticCapture(out_bmp_path);
    return PT_OK;
}

// ---------------------------------------------------------------------------
// JNI 导出（com.minecraftpathtracer.bridge.PresentBridge）
// ---------------------------------------------------------------------------

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeQueryPhysicalDeviceIdentity(
    JNIEnv* env, jclass, jlong vkInstance, jlong vkPhysicalDevice, jobject outIdentityBuf) {
    if (!outIdentityBuf) return PT_ERR_INVALID_ARG;
    void* ptr = env->GetDirectBufferAddress(outIdentityBuf);
    jlong cap = env->GetDirectBufferCapacity(outIdentityBuf);
    if (!ptr || cap < static_cast<jlong>(sizeof(PtPhysicalDeviceIdentity))) {
        return PT_ERR_INVALID_ARG;
    }
    return ptPresentQueryPhysicalDeviceIdentity(
        static_cast<uint64_t>(vkInstance),
        static_cast<uint64_t>(vkPhysicalDevice),
        static_cast<PtPhysicalDeviceIdentity*>(ptr));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeInit(
    JNIEnv* env, jclass, jobject targetIdentityBuf, jint width, jint height,
    jint vkFormat, jint slotCount, jint fenceTimeoutMs, jboolean enableValidation) {
    const PtPhysicalDeviceIdentity* idPtr = nullptr;
    if (targetIdentityBuf != nullptr) {
        void* ptr = env->GetDirectBufferAddress(targetIdentityBuf);
        jlong cap = env->GetDirectBufferCapacity(targetIdentityBuf);
        if (!ptr || cap < static_cast<jlong>(sizeof(PtPhysicalDeviceIdentity))) {
            return PT_ERR_INVALID_ARG;
        }
        idPtr = static_cast<const PtPhysicalDeviceIdentity*>(ptr);
    }
    if (width <= 0 || height <= 0 || slotCount <= 0 || fenceTimeoutMs < 0) {
        return PT_ERR_INVALID_ARG;
    }
    return ptPresentInit(idPtr,
                         static_cast<uint32_t>(width),
                         static_cast<uint32_t>(height),
                         static_cast<uint32_t>(vkFormat),
                         static_cast<uint32_t>(slotCount),
                         static_cast<uint32_t>(fenceTimeoutMs),
                         enableValidation ? 1u : 0u);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeResize(
    JNIEnv* env, jclass, jint width, jint height, jint vkFormat, jlongArray outNewEpoch) {
    if (width <= 0 || height <= 0) return PT_ERR_INVALID_ARG;
    uint64_t newEpoch = 0;
    int32_t rc = ptPresentResize(static_cast<uint32_t>(width),
                                 static_cast<uint32_t>(height),
                                 static_cast<uint32_t>(vkFormat),
                                 &newEpoch);
    if (rc == PT_OK && outNewEpoch && env->GetArrayLength(outNewEpoch) >= 1) {
        jlong val = static_cast<jlong>(newEpoch);
        env->SetLongArrayRegion(outNewEpoch, 0, 1, &val);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeGetSlotExportInfo(
    JNIEnv* env, jclass, jlong epoch, jint slotIndex, jobject outSlotInfoBuf) {
    if (!outSlotInfoBuf || slotIndex < 0) return PT_ERR_INVALID_ARG;
    void* ptr = env->GetDirectBufferAddress(outSlotInfoBuf);
    jlong cap = env->GetDirectBufferCapacity(outSlotInfoBuf);
    if (!ptr || cap < static_cast<jlong>(sizeof(PtSlotExportInfo))) {
        return PT_ERR_INVALID_ARG;
    }
    return ptPresentGetSlotExportInfo(static_cast<uint64_t>(epoch),
                                      static_cast<uint32_t>(slotIndex),
                                      static_cast<PtSlotExportInfo*>(ptr));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSubmitDiagnosticFrame(
    JNIEnv* env, jclass, jlong frameSequence, jlongArray outEpochAndSlot) {
    uint64_t epoch = 0;
    uint32_t slotIndex = 0;
    int32_t rc = ptPresentSubmitDiagnosticFrame(
        static_cast<uint64_t>(frameSequence), &epoch, &slotIndex);
    if (rc == PT_OK && outEpochAndSlot && env->GetArrayLength(outEpochAndSlot) >= 2) {
        jlong vals[2] = {static_cast<jlong>(epoch), static_cast<jlong>(slotIndex)};
        env->SetLongArrayRegion(outEpochAndSlot, 0, 2, vals);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeAcquireUiFrame(
    JNIEnv* env, jclass, jlongArray outFrameInfo) {
    if (!outFrameInfo || env->GetArrayLength(outFrameInfo) < 5) return PT_ERR_INVALID_ARG;
    PtPresentedFrameInfo info{};
    int32_t rc = ptPresentAcquireUiFrame(&info);
    if (rc == PT_OK) {
        jlong vals[5] = {
            static_cast<jlong>(info.epoch),
            static_cast<jlong>(info.frame_sequence),
            static_cast<jlong>(info.slot_index),
            static_cast<jlong>(info.width),
            static_cast<jlong>(info.height),
        };
        env->SetLongArrayRegion(outFrameInfo, 0, 5, vals);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeMarkUiSubmitted(
    JNIEnv*, jclass, jlong epoch, jint slotIndex) {
    if (slotIndex < 0) return PT_ERR_INVALID_ARG;
    return ptPresentMarkUiSubmitted(static_cast<uint64_t>(epoch), static_cast<uint32_t>(slotIndex));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeReleaseUiEpoch(
    JNIEnv*, jclass, jlong oldEpoch) {
    return ptPresentReleaseUiEpoch(static_cast<uint64_t>(oldEpoch));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativePollReclaim(JNIEnv*, jclass) {
    return ptPresentPollReclaim();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeGetDiagnostics(
    JNIEnv* env, jclass, jlongArray outCounters, jbyteArray outErrorUtf8) {
    PtPresentDiagnostics d{};
    int32_t rc = ptPresentGetDiagnostics(&d);
    if (rc != PT_OK) return rc;

    if (outCounters && env->GetArrayLength(outCounters) >= 10) {
        jlong vals[10] = {
            static_cast<jlong>(d.current_epoch),
            static_cast<jlong>(d.retired_epoch_count),
            static_cast<jlong>(d.submitted_frames),
            static_cast<jlong>(d.consumed_frames),
            static_cast<jlong>(d.session_state),
            static_cast<jlong>(d.last_vk_result),
            static_cast<jlong>(d.validation_layer_active),
            static_cast<jlong>(d.slot_count),
            static_cast<jlong>(d.vram_usage_bytes),
            static_cast<jlong>(d.vram_budget_bytes),
        };
        env->SetLongArrayRegion(outCounters, 0, 10, vals);
    }
    if (outErrorUtf8) {
        const jsize cap = env->GetArrayLength(outErrorUtf8);
        if (cap > 0) {
            const size_t len = std::strlen(d.last_error);
            const jsize copyLen = static_cast<jsize>(
                len < static_cast<size_t>(cap) ? len : static_cast<size_t>(cap));
            if (copyLen > 0) {
                env->SetByteArrayRegion(
                    outErrorUtf8, 0, copyLen, reinterpret_cast<const jbyte*>(d.last_error));
            }
            if (copyLen < cap) {
                const jbyte zero = 0;
                env->SetByteArrayRegion(outErrorUtf8, copyLen, 1, &zero);
            }
        }
    }
    return PT_OK;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeShutdown(JNIEnv*, jclass) {
    return ptPresentShutdown();
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeUiAttachEpoch(
    JNIEnv*, jclass, jlong uiInstance, jlong uiPhysicalDevice, jlong uiDevice,
    jint uiQueueFamily, jlong epoch, jint slotCount) {
    if (slotCount <= 0 || slotCount > PT_MAX_OUTPUT_SLOTS || uiQueueFamily < 0) {
        return PT_ERR_INVALID_ARG;
    }
    std::vector<PtSlotExportInfo> slots(static_cast<size_t>(slotCount));
    for (int i = 0; i < slotCount; ++i) {
        int32_t rc = ptPresentGetSlotExportInfo(
            static_cast<uint64_t>(epoch), static_cast<uint32_t>(i), &slots[static_cast<size_t>(i)]);
        if (rc != PT_OK) return rc;
    }
    return ptUiImporterAttachEpoch(
        static_cast<uint64_t>(uiInstance),
        static_cast<uint64_t>(uiPhysicalDevice),
        static_cast<uint64_t>(uiDevice),
        static_cast<uint32_t>(uiQueueFamily),
        static_cast<uint64_t>(epoch),
        static_cast<uint32_t>(slotCount),
        slots.data());
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeUiGetHandles(
    JNIEnv* env, jclass, jlong epoch, jint slotIndex, jlongArray outHandles) {
    if (!outHandles || env->GetArrayLength(outHandles) < 4 || slotIndex < 0) {
        return PT_ERR_INVALID_ARG;
    }
    uint64_t h[4] = {};
    int32_t rc = ptUiImporterGetHandles(
        static_cast<uint64_t>(epoch), static_cast<uint32_t>(slotIndex),
        &h[0], &h[1], &h[2], &h[3]);
    if (rc == PT_OK) {
        jlong vals[4] = {
            static_cast<jlong>(h[0]), static_cast<jlong>(h[1]),
            static_cast<jlong>(h[2]), static_cast<jlong>(h[3]),
        };
        env->SetLongArrayRegion(outHandles, 0, 4, vals);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeUiCmdAcquire(
    JNIEnv*, jclass, jlong uiCmdBuffer, jlong epoch, jint slotIndex) {
    if (slotIndex < 0) return PT_ERR_INVALID_ARG;
    return ptUiImporterCmdAcquire(
        static_cast<uint64_t>(uiCmdBuffer),
        static_cast<uint64_t>(epoch),
        static_cast<uint32_t>(slotIndex));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeUiCmdRelease(
    JNIEnv*, jclass, jlong uiCmdBuffer, jlong epoch, jint slotIndex) {
    if (slotIndex < 0) return PT_ERR_INVALID_ARG;
    return ptUiImporterCmdRelease(
        static_cast<uint64_t>(uiCmdBuffer),
        static_cast<uint64_t>(epoch),
        static_cast<uint32_t>(slotIndex));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeUiDestroyEpoch(
    JNIEnv*, jclass, jlong epoch) {
    return ptUiImporterDestroyEpoch(static_cast<uint64_t>(epoch));
}

// ---- 正式世界场景与统一帧图 JNI 导出 ----

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSetWorldEpoch(
    JNIEnv*, jclass, jlong worldEpoch) {
    return ptSceneSetWorldEpoch(static_cast<uint64_t>(worldEpoch));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSetResourceEpoch(
    JNIEnv*, jclass, jlong resourceEpoch) {
    return ptSceneSetResourceEpoch(static_cast<uint64_t>(resourceEpoch));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneRegisterMaterial(
    JNIEnv* env, jclass, jobject materialBuf) {
    if (!materialBuf) return PT_ERR_INVALID_ARG;
    void* p = env->GetDirectBufferAddress(materialBuf);
    jlong cap = env->GetDirectBufferCapacity(materialBuf);
    if (!p || cap <= 0) return PT_ERR_INVALID_ARG;
    return ptSceneRegisterMaterial(p, static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneRegisterBlockCube(
    JNIEnv* env, jclass, jint blockstateId, jintArray faceMats6,
    jint occlusionMask, jint modelKind, jfloat fluidHeight) {
    if (!faceMats6 || env->GetArrayLength(faceMats6) < 6) return PT_ERR_INVALID_ARG;
    jint mats[6] = {};
    env->GetIntArrayRegion(faceMats6, 0, 6, mats);
    uint32_t uMats[6];
    for (int i = 0; i < 6; ++i) uMats[i] = static_cast<uint32_t>(mats[i]);
    return ptSceneRegisterBlockCube(
        static_cast<uint32_t>(blockstateId), uMats,
        static_cast<uint32_t>(occlusionMask), static_cast<uint32_t>(modelKind), fluidHeight);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneRegisterBlockCustomMesh(
    JNIEnv* env, jclass, jint blockstateId, jint occlusionMask, jint triCount, jobject triBuf) {
    if (blockstateId <= 0 || triCount < 0) return PT_ERR_INVALID_ARG;
    void* p = triBuf ? env->GetDirectBufferAddress(triBuf) : nullptr;
    jlong cap = triBuf ? env->GetDirectBufferCapacity(triBuf) : 0;
    if (triCount > 0 && (!p || cap < static_cast<jlong>(triCount) * 80)) {
        return PT_ERR_INVALID_ARG;
    }
    return ptSceneRegisterBlockCustomMesh(
        static_cast<uint32_t>(blockstateId),
        static_cast<uint32_t>(occlusionMask),
        static_cast<uint32_t>(triCount),
        p, static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSyncEntities(
    JNIEnv* env, jclass, jint entityCount, jobject entityBuf) {
    if (entityCount < 0) return PT_ERR_INVALID_ARG;
    void* p = entityBuf ? env->GetDirectBufferAddress(entityBuf) : nullptr;
    jlong cap = entityBuf ? env->GetDirectBufferCapacity(entityBuf) : 0;
    if (entityCount > 0 && (!p || cap < static_cast<jlong>(entityCount) * 112)) {
        return PT_ERR_INVALID_ARG;
    }
    return ptSceneSyncEntities(
        static_cast<uint32_t>(entityCount), p, static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSubmitSectionFullPage(
    JNIEnv* env, jclass, jobject pageBuf) {
    if (!pageBuf) return PT_ERR_INVALID_ARG;
    void* p = env->GetDirectBufferAddress(pageBuf);
    jlong cap = env->GetDirectBufferCapacity(pageBuf);
    if (!p || cap <= 0) return PT_ERR_INVALID_ARG;
    return ptSceneSubmitSectionFullPage(p, static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSubmitSectionDeltaPage(
    JNIEnv* env, jclass, jobject pageBuf) {
    if (!pageBuf) return PT_ERR_INVALID_ARG;
    void* p = env->GetDirectBufferAddress(pageBuf);
    jlong cap = env->GetDirectBufferCapacity(pageBuf);
    if (!p || cap <= 0) return PT_ERR_INVALID_ARG;
    return ptSceneSubmitSectionDeltaPage(p, static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSubmitSectionUnloadBatch(
    JNIEnv* env, jclass, jobject batchBuf) {
    if (!batchBuf) return PT_ERR_INVALID_ARG;
    void* p = env->GetDirectBufferAddress(batchBuf);
    jlong cap = env->GetDirectBufferCapacity(batchBuf);
    if (!p || cap <= 0) return PT_ERR_INVALID_ARG;
    return ptSceneSubmitSectionUnloadBatch(p, static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSubmitSectionDirect(
    JNIEnv* env, jclass, jint sx, jint sy, jint sz, jint flags, jintArray blocks4096) {
    if (!blocks4096 || env->GetArrayLength(blocks4096) < 4096) return PT_ERR_INVALID_ARG;
    uint32_t tmp[4096];
    env->GetIntArrayRegion(blocks4096, 0, 4096, reinterpret_cast<jint*>(tmp));
    return ptSceneSubmitSectionDirect(sx, sy, sz, static_cast<uint32_t>(flags), tmp);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneUpdateBiomeChunk(
    JNIEnv* env, jclass, jint chunkX, jint chunkZ, jintArray rgbTriplets48) {
    if (!rgbTriplets48 || env->GetArrayLength(rgbTriplets48) < 48) return PT_ERR_INVALID_ARG;
    uint32_t tmp[48];
    env->GetIntArrayRegion(rgbTriplets48, 0, 48, reinterpret_cast<jint*>(tmp));
    return ptSceneUpdateBiomeChunk(chunkX, chunkZ, tmp);
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneSubmitWorldFrame(
    JNIEnv* env, jclass, jobject frameSnapBuf, jint maxBounces, jint spp,
    jfloat sharpness, jlongArray outEpochAndSlot) {
    if (!frameSnapBuf || maxBounces <= 0 || spp <= 0) return PT_ERR_INVALID_ARG;
    void* p = env->GetDirectBufferAddress(frameSnapBuf);
    jlong cap = env->GetDirectBufferCapacity(frameSnapBuf);
    if (!p || cap <= 0) return PT_ERR_INVALID_ARG;
    uint64_t ep = 0;
    uint32_t slot = 0;
    int32_t rc = ptSceneSubmitWorldFrame(
        p, static_cast<uint32_t>(cap),
        static_cast<uint32_t>(maxBounces), static_cast<uint32_t>(spp),
        sharpness, &ep, &slot);
    if (rc == PT_OK && outEpochAndSlot && env->GetArrayLength(outEpochAndSlot) >= 2) {
        jlong vals[2] = {static_cast<jlong>(ep), static_cast<jlong>(slot)};
        env->SetLongArrayRegion(outEpochAndSlot, 0, 2, vals);
    }
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeSceneUploadAtlasSubImage(
    JNIEnv* env, jclass, jint texId, jint dstX, jint dstY, jint subW, jint subH,
    jobject rgba8Buf) {
    if (!rgba8Buf || texId <= 0 || dstX < 0 || dstY < 0 || subW <= 0 || subH <= 0) {
        return PT_ERR_INVALID_ARG;
    }
    void* p = env->GetDirectBufferAddress(rgba8Buf);
    jlong cap = env->GetDirectBufferCapacity(rgba8Buf);
    if (!p || cap <= 0) return PT_ERR_INVALID_ARG;
    return ptSceneUploadAtlasSubImage(
        static_cast<uint32_t>(texId), static_cast<uint32_t>(dstX), static_cast<uint32_t>(dstY),
        static_cast<uint32_t>(subW), static_cast<uint32_t>(subH),
        static_cast<const uint8_t*>(p), static_cast<uint32_t>(cap));
}

JNIEXPORT jint JNICALL
Java_com_minecraftpathtracer_bridge_PresentBridge_nativeRequestDiagnosticCapture(
    JNIEnv* env, jclass, jstring outBmpPath) {
    if (!outBmpPath) return PT_ERR_INVALID_ARG;
    const char* p = env->GetStringUTFChars(outBmpPath, nullptr);
    int32_t rc = ptPresentRequestDiagnosticCapture(p);
    env->ReleaseStringUTFChars(outBmpPath, p);
    return rc;
}

}  // extern "C"
