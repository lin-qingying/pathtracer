package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.FrameProfiler;
import com.minecraftpathtracer.client.PathTracerConfig;

import net.minecraft.client.Minecraft;

import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * Takeover performance yardstick: measures a whole presented frame.
 *
 * The frame boundary is {@code Minecraft.renderFrame(boolean)}, which covers
 * extract -> level render -> GUI -> present. Instrumenting renderLevel instead
 * would miss composition and presentation, which is most of the frame time the
 * 2× target is really about.
 *
 * Overhead: two nanoTime() calls. No allocation, no logging unless a report
 * window closes, so the instrument cannot noticeably move the 2.5 ms budget it
 * is measuring.
 */
@Mixin(Minecraft.class)
public abstract class FrameTimingMixin {

    @Inject(method = "renderFrame", at = @At("HEAD"))
    private void pathtracer$frameBegin(boolean renderLevel, CallbackInfo ci) {
        if (PathTracerConfig.enabled() || PathTracerConfig.profilingEnabled()) {
            FrameProfiler.beginFrame();
        }
    }

    @Inject(method = "renderFrame", at = @At("RETURN"))
    private void pathtracer$frameEnd(boolean renderLevel, CallbackInfo ci) {
        if (PathTracerConfig.enabled() || PathTracerConfig.profilingEnabled()) {
            FrameProfiler.endFrame();
        }
    }
}
