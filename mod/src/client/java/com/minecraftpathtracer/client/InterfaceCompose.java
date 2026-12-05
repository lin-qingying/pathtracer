package com.minecraftpathtracer.client;

import com.minecraftpathtracer.bridge.SectionBridge;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.device.GpuDevice;
import com.mojang.renderpearl.api.textures.GpuTexture;
import com.mojang.renderpearl.api.textures.GpuTextureView;

import java.nio.ByteBuffer;

/**
 * Interface-level P9 output: upload the RT frame into a renderpearl-owned
 * GpuTexture via CommandEncoder.writeToTexture, then let the game's normal
 * surface blit present it. This avoids the game device's missing external
 * memory extensions entirely (the direct-handle path hangs the driver).
 *
 * Takeover changes:
 *   - The staging texture now tracks the window size instead of a fixed
 *     128x128, so the presented image is the traced image rather than an
 *     upscaled thumbnail. Resizing reallocates lazily and re-sizes the native
 *     render targets to match.
 *   - A copy failure disables the compose path (and therefore the takeover)
 *     instead of silently continuing.
 */
public final class InterfaceCompose {
    private InterfaceCompose() {}

    /** Fallback only used before a size is known (headless / test). */
    private static final int DEFAULT_W = 128, DEFAULT_H = 128;

    private static GpuTexture texture;
    private static GpuTextureView view;
    private static ByteBuffer pixels;
    private static int texW, texH;
    private static boolean failed;
    private static boolean failedLogged;

    public static boolean failed() {
        return failed;
    }

    /**
     * Upload into the encoder the game is already using; no extra submit.
     * Returns null when there is nothing to present this frame, in which case
     * the caller must fall through to the vanilla blit.
     */
    public static synchronized GpuTextureView takeView(CommandEncoder encoder) {
        if (failed || !PathTracerConfig.enabled() || !PathTracerTakeover.frameReady) {
            return null;
        }
        try {
            PathTracerTakeover.frameReady = false;

            int[] size = new int[2];
            if (SectionBridge.nativeSize(size) != 0 || size[0] <= 0 || size[1] <= 0) {
                return null;
            }
            int w = size[0], h = size[1];
            if (w != texW || h != texH || texture == null) {
                if (!reallocate(w, h)) return null;
            }

            pixels.clear();
            int copied = SectionBridge.nativeCopyLastFrame(pixels);
            if (copied != w * h * 4) {
                fail("copyLastFrame copied=" + copied + " expected=" + (w * h * 4));
                return null;
            }
            pixels.flip();
            encoder.writeToTexture(texture, pixels, 0, 0, w, h, 0, 0);
            return view;
        } catch (Throwable t) {
            fail(t.toString());
            return null;
        }
    }

    /**
     * Asks the native renderer to match the window extent and reallocates the
     * staging texture. Called once per resolution change, not per frame.
     */
    private static boolean reallocate(int w, int h) {
        GpuDevice device = RenderSystem.getDevice();
        if (device == null) return false;

        // Make the native targets match before allocating staging memory, so a
        // failure here cannot leave a half-resized pair behind.
        int rc = SectionBridge.nativeResize(w, h);
        if (rc != 0) {
            fail("nativeResize(" + w + "x" + h + ") rc=" + rc);
            return false;
        }

        if (view != null) {
            view.close();
            view = null;
        }
        if (texture != null) {
            texture.close();
            texture = null;
        }
        texture = device.createTexture("pathtracer-frame",
                GpuTexture.USAGE_COPY_DST | GpuTexture.USAGE_COPY_SRC |
                GpuTexture.USAGE_TEXTURE_BINDING,
                GpuFormat.RGBA8_UNORM, w, h, 1, 1);
        if (texture == null) {
            fail("createTexture(" + w + "x" + h + ") returned null");
            return false;
        }
        view = device.createTextureView(texture);
        pixels = ByteBuffer.allocateDirect(w * h * 4);
        texW = w;
        texH = h;
        PathTracerClient.LOGGER.info("[terrain] compose target resized to {}x{}", w, h);
        return true;
    }

    /** Preferred size for the next frame; defaults when nothing is known yet. */
    public static int[] preferredSize(int windowW, int windowH) {
        int w = windowW > 0 ? windowW : DEFAULT_W;
        int h = windowH > 0 ? windowH : DEFAULT_H;
        return new int[]{w, h};
    }

    private static void fail(String message) {
        if (failed) return;
        failed = true;
        if (!failedLogged) {
            failedLogged = true;
            PathTracerClient.LOGGER.warn("[terrain] compose disabled after failure: {}", message);
        }
    }
}
