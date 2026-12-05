package com.minecraftpathtracer.client;

import com.minecraftpathtracer.client.mixin.FrontendGpuDeviceAccessor;
import com.minecraftpathtracer.client.mixin.FrontendGpuSurfaceAccessor;
import com.minecraftpathtracer.client.mixin.VulkanGpuSurfaceAccessor;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.api.device.GpuDevice;
import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.backend.api.GpuDeviceBackend;
import com.mojang.renderpearl.backend.api.GpuSurfaceBackend;
import com.mojang.renderpearl.backend.vulkan.VulkanDevice;
import com.mojang.renderpearl.backend.vulkan.VulkanGpuSurface;
import com.mojang.renderpearl.backend.vulkan.VulkanQueue;
import com.mojang.renderpearl.frontend.FrontendGpuDevice;
import com.mojang.renderpearl.frontend.FrontendGpuSurface;
import net.minecraft.client.Minecraft;

/**
 * Runtime bridge from renderpearl (MC 26.3) to our compose path.
 *
 * Uses Mixin @Accessor for the private backend/swapchain fields (works under
 * the module system without --add-opens) and public LWJGL address() for the
 * VkDevice / VkQueue handle values. On the OpenGL backend this is a no-op.
 */
public final class RenderpearlRuntime {
    private RenderpearlRuntime() {}

    private static VulkanGpuSurfaceAccessor surface = null;
    private static boolean failed = false;

    /** Called from the P1 takeover hook when handles are missing. */
    public static synchronized boolean ensureInstalled() {
        if (PathTracerTakeover.RuntimeHandles.ready()) return true;
        if (failed) return false;
        try {
            GpuDevice device = RenderSystem.getDevice();
            if (!(device instanceof FrontendGpuDevice frontend)) {
                return fail("device is not FrontendGpuDevice");
            }
            GpuDeviceBackend backend =
                    ((FrontendGpuDeviceAccessor) frontend).pathtracer$backend();
            if (!(backend instanceof VulkanDevice vkDevice)) {
                return fail("backend is not Vulkan (OpenGL path unsupported)");
            }
            VulkanQueue queue = vkDevice.graphicsQueue();
            long instanceHandle = vkDevice.instance().vkInstance().address();
            long deviceHandle = vkDevice.vkDevice().address();
            long queueHandle = queue.vkQueue().address();
            int family = queue.queueFamilyIndex();

            GpuSurface gpuSurface = Minecraft.getInstance().windowSurface();
            if (!(gpuSurface instanceof FrontendGpuSurface frontendSurface)) {
                return fail("surface is not FrontendGpuSurface");
            }
            GpuSurfaceBackend sb =
                    ((FrontendGpuSurfaceAccessor) frontendSurface).pathtracer$backend();
            if (!(sb instanceof VulkanGpuSurface)) {
                return fail("surface backend is not Vulkan");
            }
            surface = (VulkanGpuSurfaceAccessor) sb;
            if (!currentImageValid()) return false;

            int w = surface.pathtracer$swapchainWidth();
            int h = surface.pathtracer$swapchainHeight();
            int fmt = surface.pathtracer$swapchainImageFormat();
            if (!currentImageValid()) return false;
            long image = surface.pathtracer$swapchainImages()
                    .getLong(surface.pathtracer$currentImageIndex());
            PathTracerTakeover.RuntimeHandles.install(
                    instanceHandle, deviceHandle, queueHandle, family,
                    image, w, h, fmt);
            if (!PathTracerTakeover.RuntimeHandles.ready()) {
                return fail("compose init rejected handles");
            }
            refresh();  // native target already installed with this frame's image
            PathTracerClient.LOGGER.info(
                    "[M3] runtime handles: device=0x{} queue=0x{} family={} {}x{} fmt={}",
                    Long.toHexString(deviceHandle), Long.toHexString(queueHandle),
                    family, w, h, fmt);
            return true;
        } catch (Throwable t) {
            return fail(t.toString());
        }
    }

    /**
     * The swapchain image index changes after every acquire; keep the native
     * compose target in sync. Returns false during startup / after reconfigure.
     */
    public static synchronized boolean refresh() {
        if (surface == null || !currentImageValid()) return false;
        try {
            long image = surface.pathtracer$swapchainImages()
                    .getLong(surface.pathtracer$currentImageIndex());
            return PathTracerTakeover.RuntimeHandles.refreshTarget(image,
                    surface.pathtracer$swapchainWidth(),
                    surface.pathtracer$swapchainHeight(),
                    surface.pathtracer$swapchainImageFormat());
        } catch (Throwable t) {
            return fail(t.toString());
        }
    }

    private static boolean currentImageValid() {
        int idx = surface.pathtracer$currentImageIndex();
        return idx >= 0 && idx < surface.pathtracer$swapchainImages().size();
    }

    private static boolean fail(String message) {
        if (!failed) {
            PathTracerClient.LOGGER.warn("[M3] renderpearl bridge disabled: {}", message);
            failed = true;
        }
        return false;
    }
}
