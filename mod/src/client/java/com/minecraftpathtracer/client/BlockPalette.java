package com.minecraftpathtracer.client;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import com.minecraftpathtracer.bridge.SectionBridge;

import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.block.BlockStateModelSet;
import net.minecraft.client.renderer.block.dispatch.BlockStateModel;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.chunk.ChunkSectionLayer;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.Direction;
import net.minecraft.util.RandomSource;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.material.MapColor;

/**
 * Maps vanilla BlockStates to native palette ids and feeds the native side the
 * per-face atlas rect each id needs.
 *
 * The native mesh bakes one UV rect per (block id, face) pair, so the id has to
 * be assigned before meshing starts. Ids are allocated on first use and stay
 * stable for the session; the mapping is pushed through the section bridge.
 *
 * Capacity: block ids travel through the IDL as a signed byte, which caps the
 * table at 128 entries (0 = air). Anything past that shares the UNKNOWN slot —
 * the first version trades block variety for a working pipeline; widening the
 * IDL to int16 lifts the limit later.
 */
public final class BlockPalette {

    public static final int AIR = 0;
    /** Shared fallback id once the 1..126 range is exhausted. */
    public static final int UNKNOWN = 127;

    /** BlockState registry id -> palette id. Index == Block.getId(state). */
    private static int[] idByState = new int[0];
    private static int nextId = 1;
    private static boolean unknownAssigned;
    private static int overflowBlocks;

    private BlockPalette() {}

    public static int idOf(BlockState state) {
        if (state.isAir()) {
            return AIR;
        }
        int gid = Block.getId(state);
        if (gid < 0) {
            return UNKNOWN;
        }
        if (gid >= idByState.length) {
            int grown = Math.max(gid + 1, idByState.length == 0 ? 4096 : idByState.length * 2);
            idByState = Arrays.copyOf(idByState, grown);
        }
        int id = idByState[gid];
        if (id != 0) {
            return id;
        }
        return register(state, gid);
    }

    /** Resets the table (level unload / resource reload). */
    public static void reset() {
        idByState = new int[0];
        nextId = 1;
        unknownAssigned = false;
        overflowBlocks = 0;
    }

    public static int overflowBlocks() {
        return overflowBlocks;
    }

    private static int register(BlockState state, int gid) {
        int id;
        if (nextId < UNKNOWN) {
            id = nextId++;
        } else {
            if (unknownAssigned) {
                // Everything past the table shares one slot; reuse its rects.
                idByState[gid] = UNKNOWN;
                overflowBlocks++;
                return UNKNOWN;
            }
            unknownAssigned = true;
            id = UNKNOWN;
            overflowBlocks++;
        }
        idByState[gid] = id;
        try {
            boolean hidden = pushFaceUv(state, id);
            SectionBridge.nativeSetBlockTerrainHidden(id, hidden);
            pushColor(state, id);
        } catch (Throwable t) {
            PathTracerClient.LOGGER.warn("[block-palette] could not bake block {}: {}",
                    state, t.toString());
        }
        return id;
    }

    /**
     * Bakes the six face sprites into atlas rects and pushes them to native.
     * Non-cube models (stairs, slabs, fences) simply take whichever sprite each
     * direction reports; the native mesher still treats every block as a cube,
     * so those blocks look approximate until per-block models land.
     *
     * @return true when the block must stay out of the opaque terrain mesh:
     *         fluids and anything the model system gives no direction quads for,
     *         plus blocks whose quads belong to the translucent layer. Those are
     *         drawn by the vanilla pass instead, which is the only way water and
     *         glass keep their exact vanilla look and sorting.
     */
    private static boolean pushFaceUv(BlockState state, int id) {
        if (!SectionBridge.available()) {
            return false;
        }
        BlockStateModelSet models = Minecraft.getInstance().getModelManager().getBlockStateModelSet();
        BlockStateModel model = models.get(state);
        if (model == null) {
            return false;
        }
        List<BlockStateModelPart> parts = new ArrayList<>(4);
        model.collectParts(RandomSource.create(id), parts);

        TextureAtlasSprite[] perFace = new TextureAtlasSprite[6];
        boolean translucent = false;
        for (BlockStateModelPart part : parts) {
            for (Direction dir : Direction.values()) {
                int face = faceIndex(dir);
                List<BakedQuad> quads = part.getQuads(dir);
                if (quads.isEmpty()) {
                    continue;
                }
                BakedQuad quad = quads.get(0);
                if (quad.materialInfo().layer() == ChunkSectionLayer.TRANSLUCENT) {
                    translucent = true;
                }
                if (perFace[face] == null) {
                    perFace[face] = quad.materialInfo().sprite();
                }
            }
        }

        TextureAtlasSprite fallback = null;
        for (TextureAtlasSprite s : perFace) {
            if (s != null) {
                fallback = s;
                break;
            }
        }
        // No directional quads at all: a fluid (water/lava), a barrier, or some
        // other block the cube mesher cannot represent. Leave it to vanilla.
        if (fallback == null) {
            return true;
        }
        for (int face = 0; face < 6; face++) {
            TextureAtlasSprite s = perFace[face] != null ? perFace[face] : fallback;
            SectionBridge.nativeSetBlockFaceUv(id, face,
                    s.getU0(), s.getV0(), s.getU1(), s.getV1());
        }
        return translucent;
    }

    /** Flat albedo for the path tracer, which has no texture sampling yet. */
    private static void pushColor(BlockState state, int id) {
        if (!SectionBridge.available()) {
            return;
        }
        MapColor mapColor = state.getBlock().defaultMapColor();
        int rgb = mapColor == null ? 0x808080 : mapColor.col;
        SectionBridge.nativeSetPaletteColor(id,
                ((rgb >> 16) & 0xFF) / 255.0f,
                ((rgb >> 8) & 0xFF) / 255.0f,
                (rgb & 0xFF) / 255.0f);
    }

    /** Face order shared with native: +X, -X, +Y, -Y, +Z, -Z. */
    private static int faceIndex(Direction dir) {
        return switch (dir) {
            case EAST -> 0;
            case WEST -> 1;
            case UP -> 2;
            case DOWN -> 3;
            case SOUTH -> 4;
            case NORTH -> 5;
        };
    }
}
