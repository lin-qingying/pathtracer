package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.player.LocalPlayer;
import net.minecraft.core.SectionPos;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * 消除进图“加载地形中” 30 秒超时卡顿：
 * 原版 WaitingForPlayerChunk 依赖原版区块编译置位 playerSectionReady，
 * 在正式路径追踪全场景接管（阻断原版区块编译）下，只要玩家脚下区块已由服务端下发即立即放行进入世界。
 */
@Mixin(targets = "net.minecraft.client.multiplayer.LevelLoadTracker$WaitingForPlayerChunk")
public abstract class LevelLoadReadyMixin {

    @Shadow @Final private LocalPlayer player;
    @Shadow @Final private ClientLevel level;

    @Inject(method = "isReady", at = @At("HEAD"), cancellable = true)
    private void pathtracer$readyWhenPlayerChunkLoaded(CallbackInfoReturnable<Boolean> cir) {
        if (!RendererSessionState.blocksVanillaWorld() || player == null || level == null) {
            return;
        }
        int cx = SectionPos.blockToSectionCoord(player.getBlockX());
        int cz = SectionPos.blockToSectionCoord(player.getBlockZ());
        if (level.getChunkSource().getChunkNow(cx, cz) != null) {
            cir.setReturnValue(true);
        }
    }
}
