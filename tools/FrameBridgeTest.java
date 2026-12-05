package com.minecraftpathtracer.bridge;

import java.lang.management.ManagementFactory;
import java.nio.ByteBuffer;

import com.sun.management.ThreadMXBean;

/** M0.5 standalone prototype test. Run without a game: java -cp ... FrameBridgeTest. */
public final class FrameBridgeTest {

    private static final int FRAMES = 200_000;
    private static final int NATIVE_ITERS = 1024;   // one-off C++ read benchmark
    private static final int BENCH_ITERS = 0;       // benchmark loop: validate, no printf

    public static void main(String[] args) {
        int expected = FrameBridge.nativeStructSize();
        if (expected != FrameLayout.FrameData.SIZE) {
            throw new AssertionError("C++ size " + expected + " != Java " + FrameLayout.FrameData.SIZE);
        }
        System.out.println("[M0.5] struct size C++/Java agree: " + expected);

        ByteBuffer buf = ByteBuffer.allocateDirect(FrameLayout.FrameData.SIZE).order(FrameLayout.ORDER);
        FrameBridge.writeFrame(buf, 1, 1.5, 2.5, 3.5, 123.5f, 2, 960, 540);
        int rc = FrameBridge.nativeOnFrame(buf, NATIVE_ITERS);
        if (rc != 0) {
            throw new AssertionError("native validation failed: " + rc);
        }

        // Zero-allocation check: write + native call in a tight loop, measure thread allocated bytes.
        ThreadMXBean bean = (ThreadMXBean) ManagementFactory.getThreadMXBean();
        boolean allocSupported = bean.isThreadAllocatedMemorySupported();
        if (allocSupported) bean.setThreadAllocatedMemoryEnabled(true);
        long tid = Thread.currentThread().getId();

        // warmup
        for (int i = 0; i < 20_000; i++) {
            FrameBridge.writeFrame(buf, i, i, i + 1, i + 2, i * 0.5f, i % 4, 960, 540);
            FrameBridge.nativeOnFrame(buf, BENCH_ITERS);
        }

        long beforeNs = System.nanoTime();
        long beforeBytes = allocSupported ? bean.getThreadAllocatedBytes(tid) : -1;
        for (int i = 0; i < FRAMES; i++) {
            FrameBridge.writeFrame(buf, i, i, i + 1, i + 2, i * 0.5f, i % 4, 960, 540);
            FrameBridge.nativeOnFrame(buf, BENCH_ITERS);
        }
        long afterBytes = allocSupported ? bean.getThreadAllocatedBytes(tid) : -1;
        long afterNs = System.nanoTime();

        double msPerFrame = (afterNs - beforeNs) / 1e6 / FRAMES;
        System.out.printf("[M0.5] frames=%d total=%.2fms per_frame=%.4fms%n",
                FRAMES, (afterNs - beforeNs) / 1e6, msPerFrame);
        if (allocSupported) {
            long bytes = afterBytes - beforeBytes;
            System.out.printf("[M0.5] allocated bytes total=%d per_frame=%.4f%n", bytes, (double) bytes / FRAMES);
        } else {
            System.out.println("[M0.5] thread allocation measurement unsupported on this JVM");
        }
        System.out.println("[M0.5] DONE");
    }
}
