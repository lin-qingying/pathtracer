package com.minecraftpathtracer.client.mixin;

import java.util.ArrayList;
import java.util.List;

import com.minecraftpathtracer.client.terrain.TerrainPipeline;
import com.mojang.renderpearl.api.pipeline.RenderPipeline;

import net.minecraft.client.renderer.RenderPipelines;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * Adds the terrain pipeline to the set the shader reload compiles.
 *
 * The alternative - compiling it on the side and inserting it into the
 * {@code PipelineCache} after the fact - would need its own copy of the shader
 * source and would not be recompiled when the player changes resource packs.
 * Going through the vanilla list means our shader is loaded, compiled and
 * hot-reloaded exactly like {@code core/terrain.vsh}.
 */
@Mixin(RenderPipelines.class)
public abstract class TerrainPipelinesMixin {

    @Inject(method = "requiredPipelines", at = @At("RETURN"), cancellable = true)
    private static void pt$addTerrainPipeline(CallbackInfoReturnable<List<RenderPipeline>> cir) {
        RenderPipeline terrain = TerrainPipeline.pipelineOrNull();
        if (terrain == null) {
            // Building failed and has been logged; leave the vanilla set alone
            // rather than break the whole shader reload.
            return;
        }
        List<RenderPipeline> base = cir.getReturnValue();
        if (base.contains(terrain)) {
            return;
        }
        List<RenderPipeline> withTerrain = new ArrayList<>(base.size() + 1);
        withTerrain.addAll(base);
        withTerrain.add(terrain);
        cir.setReturnValue(withTerrain);
    }
}
