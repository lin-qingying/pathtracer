package com.minecraftpathtracer.client;

import java.util.Arrays;

/**
 * Per-frame timing instrument for the takeover performance yardstick.
 *
 * Takeover acceptance: at least 2× the vanilla Vulkan framerate on the same world
 * (view distance 32/32, static camera, world fully loaded). Doubling is a
 * FLOOR — higher is strictly better — so this sampler reports the real
 * distribution rather than a single number.
 *
 * Measurement hygiene, learned the hard way on 2026-11-19:
 *
 *   1. Minecraft's `inactivityFpsLimit` caps the frame rate (60 FPS when set to
 *      "afk") as soon as there is no input. A capped window has p50 pinned to
 *      the display period (16.67 ms at 60 Hz) and is worthless for A/B.
 *      {@link #looksCapped()} detects that and the report says so explicitly.
 *   2. The first seconds after world load are dominated by chunk meshing and
 *      shader/pipeline warmup. {@link #WARMUP_FRAMES} frames are discarded so
 *      the numbers describe steady state.
 *
 * Cost: one nanoTime() pair per frame plus a fixed-size ring; no allocation on
 * the hot path and no logging outside a report window.
 */
public final class FrameProfiler {
    private FrameProfiler() {}

    /** Frames per report window (~4.8 s at 250 FPS, ~10 s at 125 FPS). */
    public static final int REPORT_FRAMES = 1200;

    /**
     * Frames ignored after (re)start. 600 frames is 5 s at 120 FPS — enough for
     * chunk upload bursts to settle without hiding a real regression.
     */
    public static final int WARMUP_FRAMES = 600;

    private static final long[] samples = new long[REPORT_FRAMES];
    private static final long[] sorted = new long[REPORT_FRAMES];
    private static int count;
    private static int warmupLeft = WARMUP_FRAMES;
    private static long frameStartNs;
    private static long windowStartNs;
    private static long totalFrames;

    /**
     * A p50 within this distance of a 60 Hz vsync period is treated as a
     * capped window (either inactivity limit or vertical sync), not as a
     * measurement of the renderer.
     */
    private static final double VSYNC_60HZ_MS = 16.667;
    private static final double CAP_TOLERANCE_MS = 0.45;

    /** Records the start of a frame we intend to time. */
    public static void beginFrame() {
        frameStartNs = System.nanoTime();
    }

    /**
     * Records the end of a timed frame. Safe to call without a matching
     * {@link #beginFrame()} — the sample is ignored.
     */
    public static void endFrame() {
        if (frameStartNs == 0L) return;
        long dt = System.nanoTime() - frameStartNs;
        frameStartNs = 0L;
        if (dt <= 0L) return;

        totalFrames++;
        if (warmupLeft > 0) {
            warmupLeft--;
            return;
        }

        if (count == 0) windowStartNs = System.nanoTime();
        samples[count++] = dt;
        if (count >= REPORT_FRAMES) report("window");
    }

    /** Emits a partial report. Call on world unload / takeover disable. */
    public static void flush(String reason) {
        if (count > 0) report(reason);
    }

    /** Restarts measurement, discarding the current window and warmup state. */
    public static void restart() {
        count = 0;
        warmupLeft = WARMUP_FRAMES;
        frameStartNs = 0L;
        windowStartNs = 0L;
    }

    public static long totalFrames() {
        return totalFrames;
    }

    public static boolean warmingUp() {
        return warmupLeft > 0;
    }

    private static void report(String reason) {
        int n = count;
        System.arraycopy(samples, 0, sorted, 0, n);
        Arrays.sort(sorted, 0, n);

        long sum = 0L;
        for (int i = 0; i < n; i++) sum += samples[i];
        double avgMs = (sum / (double) n) / 1e6;
        double p50Ms = sorted[(int) (n * 0.50)] / 1e6;
        double p95Ms = sorted[Math.min(n - 1, (int) (n * 0.95))] / 1e6;

        // 1% low: average of the slowest 1% of frames, reported in ms and FPS.
        int slowCount = Math.max(1, n / 100);
        long slowSum = 0L;
        for (int i = n - slowCount; i < n; i++) slowSum += sorted[i];
        double low1Ms = (slowSum / (double) slowCount) / 1e6;

        double fpsAvg = avgMs > 0 ? 1000.0 / avgMs : 0.0;
        double fpsP50 = p50Ms > 0 ? 1000.0 / p50Ms : 0.0;
        double fpsLow1 = low1Ms > 0 ? 1000.0 / low1Ms : 0.0;
        double windowSec = (System.nanoTime() - windowStartNs) / 1e9;

        boolean capped = Math.abs(p50Ms - VSYNC_60HZ_MS) < CAP_TOLERANCE_MS;

        PathTracerClient.LOGGER.info(String.format(
                "[PTPERF] %s%s frames=%d window=%.2fs avg=%.3fms (%.1f FPS) "
                        + "p50=%.3fms (%.1f FPS) p95=%.3fms 1%%low=%.3fms (%.1f FPS) total=%d",
                reason, capped ? " CAPPED-60HZ(INVALID-FOR-AB)" : "",
                n, windowSec, avgMs, fpsAvg, p50Ms, fpsP50, p95Ms, low1Ms, fpsLow1,
                totalFrames));

        if (capped) {
            PathTracerClient.LOGGER.warn(
                    "[PTPERF] p50 is pinned to the 60 Hz display period; this window "
                            + "measured a frame cap, not the renderer. Set "
                            + "inactivityFpsLimit:\"minimized\" and enableVsync:false, "
                            + "and keep the window focused while sampling.");
        }

        count = 0;
    }

    /** True when the last reported window was pinned to a 60 Hz cap. */
    public static boolean looksCapped() {
        if (count < 30) return false;
        int n = count;
        System.arraycopy(samples, 0, sorted, 0, n);
        Arrays.sort(sorted, 0, n);
        double p50Ms = sorted[(int) (n * 0.50)] / 1e6;
        return Math.abs(p50Ms - VSYNC_60HZ_MS) < CAP_TOLERANCE_MS;
    }

    /** Test/diagnostic hook: clears accumulated state. */
    public static void reset() {
        count = 0;
        warmupLeft = WARMUP_FRAMES;
        totalFrames = 0L;
        frameStartNs = 0L;
        windowStartNs = 0L;
    }
}
