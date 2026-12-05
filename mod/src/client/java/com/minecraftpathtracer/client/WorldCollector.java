package com.minecraftpathtracer.client;

import java.nio.ByteBuffer;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.Map;
import java.util.Set;

import com.minecraftpathtracer.bridge.SectionBridge;
import com.minecraftpathtracer.bridge.SectionWriters;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import com.minecraftpathtracer.client.terrain.TerrainMesh;

import net.minecraft.client.Minecraft;
import net.minecraft.core.BlockPos;
import net.minecraft.core.SectionPos;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.LevelChunkSection;

/**
 * Mirrors the vanilla client's world into the native SectionManager via the
 * SectionFull / SectionDelta IDL channel.
 *
 * Data flow:
 *   LevelExtractor.blockChanged / setSectionDirtyWithNeighbors  (P5 hooks)
 *     -> onBlockChanged / onSectionDirty   (record pending changes)
 *     -> sync()                            (called at render level HEAD)
 *         -> stream the world in: scan a few chunks and push a few sections
 *            per frame, nearest chunks first (never a one-shot full scan)
 *         -> afterwards: drain pending changes (SectionDelta)
 *
 * The whole render-distance world is collected, but the work is spread over
 * many frames: pushing 4000+ sections in one frame stalls the render thread for
 * seconds and was measured to hang the driver at view distance 32.
 *
 * The buffer format is the generated FrameLayout; native parses the same
 * structs from frame_generated.h. Asserted end-to-end by the offline test.
 */
public final class WorldCollector {

    private static final int MAX_DELTA_UPDATES = 64;

    // Per-frame budgets. These are the knobs that decide whether streaming the
    // world in stays smooth: reading a section is 4096 block lookups, meshing it
    // is another 4096, so both have to be bounded. Override with
    // -Dpathtracer.collect.push=<n> when tuning.
    private static final int MAX_SCAN_CHUNKS_PER_FRAME = 24;
    private static final int MAX_PUSH_PER_FRAME =
            Integer.getInteger("pathtracer.collect.push", 16);
    private static final int MAX_REMESH_PER_FRAME =
            Integer.getInteger("pathtracer.collect.remesh", 16);
    private static final int MAX_DIRTY_PER_FRAME = 16;

    // Hard stop if the world keeps reporting new sections (runaway mods/exploits).
    private static final int MAX_KNOWN_SECTIONS = 40000;
    // A finished scan only covers the chunks the client had loaded at the time.
    // Chunks beyond the server's view distance never load at all, so waiting for
    // them is waiting forever: a full pass is a scan of ~4225 chunks and the
    // world is already playable without them. Three retries covers the slow
    // tail of world load; everything after that arrives through the dirty
    // section hooks.
    private static final int MAX_SCAN_RETRIES = 3;

    // Bridge guard: when the native bridge is not ready, every push fails and the
    // collector used to retry forever — 362k "SectionFull rejected rc=-1" lines
    // in one session and a dead render thread. Once this many consecutive
    // pushes fail we stop pushing until the native side reports ready again.
    private static final int MAX_CONSECUTIVE_FAILURES = 8;
    private static int consecutiveFailures;
    private static boolean suspended;
    private static int suppressedPushLogs;

    // Pending block changes: sectionKey -> (localIndex -> blockId).
    private static final Map<Long, Map<Integer, Integer>> pending = new HashMap<>();
    // Sections flagged dirty without per-block info (full re-push required).
    private static final Set<Long> dirtySections = new HashSet<>();
    // Sections the native side already holds (have received a SectionFull).
    private static final Set<Long> knownSections = new HashSet<>();

    // Streaming state. Chunks are scanned nearest-first; sections found in them
    // are queued and pushed within the same per-frame budget.
    private static final ArrayDeque<Long> inbox = new ArrayDeque<>();
    private static final Set<Long> queued = new HashSet<>();
    private static int[] scanDx = new int[0];
    private static int[] scanDz = new int[0];
    private static int scanPos;
    private static boolean scanDone;
    private static int scanRadius = -1;
    private static int scanCenterCx;
    private static int scanCenterCz;
    private static boolean backfill;

    private static boolean fullSyncDone;
    private static int sectionsSent;
    private static long lastProgressLogNs;
    private static long lastScanRetryNs;
    private static int scanRetries;
    private static int nullChunks;

