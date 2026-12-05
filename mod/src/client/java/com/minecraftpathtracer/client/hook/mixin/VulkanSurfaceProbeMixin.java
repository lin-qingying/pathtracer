package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.present.UiDeviceCapabilityProbe;
import com.mojang.renderpearl.backend.vulkan.VulkanGpuSurface;
import java.nio.LongBuffer;
import org.lwjgl.vulkan.KHRSwapchain;
import org.lwjgl.vulkan.VK12;
import org.lwjgl.vulkan.VkAllocationCallbacks;
import org.lwjgl.vulkan.VkDevice;
import org.lwjgl.vulkan.VkSwapchainCreateInfoKHR;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.Redirect;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** 交换链创建与呈现仅采证，不插入提交，也不更改窗口资源所有权。 */
@Mixin(VulkanGpuSurface.class)
public abstract class VulkanSurfaceProbeMixin {
    @Redirect(method = "configure", at = @At(value = "INVOKE", target = "Lorg/lwjgl/vulkan/KHRSwapchain;vkCreateSwapchainKHR(Lorg/lwjgl/vulkan/VkDevice;Lorg/lwjgl/vulkan/VkSwapchainCreateInfoKHR;Lorg/lwjgl/vulkan/VkAllocationCallbacks;Ljava/nio/LongBuffer;)I"))
    private int pathtracer$captureSwapchain(VkDevice device, VkSwapchainCreateInfoKHR info,
            VkAllocationCallbacks allocator, LongBuffer result) {
        int status = KHRSwapchain.vkCreateSwapchainKHR(device, info, allocator, result);
        UiDeviceCapabilityProbe.swapchainCreated(device.address(), info, status,
                status == VK12.VK_SUCCESS ? result.get(0) : 0);
        return status;
    }
    @Inject(method = "blitFromTexture", at = @At("RETURN"))
    private void pathtracer$recordBlit(CallbackInfo ci) { UiDeviceCapabilityProbe.encoderEvent("surface.blit.return"); }
    @Inject(method = "present", at = @At("RETURN"))
    private void pathtracer$recordPresent(CallbackInfo ci) { UiDeviceCapabilityProbe.presented(); }
}
