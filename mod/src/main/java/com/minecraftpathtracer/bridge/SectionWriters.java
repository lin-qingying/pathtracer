package com.minecraftpathtracer.bridge;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * Writes IDL SectionFull / SectionDelta structs into reusable direct buffers
 * using generated FrameLayout offsets. Zero per-call allocation.
 */
public final class SectionWriters {

    private static final ByteBuffer FULL = direct(FrameLayout.SectionFull.SIZE);
    private static final ByteBuffer DELTA = direct(FrameLayout.SectionDelta.SIZE);
    private static int updateCount;

    private SectionWriters() {}

    private static ByteBuffer direct(int size) {
        ByteBuffer b = ByteBuffer.allocateDirect(size);
        b.order(FrameLayout.ORDER);
        return b;
    }

    /**
     * Writes a full section: blocks4096 indexed [x + 16*z + 256*y].
     * Returns the buffer to pass to nativeSetSectionFull.
     */
    public static ByteBuffer writeFull(int sx, int sy, int sz, byte[] blocks4096) {
        assert blocks4096.length == 4096 : "section data must be 4096 bytes";
        for (int i = 0; i < 4096; i++) {
            FULL.put(FrameLayout.SectionFull.BLOCKS + i, blocks4096[i]);
        }
        putHeader(FULL, sx, sy, sz);
        FULL.position(0);
        FULL.limit(FrameLayout.SectionFull.SIZE);
        return FULL;
    }

    /** Begins an incremental delta for one section. */
    public static void beginDelta(int sx, int sy, int sz) {
        putHeader(DELTA, sx, sy, sz);
        updateCount = 0;
    }

    /** Adds one block change (max 64 per section per frame). */
    public static void addUpdate(int localIndex, int blockId) {
        if (updateCount >= FrameLayout.SectionDelta.UPDATES_COUNT) {
            throw new IllegalStateException("SectionDelta overflow (max 64)");
        }
        int base = FrameLayout.SectionDelta.UPDATES
                + updateCount * FrameLayout.SectionDelta.UPDATES_STRIDE;
        FrameLayout.putU32(DELTA, base + FrameLayout.BlockUpdate.LOCAL_INDEX, localIndex);
        FrameLayout.putU32(DELTA, base + FrameLayout.BlockUpdate.BLOCK_ID, blockId);
        updateCount++;
    }

    /** Returns the buffer to pass to nativeApplySectionDelta. */
    public static ByteBuffer endDelta() {
        FrameLayout.putU32(DELTA, FrameLayout.SectionDelta.UPDATE_COUNT, updateCount);
        DELTA.position(0);
        DELTA.limit(FrameLayout.SectionDelta.SIZE);
        return DELTA;
    }

    private static void putHeader(ByteBuffer b, int sx, int sy, int sz) {
        FrameLayout.putI32(b, 0, sx);
        FrameLayout.putI32(b, FrameLayout.SectionFull.SECTION_Y, sy);
        FrameLayout.putI32(b, FrameLayout.SectionFull.SECTION_Z, sz);
    }
}
