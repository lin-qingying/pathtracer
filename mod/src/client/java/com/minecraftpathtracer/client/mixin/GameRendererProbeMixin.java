package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.PathTracerConfig;
import com.minecraftpathtracer.client.ProbeLogger;
import com.minecraftpathtracer.client.WorldCollector;

import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.client.renderer.state.GameRenderState;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import net.minecraft.client.renderer.state.level.LevelRenderState;
import net.minecraft.client.renderer.state.level.SkyRenderState;
import net.minecraft.client.renderer.state.level.WeatherRenderState;

import org.joml.Matrix4f;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * M0.2 probe: dump camera / dimension / gameTime / weather at the start of
 * renderLevel. Read-only; does not alter rendering.
 */
@Mixin(GameRenderer.class)
public class GameRendererProbeMixin {

    @Inject(method = "renderLevel", at = @At("HEAD"))
    private void onRenderLevel(CallbackInfo ci) {
        GameRenderer self = (GameRenderer) (Object) this;
        GameRenderState gameState = self.gameRenderState();
        if (gameState == null || !gameState.shouldRenderLevel) {
            return;
        }
        LevelRenderState level = gameState.levelRenderState;
        if (level == null) {
            return;
        }

        // M2.2: world collection only when the tracer is enabled; otherwise
        // the native bridge does not exist and every section is rejected.
        if (PathTracerConfig.enabled()) {
            WorldCollector.sync();
        }

        if (!ProbeLogger.shouldDump()) {
            return;
        }

        CameraRenderState cam = level.cameraRenderState;
        if (cam != null) {
            Matrix4f projection = cam.projectionMatrix;
            Matrix4f viewRot = cam.viewRotationMatrix;
            ProbeLogger.dumpCamera(
                    cam.pos != null ? cam.pos.x : Double.NaN,
                    cam.pos != null ? cam.pos.y : Double.NaN,
                    cam.pos != null ? cam.pos.z : Double.NaN,
                    cam.xRot,
                    cam.yRot,
                    matrix(projection),
                    matrix(viewRot));
        }

        SkyRenderState sky = level.skyRenderState;
        WeatherRenderState weather = level.weatherRenderState;
        ProbeLogger.dumpEnvironment(
                level.gameTime,
                level.worldPartialTicks,
                sky != null ? sky.skybox : null,
                sky != null ? sky.sunAngle : Float.NaN,
                sky != null ? sky.rainBrightness : Float.NaN,
                sky != null ? sky.starBrightness : Float.NaN,
                weather != null ? weather.intensity : Float.NaN);
    }

    private static float[] matrix(Matrix4f m) {
        if (m == null) {
            return null;
        }
        float[] out = new float[16];
        m.get(out);
        return out;
    }
}
