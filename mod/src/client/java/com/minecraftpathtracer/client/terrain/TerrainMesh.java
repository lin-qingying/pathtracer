package com.minecraftpathtracer.client.terrain;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

import com.minecraftpathtracer.bridge.SectionBridge;
import com.minecraftpathtracer.client.PathTracerClient;
import com.minecraftpathtracer.client.PathTracerConfig;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.buffers.GpuBuffer;

/**
 * Owns the GPU copy of the native section mesh.
 *
 * The native side meshes the world it was fed into greedy-merged quads, in this
 * renderer's own vertex format (see {@link #VERTEX_BYTES}): the vanilla
 * vertex format cannot express a quad that repeats its sprite, which is what
 * merging needs. This class pulls that CPU mesh out and uploads it as one
 * game-device buffer, so the whole world is a single draw instead of one draw
 * per section — which is the point of owning the geometry.
 *
 * Remeshing and uploading are separate steps on purpose. Streaming the world in
 * re-meshes a few sections every frame; uploading re-exports the whole CPU mesh,
 * so it is done only once the world is fully collected.
 */
public final class TerrainMesh {

    /**
     * pos3f + tileUv2f + atlasRect4xunorm16 + color4xunorm8 + light2xi16.
     * Mirrors mcptracer::world::TerrainVertex; 9 floats exactly, so the JNI
     * export is a flat memcpy of the native mesh.
     */
    public static final int VERTEX_BYTES = 36;

    // Guards against a single allocation blowing up. At view distance 32 the
    // merged world is ~24.5M vertices (841 MiB) in one buffer: one allocation,
    // one draw, and 841 MiB of a 4-6 GiB card. Frustum culling and LOD are what
    // bring that down; incremental per-section upload is what removes the
    // whole-buffer rewrite when a single block changes. Until one of those
    // lands, this cap is the "does it fit at all" check and the log line prints
    // the real number when it does not.
    private static final int MAX_UPLOAD_VERTICES =
            Integer.getInteger("pathtracer.terrain.maxUploadVertices", 32_000_000);

    private static GpuBuffer vertexBuffer;
    // The buffer replaced by the last upload. It is closed one upload later, not
    // immediately: the frame that is currently in flight may still reference it,
    // and destroying a buffer a submitted command buffer reads is a GPU fault,
    // not a glitch (it shows up as VK_ERROR_DEVICE_LOST).
    private static GpuBuffer retiredBuffer;
    private static int vertexCount;
    private static long uploadedRevision = -1;
    private static long revisionChangedNs;
    private static ByteBuffer scratch;
    private static int uploads;
    private static boolean loggedMismatch;
    private static boolean loggedOversize;
    private static long lastSeenRevision = -1;

    // A rebuild has to wait until the mesh stops changing. Streaming the world in
    // re-meshes a few sections every frame, and re-exporting 20M vertices at that
    // rate is both useless (the next frame changes it again) and expensive.
    private static final long SETTLE_NANOS = 750_000_000L;

    private TerrainMesh() {}

    /**
     * Re-meshes at most {@code maxSections} dirty sections. Bounded so streaming
     * the world in cannot stall the render thread.
     *
     * @return sections actually re-meshed; {@code maxSections} means there is
     *         still a backlog, so callers must not upload yet.
     */
    public static int remesh(int maxSections) {
        if (!SectionBridge.available() || !PathTracerConfig.enabled()) {
            return 0;
        }
        return Math.max(0, SectionBridge.nativeRebuildTerrainMesh(maxSections));
    }

    /** Uploads the CPU mesh when it changed since the last upload. */
    public static void uploadIfChanged() {
        if (!SectionBridge.available() || !PathTracerConfig.enabled()) {
            return;
        }
        long revision = SectionBridge.nativeTerrainMeshRevision();
        if (revision == uploadedRevision) {
            return;
        }
        // Wait for the mesh to settle before paying for a full re-export.
        long now = System.nanoTime();
        if (revision != lastSeenRevision) {
            lastSeenRevision = revision;
            revisionChangedNs = now;
            return;
        }
        if (now - revisionChangedNs < SETTLE_NANOS) {
            return;
        }
        int count = SectionBridge.nativeTerrainMeshVertexCount();
        if (count <= 0) {
            return;
        }
        if (count > MAX_UPLOAD_VERTICES) {
            if (!loggedOversize) {
                loggedOversize = true;
                long bytes = (long) count * VERTEX_BYTES;
                PathTracerClient.LOGGER.warn(
                        "[terrain] mesh has {} vertices ({} MiB), above the {} vertex "
                                + "single-buffer limit; incremental upload required",
                        count, bytes / (1024 * 1024), MAX_UPLOAD_VERTICES);
            }
            return;
        }
        // A single GpuBuffer takes an int byte size; keep the multiply in long
        // and refuse rather than wrap.
        long byteCount = (long) count * VERTEX_BYTES;
        if (byteCount > Integer.MAX_VALUE) {
            if (!loggedOversize) {
                loggedOversize = true;
                PathTracerClient.LOGGER.warn(
                        "[terrain] mesh is {} MiB, above the single-buffer byte limit",
                        byteCount / (1024 * 1024));
            }
            return;
        }
        int bytes = (int) byteCount;
        if (scratch == null || scratch.capacity() < bytes) {
            // Direct + native order: the native side memcpy's raw vertices.
            scratch = ByteBuffer.allocateDirect(bytes).order(ByteOrder.nativeOrder());
        }
        scratch.clear();
        int written = SectionBridge.nativeCopyTerrainMesh(scratch);
        if (written != count) {
            if (!loggedMismatch) {
                loggedMismatch = true;
                PathTracerClient.LOGGER.warn(
                        "[terrain] mesh export mismatch: wrote {} of {} vertices", written, count);
            }
            return;
        }
        scratch.limit(bytes);

        if (retiredBuffer != null) {
            retiredBuffer.close();
            retiredBuffer = null;
        }
        if (vertexBuffer != null) {
            retiredBuffer = vertexBuffer;
        }
        vertexBuffer = RenderSystem.getDevice().createBuffer(
                () -> "terrain-mesh",
                GpuBuffer.USAGE_VERTEX,
                scratch);
        vertexCount = count;
        uploadedRevision = revision;
        uploads++;
        int faces = SectionBridge.nativeTerrainFaceCount();
        int quads = count / 4;
        PathTracerClient.LOGGER.info(
                "[terrain] mesh upload #{}: {} faces -> {} quads ({}x), "
                        + "{} vertices, {} MiB",
                uploads, faces, quads,
                quads > 0 ? String.format("%.2f", (double) faces / (double) quads) : "-",
                count, bytes / (1024 * 1024));
    }

    public static GpuBuffer vertexBuffer() {
        return vertexBuffer;
    }

    public static int vertexCount() {
        return vertexCount;
    }

    public static long uploadedRevision() {
        return uploadedRevision;
    }

    public static void close() {
        if (retiredBuffer != null) {
            retiredBuffer.close();
            retiredBuffer = null;
        }
        if (vertexBuffer != null) {
            vertexBuffer.close();
            vertexBuffer = null;
        }
        vertexCount = 0;
        uploadedRevision = -1;
        lastSeenRevision = -1;
        revisionChangedNs = 0;
        scratch = null;
        uploads = 0;
        loggedMismatch = false;
        loggedOversize = false;
    }
}
