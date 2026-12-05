package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.PathTracerConfig;
import net.minecraft.client.renderer.LevelRenderer;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Diagnostic switch that stops the vanilla section compiler.
 *
 * Off by default: while the takeover still draws vanilla geometry, cancelling
 * the compile pass leaves the screen without terrain. It exists to measure how
 * much memory the vanilla compile pass costs at view distance 32 (thousands of
 * section buffers built and uploaded that the takeover never draws), and will
 * become unconditional once our own mesh is the only terrain source.
 */
@Mixin(LevelRenderer.class)
public abstract class SectionCompileMixin {

    @Inject(method = "compileSections", at = @At("HEAD"), cancellable = true)
    private void pt$skipVanillaSectionCompile(CameraRenderState camera, CallbackInfo ci) {
        if (PathTracerConfig.enabled() && PathTracerConfig.skipVanillaTerrainCompile()) {
            ci.cancel();
        }
    }
}
