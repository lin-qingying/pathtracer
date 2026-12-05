package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import com.minecraftpathtracer.client.present.SharedWorldPresenter;
import net.minecraft.client.renderer.GameRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 全场景所有权父入口阻断器（依据 docs/p0-ownership-matrix.md §2）。
 *
 * 在原版基准模式与能力探查模式下完全透明不介入；
 * 在正式路径追踪会话（INITIALIZING / ACTIVE / FAULTED / SHUTDOWN）下：
 * 1. 阻断 GameRenderer.renderLevel()（含地形、透明/OIT、天空、云、天气、实体、粒子、第一人称 3D HUD）；
 * 2. 阻断 GameRenderer.applyPostEffects()（禁止原版世界后处理污染新世界帧）；
 * 3. 在二维 GuiRenderer.render 之前将 Native 共享输出帧合成至 mainRenderTarget。
 */
@Mixin(GameRenderer.class)
public abstract class FullSceneOwnershipMixin {

    @Inject(method = "renderLevel", at = @At("HEAD"), cancellable = true)
    private void pathtracer$ownRenderLevel(CallbackInfo ci) {
        if (!RendererSessionState.blocksVanillaWorld()) {
            return;
        }
        RendererSessionState.recordAudit("world.renderLevel.blocked");
        SharedWorldPresenter.renderAndComposeFrame(((GameRenderer) (Object) this).mainRenderTarget());
        ci.cancel();
    }

    @Inject(method = "applyPostEffects", at = @At("HEAD"), cancellable = true)
    private void pathtracer$blockVanillaWorldPostEffects(CallbackInfo ci) {
        if (!RendererSessionState.blocksVanillaWorld()) {
            return;
        }
        RendererSessionState.recordAudit("worldPost.process.blocked");
        ci.cancel();
    }
}
