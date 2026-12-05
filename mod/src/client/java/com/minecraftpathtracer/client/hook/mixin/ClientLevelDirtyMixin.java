package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.extract.WorldSceneExtractor;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.core.BlockPos;
import net.minecraft.core.SectionPos;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.phys.Vec3;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * 实时方块变化与区块标脏同步器：
 * 全面监听 MC 26.3 ClientLevel 的全部方块变更入口（sendBlockUpdated / setBlock / setBlocksDirty / syncBlockState），
 * 只要玩家放置/挖掘方块、红石/门/流体状态改变或服务端下发方块更新，立即高优先级标脏对应 section 及触边邻接 section，
 * 配合 Native SceneDatabase 队首插队实现 < 16 ms 下一帧即时可见！
 */
@Mixin(ClientLevel.class)
public abstract class ClientLevelDirtyMixin {

    @Unique
    private static void pathtracer$invalidatePosAndBoundary(BlockPos pos) {
        if (!RendererSessionState.blocksVanillaWorld() || pos == null) {
            return;
        }
        int sx = SectionPos.blockToSectionCoord(pos.getX());
        int sy = SectionPos.blockToSectionCoord(pos.getY());
        int sz = SectionPos.blockToSectionCoord(pos.getZ());
        WorldSceneExtractor.invalidateSection(sx, sy, sz);
        int lx = pos.getX() & 15;
        int ly = pos.getY() & 15;
        int lz = pos.getZ() & 15;
        if (lx == 0)  WorldSceneExtractor.invalidateSection(sx - 1, sy, sz);
        if (lx == 15) WorldSceneExtractor.invalidateSection(sx + 1, sy, sz);
        if (ly == 0)  WorldSceneExtractor.invalidateSection(sx, sy - 1, sz);
        if (ly == 15) WorldSceneExtractor.invalidateSection(sx, sy + 1, sz);
        if (lz == 0)  WorldSceneExtractor.invalidateSection(sx, sy, sz - 1);
        if (lz == 15) WorldSceneExtractor.invalidateSection(sx, sy, sz + 1);
    }

    @Inject(method = "sendBlockUpdated", at = @At("TAIL"))
    private void pathtracer$onSendBlockUpdated(
            BlockPos pos, BlockState oldState, BlockState newState, int flags, CallbackInfo ci) {
        if (oldState != null && oldState.equals(newState)) return;
        pathtracer$invalidatePosAndBoundary(pos);
    }

    @Inject(method = "setBlocksDirty", at = @At("TAIL"))
    private void pathtracer$onSetBlocksDirty(
            BlockPos pos, BlockState oldState, BlockState newState, CallbackInfo ci) {
        if (oldState != null && oldState.equals(newState)) return;
        pathtracer$invalidatePosAndBoundary(pos);
    }

    @Inject(method = "syncBlockState", at = @At("TAIL"))
    private void pathtracer$onSyncBlockState(
            BlockPos pos, BlockState state, Vec3 pos0, CallbackInfo ci) {
        pathtracer$invalidatePosAndBoundary(pos);
    }

    @Inject(method = "setBlock", at = @At("RETURN"))
    private void pathtracer$onSetBlock(
            BlockPos pos, BlockState state, int flags, int recursionLeft, CallbackInfoReturnable<Boolean> cir) {
        if (Boolean.TRUE.equals(cir.getReturnValue())) {
            pathtracer$invalidatePosAndBoundary(pos);
        }
    }

    // 捕获服务端下发的批量红石/活塞/中继器/流体状态更新（ClientboundSectionBlocksUpdatePacket -> setServerVerifiedBlockState）
    @Inject(method = "setServerVerifiedBlockState", at = @At("TAIL"))
    private void pathtracer$onSetServerVerifiedBlockState(
            BlockPos pos, BlockState state, int flags, CallbackInfo ci) {
        pathtracer$invalidatePosAndBoundary(pos);
    }

    @Inject(method = "setSectionDirtyWithNeighbors", at = @At("TAIL"))
    private void pathtracer$onSetSectionDirtyWithNeighbors(int sx, int sy, int sz, CallbackInfo ci) {
        if (!RendererSessionState.blocksVanillaWorld()) return;
        WorldSceneExtractor.invalidateSection(sx, sy, sz);
    }

    @Inject(method = "setSectionRangeDirty", at = @At("TAIL"))
    private void pathtracer$onSetSectionRangeDirty(
            int minX, int minY, int minZ, int maxX, int maxY, int maxZ, CallbackInfo ci) {
        if (!RendererSessionState.blocksVanillaWorld()) return;
        int x0 = Math.max(minX, maxX - 3), y0 = Math.max(minY, maxY - 3), z0 = Math.max(minZ, maxZ - 3);
        for (int sy = y0; sy <= maxY; sy++) {
            for (int sz = z0; sz <= maxZ; sz++) {
                for (int sx = x0; sx <= maxX; sx++) {
                    WorldSceneExtractor.invalidateSection(sx, sy, sz);
                }
            }
        }
    }
}