    // Streaming cost sampling (logged once per second while collecting).
    private static long pushNanos;
    private static long remeshNanos;
    private static long windowStartNs;
    private static int lastSectionsSent;

    private WorldCollector() {}

    /** P5 hook: LevelExtractor.blockChanged(BlockPos, int). */
    public static void onBlockChanged(BlockPos pos) {
        Minecraft mc = Minecraft.getInstance();
        if (mc.level == null || !fullSyncDone) {
            // Streaming will pick the section up when it reaches this chunk.
            return;
        }
        int sx = SectionPos.blockToSectionCoord(pos.getX());
        int sy = SectionPos.blockToSectionCoord(pos.getY());
        int sz = SectionPos.blockToSectionCoord(pos.getZ());
        if (!withinCollectRadius(sx, sy, sz)) return;
        long key = SectionPos.asLong(sx, sy, sz);
        if (!knownSections.contains(key)) {
            dirtySections.add(key);
            return;
        }
        var state = mc.level.getBlockState(pos);
        int id = state.isAir() ? BlockPalette.AIR : BlockPalette.idOf(state);
        int localIndex = localIndexOf(pos.getX() & 15, pos.getY() & 15, pos.getZ() & 15);
        pending.computeIfAbsent(key, k -> new HashMap<>()).put(localIndex, id);
    }

    /** P5 hook: LevelExtractor.setSectionDirtyWithNeighbors / setSectionDirty. */
    public static void onSectionDirty(int sx, int sy, int sz) {
        if (!fullSyncDone || !withinCollectRadius(sx, sy, sz)) return;
        dirtySections.add(SectionPos.asLong(sx, sy, sz));
    }

    private static boolean withinCollectRadius(int sx, int sy, int sz) {
        Minecraft mc = Minecraft.getInstance();
        if (mc.player == null || scanRadius <= 0) return false;
        int pcx = SectionPos.blockToSectionCoord(mc.player.getBlockX());
        int pcz = SectionPos.blockToSectionCoord(mc.player.getBlockZ());
        return Math.abs(sx - pcx) <= scanRadius && Math.abs(sz - pcz) <= scanRadius;
    }

    /**
     * Render-thread entry. Advances the stream / drains pending changes within
     * the per-frame budget. Never throws; native errors are logged and degrade
     * to a full section re-push.
     */
    public static void sync() {
        if (RendererSessionState.blocksVanillaWorld()) {
            return;
        }
        Minecraft mc = Minecraft.getInstance();
        if (mc.level == null) {
            return;
        }
        if (suspended) {
            // Native bridge is unusable; do not churn the render thread.
            return;
        }

        int radius = collectRadius(mc);

        if (!fullSyncDone) {
            streamInitial(mc, radius);
        } else {
            streamBackfill(mc, radius);
        }

        long t0 = System.nanoTime();
        int remeshed = TerrainMesh.remesh(MAX_REMESH_PER_FRAME);
        remeshNanos += System.nanoTime() - t0;
        // A full re-export costs the whole mesh, so only upload when the world
        // is settled and no dirty section is still waiting to be meshed.
        boolean backlog = remeshed >= MAX_REMESH_PER_FRAME;
        if (fullSyncDone && !backfill && !backlog) {
            TerrainMesh.uploadIfChanged();
        }
        drain(mc);

        if (!fullSyncDone || backfill) {
            logStreamCost();
        }
    }

    /** True once the first pass over the render-distance world finished. */
    public static boolean syncComplete() {
        return fullSyncDone && !backfill;
    }

    private static void streamInitial(Minecraft mc, int radius) {
        if (scanRadius != radius || scanDx.length == 0) {
            prepareScan(mc, radius);
        }
        scanStep(mc);
        pushStep(mc);

        if (!scanDone || !inbox.isEmpty()) {
            logProgress();
            return;
        }
        // A finished scan only means "every chunk that was loaded at the time".
        // View-distance chunks stream in over several seconds, so an empty pass
        // early in world load must not be treated as a complete world.
        if (nullChunks > 0 && maybeRescan()) {
            return;
        }
        if (knownSections.isEmpty()) {
            return;
        }
        fullSyncDone = true;
        PathTracerClient.LOGGER.info("[terrain] world collected: {} sections, radius {}"
                        + " ({} missing chunks skipped after {} retries)",
                knownSections.size(), radius, nullChunks, scanRetries);
    }

