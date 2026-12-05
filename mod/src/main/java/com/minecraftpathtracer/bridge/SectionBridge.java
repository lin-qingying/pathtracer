package com.minecraftpathtracer.bridge;

/**
 * JNI surface of the native section bridge (section_bridge.dll).
 *
 * The Java collector pushes IDL SectionFull / SectionDelta buffers (direct
 * ByteBuffers in FrameLayout format) straight into the native world pipeline:
 * SectionManager -> BLAS/TLAS -> ray-query render.
 *
 * This DLL also owns the renderer for offline verification; once M3 wires the
 * swapchain interop, rendering happens inside the game process instead.
 */
public final class SectionBridge {

    /**
     * Native library availability. A missing DLL must not crash the game:
     * every caller checks {@link #available()} first, and the takeover falls
     * back to vanilla rendering.
     */
    private static final boolean LOADED;

    static {
        boolean ok;
        try {
            System.loadLibrary("section_bridge");
            ok = true;
        } catch (Throwable t) {
            org.slf4j.LoggerFactory.getLogger("minecraft-pathtracer")
                    .warn("[terrain] section_bridge unavailable: {}", t.toString());
            ok = false;
        }
        LOADED = ok;
    }

    private SectionBridge() {}

    /** False when the native DLL could not be loaded; all calls are no-ops. */
    public static boolean available() {
        return LOADED;
    }

    /** Loads world.comp.spv, creates the RT device + renderer. 0 = ok. */
    public static native int nativeInit(String spvPath);

    /**
     * terrain takeover path: creates the section store and CPU meshing only, with no
     * RT device and no renderer. The game's own device does the drawing, so
     * the (expensive) RT device must not be created here. 0 = ok.
     */
    public static native int nativeInitCpuOnly();

    /**
     * Recreates the internal render targets at the given resolution so the
     * traced frame matches the swapchain instead of the 128x128 default.
     * 0 = ok (including "already this size"), -1 = not initialized,
     * -2 = invalid size, -3 = Vulkan failure (bridge is unusable afterwards).
     */
    public static native int nativeResize(int width, int height);

    /** out: int[2] filled with the current internal width/height. */
    public static native int nativeSize(int[] out);

    public static native void nativeShutdown();

    /** buf: one IDL SectionFull (4108 bytes). 0 = ok. */
    public static native int nativeSetSectionFull(java.nio.ByteBuffer buf);

    /** buf: one IDL SectionDelta (528 bytes). 0 = ok, -3 = unknown section. */
    public static native int nativeApplySectionDelta(java.nio.ByteBuffer buf);

    /**
     * Dynamic palette entry (rare path): registers a new block color.
     * Marks all sections dirty so vertex colors re-bake on next rebuild.
     * 0 = ok, -2 = invalid id.
     */
    public static native int nativeSetPaletteColor(int id, float r, float g, float b);

    /**
     * terrain takeover path: opaque-terrain membership for one block id.
     * Hidden ids are drawn by the vanilla translucent pass instead of the
     * terrain mesh, and they do not occlude their neighbours.
     * 0 = ok, -2 = invalid id.
     */
    public static native int nativeSetBlockTerrainHidden(int id, boolean hidden);

    /**
     * terrain takeover path: per-face atlas rect for one block id.
     * face order: +X, -X, +Y, -Y, +Z, -Z; values are normalised atlas coords.
     * Ids are published before any section references them, so this does not
     * invalidate existing meshes.
     * 0 = ok, -2 = invalid id, -3 = invalid face.
     */
    public static native int nativeSetBlockFaceUv(
            int id, int face, float u0, float v0, float u1, float v1);

    public static native int nativeRebuild();

    /**
     * Terrain: re-mesh dirty sections, at most {@code maxSections} per call
     * (0 = unlimited). Returns the number of sections re-meshed, -1 if the
     * bridge is not initialized.
     */
    public static native int nativeRebuildTerrainMesh(int maxSections);

    /** Terrain: increments whenever the CPU mesh actually changes. */
    public static native long nativeTerrainMeshRevision();

    public static native int nativeRenderFrame(
            float px, float py, float pz,
            float lx, float ly, float lz);

    /** out: int[4] filled with grass/stone/wood/sky pixel counts. */
    public static native int nativeStats(int[] out);

    /** Export the rendered frame as a Win32 handle for ComposeBridge.nativeBlit. */
    public static native long nativeExportImageHandle();

    /** Copy the last RGBA frame into a direct buffer; returns byte count. */
    public static native int nativeCopyLastFrame(java.nio.ByteBuffer dst);

    public static native int nativeSaveBmp(String path);

    public static native int nativeVertexCount();

    public static native int nativeSectionCount();

    /** Terrain: exposed block faces before greedy merging (-1 if unavailable). */
    public static native int nativeTerrainFaceCount();

    /** Terrain: number of vertices in the cached CPU mesh (-1 if not initialized). */
    public static native int nativeTerrainMeshVertexCount();

    /**
     * Exports every cached CPU section mesh into a direct ByteBuffer in the
     * terrain renderer's vertex format (36 bytes per vertex, see
     * {@code TerrainMesh.VERTEX_BYTES}). Returns the vertex count written, -1 if
     * the bridge is not initialized, or -(requiredByteCount + 2) if the buffer
     * is too small (resize and retry).
     */
    public static native int nativeCopyTerrainMesh(java.nio.ByteBuffer dst);
}
