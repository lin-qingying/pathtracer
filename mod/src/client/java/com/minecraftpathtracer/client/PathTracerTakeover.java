package com.minecraftpathtracer.client;

import com.minecraftpathtracer.bridge.SectionBridge;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import org.joml.Vector3f;

/**
 * P1 takeover + P9 compose glue.
 *
 * The takeover changed the contract of this class. In v1 the takeover could fail and keep
 * retrying, which left the render thread stuck behind a synchronous GPU round
 * trip (one session produced 362k rejected section pushes and a dead thread).
 * The rule now is:
 *
 *   1. Every native call is wrapped and timed.
 *   2. Any failure disables the takeover permanently for the session and logs
 *      exactly once — the vanilla pipeline continues untouched.
 *   3. The native render work is rate-limited and skippable, so a slow frame
 *      degrades to a skipped frame instead of a stall.
 *
 * The original LevelRenderer path is only cancelled when a frame was actually
 * produced and blitted; every other path returns "not taken over".
 */
public final class PathTracerTakeover {
    private PathTracerTakeover() {}

    private static boolean initialized;
    private static boolean disabled;
    private static boolean loggedFailure;
    private static int frameCounter;
    private static long lastRenderNs;

    /** Marks that a fresh PT frame is available for the interface blit. */
    public static volatile boolean frameReady;

    /**
     * Render cadence. The takeover path must keep the frame time flat, so until
     * the native submit is proven non-blocking we render at a low rate and let
     * the vanilla frame through in between (the blit mixin is the only place
     * that replaces the presented image).
     *
     * Takeover exit criterion: with the watchdog in place this can go to 1.
     */
    private static final int RENDER_EVERY_N_FRAMES = 60;
    private static final int WARMUP_FRAMES = 120;

    /** If one native render blocks longer than this, stop taking over. */
    private static final long MAX_BLOCKING_RENDER_NS = 50_000_000L;  // 50 ms

    public static boolean disabled() {
        return disabled;
    }

    /** Called from the P1 HEAD mixin. Never cancels vanilla rendering. */
    public static void renderFrame(CameraRenderState state) {
        if (disabled || RendererSessionState.blocksVanillaWorld() || !PathTracerConfig.enabled() || state == null || !state.initialized) {
            return;
        }
        if (state.pos == null || state.projectionMatrix == null) return;
        if (!Float.isFinite(state.projectionMatrix.m00())) return;  // camera not ready

        // Takeover: world drawing is driven entirely by TerrainTakeoverMixin
        // inside the level RenderPass. Nothing to do at this HEAD hook.
        if (PathTracerConfig.terrainTakeover()) {
            return;
        }

        frameCounter++;
        if (frameCounter < WARMUP_FRAMES) return;
        if ((frameCounter - WARMUP_FRAMES) % RENDER_EVERY_N_FRAMES != 0) return;

        long t0 = System.nanoTime();
        try {
            if (!initialized) {
                if (!ensureNative()) return;
            }

            // P2/P5-collected world data -> SectionManager (idempotent sync).
            WorldCollector.sync();

            // Match the internal targets to the window once (the native side
            // no-ops when the size is unchanged), so the traced frame is
            // presented 1:1 instead of being stretched from 128x128.
            syncResolution();

            int rc = SectionBridge.nativeRebuild();
            if (rc != 0) {
                fail("rebuild rc=" + rc);
                return;
            }

            // View direction: transform -Z by the camera orientation once, in
            // the scratch vector (no per-frame allocation on the hot path).
            fwdScratch.set(0.0f, 0.0f, -1.0f);
            if (state.orientation != null) {
                state.orientation.transform(fwdScratch);
            }
            int rrc = SectionBridge.nativeRenderFrame(
                    (float) state.pos.x, (float) state.pos.y, (float) state.pos.z,
                    fwdScratch.x, fwdScratch.y, fwdScratch.z);
            if (rrc != 0) {
                fail("render rc=" + rrc);
                return;
            }
            frameReady = true;  // InterfaceCompose uploads on the next blit
        } catch (Throwable t) {
            fail(t.toString());
        } finally {
            lastRenderNs = System.nanoTime() - t0;
            if (lastRenderNs > MAX_BLOCKING_RENDER_NS) {
                fail("native render blocked " + (lastRenderNs / 1_000_000) + " ms");
            }
        }
    }

