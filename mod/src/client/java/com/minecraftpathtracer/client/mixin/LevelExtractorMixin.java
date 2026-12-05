package com.minecraftpathtracer.client.mixin;

import com.minecraftpathtracer.client.PathTracerConfig;
import com.minecraftpathtracer.client.WorldCollector;
import com.minecraftpathtracer.client.extract.WorldSceneExtractor;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;

import net.minecraft.client.renderer.extract.LevelExtractor;
import net.minecraft.core.BlockPos;
import net.minecraft.core.SectionPos;

import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 监听世界方块变更、区块标脏与全量失效事件，驱动正式场景提取器增量同步。
 */
@Mixin(LevelExtractor.class)
public class LevelExtractorMixin {

    @Inject(method = "blockChanged", at = @At("TAIL"))
    private void onBlockChanged(BlockPos pos, int flags, CallbackInfo ci) {
        if (RendererSessionState.isActive() || RendererSessionState.blocksVanillaWorld()) {
            WorldSceneExtractor.invalidateSection(
                    SectionPos.blockToSectionCoord(pos.getX()),
                    SectionPos.blockToSectionCoord(pos.getY()),
                    SectionPos.blockToSectionCoord(pos.getZ()));
            return;
        }
        if (!PathTracerConfig.enabled()) return;
        WorldCollector.onBlockChanged(pos);
    }

    @Inject(method = "setSectionDirty", at = @At("TAIL"))
    private void onSectionDirty(int sx, int sy, int sz, CallbackInfo ci) {
        if (RendererSessionState.isActive() || RendererSessionState.blocksVanillaWorld()) {
            WorldSceneExtractor.invalidateSyncedSection(sx, sy, sz);
            return;
        }
        if (!PathTracerConfig.enabled()) return;
        WorldCollector.onSectionDirty(sx, sy, sz);
    }

    @Inject(method = "setSectionDirtyWithNeighbors", at = @At("TAIL"))
    private void onSectionDirtyNeighbors(int sx, int sy, int sz, CallbackInfo ci) {
        if (RendererSessionState.isActive() || RendererSessionState.blocksVanillaWorld()) {
            WorldSceneExtractor.invalidateSyncedSection(sx, sy, sz);
            return;
        }
        if (!PathTracerConfig.enabled()) return;
        WorldCollector.onSectionDirty(sx, sy, sz);
    }

    @Inject(method = "allChanged", at = @At("TAIL"))
    private void onAllChanged(CallbackInfo ci) {
        if (RendererSessionState.isActive()) {
            WorldSceneExtractor.resetAll();
        }
    }
}