    private static void streamBackfill(Minecraft mc, int radius) {
        boolean moved = playerChangedChunk(mc);
        if (moved || radius != scanRadius) {
            prepareScan(mc, radius);
            backfill = true;
        }
        if (!backfill) {
            // Do not rescan here. A rescan re-walks the whole radius, and every
            // section it re-pushes bumps the mesh revision, which re-exports and
            // re-uploads the entire world mesh (~620 MiB). Chunks that stream in
            // later are picked up by the dirty-section hooks instead.
            return;
        }
        scanStep(mc);
        pushStep(mc);
        if (scanDone && inbox.isEmpty()) {
            backfill = false;
            PathTracerClient.LOGGER.info("[terrain] backfill done: {} sections",
                    knownSections.size());
        }
    }

    /** Restarts the scan when the previous pass hit chunks that were not loaded. */
    private static boolean maybeRescan() {
        if (nullChunks <= 0 || scanRetries >= MAX_SCAN_RETRIES) {
            return false;
        }
        long now = System.nanoTime();
        if (now - lastScanRetryNs < 1_000_000_000L) {
            return false;
        }
        lastScanRetryNs = now;
        scanRetries++;
        restartScan();
        return true;
    }

    private static void restartScan() {
        scanPos = 0;
        scanDone = false;
        nullChunks = 0;
    }

    private static int collectRadius(Minecraft mc) {
        // Match the render distance: the takeover has to cover what the player
        // can see, otherwise terrain disappears at the edge of the near field.
        int configured = mc.options.getEffectiveRenderDistance();
        return Math.max(2, Math.min(32, configured));
    }

    private static boolean playerChangedChunk(Minecraft mc) {
        if (mc.player == null) return false;
        return SectionPos.blockToSectionCoord(mc.player.getBlockX()) != scanCenterCx
                || SectionPos.blockToSectionCoord(mc.player.getBlockZ()) != scanCenterCz;
    }

    // ------------------------------------------------------------------
    // Streaming
    // ------------------------------------------------------------------

    private static void prepareScan(Minecraft mc, int radius) {
        scanCenterCx = mc.player == null ? 0 : SectionPos.blockToSectionCoord(mc.player.getBlockX());
        scanCenterCz = mc.player == null ? 0 : SectionPos.blockToSectionCoord(mc.player.getBlockZ());
        buildScanOrder(radius);
        scanRadius = radius;
        scanRetries = 0;
        restartScan();
        inbox.clear();
        queued.clear();
    }

    /** Chunk offsets sorted by distance so the near field is meshed first. */
    private static void buildScanOrder(int radius) {
        int side = radius * 2 + 1;
        int n = side * side;
        long[] keys = new long[n];
        int k = 0;
        for (int dz = -radius; dz <= radius; dz++) {
            for (int dx = -radius; dx <= radius; dx++) {
                int i = dz + radius;
                int j = dx + radius;
                keys[k++] = ((long) (dx * dx + dz * dz) << 32)
                        | ((long) i * side + j);
            }
        }
        Arrays.sort(keys);
        scanDx = new int[n];
        scanDz = new int[n];
        for (int i = 0; i < n; i++) {
            int idx = (int) (keys[i] & 0xFFFFFFFFL);
            scanDx[i] = idx % side - radius;
            scanDz[i] = idx / side - radius;
        }
    }

    private static void scanStep(Minecraft mc) {
        if (scanDone) {
            return;
        }
        int len = scanDx.length;
        int end = Math.min(scanPos + MAX_SCAN_CHUNKS_PER_FRAME, len);
        for (; scanPos < end; scanPos++) {
            int cx = scanCenterCx + scanDx[scanPos];
            int cz = scanCenterCz + scanDz[scanPos];
            LevelChunk chunk = mc.level.getChunkSource().getChunkNow(cx, cz);
            if (chunk == null) {
                nullChunks++;
                continue;
            }
            queueChunkSections(mc, chunk);
        }
        if (scanPos >= len) {
            scanDone = true;
        }
    }

