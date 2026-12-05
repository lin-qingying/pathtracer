package com.minecraftpathtracer.client.terrain;

import java.util.List;

import com.minecraftpathtracer.client.PathTracerClient;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.pipeline.ColorTargetState;
import com.mojang.renderpearl.api.pipeline.CompiledRenderPipeline;
import com.mojang.renderpearl.api.pipeline.PrimitiveTopology;
import com.mojang.renderpearl.api.pipeline.RenderPipeline;
import com.mojang.renderpearl.api.vertex.VertexFormat;
import com.mojang.blaze3d.systems.RenderSystem;

import net.minecraft.client.renderer.BindGroupLayouts;
import net.minecraft.client.renderer.RenderPipelines;
import net.minecraft.resources.Identifier;

/**
 * The terrain renderer's own pipeline: the vertex format of the greedy-merged
 * mesh, and a shader that tiles a sprite across a merged quad.
 *
 * It is registered through {@code RenderPipelines.requiredPipelines()} (see
 * {@code TerrainPipelinesMixin}) so the vanilla shader reload compiles it
 * together with every other pipeline, gets the same hot-reload treatment, and
 * lands in the same {@code PipelineCache} that {@link RenderSystem} reads from.
 * Compiling it separately would mean owning a second cache and a second reload
 * path - two things that can drift apart.
 *
 * Attachment state (colour targets, depth, culling) is copied from the vanilla
 * solid-terrain pipeline rather than hardcoded: it must match the level render
 * pass exactly, and that is a property of the pass, not of this renderer.
 */
public final class TerrainPipeline {

    public static final Identifier LOCATION =
            Identifier.parse("minecraft-pathtracer:terrain");
    private static final Identifier SHADER =
            Identifier.parse("minecraft-pathtracer:core/terrain");

    /**
     * Mirrors mcptracer::world::TerrainVertex byte for byte (36 bytes):
     * pos3f + tileUv2f + atlasRect4xunorm16 + color4xunorm8 + light2xi16.
     * The element names have to match the {@code in} names in terrain.vsh.
     */
    public static final VertexFormat VERTEX_FORMAT = VertexFormat.builder(0)
            .addAttribute("Position", GpuFormat.RGB32_FLOAT)
            .addAttribute("UV0", GpuFormat.RG32_FLOAT)
            .addAttribute("UV1", GpuFormat.RGBA16_UNORM)
            .addAttribute("Color", GpuFormat.RGBA8_UNORM)
            .addAttribute("UV2", GpuFormat.RG16_SINT)
            .build();

    private static RenderPipeline pipeline;
    private static boolean buildFailed;

    private TerrainPipeline() {}

    /**
     * The pipeline, or {@code null} if it could not be built. Building touches
     * {@link RenderPipelines}, whose static initializer builds every vanilla
     * pipeline, so it happens on first use instead of in this class's static
     * initializer: the caller may itself be inside {@link RenderPipelines}.
     */
    public static synchronized RenderPipeline pipelineOrNull() {
        if (pipeline != null || buildFailed) {
            return pipeline;
        }
        try {
            pipeline = build();
        } catch (Throwable t) {
            buildFailed = true;
            PathTracerClient.LOGGER.error(
                    "[terrain] could not build the terrain pipeline; the world stays vanilla", t);
        }
        return pipeline;
    }

    /** Compiled by the shader reload; null until that has run. */
    public static CompiledRenderPipeline compiled() {
        RenderPipeline rp = pipelineOrNull();
        return rp == null ? null : RenderSystem.getCompiledPipelineNullable(rp);
    }

    private static RenderPipeline build() {
        // The vanilla solid-terrain pipeline draws the same pass, so its target
        // state is the one this pipeline has to match.
        RenderPipeline solid = RenderPipelines.SOLID_TERRAIN;

        RenderPipeline.Builder b = RenderPipeline.builder()
                .withLocation(LOCATION)
                // Same bind groups the vanilla terrain shader declares. The
                // global ones (Globals / Projection / Fog) are set once for the
                // level pass; setPipeline() replays everything the pass holds.
                .withBindGroupLayout(BindGroupLayouts.GLOBALS)
                .withBindGroupLayout(BindGroupLayouts.FOG)
                .withBindGroupLayout(BindGroupLayouts.SAMPLER0)
                .withBindGroupLayout(BindGroupLayouts.SAMPLER2)
                .withBindGroupLayout(BindGroupLayouts.PROJECTION)
                .withBindGroupLayout(BindGroupLayouts.TERRAIN_INFO)
                .withVertexBinding(0, VERTEX_FORMAT)
                .withPrimitiveTopology(PrimitiveTopology.QUADS)
                .withVertexShader(SHADER)
                .withFragmentShader(SHADER)
                .withCull(solid.isCull())
                .withDepthStencilState(solid.getDepthStencilState());

        List<ColorTargetState> targets = solid.getColorTargetStates();
        for (int i = 0; i < targets.size(); i++) {
            b.withColorTargetState(i, targets.get(i));
        }
        return b.build();
    }
}
