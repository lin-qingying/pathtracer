package com.minecraftpathtracer.client.mixin;

import com.mojang.renderpearl.backend.vulkan.VulkanDevice;
import com.mojang.renderpearl.backend.vulkan.VulkanGpuSurface;
import it.unimi.dsi.fastutil.longs.LongList;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** Exposes swapchain handles/state for the P9 compose path. */
@Mixin(VulkanGpuSurface.class)
public interface VulkanGpuSurfaceAccessor {
    @Accessor("device")
    VulkanDevice pathtracer$device();

    @Accessor("swapchainImages")
    LongList pathtracer$swapchainImages();

    @Accessor("currentImageIndex")
    int pathtracer$currentImageIndex();

    @Accessor("swapchainWidth")
    int pathtracer$swapchainWidth();

    @Accessor("swapchainHeight")
    int pathtracer$swapchainHeight();

    @Accessor("swapchainImageFormat")
    int pathtracer$swapchainImageFormat();
}
