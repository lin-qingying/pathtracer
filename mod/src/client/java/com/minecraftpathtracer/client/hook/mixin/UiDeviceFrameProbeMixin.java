package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.present.UiDeviceCapabilityProbe;
import net.minecraft.client.renderer.GameRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** 标题界面也有渲染帧，能力采证不依赖进入世界或 Native 初始化成功。 */
@Mixin(GameRenderer.class)
public abstract class UiDeviceFrameProbeMixin {
    @Inject(method = "render", at = @At("HEAD"))
    private void pathtracer$captureFrameTarget(CallbackInfo ci) {
        UiDeviceCapabilityProbe.frameStarted(((GameRenderer) (Object) this).mainRenderTarget());
    }
}
