package com.minecraftpathtracer.client.extract;

import com.minecraftpathtracer.bridge.FrameLayout;
import java.nio.ByteBuffer;

/**
 * 新一代 IDL v3 分页事务写入器（u32 blockstateId + 双 epoch + 显式卸载 + 完整时域相机与材质）。
 * 依据方案 §6 与 docs/p2-scene-protocol-draft.md：
 * - 所有 section 坐标均为有符号 section 单位（非方块坐标）；
 * - 单个 16^3 section 切分为 4 页定长 SectionFullPage（每页 1024 个 u32），零 u8 截断；
 * - 复用直接 ByteBuffer，零逐调用堆分配。
 */
public final class ScenePageWriter {
    public static final int PAYLOAD_SECTION_FULL_PAGE   = 1;
    public static final int PAYLOAD_SECTION_DELTA_PAGE  = 2;
    public static final int PAYLOAD_SECTION_UNLOAD      = 3;
    public static final int PAYLOAD_FRAME_SNAPSHOT      = 10;

    private final ByteBuffer sectionPageBuf = direct(FrameLayout.SectionFullPage.SIZE);
    private final ByteBuffer unloadBatchBuf = direct(FrameLayout.SectionUnloadBatch.SIZE);
    private final ByteBuffer materialRecBuf = direct(FrameLayout.MaterialRecord.SIZE);
    private final ByteBuffer frameSnapBuf   = direct(FrameLayout.FrameSnapshot.SIZE);

    private static ByteBuffer direct(int bytes) {
        return ByteBuffer.allocateDirect(bytes).order(FrameLayout.ORDER);
    }

