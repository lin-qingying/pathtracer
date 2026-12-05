package com.minecraftpathtracer.client.terrain;

import com.minecraftpathtracer.client.PathTracerConfig;
import com.minecraftpathtracer.client.mixin.ChunkSectionsAccessors;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.blaze3d.systems.RenderSystem.AutoStorageIndexBuffer;
import com.mojang.renderpearl.api.buffers.GpuBuffer;
import com.mojang.renderpearl.api.commands.RenderPass;
import com.mojang.renderpearl.api.pipeline.CompiledRenderPipeline;
import com.mojang.renderpearl.api.pipeline.PrimitiveTopology;
import com.mojang.renderpearl.api.textures.FilterMode;
import com.mojang.renderpearl.api.textures.GpuSampler;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import net.minecraft.client.renderer.chunk.ChunkSectionsToRender;
import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

/**
 * Draws the world with the renderer's own pipeline.
 *
 * One vertex buffer, one draw call for the whole view distance: the mesh is
 * already merged, so there is no per-section draw list to build and nothing to
 * sort. The vanilla chunk renderer still runs (it owns water/glass and the
 * section data we stream from), but its opaque pass is cancelled before it can
 * issue any draw.
 *
 * Returns {@code false} when it cannot draw, and then the caller must not cancel
 * the vanilla pass - a broken pipeline has to degrade to vanilla terrain, never
 * to a missing world.
 */
public final class TerrainRenderer {
    private static final Logger LOGGER = LoggerFactory.getLogger("minecraft-pathtracer");

    private static final TerrainRenderer INSTANCE = new TerrainRenderer();
    public static TerrainRenderer instance() { return INSTANCE; }

    private boolean failed;
    private boolean loggedFailure;
    private boolean loggedFirstDraw;

    private TerrainRenderer() {}

    public boolean drawTerrain(RenderPass pass, GpuSampler chunkSampler,
                               GpuTextureView atlasView, GpuTextureView lightmapView,
                               ChunkSectionsToRender sections) {
        if (failed || sections == null) return false;
        if (!PathTracerConfig.enabled() || !PathTracerConfig.terrainTakeover()) return false;

        CompiledRenderPipeline compiled = TerrainPipeline.compiled();
        GpuBuffer vertices = TerrainMesh.vertexBuffer();
        int vertexCount = TerrainMesh.vertexCount();
        if (compiled == null) {
            // Shader reload has not compiled us yet (or it failed). Vanilla
            // keeps drawing; retrying every frame is free.
            return false;
        }
        if (vertices == null || vertexCount < 4) {
            return false;
        }

        try {
            // Same uniforms the vanilla terrain draw uses. Globals / Projection
            // / Fog are set once for the level pass and are re-applied by
            // setPipeline(); these three are per-draw.
            pass.setUniform("TerrainUniform", ((ChunkSectionsAccessors) sections).pt$terrainTransformUbo());
            pass.setUniform("Sampler0", atlasView, chunkSampler);
            GpuSampler clampLinear = RenderSystem.getSamplerCache().getClampToEdge(FilterMode.LINEAR);
            pass.setUniform("Sampler2", lightmapView, clampLinear);

            pass.setPipeline(compiled);
            pass.setVertexBuffer(0, vertices.slice());
            // The mesh stores 4 vertices per quad. Vulkan has no quad topology,
            // so the quad->triangle split comes from the shared sequential
            // index buffer, exactly like the vanilla terrain draw: index i*4+k
            // expands to triangles (0,1,2) (0,2,3).
            int indexCount = vertexCount / 4 * 6;
            AutoStorageIndexBuffer sequential =
                    RenderSystem.getSequentialBuffer(PrimitiveTopology.QUADS);
            GpuBuffer indices = sequential.getBuffer(indexCount);
            pass.setIndexBuffer(indices, sequential.type());
            pass.drawIndexed(indexCount, 1, 0, 0, 0);

            if (!loggedFirstDraw) {
                loggedFirstDraw = true;
                LOGGER.info("[terrain] world drawn by own pipeline: {} vertices in 1 draw",
                        vertexCount);
            }
            return true;
        } catch (Throwable t) {
            fail("drawTerrain: " + t);
            return false;
        }
    }

    private void fail(String message) {
        failed = true;
        if (!loggedFailure) {
            loggedFailure = true;
            LOGGER.warn("[terrain] world renderer disabled: {} (vanilla rendering continues)", message);
        }
    }
}
