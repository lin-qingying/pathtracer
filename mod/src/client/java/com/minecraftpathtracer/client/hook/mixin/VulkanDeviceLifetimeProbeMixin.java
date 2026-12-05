package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.present.SharedWorldPresenter;
import com.minecraftpathtracer.client.present.UiDeviceCapabilityProbe;
import com.mojang.renderpearl.backend.vulkan.VulkanDevice;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** 在游戏 UI 设备销毁前先安全释放共享导入资源与独立 RT 设备，并观察设备关闭返回。 */
@Mixin(VulkanDevice.class)
public abstract class VulkanDeviceLifetimeProbeMixin {
    @Inject(method = "close", at = @At("HEAD"))
    private void pathtracer$beforeClose(CallbackInfo ci) {
        SharedWorldPresenter.shutdown();
    }

    @Inject(method = "close", at = @At("RETURN"))
    private void pathtracer$closed(CallbackInfo ci) {
        UiDeviceCapabilityProbe.deviceClosed(((VulkanDevice) (Object) this).vkDevice().address());
    }
}
