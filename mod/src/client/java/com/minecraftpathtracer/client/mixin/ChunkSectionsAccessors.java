package com.minecraftpathtracer.client.mixin;

import com.mojang.renderpearl.api.buffers.GpuBufferSlice;
import net.minecraft.client.renderer.chunk.ChunkSectionsToRender;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** Exposes the per-frame terrain transform UBO (ModelViewMat + atlas size). */
@Mixin(ChunkSectionsToRender.class)
public interface ChunkSectionsAccessors {
    @Accessor("terrainTransformUBO")
    GpuBufferSlice pt$terrainTransformUbo();
}
