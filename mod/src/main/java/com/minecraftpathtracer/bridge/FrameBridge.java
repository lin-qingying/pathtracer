package com.minecraftpathtracer.bridge;

import java.nio.ByteBuffer;

/**
 * M0.5 JNI bridge. Java writes a fixed-layout FrameData into a reusable direct
 * ByteBuffer using generated offsets; the pointer is passed to native in one call.
 */
public final class FrameBridge {

    static {
        System.loadLibrary("frame_bridge");
    }

    private FrameBridge() {}

    public static native int nativeOnFrame(ByteBuffer buffer, int iterations);

    public static native int nativeStructSize();

    /**
     * Write one frame. Uses only absolute offset puts on a preallocated direct
     * buffer -> no per-frame allocation, no object creation.
     */
    public static void writeFrame(
            ByteBuffer b, int frameIndex,
            double px, double py, double pz,
            float gameTime, int weather,
            int width, int height) {
        int base = 0;
        FrameLayout.putU32(b, base + FrameLayout.FrameHeader.MAGIC, FrameLayout.MAGIC);
        FrameLayout.putU32(b, base + FrameLayout.FrameHeader.VERSION, FrameLayout.VERSION);
        FrameLayout.putU32(b, base + FrameLayout.FrameHeader.FRAME_INDEX, frameIndex);
        FrameLayout.putU32(b, base + FrameLayout.FrameHeader.BYTE_SIZE, FrameLayout.FrameData.SIZE);

        int cam = base + FrameLayout.FrameData.CAMERA;
        FrameLayout.putF32(b, cam + FrameLayout.CameraData.POSITION + FrameLayout.Vec3.X, (float) px);
        FrameLayout.putF32(b, cam + FrameLayout.CameraData.POSITION + FrameLayout.Vec3.Y, (float) py);
        FrameLayout.putF32(b, cam + FrameLayout.CameraData.POSITION + FrameLayout.Vec3.Z, (float) pz);
        FrameLayout.putF32(b, cam + FrameLayout.CameraData.GAME_TIME, gameTime);
        FrameLayout.putU32(b, cam + FrameLayout.CameraData.WEATHER, weather);

        int vp = base + FrameLayout.FrameData.VIEWPORT;
        FrameLayout.putI32(b, vp + FrameLayout.Rect.WIDTH, width);
        FrameLayout.putI32(b, vp + FrameLayout.Rect.HEIGHT, height);
    }
}