    /** Reused view-direction scratch; the takeover runs on the render thread. */
    private static final Vector3f fwdScratch = new Vector3f();

    /** Last resolution we asked the native renderer for (0 = never asked). */
    private static int lastW, lastH;

    /**
     * Keeps the native render targets at the window resolution. Called every
     * takeover frame; the native side returns immediately when unchanged, so
     * the steady-state cost is one int pair comparison.
     */
    private static void syncResolution() {
        int w = 0, h = 0;
        var window = net.minecraft.client.Minecraft.getInstance().getWindow();
        if (window != null) {
            w = window.getWidth();
            h = window.getHeight();
        }
        if (w <= 0 || h <= 0) return;
        if (w == lastW && h == lastH) return;

        int rc = SectionBridge.nativeResize(w, h);
        if (rc == 0) {
            lastW = w;
            lastH = h;
            PathTracerClient.LOGGER.info("[terrain] native render size -> {}x{}", w, h);
        } else {
            fail("nativeResize(" + w + "x" + h + ") rc=" + rc);
        }
    }

    private static boolean ensureNative() {
        if (!SectionBridge.available()) {
            fail("section_bridge DLL not loaded");
            return false;
        }
        if (PathTracerClient.nativeInitialized) {
            initialized = true;
            WorldCollector.onNativeReady();
            return true;
        }
        int rc = SectionBridge.nativeInit(PathTracerConfig.shaderPath());
        if (rc == 0 || rc == -10) {  // -10 = already initialized
            PathTracerClient.nativeInitialized = true;
            initialized = true;
            WorldCollector.onNativeReady();
            return true;
        }
        fail("section_bridge init rc=" + rc);
        return false;
    }

    /**
     * Single-shot failure latch. The takeover is disabled for the rest of the
     * session: a broken native path must never degrade the game's framerate or
     * spam the log.
     */
    private static void fail(String message) {
        if (disabled) return;
        disabled = true;
        frameReady = false;
        WorldCollector.reset();
        FrameProfiler.flush("takeover-failed");
        if (!loggedFailure) {
            loggedFailure = true;
            PathTracerClient.LOGGER.warn(
                    "[terrain] takeover disabled for this session after failure: {} "
                            + "(vanilla rendering continues)", message);
        }
    }

    public static int frameCounter() {
        return frameCounter;
    }

    public static long lastRenderNanos() {
        return lastRenderNs;
    }

    /** Holder for renderpearl device/queue/destination-image handles. */
    public static final class RuntimeHandles {
        private static long device, queue, dstImage;
        private static int queueFamily, width, height, format;
        private static boolean ready;

        private RuntimeHandles() {}

        /** Called once from the P9 reflection hook when the swapchain is known. */
        public static synchronized void install(long inst, long dev, long q, int family,
                                                long dst, int w, int h, int fmt) {
            int rc = com.minecraftpathtracer.bridge.ComposeBridge.nativeInit(
                    inst, dev, q, family, dst, w, h, fmt);
            if (rc == 0) {
                device = dev; queue = q; queueFamily = family;
                dstImage = dst; width = w; height = h; format = fmt;
                ready = true;
            } else {
                PathTracerClient.LOGGER.warn("[terrain] compose init failed: rc={}", rc);
            }
        }

        public static boolean ready() { return ready; }
        public static int width() { return width; }
        public static int height() { return height; }

        /** Refresh the current swapchain image before each takeover frame. */
        public static synchronized boolean refreshTarget(long dst, int w, int h, int fmt) {
            if (!ready) return false;
            int rc = com.minecraftpathtracer.bridge.ComposeBridge.nativeSetTarget(dst, w, h, fmt);
            if (rc == 0) {
                dstImage = dst; width = w; height = h; format = fmt;
            }
            return rc == 0;
        }

        public static long device() { return device; }
        public static long queue() { return queue; }
        public static int queueFamily() { return queueFamily; }
        public static long dstImage() { return dstImage; }
        public static int format() { return format; }
    }
}
