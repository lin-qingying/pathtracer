package com.minecraftpathtracer.bridge;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * 独立硬件 RT 设备与跨设备共享输出槽协议的 JNI 绑定（对应 native/present/present_bridge.dll）。
 * 契约依据：docs/p1-present-contract.md。
 *
 * 注意：采用显式懒加载（ensureLoaded），在原版基准会话或 UI 能力专项探查会话中不会加载 Native DLL。
 */
public final class PresentBridge {
    public static final int PT_OK                      = 0;
    public static final int PT_ERR_NO_FREE_SLOT        = 1;
    public static final int PT_ERR_NO_READY_FRAME      = 2;
    public static final int PT_ERR_EPOCH_STALE         = 3;

    public static final int PT_ERR_INVALID_ARG         = -1;
    public static final int PT_ERR_NOT_INITIALIZED     = -2;
    public static final int PT_ERR_DEVICE_NOT_MATCHED  = -3;
    public static final int PT_ERR_CAPABILITY_MISSING  = -4;
    public static final int PT_ERR_MEMORY_INCOMPATIBLE = -5;
    public static final int PT_ERR_VULKAN_FAILED       = -6;
    public static final int PT_ERR_GPU_TIMEOUT         = -7;
    public static final int PT_ERR_DEVICE_LOST         = -8;
    public static final int PT_ERR_SESSION_FAULTED     = -9;
    public static final int PT_ERR_INVALID_STATE       = -10;

    public static final int IDENTITY_BYTES = 64;
    public static final int SLOT_EXPORT_INFO_BYTES = 80;
    public static final int VK_FORMAT_R8G8B8A8_UNORM = 37;

    private static volatile boolean loadAttempted = false;
    private static volatile boolean loaded = false;
    private static volatile String loadError = "";

    private PresentBridge() {}

    /** 按需加载 present_bridge.dll；失败时不抛异常静默崩溃，而是记录错误供会话进入显式故障态。 */
    public static synchronized boolean ensureLoaded() {
        if (loadAttempted) {
            return loaded;
        }
        loadAttempted = true;
        try {
            System.loadLibrary("present_bridge");
            loaded = true;
            loadError = "";
        } catch (Throwable t) {
            loaded = false;
            loadError = t.toString();
        }
        return loaded;
    }

    public static boolean available() {
        return loaded;
    }

    public static String lastLoadError() {
        return loadError;
    }

    public static ByteBuffer allocateIdentityBuffer() {
        return ByteBuffer.allocateDirect(IDENTITY_BYTES).order(ByteOrder.LITTLE_ENDIAN);
    }

    public static ByteBuffer allocateSlotExportBuffer() {
        return ByteBuffer.allocateDirect(SLOT_EXPORT_INFO_BYTES).order(ByteOrder.LITTLE_ENDIAN);
    }

    // ---- 1. 物理设备身份查询与会话生命周期 ----

    public static native int nativeQueryPhysicalDeviceIdentity(
            long vkInstance, long vkPhysicalDevice, ByteBuffer outIdentity);

    public static native int nativeInit(
            ByteBuffer targetIdentity, int width, int height,
            int vkFormat, int slotCount, int fenceTimeoutMs, boolean enableValidation);

    public static native int nativeResize(
            int width, int height, int vkFormat, long[] outNewEpoch);

    public static native int nativeGetSlotExportInfo(
            long epoch, int slotIndex, ByteBuffer outSlotInfo);

    // ---- 2. 逐帧双向同步接口（零回读、零队列阻塞） ----

    public static native int nativeSubmitDiagnosticFrame(
            long frameSequence, long[] outEpochAndSlot);

    public static native int nativeAcquireUiFrame(long[] outFrameInfo);

    public static native int nativeMarkUiSubmitted(long epoch, int slotIndex);

    // ---- 3. Epoch 延迟回收、诊断与关闭 ----

    public static native int nativeReleaseUiEpoch(long oldEpoch);

    public static native int nativePollReclaim();

    public static native int nativeGetDiagnostics(long[] outCounters, byte[] outErrorUtf8);

    public static native int nativeShutdown();

    // ---- 4. UI 侧规范导入与队列所有权屏障录制辅助 ----

    public static native int nativeUiAttachEpoch(
            long uiInstance, long uiPhysicalDevice, long uiDevice, int uiQueueFamily,
            long epoch, int slotCount);

    public static native int nativeUiGetHandles(
            long epoch, int slotIndex, long[] outHandles);

    public static native int nativeUiCmdAcquire(
            long uiCmdBuffer, long epoch, int slotIndex);

    public static native int nativeUiCmdRelease(
            long uiCmdBuffer, long epoch, int slotIndex);

    public static native int nativeUiDestroyEpoch(long epoch);

    // ---- 5. 正式 IDL v3 世界场景与统一帧图（PT + NRD RELAX + FSR 2） ----

    public static native int nativeSceneSetWorldEpoch(long worldEpoch);

    public static native int nativeSceneSetResourceEpoch(long resourceEpoch);

    public static native int nativeSceneRegisterMaterial(ByteBuffer materialRecordBuf);

    public static native int nativeSceneRegisterBlockCube(
            int blockstateId, int[] faceMats6, int occlusionMask, int modelKind, float fluidHeight);

    public static native int nativeSceneRegisterBlockCustomMesh(
            int blockstateId, int occlusionMask, int triCount, ByteBuffer triBuf);

    public static native int nativeSceneSyncEntities(
            int entityCount, ByteBuffer entityBuf);

    public static native int nativeSceneSubmitSectionFullPage(ByteBuffer pageBuf);

    public static native int nativeSceneSubmitSectionDeltaPage(ByteBuffer pageBuf);

    public static native int nativeSceneSubmitSectionUnloadBatch(ByteBuffer batchBuf);

    public static native int nativeSceneSubmitSectionDirect(
            int sx, int sy, int sz, int flags, int[] blocks4096);

    public static native int nativeSceneUpdateBiomeChunk(
            int chunkX, int chunkZ, int[] rgbTriplets48);

    public static native int nativeSceneSubmitWorldFrame(
            ByteBuffer frameSnapshotBuf, int maxBounces, int spp,
            float sharpness, long[] outEpochAndSlot);

    public static native int nativeSceneUploadAtlasSubImage(
            int texId, int dstX, int dstY, int subW, int subH, ByteBuffer rgba8Buf);

    public static native int nativeRequestDiagnosticCapture(String outBmpPath);
}
