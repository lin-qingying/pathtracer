package com.minecraftpathtracer.bridge;

/**
 * JNI surface of compose_bridge.dll (P9 output path).
 *
 * Feeds a Win32 handle exported from the RT device's frame image into the
 * game's VkDevice and blits it to a renderpearl-owned destination image.
 * Game-side handles are supplied by the runtime reflection layer (TODO: M3
 * in-game spike); no game internals are referenced here.
 */
public final class ComposeBridge {
    static {
        System.loadLibrary("compose_bridge");
    }

    private ComposeBridge() {}

    /** dstFormat is a numeric VkFormat (e.g. 37 = B8G8R8A8_UNORM). 0 = ok. */
    public static native int nativeInit(long gameInstance, long gameDevice,
                                        long gameQueue, int queueFamily,
                                        long dstImage, int width, int height,
                                        int dstFormat);

    /** Refresh the swapchain image to blit into (image index changes per frame). */
    public static native int nativeSetTarget(long dstImage, int width,
                                             int height, int dstFormat);

    /** srcHandle: Win32 HANDLE from SectionBridge.nativeExportImageHandle(). */
    public static native int nativeBlit(long srcHandle, int width, int height);

    public static native int nativeShutdown();
}
