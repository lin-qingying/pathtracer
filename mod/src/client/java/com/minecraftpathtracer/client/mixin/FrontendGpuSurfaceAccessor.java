package com.minecraftpathtracer.client.mixin;

import com.mojang.renderpearl.backend.api.GpuSurfaceBackend;
import com.mojang.renderpearl.frontend.FrontendGpuSurface;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** Exposes the concrete (Vulkan) surface backend. */
@Mixin(FrontendGpuSurface.class)
public interface FrontendGpuSurfaceAccessor {
    @Accessor("backend")
    GpuSurfaceBackend pathtracer$backend();
}