    private static void queueChunkSections(Minecraft mc, LevelChunk chunk) {
        LevelChunkSection[] sections = chunk.getSections();
        int baseSy = SectionPos.blockToSectionCoord(mc.level.getMinSectionY());
        int cx = chunk.getPos().x();
        int cz = chunk.getPos().z();
        for (int i = 0; i < sections.length; i++) {
            if (sections[i].hasOnlyAir()) continue;
            int sy = baseSy + i;
            long key = SectionPos.asLong(cx, sy, cz);
            if (knownSections.contains(key)) continue;
            if (knownSections.size() + queued.size() >= MAX_KNOWN_SECTIONS) {
                return;
            }
            if (queued.add(key)) {
                inbox.add(key);
            }
        }
    }

    private static void pushStep(Minecraft mc) {
        long t0 = System.nanoTime();
        int budget = MAX_PUSH_PER_FRAME;
        while (budget-- > 0 && !inbox.isEmpty() && !suspended) {
            long key = inbox.poll();
            queued.remove(key);
            SectionPos sp = SectionPos.of(key);
            pushFull(mc, sp.getX(), sp.getY(), sp.getZ());
        }
        pushNanos += System.nanoTime() - t0;
        if (suspended) {
            inbox.clear();
            queued.clear();
        }
    }

    private static void logProgress() {
        long now = System.nanoTime();
        if (now - lastProgressLogNs < 2_000_000_000L) return;
        lastProgressLogNs = now;
        PathTracerClient.LOGGER.info(
                "[terrain] collecting: {} sections, {} queued, chunks {}/{}",
                knownSections.size(), inbox.size(), scanPos, scanDx.length);
    }

    /** Per-second cost of streaming, so the budget can be tuned from data. */
    private static void logStreamCost() {
        long now = System.nanoTime();
        if (windowStartNs == 0) {
            windowStartNs = now;
            lastSectionsSent = sectionsSent;
            return;
        }
        long elapsed = now - windowStartNs;
        if (elapsed < 1_000_000_000L) return;
        double seconds = elapsed / 1e9;
        double perSecond = (sectionsSent - lastSectionsSent) / seconds;
        PathTracerClient.LOGGER.info(
                "[terrain] stream cost: push {} ms/s, remesh {} ms/s, {} sections/s",
                String.format("%.1f", pushNanos / 1e6),
                String.format("%.1f", remeshNanos / 1e6),
                String.format("%.0f", perSecond));
        pushNanos = 0;
        remeshNanos = 0;
        windowStartNs = now;
        lastSectionsSent = sectionsSent;
    }

    /**
     * Called when the native bridge becomes ready. Clears the suspension so the
     * next sync() re-pushes the world.
     */
    public static void onNativeReady() {
        suspended = false;
        consecutiveFailures = 0;
        suppressedPushLogs = 0;
        fullSyncDone = false;
        knownSections.clear();
        inbox.clear();
        queued.clear();
        scanRadius = -1;
    }

    public static boolean suspended() {
        return suspended;
    }

    public static int sectionsSent() {
        return sectionsSent;
    }

    public static void reset() {
        pending.clear();
        dirtySections.clear();
        knownSections.clear();
        inbox.clear();
        queued.clear();
        fullSyncDone = false;
        backfill = false;
        scanRadius = -1;
        scanDx = new int[0];
        scanDz = new int[0];
        scanPos = 0;
        scanDone = false;
        scanRetries = 0;
        nullChunks = 0;
        sectionsSent = 0;
        consecutiveFailures = 0;
        suspended = false;
        suppressedPushLogs = 0;
    }

    // ------------------------------------------------------------------
    // Section push
    // ------------------------------------------------------------------

    private static void pushFull(Minecraft mc, int sx, int sy, int sz) {
        if (suspended) {
            return;
        }
        long key = SectionPos.asLong(sx, sy, sz);
        byte[] blocks = new byte[4096];
        if (!readSection(mc, sx, sy, sz, blocks)) {
            // Chunk unloaded between queueing and pushing. Skip it: the next
            // backfill pass picks it up again.
            queued.remove(key);
            return;
        }
        // Native SectionManager keys sections by their BLOCK-space origin
        // (multiples of 16), matching buildSectionMesh/getBlock. section_x in
        // the IDL therefore carries the origin, not the chunk coordinate.
        ByteBuffer buf = SectionWriters.writeFull(sx * 16, sy * 16, sz * 16, blocks);
        int rc = SectionBridge.nativeSetSectionFull(buf);
        if (rc == 0) {
            knownSections.add(key);
            sectionsSent++;
            consecutiveFailures = 0;
        } else {
            onPushFailure("SectionFull", rc, sx, sy, sz);
        }
    }

