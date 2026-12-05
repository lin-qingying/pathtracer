package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import net.minecraft.client.renderer.LevelRenderer;
import net.minecraft.core.BlockPos;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * 原版区块 GPU 生产阻断器（依据 docs/p0-ownership-matrix.md §3）。
 * 1. 正式路径追踪会话启用后停止原版 compileSections 调度，避免原版持续生产区块 GPU 缓冲与上传；
 * 2. 同步告知原版 LevelLoadingScreen 区块已由新渲染器接管就绪，避免原版苦等 compileSections 超时卡死 30 秒。
 */
@Mixin(LevelRenderer.class)
public abstract class SectionProductionBlockMixin {

    @Inject(method = "compileSections", at = @At("HEAD"), cancellable = true)
    private void pathtracer$blockVanillaSectionCompile(CallbackInfo ci) {
        if (!RendererSessionState.blocksVanillaWorld()) {
            return;
        }
        RendererSessionState.recordAudit("section.compile.blocked");
        ci.cancel();
    }

    @Inject(method = "hasRenderedAllSections", at = @At("HEAD"), cancellable = true)
    private void pathtracer$reportSectionsReadyForLoadingScreen(CallbackInfoReturnable<Boolean> cir) {
        if (RendererSessionState.blocksVanillaWorld()) {
            cir.setReturnValue(true);
        }
    }

    @Inject(method = "isSectionCompiledAndVisible", at = @At("HEAD"), cancellable = true)
    private void pathtracer$reportSectionVisibleForLoadingScreen(
            BlockPos pos, long expectedVersion, CallbackInfoReturnable<Boolean> cir) {
        if (RendererSessionState.blocksVanillaWorld()) {
            cir.setReturnValue(true);
        }
    }
}