    /** 写入一个 u32 材质记录（PBR 粗糙度、金属度、IOR、吸收、自发光与 Alpha 模式）。 */
    public ByteBuffer writeMaterialRecord(
            int materialId, int alphaMode, int flags, int albedoTexId,
            float r, float g, float b, float roughness,
            float er, float eg, float eb, float metallic,
            float ar, float ag, float ab, float ior) {
        ByteBuffer buf = materialRecBuf;
        FrameLayout.putU32(buf, FrameLayout.MaterialRecord.MATERIAL_ID, materialId);
        FrameLayout.putU32(buf, FrameLayout.MaterialRecord.ALPHA_MODE, alphaMode);
        FrameLayout.putU32(buf, FrameLayout.MaterialRecord.FLAGS, flags);
        FrameLayout.putU32(buf, FrameLayout.MaterialRecord.ALBEDO_TEX_ID, albedoTexId);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ALBEDO_R, r);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ALBEDO_G, g);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ALBEDO_B, b);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ROUGHNESS, roughness);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.EMISSIVE_R, er);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.EMISSIVE_G, eg);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.EMISSIVE_B, eb);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.METALLIC, metallic);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ABSORPTION_R, ar);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ABSORPTION_G, ag);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.ABSORPTION_B, ab);
        FrameLayout.putF32(buf, FrameLayout.MaterialRecord.IOR, ior);
        buf.position(0);
        buf.limit(FrameLayout.MaterialRecord.SIZE);
        return buf;
    }

    /** 写入一个 16^3 section 的第 pageIndex (0..3) 页（每页 1024 个 u32 blockstateId）。 */
    public ByteBuffer writeSectionFullPage(
            long worldEpoch, long resourceEpoch, long transactionId, long revision,
            int secX, int secY, int secZ, int sectionFlags,
            int pageIndex, int[] blockstateIds4096) {
        if (pageIndex < 0 || pageIndex >= 4) {
            throw new IllegalArgumentException("SectionFullPage pageIndex 必须在 0..3 之间");
        }
        if (blockstateIds4096 == null || blockstateIds4096.length != 4096) {
            throw new IllegalArgumentException("blockstateIds4096 长度必须为 4096");
        }
        int offset = pageIndex * 1024;
        writePageHeader(sectionPageBuf, PAYLOAD_SECTION_FULL_PAGE, 1024,
                worldEpoch, resourceEpoch, transactionId, pageIndex, 4, revision);

        int coordBase = FrameLayout.SectionFullPage.COORD;
        FrameLayout.putI32(sectionPageBuf, coordBase + FrameLayout.SectionCoord.SEC_X, secX);
        FrameLayout.putI32(sectionPageBuf, coordBase + FrameLayout.SectionCoord.SEC_Y, secY);
        FrameLayout.putI32(sectionPageBuf, coordBase + FrameLayout.SectionCoord.SEC_Z, secZ);
        FrameLayout.putU32(sectionPageBuf, coordBase + FrameLayout.SectionCoord.FLAGS, sectionFlags);
        FrameLayout.putU32(sectionPageBuf, FrameLayout.SectionFullPage.OFFSET, offset);
        FrameLayout.putU32(sectionPageBuf, FrameLayout.SectionFullPage.COUNT, 1024);

        int arrBase = FrameLayout.SectionFullPage.BLOCKSTATE_IDS;
        int stride = FrameLayout.SectionFullPage.BLOCKSTATE_IDS_STRIDE;
        for (int i = 0; i < 1024; i++) {
            FrameLayout.putU32(sectionPageBuf, arrBase + i * stride, blockstateIds4096[offset + i]);
        }
        sectionPageBuf.position(0);
        sectionPageBuf.limit(FrameLayout.SectionFullPage.SIZE);
        return sectionPageBuf;
    }

    /** 写入一批需要卸载的 section 坐标（最多 128 个 / 批）。 */
    public ByteBuffer writeSectionUnloadBatch(
            long worldEpoch, long resourceEpoch, long revision,
            int[] secCoordsXyz, int count) {
        if (count < 0 || count > FrameLayout.SectionUnloadBatch.COORDS_COUNT) {
            throw new IllegalArgumentException("unload 批次数量越界: " + count);
        }
        writePageHeader(unloadBatchBuf, PAYLOAD_SECTION_UNLOAD, count,
                worldEpoch, resourceEpoch, 0L, 0, 1, revision);
        int base = FrameLayout.SectionUnloadBatch.COORDS;
        int stride = FrameLayout.SectionUnloadBatch.COORDS_STRIDE;
        for (int i = 0; i < count; i++) {
            int off = base + i * stride;
            FrameLayout.putI32(unloadBatchBuf, off + FrameLayout.SectionCoord.SEC_X, secCoordsXyz[i * 3]);
            FrameLayout.putI32(unloadBatchBuf, off + FrameLayout.SectionCoord.SEC_Y, secCoordsXyz[i * 3 + 1]);
            FrameLayout.putI32(unloadBatchBuf, off + FrameLayout.SectionCoord.SEC_Z, secCoordsXyz[i * 3 + 2]);
            FrameLayout.putU32(unloadBatchBuf, off + FrameLayout.SectionCoord.FLAGS, 0);
        }
        unloadBatchBuf.position(0);
        unloadBatchBuf.limit(FrameLayout.SectionUnloadBatch.SIZE);
        return unloadBatchBuf;
    }

    /** 写入完整每帧不可变 FrameSnapshot（含当前/上一帧相机、太阳/天空/天气、32 位实时特性开关与内部/输出分辨率）。 */
    public ByteBuffer writeFrameSnapshot(
            long worldEpoch, long resourceEpoch, long frameSequence,
            float[] currPos3, float[] currRight3, float[] currUp3, float[] currFwd3, float currTanHalfFov,
            float[] prevPos3, float[] prevRight3, float[] prevUp3, float[] prevFwd3, float prevTanHalfFov,
            float[] sunDir3, float[] skyZen3, float[] skyHor3,
            float exposure, float gameTime, int weatherFlags, int historyResetFlags,
            int renderW, int renderH, int outputW, int outputH, int renderFeatureFlags) {
        ByteBuffer b = frameSnapBuf;
        writePageHeader(b, PAYLOAD_FRAME_SNAPSHOT, 1,
                worldEpoch, resourceEpoch, 0L, 0, 1, frameSequence);
        FrameLayout.putU64(b, FrameLayout.FrameSnapshot.FRAME_SEQUENCE, frameSequence);

        writeCameraPose(b, FrameLayout.FrameSnapshot.CURRENT_CAMERA,
                currPos3, currRight3, currUp3, currFwd3, currTanHalfFov);
        writeCameraPose(b, FrameLayout.FrameSnapshot.PREVIOUS_CAMERA,
                prevPos3, prevRight3, prevUp3, prevFwd3, prevTanHalfFov);

        putVec3(b, FrameLayout.FrameSnapshot.SUN_DIRECTION, sunDir3);
        FrameLayout.putF32(b, FrameLayout.FrameSnapshot.EXPOSURE, exposure);
        putVec3(b, FrameLayout.FrameSnapshot.SKY_ZENITH, skyZen3);
        FrameLayout.putF32(b, FrameLayout.FrameSnapshot.GAME_TIME, gameTime);
        putVec3(b, FrameLayout.FrameSnapshot.SKY_HORIZON, skyHor3);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.WEATHER_FLAGS, weatherFlags);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.HISTORY_RESET_FLAGS, historyResetFlags);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.RENDER_WIDTH, renderW);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.RENDER_HEIGHT, renderH);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.OUTPUT_WIDTH, outputW);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.OUTPUT_HEIGHT, outputH);
        FrameLayout.putU32(b, FrameLayout.FrameSnapshot.RESERVED, renderFeatureFlags);
        b.position(0);
        b.limit(FrameLayout.FrameSnapshot.SIZE);
        return b;
    }

    private static void writeCameraPose(
            ByteBuffer b, int base,
            float[] pos, float[] right, float[] up, float[] fwd, float tanHalfFov) {
        // 写入列主序 view 旋转矩阵（行 0 = right，行 1 = up，行 2 = -fwd）
        int mBase = base + FrameLayout.CameraPose.VIEW;
        float[] m = new float[16];
        m[0] = right[0]; m[4] = right[1]; m[8]  = right[2];
        m[1] = up[0];    m[5] = up[1];    m[9]  = up[2];
        m[2] = -fwd[0];  m[6] = -fwd[1];  m[10] = -fwd[2];
        m[15] = 1.0f;
        for (int i = 0; i < 16; i++) {
            FrameLayout.putF32(b, mBase + i * 4, m[i]);
        }
        putVec3(b, base + FrameLayout.CameraPose.POSITION, pos);
        FrameLayout.putF32(b, base + FrameLayout.CameraPose.TAN_HALF_FOV_Y, tanHalfFov);
        FrameLayout.putF32(b, base + FrameLayout.CameraPose.NEAR_PLANE, 0.05f);
        FrameLayout.putF32(b, base + FrameLayout.CameraPose.FAR_PLANE, 512.0f);
        FrameLayout.putF32(b, base + FrameLayout.CameraPose.JITTER_X, 0.0f);
        FrameLayout.putF32(b, base + FrameLayout.CameraPose.JITTER_Y, 0.0f);
    }

    private static void putVec3(ByteBuffer b, int off, float[] v) {
        FrameLayout.putF32(b, off + FrameLayout.Vec3.X, v[0]);
        FrameLayout.putF32(b, off + FrameLayout.Vec3.Y, v[1]);
        FrameLayout.putF32(b, off + FrameLayout.Vec3.Z, v[2]);
    }

    private static void writePageHeader(
            ByteBuffer b, int payloadType, int recordCount,
            long worldEpoch, long resourceEpoch, long txId,
            int pageIndex, int totalPages, long revision) {
        FrameLayout.putU32(b, FrameLayout.PageHeader.MAGIC, FrameLayout.MAGIC);
        FrameLayout.putU32(b, FrameLayout.PageHeader.VERSION, FrameLayout.VERSION);
        FrameLayout.putU32(b, FrameLayout.PageHeader.PAYLOAD_TYPE, payloadType);
        FrameLayout.putU32(b, FrameLayout.PageHeader.RECORD_COUNT, recordCount);
        FrameLayout.putU64(b, FrameLayout.PageHeader.WORLD_EPOCH, worldEpoch);
        FrameLayout.putU64(b, FrameLayout.PageHeader.RESOURCE_EPOCH, resourceEpoch);
        FrameLayout.putU64(b, FrameLayout.PageHeader.TRANSACTION_ID, txId);
        FrameLayout.putU32(b, FrameLayout.PageHeader.PAGE_INDEX, pageIndex);
        FrameLayout.putU32(b, FrameLayout.PageHeader.TOTAL_PAGES, totalPages);
        FrameLayout.putU64(b, FrameLayout.PageHeader.OBJECT_REVISION, revision);
    }
}
