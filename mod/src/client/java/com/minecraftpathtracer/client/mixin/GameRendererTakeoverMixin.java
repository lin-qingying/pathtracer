package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.PathTracerTakeover;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.client.renderer.state.GameRenderState;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import net.minecraft.client.renderer.state.level.LevelRenderState;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * P1 render hook: produces the PT frame each frame. Vanilla rendering is NOT
 * cancelled here — the interface-level P9 blit mixin replaces the final blit
 * source with the PT texture instead.
 */
@Mixin(GameRenderer.class)
public abstract class GameRendererTakeoverMixin {
    @Inject(method = "renderLevel", at = @At("HEAD"))
    private void pathtracer$renderFrame(CallbackInfo ci) {
        GameRenderer self = (GameRenderer) (Object) this;
        GameRenderState gameState = self.gameRenderState();
        if (gameState == null || !gameState.shouldRenderLevel) return;
        LevelRenderState level = gameState.levelRenderState;
        if (level == null) return;
        CameraRenderState camera = level.cameraRenderState;
        if (camera == null) return;
        PathTracerTakeover.renderFrame(camera);
    }
}
