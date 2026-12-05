package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.InterfaceCompose;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.device.GpuSurface;
import com.mojang.renderpearl.api.textures.GpuTextureView;
import com.mojang.renderpearl.frontend.FrontendGpuSurface;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/** P9 interface path: blit the PT texture instead of the vanilla frame. */
@Mixin(FrontendGpuSurface.class)
public abstract class FrontendGpuSurfaceBlitMixin {
    @Inject(
        method = "blitFromTexture(Lcom/mojang/renderpearl/api/commands/CommandEncoder;Lcom/mojang/renderpearl/api/textures/GpuTextureView;)V",
        at = @At("HEAD"),
        cancellable = true
    )
    private void pathtracer$blit(CommandEncoder encoder, GpuTextureView original,
                                 CallbackInfo ci) {
        GpuTextureView pt = InterfaceCompose.takeView(encoder);
        if (pt == null) return;
        // Call the interface method on this instance; our HEAD injector does
        // not re-enter because frameReady has been cleared by takeView().
        ((GpuSurface) (Object) this).blitFromTexture(encoder, pt);
        ci.cancel();
    }
}