    /**
     * Failure policy: the first few failures are logged verbatim, then we stop
     * logging and suspend the collector entirely. A permanently broken bridge
     * must never turn into per-frame log spam on the render thread.
     */
    private static void onPushFailure(String what, int rc, int sx, int sy, int sz) {
        consecutiveFailures++;
        if (suppressedPushLogs < 3) {
            PathTracerClient.LOGGER.error(
                    "[M2.2] {} rejected rc={} at ({},{},{})", what, rc, sx, sy, sz);
            suppressedPushLogs++;
        }
        if (consecutiveFailures >= MAX_CONSECUTIVE_FAILURES) {
            suspended = true;
            pending.clear();
            dirtySections.clear();
            PathTracerClient.LOGGER.warn(
                    "[M2.2] world collector suspended after {} consecutive native "
                            + "failures (last rc={}); it resumes when the bridge reports ready",
                    consecutiveFailures, rc);
        }
    }

    /**
     * Reads one section into blocks4096 [x + 16*z + 256*y] (y-major).
     * Returns false when the chunk is not loaded (caller must not mark the
     * section as known).
     */
    private static boolean readSection(Minecraft mc, int sx, int sy, int sz, byte[] out) {
        LevelChunk chunk = mc.level.getChunkSource().getChunkNow(sx, sz);
        if (chunk == null) {
            return false;
        }
        LevelChunkSection[] sections = chunk.getSections();
        int idx = sy - SectionPos.blockToSectionCoord(mc.level.getMinSectionY());
        if (idx < 0 || idx >= sections.length) {
            return true;  // stays all-air
        }
        LevelChunkSection section = sections[idx];
        for (int y = 0; y < 16; y++) {
            for (int z = 0; z < 16; z++) {
                for (int x = 0; x < 16; x++) {
                    var state = section.getBlockState(x, y, z);
                    out[x + 16 * z + 256 * y] = (byte) BlockPalette.idOf(state);
                }
            }
        }
        return true;
    }

    private static int localIndexOf(int x, int y, int z) {
        return x + 16 * z + 256 * y;
    }

    // ------------------------------------------------------------------
    // Delta drain
    // ------------------------------------------------------------------

    private static void drain(Minecraft mc) {
        if (dirtySections.isEmpty() && pending.isEmpty()) {
            return;
        }
        int budget = MAX_DIRTY_PER_FRAME;

        Iterator<Long> it = dirtySections.iterator();
        while (it.hasNext() && budget-- > 0) {
            long key = it.next();
            it.remove();
            SectionPos sp = SectionPos.of(key);
            pushFull(mc, sp.getX(), sp.getY(), sp.getZ());
        }
        if (budget <= 0) {
            return;
        }

        Iterator<Map.Entry<Long, Map<Integer, Integer>>> pit = pending.entrySet().iterator();
        while (pit.hasNext() && budget-- > 0) {
            Map.Entry<Long, Map<Integer, Integer>> e = pit.next();
            pit.remove();
            long key = e.getKey();
            Map<Integer, Integer> changes = e.getValue();
            SectionPos sp = SectionPos.of(key);
            if (!knownSections.contains(key) || changes.size() > MAX_DELTA_UPDATES) {
                pushFull(mc, sp.getX(), sp.getY(), sp.getZ());
                continue;
            }
            SectionWriters.beginDelta(sp.getX() * 16, sp.getY() * 16, sp.getZ() * 16);
            for (Map.Entry<Integer, Integer> u : changes.entrySet()) {
                SectionWriters.addUpdate(u.getKey(), u.getValue());
            }
            ByteBuffer buf = SectionWriters.endDelta();
            int rc = SectionBridge.nativeApplySectionDelta(buf);
            if (rc == -3) {
                // Native lost track of this section: resend as full.
                pushFull(mc, sp.getX(), sp.getY(), sp.getZ());
            } else if (rc != 0) {
                onPushFailure("SectionDelta", rc, sp.getX(), sp.getY(), sp.getZ());
            } else {
                consecutiveFailures = 0;
            }
        }
    }
}
