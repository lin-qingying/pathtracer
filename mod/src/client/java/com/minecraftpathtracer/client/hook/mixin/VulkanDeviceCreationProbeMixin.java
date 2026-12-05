package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.present.UiDeviceCapabilityProbe;
import com.mojang.renderpearl.backend.vulkan.VulkanBackend;
import com.mojang.renderpearl.backend.vulkan.VulkanPhysicalDevice;
import com.mojang.renderpearl.backend.vulkan.init.FeatureSet;
import org.lwjgl.PointerBuffer;
import org.lwjgl.vulkan.VK12;
import org.lwjgl.vulkan.VkAllocationCallbacks;
import org.lwjgl.vulkan.VkDeviceCreateInfo;
import org.lwjgl.vulkan.VkPhysicalDevice;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Redirect;

/** 在栈上创建参数仍有效时复制证据；只有 vkCreateDevice 成功才记录实际启用。 */
@Mixin(VulkanBackend.class)
public abstract class VulkanDeviceCreationProbeMixin {
    @Redirect(method = "createDevice(Lcom/mojang/renderpearl/backend/vulkan/init/FeatureSet;Lcom/mojang/renderpearl/backend/vulkan/VulkanPhysicalDevice;)Lorg/lwjgl/vulkan/VkDevice;",
            at = @At(value = "INVOKE", target = "Lorg/lwjgl/vulkan/VK12;vkCreateDevice(Lorg/lwjgl/vulkan/VkPhysicalDevice;Lorg/lwjgl/vulkan/VkDeviceCreateInfo;Lorg/lwjgl/vulkan/VkAllocationCallbacks;Lorg/lwjgl/PointerBuffer;)I"))
    private static int pathtracer$captureCreateDevice(VkPhysicalDevice physical, VkDeviceCreateInfo info,
            VkAllocationCallbacks allocator, PointerBuffer result, FeatureSet selected, VulkanPhysicalDevice adapter) {
        var evidence = UiDeviceCapabilityProbe.copyCreationParameters(physical, info, selected);
        int status = VK12.vkCreateDevice(physical, info, allocator, result);
        UiDeviceCapabilityProbe.deviceCreated(evidence, status, status == VK12.VK_SUCCESS ? result.get(0) : 0);
        return status;
    }
}
