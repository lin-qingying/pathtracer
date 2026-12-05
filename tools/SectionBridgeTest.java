import java.nio.ByteBuffer;

import com.minecraftpathtracer.bridge.SectionBridge;
import com.minecraftpathtracer.bridge.SectionWriters;

/**
 * M2.2 offline end-to-end test: Java writes IDL SectionFull / SectionDelta
 * buffers -> JNI -> native SectionManager -> render -> pixel-classify.
 * Mirrors m2_spike: grass floor + stone pillar at (8,1..4,8), then
 * pillar->wood, then pillar removed.
 *
 * Requires section_bridge.dll on java.library.path and world.comp.spv.
 */
public final class SectionBridgeTest {

    public static void main(String[] args) throws Exception {
        String spv = args.length > 0 ? args[0] : "native/shaders/world.comp.spv";

        int rc = SectionBridge.nativeInit(spv);
        if (rc != 0) {
            System.out.println("[m2.2-test] FAIL: nativeInit rc=" + rc);
            System.exit(1);
        }
        System.out.println("[m2.2-test] native bridge ready");

        // ---- Initial world: 2x2x2 sections, grass floor + stone pillar. ----
        byte[] section = new byte[4096];
        for (int cz = 0; cz < 2; cz++)
        for (int cy = 0; cy < 2; cy++)
        for (int cx = 0; cx < 2; cx++) {
            fillBase(section, cx, cy, cz);
            ByteBuffer buf = SectionWriters.writeFull(cx * 16, cy * 16, cz * 16, section);
            int src = SectionBridge.nativeSetSectionFull(buf);
            if (src != 0) {
                System.out.println("[m2.2-test] FAIL: SectionFull rc=" + src);
                System.exit(1);
            }
        }

        check(SectionBridge.nativeRebuild(), "rebuild 1");
        int[] s1 = render();

        // ---- Delta 1: pillar stone -> wood (4 BlockUpdates). ----
        SectionWriters.beginDelta(0, 0, 0);
        for (int y = 1; y <= 4; y++) {
            SectionWriters.addUpdate(8 + 16 * 8 + 256 * y, 3);  // wood
        }
        check(SectionBridge.nativeApplySectionDelta(SectionWriters.endDelta()), "delta 1");
        check(SectionBridge.nativeRebuild(), "rebuild 2");
        int[] s2 = render();

        // ---- Delta 2: remove the pillar (4 BlockUpdates). ----
        SectionWriters.beginDelta(0, 0, 0);
        for (int y = 1; y <= 4; y++) {
            SectionWriters.addUpdate(8 + 16 * 8 + 256 * y, 0);  // air
        }
        check(SectionBridge.nativeApplySectionDelta(SectionWriters.endDelta()), "delta 2");
        check(SectionBridge.nativeRebuild(), "rebuild 3");
        int[] s3 = render();

        System.out.printf("[m2.2-test] frame1: grass=%d stone=%d wood=%d sky=%d verts=%d%n",
                s1[0], s1[1], s1[2], s1[3], SectionBridge.nativeVertexCount());
        System.out.printf("[m2.2-test] frame2: grass=%d stone=%d wood=%d sky=%d%n",
                s2[0], s2[1], s2[2], s2[3]);
        System.out.printf("[m2.2-test] frame3: grass=%d stone=%d wood=%d sky=%d%n",
                s3[0], s3[1], s3[2], s3[3]);

        boolean ok1 = s1[1] > 100 && s1[2] < 10;                    // pillar = stone
        boolean ok2 = s2[2] > 5 && s2[1] < 10;                      // pillar -> wood
        boolean ok3 = s3[1] < 10 && s3[2] < 10 && s3[0] > s1[0];    // pillar removed
        System.out.println("[m2.2-test] checks: pillar=stone " + (ok1 ? "OK" : "BAD")
                + ", pillar->wood " + (ok2 ? "OK" : "BAD")
                + ", pillar removed " + (ok3 ? "OK" : "BAD"));

        SectionBridge.nativeSaveBmp("build/m22_last_frame.bmp");
        SectionBridge.nativeShutdown();

        boolean pass = ok1 && ok2 && ok3;
        System.out.println("[m2.2-test] RESULT: " + (pass
                ? "PASS - Java IDL buffers consumed correctly by native pipeline"
                : "FAIL"));
        System.exit(pass ? 0 : 1);
    }

    static void fillBase(byte[] blocks, int cx, int cy, int cz) {
        java.util.Arrays.fill(blocks, (byte) 0);
        if (cy == 0) {
            for (int z = 0; z < 16; z++)
            for (int x = 0; x < 16; x++)
                blocks[x + 16 * z] = 1;  // grass floor at world y=0
        }
        if (cx == 0 && cy == 0 && cz == 0) {
            for (int y = 1; y <= 4; y++) {
                blocks[8 + 16 * 8 + 256 * y] = 2;  // stone pillar
            }
        }
    }

    static int[] render() {
        // Camera at (8,6,18) looking at (8,1.5,8), like m2_spike.
        check(SectionBridge.nativeRenderFrame(
                8.0f, 6.0f, 18.0f, 0.0f, -4.5f, -10.0f), "renderFrame");
        int[] stats = new int[4];
        check(SectionBridge.nativeStats(stats), "stats");
        return stats;
    }

    static void check(int rc, String what) {
        if (rc != 0) {
            System.out.println("[m2.2-test] FAIL: " + what + " rc=" + rc);
            System.exit(1);
        }
    }

    private SectionBridgeTest() {}
}
