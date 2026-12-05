package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.present.UiDeviceCapabilityProbe;
import com.mojang.renderpearl.backend.vulkan.VulkanCommandEncoder;
import org.lwjgl.vulkan.VkCommandBuffer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** 记录成功排入编码器的操作；计数不代表 GPU 完成，不能作为资源回收证明。 */
@Mixin(VulkanCommandEncoder.class)
public abstract class VulkanEncoderProbeMixin {
    @Inject(method = "waitSemaphore", at = @At("RETURN"))
    private void pathtracer$wait(long semaphore, long value, long stage, CallbackInfo ci) {
        if (!UiDeviceCapabilityProbe.tracingEncoder()) return;
        UiDeviceCapabilityProbe.encoderEvent("encoder.wait semaphore=" + Long.toHexString(semaphore) + " value=" + value + " stage=" + stage);
    }
    @Inject(method = "signalSemaphore", at = @At("RETURN"))
    private void pathtracer$signal(long semaphore, long value, long stage, CallbackInfo ci) {
        if (!UiDeviceCapabilityProbe.tracingEncoder()) return;
        UiDeviceCapabilityProbe.encoderEvent("encoder.signal semaphore=" + Long.toHexString(semaphore) + " value=" + value + " stage=" + stage);
    }
    @Inject(method = "execute", at = @At("RETURN"))
    private void pathtracer$execute(VkCommandBuffer buffer, CallbackInfo ci) {
        if (!UiDeviceCapabilityProbe.tracingEncoder()) return;
        UiDeviceCapabilityProbe.encoderEvent("encoder.execute commandBuffer=" + Long.toHexString(buffer.address()));
    }
    @Inject(method = "submit", at = @At("RETURN"))
    private void pathtracer$submit(CallbackInfo ci) { UiDeviceCapabilityProbe.encoderEvent("encoder.submit.return"); }
}
