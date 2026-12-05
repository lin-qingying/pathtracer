package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.PathTracerConfig;
import com.minecraftpathtracer.client.terrain.TerrainRenderer;
import com.mojang.renderpearl.api.commands.RenderPass;
import com.mojang.renderpearl.api.textures.GpuSampler;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import net.minecraft.client.Minecraft;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.client.renderer.chunk.ChunkSectionLayerGroup;
import net.minecraft.client.renderer.chunk.ChunkSectionsToRender;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Full terrain takeover: cancel the vanilla terrain group draw and draw the terrain
 * with our own scheduler instead. Sky, entities, particles and UI stay vanilla.
 */
@Mixin(ChunkSectionsToRender.class)
public abstract class TerrainTakeoverMixin {
    @Inject(
        method = "renderGroup(Lnet/minecraft/client/renderer/chunk/ChunkSectionLayerGroup;"
               + "Lcom/mojang/renderpearl/api/commands/RenderPass;"
               + "Lcom/mojang/renderpearl/api/textures/GpuSampler;"
               + "Lcom/mojang/renderpearl/api/textures/GpuTextureView;Z)V",
        at = @At("HEAD"),
        cancellable = true
    )
    private void pt$renderGroup(ChunkSectionLayerGroup group, RenderPass pass,
                                GpuSampler sampler, GpuTextureView atlas,
                                boolean wireframe, CallbackInfo ci) {
        if (!PathTracerConfig.enabled() || !PathTracerConfig.terrainTakeover()) return;
        // We own opaque terrain. Translucent terrain stays on the vanilla
        // OIT / classic-transparency path so water and glass keep their exact
        // vanilla look and sorting.
        if (group != ChunkSectionLayerGroup.OPAQUE) {
            return;
        }
        GameRenderer gr = Minecraft.getInstance().gameRenderer;
        GpuTextureView lightmap = gr.lightmap();
        ChunkSectionsToRender self = (ChunkSectionsToRender) (Object) this;
        // Cancel only when our own draw actually went out: a pipeline that is
        // not compiled yet (or failed) must fall through to vanilla terrain
        // instead of leaving a hole in the world.
        if (TerrainRenderer.instance().drawTerrain(pass, sampler, atlas, lightmap, self)) {
            ci.cancel();
        }
    }
}
