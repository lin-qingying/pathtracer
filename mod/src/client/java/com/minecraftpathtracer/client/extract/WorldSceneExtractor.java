package com.minecraftpathtracer.client.extract;

import com.minecraftpathtracer.bridge.PresentBridge;
import com.minecraftpathtracer.client.PathTracerClient;
import com.minecraftpathtracer.client.config.RendererSettings;
import com.minecraftpathtracer.client.config.RendererSettingsStore;
import com.minecraftpathtracer.client.hook.mixin.ParticleAccessor;
import com.minecraftpathtracer.client.hook.mixin.ParticleEngineAccessor;
import com.minecraftpathtracer.client.hook.mixin.ParticleGroupAccessor;
import com.minecraftpathtracer.client.hook.mixin.SpriteContentsAccessor;
import com.mojang.blaze3d.platform.NativeImage;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.Set;
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.model.geom.builders.UVPair;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.particle.Particle;
import net.minecraft.client.particle.ParticleGroup;
import net.minecraft.client.renderer.block.BlockStateModelSet;
import net.minecraft.client.renderer.block.dispatch.BlockStateModel;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.chunk.ChunkSectionLayer;
import net.minecraft.client.renderer.texture.SpriteContents;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Direction;
import net.minecraft.core.SectionPos;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.resources.Identifier;
import net.minecraft.server.packs.resources.Resource;
import net.minecraft.tags.BlockTags;
import net.minecraft.tags.FluidTags;
import net.minecraft.util.RandomSource;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.LivingEntity;
import net.minecraft.world.entity.item.ItemEntity;
import net.minecraft.world.entity.monster.Enemy;
import net.minecraft.world.item.BlockItem;
import net.minecraft.world.item.ItemStack;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.block.Block;
import net.minecraft.world.level.block.Blocks;
import net.minecraft.world.level.block.RedstoneWireBlock;
import net.minecraft.world.level.block.StainedGlassBlock;
import net.minecraft.world.level.block.StainedGlassPaneBlock;
import net.minecraft.world.level.block.entity.BlockEntity;
import net.minecraft.world.level.block.entity.ChestBlockEntity;
import net.minecraft.world.level.block.entity.EnderChestBlockEntity;
import net.minecraft.world.level.block.entity.ShulkerBoxBlockEntity;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.level.block.state.properties.BlockStateProperties;
import net.minecraft.world.level.chunk.LevelChunk;
import net.minecraft.world.level.chunk.LevelChunkSection;
import net.minecraft.world.level.material.FluidState;
import net.minecraft.world.level.material.FogType;
import net.minecraft.world.level.material.MapColor;
import net.minecraft.world.phys.Vec3;
import org.joml.Vector3fc;

/**
 * 正式 MC 26.3 世界场景提取器（u32 BlockState/Material + 双 Epoch + 增量分页流式传输 + 实时相机/环境快照）。
 *
 * 严格遵循方案 §6–§7：
 * - 所有 blockstateId 与 materialId 均为 u32，彻底淘汰旧 128 槽 u8 上限与共享 UNKNOWN=127；
 * - 所有 section 坐标严格使用有符号 section 单位；
 * - 维度切换/重进世界递增 worldEpoch 并清空旧跟踪集，卸载超出视距的区块发送显式 SectionUnloadBatch；
 * - 严格按每帧流式预算推送，不在单帧内同步扫描全地图卡死渲染线程。
 */
public final class WorldSceneExtractor {
    private static final int MODEL_KIND_FULL_CUBE = 1;
    private static final int MODEL_KIND_FLUID     = 3;
    private static final int ALPHA_OPAQUE         = 0;
    private static final int ALPHA_CUTOUT         = 1;
    private static final int ALPHA_TRANSMISSIVE   = 2;

    // GpuMaterial.flags 位标志（与 native/shaders/path_tracer.comp 严格一致）：
    private static final int MAT_FLAG_DOUBLE_SIDED  = 1;
    private static final int MAT_FLAG_NETHER_PORTAL = 4;    // 独立地狱传送门 3D 视差漩涡能量膜
    private static final int MAT_FLAG_END_PORTAL    = 8;    // 独立末地传送门 6 层无限星海深空虚空
    private static final int MAT_FLAG_FIRE          = 16;   // 动态摇曳燃烧普通火焰与篝火
    private static final int MAT_FLAG_SOUL_FIRE     = 32;   // 动态青蓝灵魂火焰与灵魂篝火
    private static final int MAT_FLAG_LAVA          = 64;   // 动态流动炽热熔岩与玄武岩冷壳
    private static final int MAT_FLAG_STAINED_GLASS = 128;  // 染色玻璃：保留边框纹理 + 彩色阳光投影 + 室内彩色环境光 GI
    private static final int MAT_FLAG_JELLY         = 256;  // 史莱姆外层 / 粘液块 / 蜂蜜块：晶莹半透明果冻凝胶
    private static final int MAT_FLAG_TINTED_GLASS  = 512;  // 遮光玻璃：深邃烟紫半透明且物理阻断直射光穿透
    private static final int MAT_FLAG_TINT_GRASS    = 1024; // 世界空间实时群系草色插值（草方块顶/高草/蕨/甘蔗）
    private static final int MAT_FLAG_TINT_FOLIAGE  = 2048; // 世界空间实时群系叶色插值（橡树/丛林/金合欢/深色橡树/红树/藤蔓）
    private static final int MAT_FLAG_TINT_WATER    = 4096; // 世界空间实时群系水色插值（水体/含水方块/气泡柱）
    private static final int MAT_FLAG_GRASS_SIDE_OV = 8192; // 草方块侧面（泥土原色底 + Alpha 通道标记的群系草缘覆层）
    private static final int MAT_FLAG_ORE_VEIN      = 16384;// 矿石方块（岩石基底保持纯粗糙漫反射，仅矿脉晶粒纹素具备受光光泽）

    private static final int MAX_SECTIONS_PER_FRAME = 16;
    private static final int ATLAS_TILE_SIZE = 16;
    private static final int ATLAS_TILES_PER_ROW = 64;   // y=0..511 -> 2048 块 16x16 方块贴图槽
    private static final int MAX_BLOCK_TEX_SLOTS = 2048;
    private static final int SKIN_TILE_SIZE = 64;        // y=512..1023 -> 128 块完整 64x64 生物/玩家/箱子皮肤槽
    private static final int SKIN_TILES_PER_ROW = 16;
    private static final int MAX_SKIN_SLOTS = 128;
    private static final int ENTITY_BOX_MODEL_ID = 0x60000001;
    private static final int ENTITY_HUMANOID_MODEL_ID = 0x60000002;
    private static final int ENTITY_EMBER_MODEL_ID = 0x60000003;
    private static final int ENTITY_RAIN_MODEL_ID = 0x60000004;
    private static final int FIRST_PERSON_HAND_ENTITY_ID = 0x6FFFFFF1;
    private static final int MAX_SYNC_ENTITIES = 384;
    private static final int MAX_CUSTOM_TRIS = 1024;

    private static final ScenePageWriter writer = new ScenePageWriter();
    private static final Map<Integer, Integer> stateToNativeId = new HashMap<>();
    private static final Map<String, Integer> spriteToTexId = new HashMap<>();
    private static final Map<String, Integer> materialCache = new HashMap<>();
    private static final Map<String, Integer> entityModelCache = new HashMap<>();
    private static final Map<Integer, float[]> prevEntityMats = new HashMap<>();
    private static final Set<Long> syncedSections = new HashSet<>();
    private static final Set<Long> syncedBiomeChunks = new HashSet<>();
    private static final Set<Long> priorityDirtySections = new HashSet<>();
    private static final int[] biomeScratch48 = new int[48];
    private static int spiralCursor = 0;
    private static int lastStreamCx = Integer.MIN_VALUE;
    private static int lastStreamCz = Integer.MIN_VALUE;
    private static long lastAnimatedTick = Long.MIN_VALUE;

    private static final class AnimatedSpriteEntry {
        final int texId;
        final int dstX;
        final int dstY;
        final byte[][] framesRgba;
        final int ticksPerFrame;
        final boolean pingPong;
        int lastFrameIdx = 0;

        AnimatedSpriteEntry(int texId, int dstX, int dstY, byte[][] framesRgba, int ticksPerFrame, boolean pingPong) {
            this.texId = texId;
            this.dstX = dstX;
            this.dstY = dstY;
            this.framesRgba = framesRgba;
            this.ticksPerFrame = Math.max(1, ticksPerFrame);
            this.pingPong = pingPong;
        }
    }
    private static final List<AnimatedSpriteEntry> animatedSprites = new ArrayList<>();

    private static final int MAX_SPIRAL_RADIUS = 26;
    private static final int[] SPIRAL_DX;
    private static final int[] SPIRAL_DZ;
    private static final int[] SPIRAL_R;
    static {
        List<int[]> pts = new ArrayList<>((MAX_SPIRAL_RADIUS * 2 + 1) * (MAX_SPIRAL_RADIUS * 2 + 1));
        pts.add(new int[]{0, 0, 0});
        for (int r = 1; r <= MAX_SPIRAL_RADIUS; r++) {
            for (int dz = -r; dz <= r; dz++) {
                for (int dx = -r; dx <= r; dx++) {
                    if (Math.max(Math.abs(dx), Math.abs(dz)) == r) {
                        pts.add(new int[]{dx, dz, r});
                    }
                }
            }
        }
        pts.sort((a, b) -> {
            int da = a[0] * a[0] + a[1] * a[1];
            int db = b[0] * b[0] + b[1] * b[1];
            return Integer.compare(da, db);
        });
        SPIRAL_DX = new int[pts.size()];
        SPIRAL_DZ = new int[pts.size()];
        SPIRAL_R  = new int[pts.size()];
        for (int i = 0; i < pts.size(); i++) {
            SPIRAL_DX[i] = pts.get(i)[0];
            SPIRAL_DZ[i] = pts.get(i)[1];
            SPIRAL_R[i]  = pts.get(i)[2];
        }
    }
    private static final long[] diagCounters = new long[10];
    private static final byte[] diagErrScratch = new byte[64];
    private static int vramCappedRadius = 32;
    private static boolean vramStreamingPaused = false;
    private static long lastVramCheckFrame = -100;
    private static int nextDynamicModelId = 0x60000100;
    private static final int[] blockScratch4096 = new int[4096];
    private static final int[] unloadScratch = new int[128 * 3];
    private static final ByteBuffer tileUploadBuf =
            ByteBuffer.allocateDirect(ATLAS_TILE_SIZE * ATLAS_TILE_SIZE * 4).order(ByteOrder.LITTLE_ENDIAN);
    private static final ByteBuffer skinUploadBuf =
            ByteBuffer.allocateDirect(SKIN_TILE_SIZE * SKIN_TILE_SIZE * 4).order(ByteOrder.LITTLE_ENDIAN);
    private static int nextSkinSlot = 0;
    private static final ByteBuffer customMeshBuf =
            ByteBuffer.allocateDirect(MAX_CUSTOM_TRIS * 80).order(ByteOrder.LITTLE_ENDIAN);
    private static final ByteBuffer entitySyncBuf =
            ByteBuffer.allocateDirect(MAX_SYNC_ENTITIES * 112).order(ByteOrder.LITTLE_ENDIAN);

    private static float[] smoothNetherZen = new float[]{0.18f, 0.038f, 0.018f};
    private static float[] smoothNetherHor = new float[]{0.34f, 0.085f, 0.035f};
    private static ClientLevel lastLevel = null;

    private static int resolveNetherBiomeCode(ClientLevel level, BlockPos pos) {
        try {
            var holder = level.getBiome(pos);
            String key = holder.unwrapKey().map(k -> k.identifier().getPath()).orElse("");
            if (key.contains("crimson")) return 1;      // 绯红森林
            if (key.contains("warped"))  return 2;      // 诡异森林
            if (key.contains("soul"))    return 3;      // 灵魂沙峡谷
            if (key.contains("basalt"))  return 4;      // 玄武岩三角洲
        } catch (Throwable ignored) {}
        return 0;  // 下界荒地
    }
    private static boolean entityModelRegistered = false;
    private static int entityDefaultMatId = 0;
    private static int entityHostileMatId = 0;
    private static int entityAnimalMatId = 0;
    private static int entityItemMatId = 0;
    private static int entityHandMatId = 0;
    private static long worldEpoch = 0;
    private static long resourceEpoch = 1;
    private static long nextTxId = 1;
    private static long revisionCounter = 0;
    private static int nextBlockstateId = 1;
    private static int nextMaterialId = 1;
    private static int nextTexId = 1;

    private static boolean hasPrevCam = false;
    private static final float[] prevPos = new float[3];
    private static final float[] prevRight = new float[]{1, 0, 0};
    private static final float[] prevUp = new float[]{0, 1, 0};
    private static final float[] prevFwd = new float[]{0, 0, -1};
    private static float prevTanHalfFov = 0.57735f;

    private WorldSceneExtractor() {}

    /** 重置全部 Java 侧世界/资源同步状态（会话关闭或重新初始化时调用）。 */
    public static synchronized void resetAll() {
        lastLevel = null;
        stateToNativeId.clear();
        spriteToTexId.clear();
        materialCache.clear();
        entityModelCache.clear();
        prevEntityMats.clear();
        syncedSections.clear();
        syncedBiomeChunks.clear();
        priorityDirtySections.clear();
        animatedSprites.clear();
        spiralCursor = 0;
        lastStreamCx = Integer.MIN_VALUE;
        lastStreamCz = Integer.MIN_VALUE;
        lastAnimatedTick = Long.MIN_VALUE;
        vramCappedRadius = 32;
        vramStreamingPaused = false;
        lastVramCheckFrame = -100;
        entityModelRegistered = false;
        entityDefaultMatId = 0;
        nextBlockstateId = 1;
        nextMaterialId = 1;
        nextTexId = 1;
        nextSkinSlot = 0;
        nextDynamicModelId = 0x60000100;
        EntitySkeletonCapture.resetCaches();
        capturedSkeletalIds.clear();
        skeletonCapture = null;
        hasPrevCam = false;
    }

    /** 实时方块变更（放置/破坏/红石/流体）时，立即加入高优先级队列以便下一帧即时重推。 */
    public static synchronized void invalidateSection(int sx, int sy, int sz) {
        long colKey = (((long) sx) << 32) ^ (sz & 0xFFFFFFFFL);
        long key = SectionPos.asLong(sx, sy, sz);
        boolean wasSynced = syncedSections.remove(key);
        if (wasSynced || syncedBiomeChunks.contains(colKey)) {
            priorityDirtySections.add(key);
        }
    }

    /** 原版光照/区块脏回调：仅当该 section 此前已流式上屏时才重推，严防 SkyLightEngine 提前单推远山树冠造成悬空山顶！ */
    public static synchronized void invalidateSyncedSection(int sx, int sy, int sz) {
        long key = SectionPos.asLong(sx, sy, sz);
        if (syncedSections.remove(key)) {
            priorityDirtySections.add(key);
        }
    }

    /**
     * 每帧在渲染线程调用：
     * 1. 检测世界/维度切换并递增 worldEpoch；
     * 2. 按预算增量流式上传新增非空 section 与卸载移出范围的 section；
     * 3. 采集实时 Camera、日照/天空/水下介质与配置画质参数，提交至 Native WorldFrameGraph。
     */
    public static synchronized int syncAndSubmitWorldFrame(
            Minecraft mc, int outputW, int outputH, long frameSequence, long[] outEpochAndSlot) {
        ClientLevel level = mc.level;
        if (level == null || mc.player == null) {
            return PresentBridge.PT_ERR_NO_READY_FRAME;
        }

        int historyResetFlags = 0;
        if (level != lastLevel) {
            lastLevel = level;
            worldEpoch++;
            syncedSections.clear();
            syncedBiomeChunks.clear();
            priorityDirtySections.clear();
            animatedSprites.clear();
            spiralCursor = 0;
            lastStreamCx = Integer.MIN_VALUE;
            lastStreamCz = Integer.MIN_VALUE;
            lastAnimatedTick = Long.MIN_VALUE;
            stateToNativeId.clear();
            spriteToTexId.clear();
            materialCache.clear();
            entityModelCache.clear();
            prevEntityMats.clear();
            vramCappedRadius = 32;
            vramStreamingPaused = false;
            lastVramCheckFrame = -100;
            entityModelRegistered = false;
            entityDefaultMatId = 0;
            nextBlockstateId = 1;
            nextMaterialId = 1;
            nextTexId = 1;
            nextSkinSlot = 0;
            nextDynamicModelId = 0x60000100;
            EntitySkeletonCapture.resetCaches();
            hasPrevCam = false;
            historyResetFlags |= 2;  // bit1 = 切换世界/维度
            PresentBridge.nativeSceneSetWorldEpoch(worldEpoch);
            PathTracerClient.LOGGER.info("[extract] 切换世界会话，worldEpoch={}", worldEpoch);
        }

        // 1. 显存自适应水位调节：按真实 VK_EXT_memory_budget 主动淘汰远端区块，绝不停止加载玩家前方新区块！
        int centerCx = SectionPos.blockToSectionCoord(mc.player.getBlockX());
        int centerCy = SectionPos.blockToSectionCoord(mc.player.getBlockY());
        int centerCz = SectionPos.blockToSectionCoord(mc.player.getBlockZ());
        int requestedRadius = Math.max(2, mc.options.getEffectiveRenderDistance());
        if (frameSequence - lastVramCheckFrame >= 15) {
            lastVramCheckFrame = frameSequence;
            if (PresentBridge.nativeGetDiagnostics(diagCounters, diagErrScratch) == PresentBridge.PT_OK) {
                long usage = diagCounters[8];
                long budget = diagCounters[9];
                if (budget > 0) {
                    // 稀疏 64 位光学砖块 + 微 BLAS 4 GB 显存黄金视距 18 区块（288m 全景地平线，零流式掉帧）！
                    if (budget <= 4200L * 1024L * 1024L && vramCappedRadius > 18) {
                        vramCappedRadius = 18;
                    }
                    if (usage >= (budget * 76L) / 100L && vramCappedRadius > 10) {
                        vramCappedRadius = Math.max(10, vramCappedRadius - 1);
                        PathTracerClient.LOGGER.info(
                                "[extract] 显存水位 ({}/{} MiB) 收缩流式视距至 {} chunks 并主动淘汰远端区块（前方新区块照常加载）",
                                usage / (1024 * 1024), budget / (1024 * 1024), vramCappedRadius);
                    } else if (usage <= (budget * 60L) / 100L && vramCappedRadius < requestedRadius) {
                        int maxForCard = (budget <= 4200L * 1024L * 1024L) ? 18 : requestedRadius;
                        if (vramCappedRadius < maxForCard) {
                            vramCappedRadius++;
                        }
                    }
                }
            }
        }
        int effectiveRadius = Math.min(requestedRadius, vramCappedRadius);

        // 1.5 增量卸载超出自适应视距的旧 section（显式 SectionUnloadBatch，保证移动时持续释放远端显存）
        streamUnloadOutOfRange(centerCx, centerCz, effectiveRadius + 1);

        // 2. 优先刷新玩家实时修改的脏 section，再按零卡顿游标增量流式加载地形 + 逐游戏刻驱动原版动态方块纹理动画！
        Camera cam = mc.gameRenderer.mainCamera();
        Vector3fc fwdPre = cam.forwardVector();
        streamPriorityDirtySections(level);
        streamLoadedSections(mc, level, centerCx, centerCy, centerCz, effectiveRadius, fwdPre.x(), fwdPre.z());
        tickAnimatedSprites(level.getGameTime());

        // 2.5 同步玩家视野附近的活跃动态实体（含上一帧 3x4 变换，用于刚体 Motion Vector 与阴影/反射）
        syncVisibleEntities(mc, level);

        // 3. 提取真实相机与环境快照并提交至统一帧图（PT + HalfResSky + NRD RELAX + FSR 2）
        Vec3 p = cam.position();
        Vector3fc fwdV = cam.forwardVector();
        Vector3fc upV = cam.upVector();
        Vector3fc leftV = cam.leftVector();

        float[] currPos = new float[]{(float) p.x, (float) p.y, (float) p.z};
        float[] currRight = new float[]{-leftV.x(), -leftV.y(), -leftV.z()};
        float[] currUp = new float[]{upV.x(), upV.y(), upV.z()};
        float[] currFwd = new float[]{fwdV.x(), fwdV.y(), fwdV.z()};
        float fovDeg = Math.max(30.0f, Math.min(110.0f, cam.getFov()));
        float currTanHalfFov = (float) Math.tan(Math.toRadians(fovDeg * 0.5));

        if (!hasPrevCam) {
            System.arraycopy(currPos, 0, prevPos, 0, 3);
            System.arraycopy(currRight, 0, prevRight, 0, 3);
            System.arraycopy(currUp, 0, prevUp, 0, 3);
            System.arraycopy(currFwd, 0, prevFwd, 0, 3);
            prevTanHalfFov = currTanHalfFov;
            historyResetFlags |= 1;
        } else {
            // 相机大幅瞬移（> 8 格）触发时域历史重置，杜绝鬼影
            float dx = currPos[0] - prevPos[0], dy = currPos[1] - prevPos[1], dz = currPos[2] - prevPos[2];
            if (dx * dx + dy * dy + dz * dz > 64.0f) {
                historyResetFlags |= 1;
            }
        }

        // 计算真实日夜时钟、降雨压暗与多维度（主世界 / 下界 / 末地）天空辐射
        // MC 规范：dayTime=0 为日出 (0°)，6000 为正午 (90°)，12000 为日落 (180°)，18000 为午夜 (270°)
        long clockTime = level.getOverworldClockTime();
        long dayTime = Math.floorMod(clockTime, 24000L);
        float rainLevel = Math.max(0.0f, Math.min(1.0f, level.getRainLevel(1.0f)));
        float thunderLevel = Math.max(0.0f, Math.min(1.0f, level.getThunderLevel(1.0f)));
        boolean isNether = level.dimension() == Level.NETHER;
        boolean isEnd = level.dimension() == Level.END;

        double sunAngle = (dayTime / 24000.0) * Math.PI * 2.0;
        // 给日出(dayTime=0..600)增加约 12° 自然初升仰角，避免开局清晨太阳贴地过暗
        float sunY = (float) Math.sin(sunAngle + 0.20);
        float sunX = (float) Math.cos(sunAngle + 0.20);
        // 夜晚（sunY < -0.05）切换为对侧清冷月光方向（保证夜晚仍可见地形与月光阴影，绝不漆黑一片）
        boolean isNight = (!isNether && !isEnd && sunY < -0.05f);
        float[] sunDir = isNight
                ? new float[]{-sunX * 0.85f, Math.max(-sunY, 0.22f), -0.28f}
                : new float[]{sunX * 0.85f, Math.max(sunY, 0.08f), 0.30f};

        float[] skyZen;
        float[] skyHor;
        int weatherFlags = 1;  // bit0 = clouds
        if (isNether) {
            // 下界 5 大群系专属环境色平滑插值 + bit24..27 编码群系 ID 驱动 3D 空间孢子/火山灰/灵魂灰烬粒子！
            int nb = resolveNetherBiomeCode(level, mc.player.blockPosition());
            weatherFlags = 8 | ((nb & 0xF) << 24);
            float[] tz, th;
            switch (nb) {
                case 1 -> { // 绯红森林：浓郁深绯红孢子雾
                    tz = new float[]{0.22f, 0.024f, 0.036f};
                    th = new float[]{0.44f, 0.052f, 0.072f};
                }
                case 2 -> { // 诡异森林：幽邃青靛蓝神秘孢子雾
                    tz = new float[]{0.028f, 0.068f, 0.145f};
                    th = new float[]{0.052f, 0.165f, 0.260f};
                }
                case 3 -> { // 灵魂沙峡谷：清冷幽蓝青灰灵魂雾
                    tz = new float[]{0.042f, 0.110f, 0.140f};
                    th = new float[]{0.095f, 0.235f, 0.275f};
                }
                case 4 -> { // 玄武岩三角洲：厚重火山灰烟霾雾
                    tz = new float[]{0.125f, 0.110f, 0.128f};
                    th = new float[]{0.270f, 0.235f, 0.268f};
                }
                default -> { // 下界荒地：炽暖火山暗红余烬雾
                    tz = new float[]{0.20f, 0.042f, 0.020f};
                    th = new float[]{0.38f, 0.095f, 0.038f};
                }
            }
            for (int i = 0; i < 3; i++) {
                smoothNetherZen[i] += (tz[i] - smoothNetherZen[i]) * 0.08f;
                smoothNetherHor[i] += (th[i] - smoothNetherHor[i]) * 0.08f;
            }
            skyZen = new float[]{smoothNetherZen[0], smoothNetherZen[1], smoothNetherZen[2]};
            skyHor = new float[]{smoothNetherHor[0], smoothNetherHor[1], smoothNetherHor[2]};
        } else if (isEnd) {
            // 末地：bit3(8) = 无主世界太阳/云，bit7(128) = 末地深空星云穹顶 + 淡紫宇宙环境光 + 虚空浮尘粒子！
            weatherFlags = 8 | 128;
            skyZen = new float[]{0.028f, 0.015f, 0.062f};
            skyHor = new float[]{0.105f, 0.062f, 0.195f};
        } else {
            if (isNight) weatherFlags |= 16;  // bit4 = moonlight mode
            // 检测玩家所在群系是否为降雪群系（bit5 = 32）与当前是否正在闪电雷击（bit6 = 64）
            try {
                if (level.getPrecipitationAt(mc.player.blockPosition())
                        == net.minecraft.world.level.biome.Biome.Precipitation.SNOW) {
                    weatherFlags |= 32;
                }
            } catch (Throwable ignored) {}
            if (hasActiveLightningBolt) {
                weatherFlags |= 64;
            }
            // 将实时雨量与雷暴强度编码至 weatherFlags bit8..15 与 bit16..23（零 ABI 变更驱动暴雨暗空/湿滑水洼/雨丝/雪花）
            int rainByte = Math.round(rainLevel * 255.0f) & 0xFF;
            int thunderByte = Math.round(thunderLevel * 255.0f) & 0xFF;
            weatherFlags |= (rainByte << 8) | (thunderByte << 16);

            float dayFactor = Math.max(0.0f, Math.min(1.0f, sunY * 1.9f + 0.18f));
            float sunsetFactor = Math.max(0.0f, 1.0f - Math.abs(sunY) * 3.8f);
            // 精确标定线性 HDR 天空辐射（杜绝 ACES 过曝变白！晴朗天顶深宝石蓝，地平线清透蔚蓝，日落金橙，雨天深灰蓝）
            float clearZenR = 0.045f * dayFactor + 0.035f * sunsetFactor + 0.010f;
            float clearZenG = 0.155f * dayFactor + 0.055f * sunsetFactor + 0.018f;
            float clearZenB = 0.480f * dayFactor + 0.160f * sunsetFactor + 0.048f;

            float clearHorR = 0.280f * dayFactor + 0.720f * sunsetFactor + 0.022f;
            float clearHorG = 0.460f * dayFactor + 0.280f * sunsetFactor + 0.036f;
            float clearHorB = 0.740f * dayFactor + 0.110f * sunsetFactor + 0.078f;

            float stormDark = 1.0f - thunderLevel * 0.42f;
            float stormZenR = (0.045f * dayFactor + 0.008f) * stormDark;
            float stormZenG = (0.062f * dayFactor + 0.012f) * stormDark;
            float stormZenB = (0.095f * dayFactor + 0.022f) * stormDark;

            float stormHorR = (0.095f * dayFactor + 0.015f) * stormDark;
            float stormHorG = (0.120f * dayFactor + 0.020f) * stormDark;
            float stormHorB = (0.165f * dayFactor + 0.034f) * stormDark;

            skyZen = new float[]{
                clearZenR + (stormZenR - clearZenR) * rainLevel,
                clearZenG + (stormZenG - clearZenG) * rainLevel,
                clearZenB + (stormZenB - clearZenB) * rainLevel
            };
            skyHor = new float[]{
                clearHorR + (stormHorR - clearHorR) * rainLevel,
                clearHorG + (stormHorG - clearHorG) * rainLevel,
                clearHorB + (stormHorB - clearHorB) * rainLevel
            };
        }
        if (cam.getFluidInCamera() == FogType.WATER) {
            weatherFlags |= 2;  // bit1 = camera underwater Beer-Lambert medium
        }

        RendererSettings settings = RendererSettingsStore.instance().activeSettings();
        int benchSpp = Integer.getInteger("pathtracer.bench.spp", 0);
        int benchBounces = Integer.getInteger("pathtracer.bench.bounces", 0);
        String benchScale = System.getProperty("pathtracer.bench.scale", "");
        RendererSettings.ResolutionScale activeScale = settings.resolutionScale();
        if (!benchScale.isEmpty()) {
            try { activeScale = RendererSettings.ResolutionScale.valueOf(benchScale); } catch (IllegalArgumentException ignored) {}
        }
        int activeSpp = (benchSpp > 0) ? benchSpp : settings.samplesPerPixel();
        int activeBounces = (benchBounces > 0) ? benchBounces : settings.maximumBounces();
        int renderW = Math.max(320, activeScale.scaledExtent(outputW));
        int renderH = Math.max(180, activeScale.scaledExtent(outputH));
        // 小窗口（<= 720p 如默认 854x480 窗口）下不进一步降采样至模糊的 320p，直接以 100% 原生锐利分辨率渲染（100+ FPS）
        if (activeScale != RendererSettings.ResolutionScale.HALF && outputW <= 1280 && outputH <= 720) {
            renderW = outputW;
            renderH = outputH;
        }
        float exposure = (float) Math.pow(2.0, settings.exposureCompensation());
        int featureFlags = settings.packRenderFeatureFlags();

        ByteBuffer snapBuf = writer.writeFrameSnapshot(
                worldEpoch, resourceEpoch, frameSequence,
                currPos, currRight, currUp, currFwd, currTanHalfFov,
                prevPos, prevRight, prevUp, prevFwd, prevTanHalfFov,
                sunDir, skyZen, skyHor,
                exposure, (float) (level.getGameTime() % 1000000L), weatherFlags, historyResetFlags,
                renderW, renderH, outputW, outputH, featureFlags);

        if (frameSequence == 370) {
            BlockPos checkP = new BlockPos(201, 79, 516);
            BlockState checkS = level.getBlockState(checkP);
            PathTracerClient.LOGGER.info("[TERRAIN-PROBE-UNDER] (201,79,516)={} nid={} syn12_4_32={} syn12_4_31={}",
                    checkS, stateToNativeId.get(Block.getId(checkS)),
                    syncedSections.contains(SectionPos.asLong(12, 4, 32)),
                    syncedSections.contains(SectionPos.asLong(12, 4, 31)));
            float aspect = (float) outputW / (float) outputH;
            int[][] testPix = {{410, 430}, {1680, 380}, {1680, 350}};
            PathTracerClient.LOGGER.info("[TERRAIN-PROBE] cam=({},{},{}) syncedSecs={} spiralCursor={} effRad={}",
                    currPos[0], currPos[1], currPos[2], syncedSections.size(), spiralCursor, effectiveRadius);
            for (int[] tp : testPix) {
                float u = (tp[0] + 0.5f) / outputW;
                float v = (tp[1] + 0.5f) / outputH;
                float ndcX = u * 2.0f - 1.0f;
                float ndcY = 1.0f - v * 2.0f;
                float dx = currRight[0] * (ndcX * aspect * currTanHalfFov) + currUp[0] * (ndcY * currTanHalfFov) + currFwd[0];
                float dy = currRight[1] * (ndcX * aspect * currTanHalfFov) + currUp[1] * (ndcY * currTanHalfFov) + currFwd[1];
                float dz = currRight[2] * (ndcX * aspect * currTanHalfFov) + currUp[2] * (ndcY * currTanHalfFov) + currFwd[2];
                float dl = (float) Math.sqrt(dx * dx + dy * dy + dz * dz);
                dx /= dl; dy /= dl; dz /= dl;
                StringBuilder sb = new StringBuilder();
                int hits = 0;
                BlockPos lastBp = null;
                for (float t = 0.5f; t < 400.0f && hits < 12; t += 0.35f) {
                    BlockPos bp = BlockPos.containing(currPos[0] + dx * t, currPos[1] + dy * t, currPos[2] + dz * t);
                    if (bp.equals(lastBp)) continue;
                    lastBp = bp;
                    BlockState bs = level.getBlockState(bp);
                    if (!bs.isAir()) {
                        int sx = SectionPos.blockToSectionCoord(bp.getX());
                        int sy = SectionPos.blockToSectionCoord(bp.getY());
                        int sz = SectionPos.blockToSectionCoord(bp.getZ());
                        boolean syn = syncedSections.contains(SectionPos.asLong(sx, sy, sz));
                        boolean hasChk = (level.getChunkSource().getChunkNow(sx, sz) != null);
                        Integer nid = stateToNativeId.get(Block.getId(bs));
                        sb.append(String.format(" [t=%.1f pos=(%d,%d,%d) sec=(%d,%d,%d) syn=%s chk=%s nid=%s st=%s]",
                                t, bp.getX(), bp.getY(), bp.getZ(), sx, sy, sz, syn, hasChk, nid, bs));
                        hits++;
                    }
                }
                PathTracerClient.LOGGER.info("[TERRAIN-PROBE] pix=({},{}) dir=({},{},{}) ->{}",
                        tp[0], tp[1], String.format("%.3f", dx), String.format("%.3f", dy), String.format("%.3f", dz),
                        hits == 0 ? " SKY_MISS_IN_MC_LEVEL" : sb.toString());
            }
        }

        int rc = PresentBridge.nativeSceneSubmitWorldFrame(
                snapBuf,
                Math.max(1, Math.min(16, activeBounces)),
                activeSpp,
                (float) settings.sharpening(),
                outEpochAndSlot);

        System.arraycopy(currPos, 0, prevPos, 0, 3);
        System.arraycopy(currRight, 0, prevRight, 0, 3);
        System.arraycopy(currUp, 0, prevUp, 0, 3);
        System.arraycopy(currFwd, 0, prevFwd, 0, 3);
        prevTanHalfFov = currTanHalfFov;
        hasPrevCam = true;
        return rc;
    }

    private static int computeMaxSyncedRadius(int centerCx, int centerCz) {
        int maxR = 0;
        for (long key : syncedSections) {
            int r = Math.max(Math.abs(SectionPos.x(key) - centerCx), Math.abs(SectionPos.z(key) - centerCz));
            if (r > maxR) maxR = r;
        }
        return maxR;
    }

    private static void streamPriorityDirtySections(ClientLevel level) {
        if (priorityDirtySections.isEmpty()) return;
        int pushed = 0;
        Iterator<Long> it = priorityDirtySections.iterator();
        while (it.hasNext() && pushed < 32) {
            long key = it.next();
            it.remove();
            int sx = SectionPos.x(key);
            int sy = SectionPos.y(key);
            int sz = SectionPos.z(key);
            LevelChunk chunk = level.getChunkSource().getChunkNow(sx, sz);
            if (chunk == null) continue;
            int idx = sy - chunk.getMinSectionY();
            LevelChunkSection[] sections = chunk.getSections();
            if (idx < 0 || idx >= sections.length) continue;
            LevelChunkSection sec = sections[idx];
            if (sec == null) continue;
            if (pushOneSection(sx, sy, sz, sec, true)) {
                syncedSections.add(key);
                pushed++;
            }
        }
    }

    private static void streamUnloadOutOfRange(int centerCx, int centerCz, int maxDist) {
        int count = 0;
        Iterator<Long> it = syncedSections.iterator();
        while (it.hasNext() && count < 128) {
            long key = it.next();
            int sx = SectionPos.x(key);
            int sy = SectionPos.y(key);
            int sz = SectionPos.z(key);
            if (Math.abs(sx - centerCx) > maxDist || Math.abs(sz - centerCz) > maxDist) {
                unloadScratch[count * 3] = sx;
                unloadScratch[count * 3 + 1] = sy;
                unloadScratch[count * 3 + 2] = sz;
                count++;
                it.remove();
                syncedBiomeChunks.remove((((long) sx) << 32) ^ (sz & 0xFFFFFFFFL));
            }
        }
        if (count > 0) {
            ByteBuffer buf = writer.writeSectionUnloadBatch(
                    worldEpoch, resourceEpoch, ++revisionCounter, unloadScratch, count);
            PresentBridge.nativeSceneSubmitSectionUnloadBatch(buf);
        }
    }

    private static void streamLoadedSections(
            Minecraft mc, ClientLevel level, int centerCx, int centerCy, int centerCz,
            int radius, float camFwdX, float camFwdZ) {
        final long startNs = System.nanoTime();
        final int synced = syncedSections.size();
        final long budgetNs = (synced < 600) ? 2_600_000L : 1_100_000L;
        final int maxPerFrame = (synced < 600) ? 36 : ((synced < 1800) ? 16 : 8);

        float fLen = (float) Math.sqrt(camFwdX * camFwdX + camFwdZ * camFwdZ);
        float fx = (fLen > 1e-4f) ? (camFwdX / fLen) : 0.0f;
        float fz = (fLen > 1e-4f) ? (camFwdZ / fLen) : -1.0f;

        if (centerCx != lastStreamCx || centerCz != lastStreamCz) {
            lastStreamCx = centerCx;
            lastStreamCz = centerCz;
            spiralCursor = 0;
        }

        final int clampedR = Math.min(radius, MAX_SPIRAL_RADIUS);
        final int totalCols = SPIRAL_DX.length;
        int pushed = 0;
        int scannedCols = 0;
        final int maxScanCols = (synced < 600) ? 400 : 180;

        while (scannedCols < maxScanCols && pushed < maxPerFrame) {
            if (pushed > 0 && (System.nanoTime() - startNs) >= budgetNs) {
                break;
            }
            int idxCol = spiralCursor;
            int r = SPIRAL_R[idxCol];
            if (r > clampedR) {
                spiralCursor = 0;
                break;
            }
            scannedCols++;

            int dx = SPIRAL_DX[idxCol];
            int dz = SPIRAL_DZ[idxCol];
            if (synced < 320 && r > 4) {
                float dotFwd = (dx * fx + dz * fz) / Math.max(1.0f, (float) Math.sqrt(dx * dx + dz * dz));
                if (dotFwd < -0.25f) {
                    spiralCursor = (spiralCursor + 1) % totalCols;
                    continue;
                }
            }

            int cx = centerCx + dx;
            int cz = centerCz + dz;
            LevelChunk chunk = level.getChunkSource().getChunkNow(cx, cz);
            if (chunk == null) {
                spiralCursor = (spiralCursor + 1) % totalCols;
                continue;
            }

            long colKey = (((long) cx) << 32) ^ (cz & 0xFFFFFFFFL);
            if (syncedBiomeChunks.add(colKey)) {
                uploadChunkBiomeTints(mc, level, chunk, cx, cz);
            }

            LevelChunkSection[] sections = chunk.getSections();
            int minSecY = chunk.getMinSectionY();
            int maxSecY = minSecY + sections.length - 1;

            // 计算该区块最低地表高度对应的 section Y：
            // 近景 (r <= 6) 或下界全高完整加载（满足深矿洞与垂直挖掘）；
            // 中远景 (r > 6) 完整加载从最低谷底往下再探 2 个 section 直至山巅 y=320 的全部地表山体，跳过深埋地下 100m 的封闭深板岩层！
            int floorSecY = minSecY;
            if (r > 6 && level.dimension() == Level.OVERWORLD) {
                int minSurfY = 320;
                try {
                    for (int hz = 2; hz <= 14; hz += 6) {
                        for (int hx = 2; hx <= 14; hx += 6) {
                            int hy = chunk.getHeight(net.minecraft.world.level.levelgen.Heightmap.Types.OCEAN_FLOOR, hx, hz);
                            if (hy < minSurfY) minSurfY = hy;
                        }
                    }
                    int surfFloorSec = SectionPos.blockToSectionCoord(minSurfY) - 2;
                    floorSecY = Math.max(minSecY, Math.min(surfFloorSec, centerCy - 2));
                } catch (Throwable ignored) {
                    floorSecY = minSecY;
                }
            }

            boolean columnCompleted = true;
            // 从下往上（谷底基座 -> 山腰 -> 山顶树冠）整列连贯推送，且整列推完才推进 spiralCursor，100% 根除任何悬空山体！
            for (int sy = floorSecY; sy <= maxSecY; sy++) {
                int sIdx = sy - minSecY;
                if (sIdx < 0 || sIdx >= sections.length) continue;
                LevelChunkSection sec = sections[sIdx];
                if (sec == null || sec.hasOnlyAir()) continue;
                long key = SectionPos.asLong(cx, sy, cz);
                if (syncedSections.contains(key)) continue;
                if (pushed >= maxPerFrame || (pushed > 0 && (System.nanoTime() - startNs) >= budgetNs)) {
                    columnCompleted = false;
                    break;
                }
                if (pushOneSection(cx, sy, cz, sec, false)) {
                    syncedSections.add(key);
                    pushed++;
                }
            }
            if (!columnCompleted) {
                return;  // 保留 spiralCursor 指向当前未完结列，下一帧紧接着补齐该列剩余垂直层！
            }
            spiralCursor = (spiralCursor + 1) % totalCols;
        }
    }

    private static void uploadChunkBiomeTints(Minecraft mc, ClientLevel level, LevelChunk chunk, int cx, int cz) {
        BlockState grassSt = Blocks.GRASS_BLOCK.defaultBlockState();
        BlockState leafSt  = Blocks.OAK_LEAVES.defaultBlockState();
        BlockState waterSt = Blocks.WATER.defaultBlockState();
        var grassTintSrc = mc.getBlockColors().getTintSource(grassSt, 0);
        var leafTintSrc  = mc.getBlockColors().getTintSource(leafSt, 0);
        var waterTintSrc = mc.getBlockColors().getTintSource(waterSt, 0);

        int baseX = cx << 4;
        int baseZ = cz << 4;
        BlockPos.MutableBlockPos mpos = new BlockPos.MutableBlockPos();
        int outIdx = 0;
        for (int sz = 0; sz < 4; sz++) {
            int wz = baseZ + sz * 4 + 2;
            for (int sx = 0; sx < 4; sx++) {
                int wx = baseX + sx * 4 + 2;
                int surfY = 72;
                try {
                    surfY = Math.max(level.getMinY() + 4,
                            chunk.getHeight(net.minecraft.world.level.levelgen.Heightmap.Types.MOTION_BLOCKING, sx * 4 + 2, sz * 4 + 2));
                } catch (Throwable ignored) {}
                mpos.set(wx, surfY, wz);
                int gCol = 0x79C05A;
                int fCol = 0x59AE30;
                int wCol = 0x3F76E4;
                try {
                    if (grassTintSrc != null) {
                        int c = grassTintSrc.colorInWorld(grassSt, level, mpos);
                        if (c != -1) gCol = c & 0xFFFFFF;
                    }
                    if (leafTintSrc != null) {
                        int c = leafTintSrc.colorInWorld(leafSt, level, mpos);
                        if (c != -1) fCol = c & 0xFFFFFF;
                    }
                    if (waterTintSrc != null) {
                        int c = waterTintSrc.colorInWorld(waterSt, level, mpos);
                        if (c != -1) wCol = c & 0xFFFFFF;
                    } else {
                        wCol = level.getBiome(mpos).value().getWaterColor() & 0xFFFFFF;
                    }
                } catch (Throwable ignored) {}
                biomeScratch48[outIdx++] = gCol;
                biomeScratch48[outIdx++] = fCol;
                biomeScratch48[outIdx++] = wCol;
            }
        }
        PresentBridge.nativeSceneUpdateBiomeChunk(cx, cz, biomeScratch48);
    }

    private static boolean pushOneSection(int sx, int sy, int sz, LevelChunkSection sec) {
        return pushOneSection(sx, sy, sz, sec, false);
    }

    private static boolean pushOneSection(int sx, int sy, int sz, LevelChunkSection sec, boolean highPriority) {
        // 游程缓存加速（MC 区块中 75%+ 相邻方块为同一种 BlockState，指针相等直取 ID，序列化提速 ~4x！）
        BlockState lastState = null;
        int lastNativeId = 0;
        int idx = 0;
        for (int y = 0; y < 16; y++) {
            for (int z = 0; z < 16; z++) {
                for (int x = 0; x < 16; x++) {
                    BlockState st = sec.getBlockState(x, y, z);
                    if (st == lastState) {
                        blockScratch4096[idx++] = lastNativeId;
                    } else {
                        lastState = st;
                        lastNativeId = st.isAir() ? 0 : resolveOrRegisterState(st);
                        blockScratch4096[idx++] = lastNativeId;
                    }
                }
            }
        }
        int sectionFlags = highPriority ? 1 : 0;
        return PresentBridge.nativeSceneSubmitSectionDirect(sx, sy, sz, sectionFlags, blockScratch4096) == PresentBridge.PT_OK;
    }

    /** 方向映射至 Native 6 面序：+X(0), -X(1), +Y(2), -Y(3), +Z(4), -Z(5)。 */
    private static int faceIndex(Direction dir) {
        return switch (dir) {
            case EAST  -> 0;
            case WEST  -> 1;
            case UP    -> 2;
            case DOWN  -> 3;
            case SOUTH -> 4;
            case NORTH -> 5;
        };
    }

    private static int resolveTintRgb(Minecraft mc, BlockState state, BlockPos samplePos, int tintIndex) {
        if (tintIndex < 0 || lastLevel == null) return -1;
        try {
            var tintSrc = mc.getBlockColors().getTintSource(state, tintIndex);
            if (tintSrc == null) return -1;
            return tintSrc.colorInWorld(state, lastLevel, samplePos);
        } catch (Throwable ignored) {
            return -1;
        }
    }

    /** 将一个 MC 26.3 TextureAtlasSprite（可选叠加第二层 tint overlay，如草方块侧面草缘）重采样为 16x16 RGBA8 上传至 Native TextureAtlas。 */
    private static int resolveOrUploadSprite(TextureAtlasSprite sprite) {
        return resolveOrUploadSprite(sprite, null, -1);
    }

    private static int resolveOrUploadSprite(TextureAtlasSprite baseSprite,
                                             TextureAtlasSprite overlaySprite,
                                             int overlayTintRgb) {
        if (baseSprite == null) return 0;
        SpriteContents baseContents = baseSprite.contents();
        if (baseContents == null) return 0;
        String cacheKey = (overlaySprite != null && overlaySprite.contents() != null)
                ? (baseContents.name() + "+" + overlaySprite.contents().name() + "#" + Integer.toHexString(overlayTintRgb))
                : baseContents.name().toString();
        Integer existing = spriteToTexId.get(cacheKey);
        if (existing != null) return existing;

        if (nextTexId >= MAX_BLOCK_TEX_SLOTS) return 0;

        NativeImage baseImg;
        try {
            baseImg = ((SpriteContentsAccessor) (Object) baseContents).pathtracer$originalImage();
        } catch (Throwable t) {
            return 0;
        }
        if (baseImg == null || baseImg.getWidth() <= 0 || baseImg.getHeight() <= 0) return 0;
        int baseW = Math.min(baseContents.width(), baseImg.getWidth());
        int baseH = Math.min(baseContents.height(), baseImg.getHeight());
        if (baseW <= 0 || baseH <= 0) return 0;

        NativeImage ovImg = null;
        int ovW = 0, ovH = 0;
        if (overlaySprite != null && overlaySprite.contents() != null) {
            try {
                ovImg = ((SpriteContentsAccessor) (Object) overlaySprite.contents()).pathtracer$originalImage();
                if (ovImg != null && ovImg.getWidth() > 0 && ovImg.getHeight() > 0) {
                    ovW = Math.min(overlaySprite.contents().width(), ovImg.getWidth());
                    ovH = Math.min(overlaySprite.contents().height(), ovImg.getHeight());
                } else {
                    ovImg = null;
                }
            } catch (Throwable ignored) {
                ovImg = null;
            }
        }
        float tr = (overlayTintRgb != -1) ? (((overlayTintRgb >> 16) & 0xFF) / 255.0f) : 1.0f;
        float tg = (overlayTintRgb != -1) ? (((overlayTintRgb >> 8) & 0xFF) / 255.0f) : 1.0f;
        float tb = (overlayTintRgb != -1) ? ((overlayTintRgb & 0xFF) / 255.0f) : 1.0f;

        tileUploadBuf.clear();
        for (int ty = 0; ty < ATLAS_TILE_SIZE; ty++) {
            int sy = (ty * baseH) / ATLAS_TILE_SIZE;
            for (int tx = 0; tx < ATLAS_TILE_SIZE; tx++) {
                int sx = (tx * baseW) / ATLAS_TILE_SIZE;
                int argb = baseImg.getPixel(sx, sy);
                int r = (argb >> 16) & 0xFF;
                int g = (argb >> 8) & 0xFF;
                int b = argb & 0xFF;
                int a = (argb >>> 24) & 0xFF;

                if (ovImg != null && ovW > 0 && ovH > 0) {
                    int osy = (ty * ovH) / ATLAS_TILE_SIZE;
                    int osx = (tx * ovW) / ATLAS_TILE_SIZE;
                    int oargb = ovImg.getPixel(osx, osy);
                    int oa = (oargb >>> 24) & 0xFF;
                    if (oa > 0) {
                        float alpha = oa / 255.0f;
                        int or = Math.min(255, Math.round(((oargb >> 16) & 0xFF) * tr));
                        int og = Math.min(255, Math.round(((oargb >> 8) & 0xFF) * tg));
                        int ob = Math.min(255, Math.round((oargb & 0xFF) * tb));
                        r = Math.round(r * (1.0f - alpha) + or * alpha);
                        g = Math.round(g * (1.0f - alpha) + og * alpha);
                        b = Math.round(b * (1.0f - alpha) + ob * alpha);
                        a = Math.max(a, oa);
                    }
                }
                tileUploadBuf.put((byte) r);
                tileUploadBuf.put((byte) g);
                tileUploadBuf.put((byte) b);
                tileUploadBuf.put((byte) a);
            }
        }
        tileUploadBuf.flip();

        int texId = nextTexId++;
        int tileIdx = texId - 1;
        int dstX = (tileIdx % ATLAS_TILES_PER_ROW) * ATLAS_TILE_SIZE;
        int dstY = (tileIdx / ATLAS_TILES_PER_ROW) * ATLAS_TILE_SIZE;
        int rc = PresentBridge.nativeSceneUploadAtlasSubImage(
                texId, dstX, dstY, ATLAS_TILE_SIZE, ATLAS_TILE_SIZE, tileUploadBuf);
        if (rc != PresentBridge.PT_OK) {
            return 0;
        }
        if (ovImg == null && baseImg.getHeight() >= baseH * 2) {
            registerAnimatedFramesFromImage(baseContents.name().getPath(), texId, dstX, dstY, baseImg, baseW, baseH);
        }
        spriteToTexId.put(cacheKey, texId);
        return texId;
    }

    /** 草方块侧面专属无烘焙贴图：RGB 保留泥土底色，草缘覆层区写入灰度亮度并将覆层权重编码入 Alpha 通道，由着色器按世界坐标实时乘群系草色！ */
    private static int resolveOrUploadGrassSideSprite(TextureAtlasSprite baseSprite, TextureAtlasSprite overlaySprite) {
        if (baseSprite == null || overlaySprite == null) return resolveOrUploadSprite(baseSprite);
        SpriteContents bc = baseSprite.contents();
        SpriteContents oc = overlaySprite.contents();
        if (bc == null || oc == null) return resolveOrUploadSprite(baseSprite);
        String cacheKey = bc.name() + "+grass_ov_dyn:" + oc.name();
        Integer existing = spriteToTexId.get(cacheKey);
        if (existing != null) return existing;
        if (nextTexId >= MAX_BLOCK_TEX_SLOTS) return resolveOrUploadSprite(baseSprite);

        try {
            NativeImage bImg = ((SpriteContentsAccessor) (Object) bc).pathtracer$originalImage();
            NativeImage oImg = ((SpriteContentsAccessor) (Object) oc).pathtracer$originalImage();
            if (bImg == null || oImg == null) return resolveOrUploadSprite(baseSprite);
            int bw = Math.min(bc.width(), bImg.getWidth()), bh = Math.min(bc.height(), bImg.getHeight());
            int ow = Math.min(oc.width(), oImg.getWidth()), oh = Math.min(oc.height(), oImg.getHeight());
            if (bw <= 0 || bh <= 0 || ow <= 0 || oh <= 0) return resolveOrUploadSprite(baseSprite);

            tileUploadBuf.clear();
            for (int ty = 0; ty < ATLAS_TILE_SIZE; ty++) {
                int sy = (ty * bh) / ATLAS_TILE_SIZE;
                int osy = (ty * oh) / ATLAS_TILE_SIZE;
                for (int tx = 0; tx < ATLAS_TILE_SIZE; tx++) {
                    int sx = (tx * bw) / ATLAS_TILE_SIZE;
                    int osx = (tx * ow) / ATLAS_TILE_SIZE;
                    int bargb = bImg.getPixel(sx, sy);
                    int oargb = oImg.getPixel(osx, osy);
                    int oa = (oargb >>> 24) & 0xFF;
                    if (oa > 24) {
                        tileUploadBuf.put((byte) ((oargb >> 16) & 0xFF));
                        tileUploadBuf.put((byte) ((oargb >> 8) & 0xFF));
                        tileUploadBuf.put((byte) (oargb & 0xFF));
                        tileUploadBuf.put((byte) oa);
                    } else {
                        tileUploadBuf.put((byte) ((bargb >> 16) & 0xFF));
                        tileUploadBuf.put((byte) ((bargb >> 8) & 0xFF));
                        tileUploadBuf.put((byte) (bargb & 0xFF));
                        tileUploadBuf.put((byte) 0);
                    }
                }
            }
            tileUploadBuf.flip();
            int texId = nextTexId++;
            int tileIdx = texId - 1;
            int dstX = (tileIdx % ATLAS_TILES_PER_ROW) * ATLAS_TILE_SIZE;
            int dstY = (tileIdx / ATLAS_TILES_PER_ROW) * ATLAS_TILE_SIZE;
            if (PresentBridge.nativeSceneUploadAtlasSubImage(
                    texId, dstX, dstY, ATLAS_TILE_SIZE, ATLAS_TILE_SIZE, tileUploadBuf) == PresentBridge.PT_OK) {
                spriteToTexId.put(cacheKey, texId);
                return texId;
            }
        } catch (Throwable ignored) {}
        return resolveOrUploadSprite(baseSprite);
    }

    /** 从资源包直接加载 16x16 方块纹理（含多帧流体/传送门动画条带）至方块图集槽。 */
    private static int resolveOrUploadBlockResourceTile(Minecraft mc, String path) {
        String cacheKey = "blocktile:" + path;
        Integer existing = spriteToTexId.get(cacheKey);
        if (existing != null) return existing;
        if (nextTexId >= MAX_BLOCK_TEX_SLOTS) return 0;
        try {
            Optional<Resource> res = mc.getResourceManager().getResource(Identifier.withDefaultNamespace(path));
            if (res.isEmpty()) return 0;
            try (InputStream is = res.get().open(); NativeImage img = NativeImage.read(is)) {
                int frameSz = Math.min(img.getWidth(), img.getHeight());
                if (path.contains("_flow") && img.getWidth() >= 32 && img.getHeight() >= img.getWidth() * 2) {
                    frameSz = img.getWidth() / 2;
                }
                if (frameSz <= 0) return 0;
                tileUploadBuf.clear();
                for (int ty = 0; ty < ATLAS_TILE_SIZE; ty++) {
                    int sy = (ty * frameSz) / ATLAS_TILE_SIZE;
                    for (int tx = 0; tx < ATLAS_TILE_SIZE; tx++) {
                        int sx = (tx * frameSz) / ATLAS_TILE_SIZE;
                        int argb = img.getPixel(sx, sy);
                        tileUploadBuf.put((byte) ((argb >> 16) & 0xFF));
                        tileUploadBuf.put((byte) ((argb >> 8) & 0xFF));
                        tileUploadBuf.put((byte) (argb & 0xFF));
                        tileUploadBuf.put((byte) ((argb >>> 24) & 0xFF));
                    }
                }
                tileUploadBuf.flip();
                int texId = nextTexId++;
                int tileIdx = texId - 1;
                int dstX = (tileIdx % ATLAS_TILES_PER_ROW) * ATLAS_TILE_SIZE;
                int dstY = (tileIdx / ATLAS_TILES_PER_ROW) * ATLAS_TILE_SIZE;
                if (PresentBridge.nativeSceneUploadAtlasSubImage(
                        texId, dstX, dstY, ATLAS_TILE_SIZE, ATLAS_TILE_SIZE, tileUploadBuf) == PresentBridge.PT_OK) {
                    if (img.getHeight() >= frameSz * 2) {
                        registerAnimatedFramesFromImage(path, texId, dstX, dstY, img, frameSz, frameSz);
                    }
                    spriteToTexId.put(cacheKey, texId);
                    return texId;
                }
            }
        } catch (Throwable ignored) {}
        return 0;
    }

    private static void registerAnimatedFramesFromImage(
            String nameHint, int texId, int dstX, int dstY, NativeImage img, int frameW, int frameH) {
        int rawFrames = Math.min(64, img.getHeight() / Math.max(1, frameH));
        if (rawFrames < 2) return;
        byte[][] frames = new byte[rawFrames][ATLAS_TILE_SIZE * ATLAS_TILE_SIZE * 4];
        for (int f = 0; f < rawFrames; f++) {
            int yBase = f * frameH;
            byte[] dst = frames[f];
            int p = 0;
            for (int ty = 0; ty < ATLAS_TILE_SIZE; ty++) {
                int sy = yBase + (ty * frameH) / ATLAS_TILE_SIZE;
                for (int tx = 0; tx < ATLAS_TILE_SIZE; tx++) {
                    int sx = (tx * frameW) / ATLAS_TILE_SIZE;
                    int argb = img.getPixel(sx, sy);
                    dst[p++] = (byte) ((argb >> 16) & 0xFF);
                    dst[p++] = (byte) ((argb >> 8) & 0xFF);
                    dst[p++] = (byte) (argb & 0xFF);
                    dst[p++] = (byte) ((argb >>> 24) & 0xFF);
                }
            }
        }
        String n = nameHint.toLowerCase();
        int ticksPerFrame = 3;
        boolean pingPong = false;
        if (n.contains("lava_still")) { ticksPerFrame = 4; pingPong = true; }
        else if (n.contains("lava_flow")) { ticksPerFrame = 3; }
        else if (n.contains("water_still")) { ticksPerFrame = 2; }
        else if (n.contains("water_flow")) { ticksPerFrame = 1; }
        else if (n.contains("fire") || n.contains("portal")) { ticksPerFrame = 1; }
        else if (n.contains("sea_lantern") || n.contains("magma")) { ticksPerFrame = 5; pingPong = true; }
        else if (n.contains("prismarine")) { ticksPerFrame = 20; pingPong = true; }
        animatedSprites.add(new AnimatedSpriteEntry(texId, dstX, dstY, frames, ticksPerFrame, pingPong));
    }

    private static void tickAnimatedSprites(long gameTime) {
        if (gameTime == lastAnimatedTick || animatedSprites.isEmpty()) return;
        lastAnimatedTick = gameTime;
        long absTick = Math.abs(gameTime);
        for (AnimatedSpriteEntry e : animatedSprites) {
            int n = e.framesRgba.length;
            if (n < 2) continue;
            long step = absTick / e.ticksPerFrame;
            int idx;
            if (e.pingPong && n > 2) {
                int period = 2 * n - 2;
                int m = (int) (step % period);
                idx = (m < n) ? m : (period - m);
            } else {
                idx = (int) (step % n);
            }
            if (idx != e.lastFrameIdx) {
                e.lastFrameIdx = idx;
                tileUploadBuf.clear();
                tileUploadBuf.put(e.framesRgba[idx]);
                tileUploadBuf.flip();
                PresentBridge.nativeSceneUploadAtlasSubImage(
                        e.texId, e.dstX, e.dstY, ATLAS_TILE_SIZE, ATLAS_TILE_SIZE, tileUploadBuf);
            }
        }
    }

    /** 精确求解满立方体单面 3-bit 二面体 UV 旋转/镜像码（0..7），完美还原横置原木、木桶、侦测器、熔炉、带釉陶瓦、柱体纹理朝向！ */
    private static int computeCubeFaceUvCode(BakedQuad q, int faceDir) {
        if (q == null) return 0;
        TextureAtlasSprite spr = q.materialInfo().sprite();
        if (spr == null) return 0;
        float uMin = spr.getU0(), uSpan = spr.getU1() - uMin;
        float vMin = spr.getV0(), vSpan = spr.getV1() - vMin;
        if (Math.abs(uSpan) < 1e-6f || Math.abs(vSpan) < 1e-6f) return 0;

        float[] cs = new float[4], ct = new float[4];
        float[] qu = new float[4], qv = new float[4];
        for (int k = 0; k < 4; k++) {
            Vector3fc p = q.position(k);
            float x = Math.max(0.0f, Math.min(1.0f, p.x()));
            float y = Math.max(0.0f, Math.min(1.0f, p.y()));
            float z = Math.max(0.0f, Math.min(1.0f, p.z()));
            switch (faceDir) {
                case 0 -> { cs[k] = 1.0f - z; ct[k] = 1.0f - y; }
                case 1 -> { cs[k] = z;        ct[k] = 1.0f - y; }
                case 2 -> { cs[k] = x;        ct[k] = z;        }
                case 3 -> { cs[k] = x;        ct[k] = 1.0f - z; }
                case 4 -> { cs[k] = x;        ct[k] = 1.0f - y; }
                default-> { cs[k] = 1.0f - x; ct[k] = 1.0f - y; }
            }
            long puv = q.packedUV(k);
            qu[k] = (UVPair.unpackU(puv) - uMin) / uSpan;
            qv[k] = (UVPair.unpackV(puv) - vMin) / vSpan;
        }
        int bestCode = 0;
        float bestErr = 1e9f;
        for (int code = 0; code < 8; code++) {
            float err = 0.0f;
            for (int k = 0; k < 4; k++) {
                float s = cs[k], t = ct[k];
                float pu, pv;
                switch (code) {
                    case 0 -> { pu = s;        pv = t;        }
                    case 1 -> { pu = 1.0f - t; pv = s;        }
                    case 2 -> { pu = 1.0f - s; pv = 1.0f - t; }
                    case 3 -> { pu = t;        pv = 1.0f - s; }
                    case 4 -> { pu = 1.0f - s; pv = t;        }
                    case 5 -> { pu = t;        pv = s;        }
                    case 6 -> { pu = s;        pv = 1.0f - t; }
                    default-> { pu = 1.0f - t; pv = 1.0f - s; }
                }
                err += Math.abs(pu - qu[k]) + Math.abs(pv - qv[k]);
            }
            if (err < bestErr) {
                bestErr = err;
                bestCode = code;
            }
        }
        return bestCode;
    }

    private static int classifyDynamicBiomeTintFlag(String blockPath, boolean isLeaves, int tintIdx) {
        if (tintIdx < 0) return 0;
        if (blockPath.equals("spruce_leaves") || blockPath.equals("birch_leaves")
                || blockPath.equals("lily_pad") || blockPath.contains("stem")
                || blockPath.equals("redstone_wire")) {
            return 0;
        }
        if (isLeaves || blockPath.equals("vine")) {
            return MAT_FLAG_TINT_FOLIAGE;
        }
        if (blockPath.contains("water") || blockPath.equals("bubble_column")) {
            return MAT_FLAG_TINT_WATER;
        }
        return MAT_FLAG_TINT_GRASS;
    }

    /** 写入一个 80 字节 ModelTriangle（与 native/scene/scene_database.h::ModelTriangle 逐字节等价）。 */
    private static void putCustomTriangle(
            ByteBuffer buf,
            Vector3fc p0, Vector3fc p1, Vector3fc p2,
            float nx, float ny, float nz,
            float u0, float v0, float u1, float v1, float u2, float v2,
            int materialId) {
        buf.putFloat(p0.x()).putFloat(p0.y()).putFloat(p0.z());
        buf.putFloat(p1.x()).putFloat(p1.y()).putFloat(p1.z());
        buf.putFloat(p2.x()).putFloat(p2.y()).putFloat(p2.z());
        buf.putFloat(nx).putFloat(ny).putFloat(nz);
        buf.putFloat(u0).putFloat(v0);
        buf.putFloat(u1).putFloat(v1);
        buf.putFloat(u2).putFloat(v2);
        buf.putInt(materialId);
        buf.putInt(0xFFFFFFFF);
    }

    /** 注册或复用一个 u32 材质记录（零哈希冲突完整键，彻底避免同贴图不同发光色/粗糙度/玻璃染色串色！）。 */
    private static int getOrCreateMaterial(
            int alphaMode, int flags, int texId,
            float r, float g, float b, float roughness,
            float er, float eg, float eb, float metallic,
            float ar, float ag, float ab, float ior,
            int tintRgb, int emission) {
        String key = alphaMode + "|" + flags + "|" + texId + "|" + tintRgb + "|" + emission
                + "|" + Math.round(r * 100) + "," + Math.round(g * 100) + "," + Math.round(b * 100)
                + "|" + Math.round(er * 10) + "," + Math.round(eg * 10) + "," + Math.round(eb * 10)
                + "|" + Math.round(roughness * 100) + "|" + Math.round(metallic * 100)
                + "|" + Math.round(ar * 100) + "," + Math.round(ag * 100) + "," + Math.round(ab * 100)
                + "|" + Math.round(ior * 100);
        Integer cached = materialCache.get(key);
        if (cached != null) return cached;
        int matId = nextMaterialId++;
        ByteBuffer matBuf = writer.writeMaterialRecord(
                matId, alphaMode, flags, texId,
                r, g, b, roughness,
                er, eg, eb, metallic,
                ar, ag, ab, ior);
        PresentBridge.nativeSceneRegisterMaterial(matBuf);
        materialCache.put(key, matId);
        return matId;
    }

    /** 供 EntitySkeletonCapture 复用：查询已上传纹理缓存。 */
    static Integer findCachedTexture(String cacheKey) {
        return spriteToTexId.get(cacheKey);
    }

    /** 供 EntitySkeletonCapture 复用：上传 16x16 方块/物品精灵。 */
    static int resolveOrUploadSpritePublic(TextureAtlasSprite sprite) {
        return resolveOrUploadSprite(sprite);
    }

    /** 供 EntitySkeletonCapture 复用：注册捕获到的生物/盔甲/物品材质（支持外层皮肤 Cutout 透明镂空）。 */
    static int registerCapturedEntityMaterial(
            int alphaMode, int texId, float r, float g, float b,
            float rough, float metal, float er, float eg, float eb, float ior) {
        return registerCapturedEntityMaterialWithFlags(
                alphaMode, 0, texId, r, g, b, rough, metal, er, eg, eb, 0.0f, 0.0f, 0.0f, ior);
    }

    /** 供 EntitySkeletonCapture 复用：注册带特殊物理标志位与吸收率（如史莱姆半透明果冻凝胶）的实体材质。 */
    static int registerCapturedEntityMaterialWithFlags(
            int alphaMode, int flags, int texId, float r, float g, float b,
            float rough, float metal, float er, float eg, float eb,
            float ar, float ag, float ab, float ior) {
        int id = nextMaterialId++;
        ByteBuffer buf = writer.writeMaterialRecord(
                id, alphaMode, flags, texId, r, g, b, rough,
                er, eg, eb, metal, ar, ag, ab, ior);
        PresentBridge.nativeSceneRegisterMaterial(buf);
        return id;
    }

    /**
     * 供 EntitySkeletonCapture 与静态回退共用：将任意尺寸（64x64 / 64x32 / 128x128）皮肤 NativeImage
     * 按规范 [0..1] UV 比例且完整保留 Alpha 通道上传至 Native TextureAtlas 下半区 (y=512..1023)。
     */
    static int uploadSkinNativeImage(String cacheKey, NativeImage img, int w, int h) {
        Integer existing = spriteToTexId.get(cacheKey);
        if (existing != null) return existing;
        if (img == null || w <= 0 || h <= 0 || nextSkinSlot >= MAX_SKIN_SLOTS) return 0;

        int imgW = Math.min(w, img.getWidth());
        int imgH = Math.min(h, img.getHeight());
        if (imgW <= 0 || imgH <= 0) return 0;

        skinUploadBuf.clear();
        for (int ty = 0; ty < SKIN_TILE_SIZE; ty++) {
            int sy = (ty * imgH) / SKIN_TILE_SIZE;
            for (int tx = 0; tx < SKIN_TILE_SIZE; tx++) {
                int sx = (tx * imgW) / SKIN_TILE_SIZE;
                int argb = img.getPixel(sx, sy);
                skinUploadBuf.put((byte) ((argb >> 16) & 0xFF));
                skinUploadBuf.put((byte) ((argb >> 8)  & 0xFF));
                skinUploadBuf.put((byte) ( argb        & 0xFF));
                skinUploadBuf.put((byte) ((argb >>> 24) & 0xFF));  // 保留真实 Alpha 驱动帽子/衣袖/羊毛镂空
            }
        }
        skinUploadBuf.flip();
        int slot = nextSkinSlot++;
        int texId = MAX_BLOCK_TEX_SLOTS + 1 + slot;
        int dstX = (slot % SKIN_TILES_PER_ROW) * SKIN_TILE_SIZE;
        int dstY = 512 + (slot / SKIN_TILES_PER_ROW) * SKIN_TILE_SIZE;
        if (PresentBridge.nativeSceneUploadAtlasSubImage(
                texId, dstX, dstY, SKIN_TILE_SIZE, SKIN_TILE_SIZE, skinUploadBuf) == PresentBridge.PT_OK) {
            spriteToTexId.put(cacheKey, texId);
            return texId;
        }
        spriteToTexId.put(cacheKey, 0);
        return 0;
    }

    /** 从原版资源包加载完整 64x64 实体/玩家/箱子皮肤 UV 图集，直接上传至 Native TextureAtlas 下半区 (y=512..1023)。 */
    private static int resolveOrUploadResourceTexture(Minecraft mc, String path) {
        if (path == null || path.isEmpty()) return 0;
        String cacheKey = "skin64:" + path;
        Integer existing = spriteToTexId.get(cacheKey);
        if (existing != null) return existing;
        if (nextSkinSlot >= MAX_SKIN_SLOTS) return 0;

        try {
            Optional<Resource> res = mc.getResourceManager().getResource(Identifier.withDefaultNamespace(path));
            if (res.isEmpty()) {
                spriteToTexId.put(cacheKey, 0);
                return 0;
            }
            try (InputStream is = res.get().open(); NativeImage img = NativeImage.read(is)) {
                return uploadSkinNativeImage(cacheKey, img, img.getWidth(), img.getHeight());
            }
        } catch (Throwable ignored) {
        }
        spriteToTexId.put(cacheKey, 0);
        return 0;
    }

    /** 按 Minecraft 官方 64x64 CubeDefinition 盒展开 UV 公式写入一个部件（头/躯干/四肢/箱子）。 */
    private static void appendMcSkinBoxToMeshBuf(
            ByteBuffer buf, float x0, float y0, float z0, float x1, float y1, float z1,
            int matId, float u, float v, float bw, float bh, float bd, float texH) {
        final float invW = 1.0f / 64.0f;
        final float invH = 1.0f / texH;
        final float[][][] faces = {
            {{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, { 1, 0, 0}},
            {{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1, 0, 0}},
            {{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, { 0, 1, 0}},
            {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, { 0,-1, 0}},
            {{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, { 0, 0, 1}},
            {{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, { 0, 0,-1}},
        };
        final float[][] faceUvRects = {
            {(u + bd + bw) * invW,      (v + bd) * invH, (u + bd + bw + bd) * invW,      (v + bd + bh) * invH},
            {u * invW,                  (v + bd) * invH, (u + bd) * invW,                (v + bd + bh) * invH},
            {(u + bd) * invW,           v * invH,        (u + bd + bw) * invW,           (v + bd) * invH},
            {(u + bd + bw) * invW,      v * invH,        (u + bd + bw + bw) * invW,      (v + bd) * invH},
            {(u + bd) * invW,           (v + bd) * invH, (u + bd + bw) * invW,           (v + bd + bh) * invH},
            {(u + bd + bw + bd) * invW, (v + bd) * invH, (u + bd + bw + bd + bw) * invW, (v + bd + bh) * invH},
        };
        int[][] tris = {{0, 1, 2}, {0, 2, 3}};
        for (int fi = 0; fi < 6; fi++) {
            float[][] f = faces[fi];
            float[] r = faceUvRects[fi];
            float[][] uvs = {{r[0], r[3]}, {r[2], r[3]}, {r[2], r[1]}, {r[0], r[1]}};
            float nx = f[4][0], ny = f[4][1], nz = f[4][2];
            for (int[] t : tris) {
                buf.putFloat(f[t[0]][0]).putFloat(f[t[0]][1]).putFloat(f[t[0]][2]);
                buf.putFloat(f[t[1]][0]).putFloat(f[t[1]][1]).putFloat(f[t[1]][2]);
                buf.putFloat(f[t[2]][0]).putFloat(f[t[2]][1]).putFloat(f[t[2]][2]);
                buf.putFloat(nx).putFloat(ny).putFloat(nz);
                buf.putFloat(uvs[t[0]][0]).putFloat(uvs[t[0]][1]);
                buf.putFloat(uvs[t[1]][0]).putFloat(uvs[t[1]][1]);
                buf.putFloat(uvs[t[2]][0]).putFloat(uvs[t[2]][1]);
                buf.putInt(matId);
                buf.putInt(0xFFFFFFFF);
            }
        }
    }

    /** 根据原版 EntityType 路径映射真实皮肤资源路径（支持常见动物、敌对生物、村民、玩家与船）。 */
    private static String resolveEntitySkinPath(String typePath) {
        return switch (typePath) {
            case "cow"      -> "textures/entity/cow/temperate_cow.png";
            case "sheep"    -> "textures/entity/sheep/sheep.png";
            case "pig"      -> "textures/entity/pig/temperate_pig.png";
            case "chicken"  -> "textures/entity/chicken/temperate_chicken.png";
            case "zombie"   -> "textures/entity/zombie/zombie.png";
            case "skeleton" -> "textures/entity/skeleton/skeleton.png";
            case "creeper"  -> "textures/entity/creeper/creeper.png";
            case "spider"   -> "textures/entity/spider/spider.png";
            case "enderman" -> "textures/entity/enderman/enderman.png";
            case "villager" -> "textures/entity/villager/villager.png";
            case "wolf"     -> "textures/entity/wolf/wolf.png";
            case "horse"    -> "textures/entity/horse/horse_brown.png";
            case "squid"    -> "textures/entity/squid/squid.png";
            case "cod"      -> "textures/entity/fish/cod.png";
            case "salmon"   -> "textures/entity/fish/salmon.png";
            case "bee"      -> "textures/entity/bee/bee.png";
            case "player"   -> "textures/entity/player/wide/steve.png";
            default         -> "textures/entity/" + typePath + "/" + typePath + ".png";
        };
    }

    /** 向 customMeshBuf 追加一个带规范 [0..1] UV 的局部空间轴对齐盒（12 三角形）。 */
    private static void appendBoxToMeshBuf(
            ByteBuffer buf, float x0, float y0, float z0, float x1, float y1, float z1, int matId) {
        final float[][][] faces = {
            {{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, { 1, 0, 0}},
            {{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1, 0, 0}},
            {{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, { 0, 1, 0}},
            {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, { 0,-1, 0}},
            {{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, { 0, 0, 1}},
            {{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, { 0, 0,-1}},
        };
        final float[][] uvs = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
        int[][] tris = {{0, 1, 2}, {0, 2, 3}};
        for (float[][] f : faces) {
            float nx = f[4][0], ny = f[4][1], nz = f[4][2];
            for (int[] t : tris) {
                buf.putFloat(f[t[0]][0]).putFloat(f[t[0]][1]).putFloat(f[t[0]][2]);
                buf.putFloat(f[t[1]][0]).putFloat(f[t[1]][1]).putFloat(f[t[1]][2]);
                buf.putFloat(f[t[2]][0]).putFloat(f[t[2]][1]).putFloat(f[t[2]][2]);
                buf.putFloat(nx).putFloat(ny).putFloat(nz);
                buf.putFloat(uvs[t[0]][0]).putFloat(uvs[t[0]][1]);
                buf.putFloat(uvs[t[1]][0]).putFloat(uvs[t[1]][1]);
                buf.putFloat(uvs[t[2]][0]).putFloat(uvs[t[2]][1]);
                buf.putInt(matId);
                buf.putInt(0xFFFFFFFF);
            }
        }
    }

    private static int registerEntityMat(int texId, float r, float g, float b,
                                         float rough, float metal, float er, float eg, float eb) {
        int id = nextMaterialId++;
        ByteBuffer buf = writer.writeMaterialRecord(
                id, ALPHA_OPAQUE, 0, texId, r, g, b, rough,
                er, eg, eb, metal, 0.0f, 0.0f, 0.0f, 1.5f);
        PresentBridge.nativeSceneRegisterMaterial(buf);
        return id;
    }

    /** 为每个生物种类/方块实体/手持方块注册专属可复用贴图 BLAS 模型（精确 MC 64x64 皮肤 UV 展开：人形/四足动物/箱子）。 */
    private static int getOrCreateTexturedEntityModel(
            String key, boolean humanoid, int texId, float r, float g, float b,
            float rough, float metal, float er, float eg, float eb) {
        Integer existing = entityModelCache.get(key);
        if (existing != null) return existing;
        int matId = registerEntityMat(texId, r, g, b, rough, metal, er, eg, eb);
        int modelId = nextDynamicModelId++;
        customMeshBuf.clear();
        int tris;
        boolean isQuadruped = key.contains(":cow") || key.contains(":pig") || key.contains(":sheep")
                || key.contains(":wolf") || key.contains(":horse") || key.contains(":fox") || key.contains(":cat");
        boolean isChestSkin = key.startsWith("be:chest") || key.startsWith("be:ender_chest");
        if (humanoid && texId > MAX_BLOCK_TEX_SLOTS) {
            // 精确 Minecraft 64x64 人形生物皮肤展开（Steve / 僵尸 / 骷髅 / 村民 / 苦力怕）
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.30f, 0.00f, -0.15f, -0.02f, 0.38f, 0.15f, matId,  0, 16, 4, 12, 4, 64); // 左腿
            appendMcSkinBoxToMeshBuf(customMeshBuf,  0.02f, 0.00f, -0.15f,  0.30f, 0.38f, 0.15f, matId,  0, 16, 4, 12, 4, 64); // 右腿
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.32f, 0.38f, -0.18f,  0.32f, 0.74f, 0.18f, matId, 16, 16, 8, 12, 4, 64); // 躯干
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.48f, 0.38f, -0.13f, -0.32f, 0.74f, 0.13f, matId, 40, 16, 4, 12, 4, 64); // 左臂
            appendMcSkinBoxToMeshBuf(customMeshBuf,  0.32f, 0.38f, -0.13f,  0.48f, 0.74f, 0.13f, matId, 40, 16, 4, 12, 4, 64); // 右臂
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.26f, 0.74f, -0.26f,  0.26f, 1.00f, 0.26f, matId,  0,  0, 8,  8, 8, 64); // 头部（含真实眼口）
            tris = 72;
        } else if (isQuadruped && texId > MAX_BLOCK_TEX_SLOTS) {
            // 精确 Minecraft 四足动物模型（牛/猪/羊/狼/马：4 腿 + 横向躯干 + 前伸头部）
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.34f, 0.00f,  0.16f, -0.12f, 0.42f, 0.38f, matId,  0, 16, 4, 12, 4, 64); // 前左腿
            appendMcSkinBoxToMeshBuf(customMeshBuf,  0.12f, 0.00f,  0.16f,  0.34f, 0.42f, 0.38f, matId,  0, 16, 4, 12, 4, 64); // 前右腿
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.34f, 0.00f, -0.38f, -0.12f, 0.42f,-0.16f, matId,  0, 16, 4, 12, 4, 64); // 后左腿
            appendMcSkinBoxToMeshBuf(customMeshBuf,  0.12f, 0.00f, -0.38f,  0.34f, 0.42f,-0.16f, matId,  0, 16, 4, 12, 4, 64); // 后右腿
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.36f, 0.40f, -0.44f,  0.36f, 0.86f, 0.38f, matId, 28,  8,10, 16, 8, 64); // 躯干
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.24f, 0.56f,  0.34f,  0.24f, 0.96f, 0.68f, matId,  0,  0, 8,  8, 6, 64); // 头部
            tris = 72;
        } else if (isChestSkin && texId > MAX_BLOCK_TEX_SLOTS) {
            // 精确 Minecraft 64x64 箱子贴图展开（箱体 + 箱盖 + 锁扣）
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.5f, 0.00f, -0.5f, 0.5f, 0.68f, 0.5f, matId, 0, 19, 14, 10, 14, 64);
            appendMcSkinBoxToMeshBuf(customMeshBuf, -0.5f, 0.68f, -0.5f, 0.5f, 1.00f, 0.5f, matId, 0,  0, 14,  5, 14, 64);
            tris = 24;
        } else if (humanoid) {
            appendBoxToMeshBuf(customMeshBuf, -0.32f, 0.00f, -0.18f, -0.04f, 0.38f, 0.18f, matId);
            appendBoxToMeshBuf(customMeshBuf,  0.04f, 0.00f, -0.18f,  0.32f, 0.38f, 0.18f, matId);
            appendBoxToMeshBuf(customMeshBuf, -0.34f, 0.38f, -0.22f,  0.34f, 0.74f, 0.22f, matId);
            appendBoxToMeshBuf(customMeshBuf, -0.50f, 0.40f, -0.14f, -0.34f, 0.72f, 0.14f, matId);
            appendBoxToMeshBuf(customMeshBuf,  0.34f, 0.40f, -0.14f,  0.50f, 0.72f, 0.14f, matId);
            appendBoxToMeshBuf(customMeshBuf, -0.26f, 0.74f, -0.26f,  0.26f, 1.00f, 0.26f, matId);
            tris = 72;
        } else {
            appendBoxToMeshBuf(customMeshBuf, -0.5f, 0.0f, -0.5f, 0.5f, 1.0f, 0.5f, matId);
            tris = 12;
        }
        customMeshBuf.flip();
        PresentBridge.nativeSceneRegisterBlockCustomMesh(modelId, 0, tris, customMeshBuf);
        entityModelCache.put(key, modelId);
        return modelId;
    }

    /** 确保基础实体与自发光粒子/雨滴模型已在 Native 注册。 */
    private static void ensureEntityBoxModelRegistered() {
        if (entityModelRegistered) return;
        entityDefaultMatId = registerEntityMat(0, 0.62f, 0.50f, 0.38f, 0.72f, 0.0f, 0, 0, 0);
        entityHostileMatId = registerEntityMat(0, 0.28f, 0.42f, 0.24f, 0.78f, 0.0f, 0, 0, 0);
        entityAnimalMatId  = registerEntityMat(0, 0.84f, 0.80f, 0.72f, 0.82f, 0.0f, 0, 0, 0);
        entityItemMatId    = registerEntityMat(0, 0.86f, 0.68f, 0.22f, 0.28f, 0.75f, 0, 0, 0);
        entityHandMatId    = registerEntityMat(0, 0.76f, 0.56f, 0.42f, 0.68f, 0.0f, 0, 0, 0);

        int emberMatId = registerEntityMat(0, 1.0f, 0.65f, 0.15f, 0.4f, 0.0f, 11.0f, 4.8f, 0.8f);
        int rainMatId  = registerEntityMat(0, 0.65f, 0.78f, 0.95f, 0.15f, 0.0f, 0, 0, 0);

        customMeshBuf.clear();
        appendBoxToMeshBuf(customMeshBuf, -0.5f, 0.0f, -0.5f, 0.5f, 1.0f, 0.5f, emberMatId);
        customMeshBuf.flip();
        PresentBridge.nativeSceneRegisterBlockCustomMesh(ENTITY_EMBER_MODEL_ID, 0, 12, customMeshBuf);

        customMeshBuf.clear();
        appendBoxToMeshBuf(customMeshBuf, -0.5f, 0.0f, -0.5f, 0.5f, 1.0f, 0.5f, rainMatId);
        customMeshBuf.flip();
        PresentBridge.nativeSceneRegisterBlockCustomMesh(ENTITY_RAIN_MODEL_ID, 0, 12, customMeshBuf);

        entityModelRegistered = true;
    }

    private static EntitySkeletonCapture skeletonCapture;
    private static final Set<Integer> capturedSkeletalIds = new HashSet<>();
    private static boolean hasActiveLightningBolt = false;
    private static long entitySyncFrameCount = 0;

    // 雷暴云内水平分散蜘蛛闪电状态机（纯视觉真实 3D 分形几何，严格仅在主世界雷雨天气触发！）
    private static final java.util.Random cloudBoltRng = new java.util.Random();
    private static long cloudBoltStartMs = 0L;
    private static long cloudBoltEndMs = 0L;
    private static long cloudBoltNextMs = 0L;
    private static long cloudBoltSeed = 0L;
    private static double cloudBoltX = 0.0, cloudBoltY = 172.0, cloudBoltZ = 0.0;
    private static int cloudBoltLastTier = -1;

    /** 与 GPU path_tracer.comp 完全一致的整数 3D 哈希与宏观云密度函数，确保云内雷电 100% 锚定于真实存在的雷暴云团！ */
    private static float gpuHash31i(int x, int y, int z) {
        int qx = x * 1597334677;
        int qy = y * (int) 3812015801L;
        int qz = z * (int) 2798796415L;
        int h = (qx ^ qy ^ qz) * 1597334677;
        h = (h ^ (h >>> 16)) * (int) 2246822519L;
        return (h & 0xFFFFFFFFL) * (1.0f / 4294967296.0f);
    }

    private static float gpuNoise3D(double x, double y, double z) {
        int ix = (int) Math.floor(x), iy = (int) Math.floor(y), iz = (int) Math.floor(z);
        float fx = (float) (x - ix), fy = (float) (y - iy), fz = (float) (z - iz);
        float ux = fx * fx * fx * (fx * (fx * 6.0f - 15.0f) + 10.0f);
        float uy = fy * fy * fy * (fy * (fy * 6.0f - 15.0f) + 10.0f);
        float uz = fz * fz * fz * (fz * (fz * 6.0f - 15.0f) + 10.0f);
        float n000 = gpuHash31i(ix, iy, iz),         n100 = gpuHash31i(ix + 1, iy, iz);
        float n010 = gpuHash31i(ix, iy + 1, iz),     n110 = gpuHash31i(ix + 1, iy + 1, iz);
        float n001 = gpuHash31i(ix, iy, iz + 1),     n101 = gpuHash31i(ix + 1, iy, iz + 1);
        float n011 = gpuHash31i(ix, iy + 1, iz + 1), n111 = gpuHash31i(ix + 1, iy + 1, iz + 1);
        float nx00 = n000 + (n100 - n000) * ux;
        float nx10 = n010 + (n110 - n010) * ux;
        float nx01 = n001 + (n101 - n001) * ux;
        float nx11 = n011 + (n111 - n011) * ux;
        float nxy0 = nx00 + (nx10 - nx00) * uy;
        float nxy1 = nx01 + (nx11 - nx01) * uy;
        return nxy0 + (nxy1 - nxy0) * uz;
    }

    private static float evalGpuMatchingCloudMacro(double wx, double wz, float timeSec, float rainAmt) {
        double windX = timeSec * 0.95, windZ = timeSec * 0.32;
        double ev = timeSec * 0.0075;
        float m1 = gpuNoise3D((wx + windX) * 0.00115, (wz + windZ) * 0.00115, ev);
        float m2 = gpuNoise3D((wx + windX * 1.28) * 0.00245, (wz + windZ * 1.28) * 0.00245, ev * 1.65 + 4.3);
        float macro = m1 * 0.65f + m2 * 0.35f;
        float h = 0.25f;
        float covLo = (0.52f + h * 0.14f) + ((0.30f + h * 0.08f) - (0.52f + h * 0.14f)) * rainAmt;
        float covHi = 0.72f + (0.56f - 0.72f) * rainAmt;
        float t = Math.max(0.0f, Math.min(1.0f, (macro - covLo) / Math.max(covHi - covLo, 1e-4f)));
        return t * t * (3.0f - 2.0f * t);
    }

    /** 采集活跃带贴图生物（真实 MC 26.3 骨骼姿态直采 + 远距回退）、方块实体、粒子与真实手持方块。 */
    private static void syncVisibleEntities(Minecraft mc, ClientLevel level) {
        ensureEntityBoxModelRegistered();
        if (skeletonCapture == null) {
            skeletonCapture = new EntitySkeletonCapture(mc);
        }
        entitySyncFrameCount++;
        Camera cam = mc.gameRenderer.mainCamera();
        Vec3 camPos = cam.position();
        boolean firstPerson = mc.options.getCameraType().isFirstPerson();
        float partial = mc.getDeltaTracker().getGameTimeDeltaPartialTick(true);
        skeletonCapture.prepareCamera(cam, partial);

        entitySyncBuf.clear();
        int count = 0;
        int skeletalBudget = 28;
        Map<Integer, float[]> nextPrev = new HashMap<>();
        Vector3fc camFwdEnt = cam.forwardVector();

        // 1. 活跃动态实体按距相机由近及远排序，确保玩家眼前生物/投掷三叉戟/箭矢/掉落物/雷电 100% 优先获真实原版骨骼直采！
        hasActiveLightningBolt = false;
        List<Entity> nearbyEntities = new ArrayList<>();
        for (Entity e : level.entitiesForRendering()) {
            if (e == null || e.isInvisible()) continue;
            if (firstPerson && e == mc.player) continue;
            boolean isLightning = (e instanceof net.minecraft.world.entity.LightningBolt);
            Vec3 pos = e.getPosition(partial);
            double dx = pos.x - camPos.x, dy = pos.y - camPos.y, dz = pos.z - camPos.z;
            double maxRange = isLightning ? 192.0 : 96.0;
            if (dx * dx + dy * dy + dz * dz <= maxRange * maxRange) {
                nearbyEntities.add(e);
                if (isLightning) hasActiveLightningBolt = true;
            }
        }
        nearbyEntities.sort((a, b) -> {
            Vec3 pa = a.getPosition(partial);
            Vec3 pb = b.getPosition(partial);
            double da = (pa.x - camPos.x) * (pa.x - camPos.x) + (pa.y - camPos.y) * (pa.y - camPos.y) + (pa.z - camPos.z) * (pa.z - camPos.z);
            double db = (pb.x - camPos.x) * (pb.x - camPos.x) + (pb.y - camPos.y) * (pb.y - camPos.y) + (pb.z - camPos.z) * (pb.z - camPos.z);
            return Double.compare(da, db);
        });

        for (Entity e : nearbyEntities) {
            if (count >= MAX_SYNC_ENTITIES - 64) break;

            Vec3 pos = e.getPosition(partial);
            double ex = pos.x, ey = pos.y, ez = pos.z;
            double dx = ex - camPos.x, dy = ey - camPos.y, dz = ez - camPos.z;
            double distSq = dx * dx + dy * dy + dz * dz;

            int modelId = 0;
            float[] curr = null;

            // 64 格内直采原版实时骨骼姿态（玩家/雷电/10 格内近景全帧率，10..18 格每 2 帧，18..64 格每 4 帧，背后 8 格外跳过省 CPU & BLAS！）
            boolean isLightningEnt = (e instanceof net.minecraft.world.entity.LightningBolt);
            double skeletalMaxRange = isLightningEnt ? 192.0 : 64.0;
            boolean behindCamFar = (!isLightningEnt && e != mc.player && distSq > 64.0
                    && (dx * camFwdEnt.x() + dy * camFwdEnt.y() + dz * camFwdEnt.z()) < -0.25 * Math.sqrt(distSq));
            if (!behindCamFar && distSq <= skeletalMaxRange * skeletalMaxRange && skeletalBudget > 0) {
                int dynModelId = 0x70000000 | (e.getId() & 0x07FFFFFF);
                boolean alreadyCaptured = capturedSkeletalIds.contains(e.getId());
                boolean refreshNow = isLightningEnt || (e == mc.player) || (distSq <= 100.0)
                        || (distSq <= 324.0 && (((entitySyncFrameCount + e.getId()) & 1L) == 0L))
                        || (((entitySyncFrameCount + e.getId()) & 3L) == 0L)
                        || !alreadyCaptured;
                int captured = refreshNow ? skeletonCapture.captureEntity(e, partial, dynModelId)
                        : (alreadyCaptured ? dynModelId : 0);
                if (captured != 0) {
                    capturedSkeletalIds.add(e.getId());
                    modelId = captured;
                    skeletalBudget--;
                    curr = new float[]{
                        1.0f, 0.0f, 0.0f, (float) ex,
                        0.0f, 1.0f, 0.0f, (float) ey,
                        0.0f, 0.0f, 1.0f, (float) ez
                    };
                }
            }

            if (modelId == 0) {
                // 远距（64..96 格）或无骨骼模型实体的轻量级贴图盒回退
                float w = Math.max(0.25f, Math.min(4.0f, e.getBbWidth()));
                float h = Math.max(0.25f, Math.min(4.0f, e.getBbHeight()));
                double yawRad = Math.toRadians(-e.getYRot(partial));
                float c = (float) Math.cos(yawRad);
                float s = (float) Math.sin(yawRad);
                boolean humanoid = (e instanceof LivingEntity && h >= 1.1f);
                String typePath = BuiltInRegistries.ENTITY_TYPE.getKey(e.getType()).getPath();
                String cacheKey = (humanoid ? "mobH:" : "mobB:") + typePath;
                Integer cachedModel = entityModelCache.get(cacheKey);
                if (cachedModel != null) {
                    modelId = cachedModel;
                } else {
                    int skinTex = resolveOrUploadResourceTexture(mc, resolveEntitySkinPath(typePath));
                    float r = (skinTex > 0) ? 1.0f : ((e instanceof Enemy) ? 0.30f : ((e instanceof ItemEntity) ? 0.88f : 0.82f));
                    float g = (skinTex > 0) ? 1.0f : ((e instanceof Enemy) ? 0.44f : ((e instanceof ItemEntity) ? 0.70f : 0.76f));
                    float b = (skinTex > 0) ? 1.0f : ((e instanceof Enemy) ? 0.26f : ((e instanceof ItemEntity) ? 0.24f : 0.68f));
                    modelId = getOrCreateTexturedEntityModel(cacheKey, humanoid, skinTex, r, g, b, 0.75f, 0.0f, 0, 0, 0);
                }
                curr = new float[]{
                    c * w, 0.0f, s * w, (float) ex,
                    0.0f,  h,    0.0f,  (float) ey,
                    -s * w, 0.0f, c * w, (float) ez
                };
            }

            float[] prev = prevEntityMats.getOrDefault(e.getId(), curr);
            nextPrev.put(e.getId(), curr);

            entitySyncBuf.putInt(e.getId());
            entitySyncBuf.putInt(modelId);
            entitySyncBuf.putInt(0);
            entitySyncBuf.putInt(isLightningEnt ? 2 : 0);
            for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(curr[i]);
            for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(prev[i]);
            count++;
        }

        // 2. 附近全部拥有原版 BlockEntityRenderer 的方块实体（箱子/末影箱/潜影盒/床/告示牌/悬挂告示牌/旗帜/头颅/饰纹陶罐/讲台书/钟/附魔台/信标/潮涌核心/移动活塞等）
        int beSkeletalBudget = 40;
        int centerCx = SectionPos.blockToSectionCoord((int) Math.floor(camPos.x));
        int centerCz = SectionPos.blockToSectionCoord((int) Math.floor(camPos.z));
        List<BlockEntity> nearbyBes = new ArrayList<>();
        var beDispatcher = mc.getBlockEntityRenderDispatcher();
        for (int dz = -3; dz <= 3; dz++) {
            for (int dx = -3; dx <= 3; dx++) {
                LevelChunk chunk = level.getChunkSource().getChunkNow(centerCx + dx, centerCz + dz);
                if (chunk == null) continue;
                for (BlockEntity be : chunk.getBlockEntities().values()) {
                    if (be == null || be.isRemoved()) continue;
                    BlockPos bp = be.getBlockPos();
                    double d2 = bp.distToCenterSqr(camPos.x, camPos.y, camPos.z);
                    if (d2 > 52.0 * 52.0) continue;
                    if (beDispatcher != null && beDispatcher.getRenderer(be) != null) {
                        nearbyBes.add(be);
                    }
                }
            }
        }
        nearbyBes.sort((a, b) -> Double.compare(
                a.getBlockPos().distToCenterSqr(camPos.x, camPos.y, camPos.z),
                b.getBlockPos().distToCenterSqr(camPos.x, camPos.y, camPos.z)));

        for (BlockEntity be : nearbyBes) {
            if (count >= MAX_SYNC_ENTITIES - 24 || beSkeletalBudget <= 0) break;
            BlockPos bp = be.getBlockPos();
            int beId = 0x60000000 ^ (bp.getX() * 73856093 ^ bp.getY() * 19349663 ^ bp.getZ() * 83492791);
            int beDynModelId = 0x78000000 | (beId & 0x07FFFFFF);
            int capturedBe = skeletonCapture.captureBlockEntity(be, partial, beDynModelId);
            if (capturedBe != 0) {
                beSkeletalBudget--;
                float[] curr = new float[]{
                    1.0f, 0.0f, 0.0f, (float) bp.getX(),
                    0.0f, 1.0f, 0.0f, (float) bp.getY(),
                    0.0f, 0.0f, 1.0f, (float) bp.getZ()
                };
                entitySyncBuf.putInt(beId);
                entitySyncBuf.putInt(capturedBe);
                entitySyncBuf.putInt(0);
                entitySyncBuf.putInt(0);
                for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(curr[i]);
                for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(curr[i]);
                count++;
            }
        }

        // 3. 统一全场景动态特效网格：真实贴图广告牌粒子（破坏碎屑子纹理/火焰/烟雾/水花，彻底消除白方块！）+ 3D 挖掘裂纹 + 准星目标方块轮廓
        if (count < MAX_SYNC_ENTITIES - 2) {
            final int fxDynModelId = 0x7FFFFF02;
            int fxModel = skeletonCapture.captureWorldFxMesh(level, cam, partial, fxDynModelId);
            if (fxModel != 0) {
                float[] ident = new float[]{
                    1, 0, 0, 0,
                    0, 1, 0, 0,
                    0, 0, 1, 0
                };
                entitySyncBuf.putInt(0x6FFFFF02);
                entitySyncBuf.putInt(fxModel);
                entitySyncBuf.putInt(0);
                entitySyncBuf.putInt(0);
                for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(ident[i]);
                for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(ident[i]);
                count++;
            }
        }

        // 3.5 真 3D 体积云内分散蜘蛛闪电（云间放电：受视频设置“天气与雷暴特效”实时控制，严格仅在主世界雷雨天气触发！）
        boolean weatherFxOn = RendererSettingsStore.instance().activeSettings().weatherEffects();
        if (weatherFxOn && level.dimension() == Level.OVERWORLD && level.getThunderLevel(1.0f) > 0.15f && count < MAX_SYNC_ENTITIES - 2) {
            long nowMs = System.currentTimeMillis();
            float timeSec = (float) (level.getGameTime() % 1000000L) * 0.05f;
            float rainL = Math.max(0.0f, Math.min(1.0f, level.getRainLevel(1.0f)));
            float thunderL = Math.max(0.0f, Math.min(1.0f, level.getThunderLevel(1.0f)));
            if (nowMs >= cloudBoltEndMs && nowMs >= cloudBoltNextMs) {
                Vector3fc fwdC = cam.forwardVector();
                double baseYaw = Math.atan2(fwdC.z(), fwdC.x());
                // 在前方视野内采样 18 个候选点，与 GPU 完全相同的 3D 云宏观密度数学对齐，严格挑出真正存在厚雷暴云的位置！
                double bestX = 0, bestY = 172, bestZ = 0;
                float bestCloud = 0.0f;
                for (int tries = 0; tries < 18; tries++) {
                    double yaw = baseYaw + (cloudBoltRng.nextDouble() - 0.5) * 2.1;
                    double dist = 85.0 + cloudBoltRng.nextDouble() * 145.0;
                    double cx = camPos.x + Math.cos(yaw) * dist;
                    double cz = camPos.z + Math.sin(yaw) * dist;
                    float macro = evalGpuMatchingCloudMacro(cx, cz, timeSec, rainL);
                    if (macro > bestCloud) {
                        bestCloud = macro;
                        bestX = cx;
                        bestZ = cz;
                        bestY = 160.0 + cloudBoltRng.nextDouble() * 28.0;
                    }
                }
                if (bestCloud > 0.22f) {
                    cloudBoltStartMs = nowMs;
                    cloudBoltEndMs = nowMs + 500L + cloudBoltRng.nextInt(280);
                    cloudBoltNextMs = cloudBoltEndMs + Math.round((1100.0f + cloudBoltRng.nextFloat() * 1700.0f) / Math.max(thunderL, 0.35f));
                    cloudBoltSeed = cloudBoltRng.nextLong() ^ (nowMs * 0x9E3779B97F4A7C15L);
                    cloudBoltX = bestX;
                    cloudBoltY = bestY;
                    cloudBoltZ = bestZ;
                    cloudBoltLastTier = -1;
                } else {
                    // 前方暂无厚雷暴云：0.4s 后再试，绝不在无云晴空强行生成！
                    cloudBoltNextMs = nowMs + 400L;
                }
            }
            if (nowMs < cloudBoltEndMs && cloudBoltEndMs > cloudBoltStartMs) {
                float u = (nowMs - cloudBoltStartMs) / (float) (cloudBoltEndMs - cloudBoltStartMs);
                // 真实阶梯先导 -> 全网回击爆燃 -> 箭式先导复燃闪烁包络
                float flicker = (u < 0.44f)
                        ? (0.72f + 0.28f * (float) Math.abs(Math.sin(u * 26.0)))
                        : ((u < 0.68f) ? 1.0f : (0.35f + 0.65f * (float) Math.abs(Math.sin((u - 0.68f) * 22.0))));
                final int cbModelId = 0x7FFFFF10;
                // 逐帧动态推进阶梯先导生长与非对称冷却，让玩家肉眼清晰看到闪电在 3D 体积云中真实传导与分叉扩散！
                int activeModel = skeletonCapture.captureIntraCloudSpiderLightning(
                        cloudBoltSeed, cloudBoltX, cloudBoltY, cloudBoltZ, u, flicker, cbModelId);
                if (activeModel != 0) {
                    float[] cbMat = new float[]{
                        1.0f, 0.0f, 0.0f, (float) cloudBoltX,
                        0.0f, 1.0f, 0.0f, (float) cloudBoltY,
                        0.0f, 0.0f, 1.0f, (float) cloudBoltZ
                    };
                    entitySyncBuf.putInt(0x6FFFFF10);
                    entitySyncBuf.putInt(activeModel);
                    entitySyncBuf.putInt(0);
                    entitySyncBuf.putInt(4);  // flags=4: 云内分散蜘蛛闪电，驱动 GPU 局部云层紫蓝内闪与体积云遮罩！
                    for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(cbMat[i]);
                    for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(cbMat[i]);
                    count++;
                }
            }
        } else {
            cloudBoltEndMs = 0L;
            cloudBoltLastTier = -1;
        }

        // 4. 第一人称双手与手持物品：直接接入 MC 26.3 官方 FirstPersonHandsAndItemsRenderer！
        // 100% 还原原版空手右臂/副手/弓拉弦蓄力/弩双手瞄准/三叉戟蓄力/盾牌格挡/吃喝/切栏与挥臂，
        // 并按透视不变 0.22x 微缩防穿墙 + 匹配 hudFov(70°) 屏幕位置 + Native 独立零运动向量 ViewModel BLAS 彻底消除移动抖动！
        if (firstPerson && mc.player != null && count < MAX_SYNC_ENTITIES) {
            final int heldDynModelId = 0x7FFFFF01;
            int heldModel = skeletonCapture.captureVanillaFirstPersonHands(heldDynModelId);
            if (heldModel != 0) {
                Vector3fc fwd = cam.forwardVector();
                Vector3fc up = cam.upVector();
                Vector3fc left = cam.leftVector();
                float rx = -left.x(), ry = -left.y(), rz = -left.z();
                float ux = up.x(),    uy = up.y(),    uz = up.z();
                float fx = fwd.x(),   fy = fwd.y(),   fz = fwd.z();

                // 按世界 FOV 与原版 hudFov(70°) 的正切比对齐 XY 投影，保证任何 FOV 下屏幕比例与原版完全一致
                float worldFov = Math.max(30.0f, Math.min(110.0f, cam.getFov()));
                float hudFov = 70.0f;
                var gs = mc.gameRenderer.gameRenderState();
                if (gs != null && gs.levelRenderState != null && gs.levelRenderState.cameraRenderState != null
                        && gs.levelRenderState.cameraRenderState.hudFov > 10.0f) {
                    hudFov = gs.levelRenderState.cameraRenderState.hudFov;
                }
                float tanRatio = (float) (Math.tan(Math.toRadians(worldFov * 0.5))
                        / Math.tan(Math.toRadians(hudFov * 0.5)));
                // 0.22x 透视不变微缩：屏幕投影 100% 等价于原版，且距相机仅 ~0.16 格，贴墙永不穿模！
                float sZ = 0.22f;
                float sXY = sZ * tanRatio;

                float[] curr = new float[]{
                    rx * sXY, ux * sXY, -fx * sZ, (float) camPos.x,
                    ry * sXY, uy * sXY, -fy * sZ, (float) camPos.y,
                    rz * sXY, uz * sXY, -fz * sZ, (float) camPos.z
                };
                float[] prev = prevEntityMats.getOrDefault(FIRST_PERSON_HAND_ENTITY_ID, curr);
                nextPrev.put(FIRST_PERSON_HAND_ENTITY_ID, curr);

                entitySyncBuf.putInt(FIRST_PERSON_HAND_ENTITY_ID);
                entitySyncBuf.putInt(heldModel);
                entitySyncBuf.putInt(0);
                entitySyncBuf.putInt(1);
                for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(curr[i]);
                for (int i = 0; i < 12; i++) entitySyncBuf.putFloat(prev[i]);
                count++;
            }
        }

        prevEntityMats.clear();
        prevEntityMats.putAll(nextPrev);
        entitySyncBuf.flip();
        PresentBridge.nativeSceneSyncEntities(count, entitySyncBuf);
    }

    /** 为每个原版 BlockState 分配唯一 u32 ID：满立方体/树叶/流体走高速 Cube/Fluid 网格，花草/楼梯/半砖/栅栏/火把走真实 BakedQuad CustomMesh。 */
    private static int resolveOrRegisterState(BlockState state) {
        int gid = Block.getId(state);
        Integer existing = stateToNativeId.get(gid);
        if (existing != null) {
            return existing;
        }
        int id = nextBlockstateId++;
        stateToNativeId.put(gid, id);

        Minecraft mc = Minecraft.getInstance();
        FluidState fluid = state.getFluidState();
        MapColor mapCol = state.getMapColor(null, null);
        int rgb = (mapCol != null && mapCol.col != 0) ? mapCol.col : 0x808080;
        float fallbackR = (float) Math.pow(((rgb >> 16) & 0xFF) / 255.0, 2.2);
        float fallbackG = (float) Math.pow(((rgb >> 8) & 0xFF) / 255.0, 2.2);
        float fallbackB = (float) Math.pow((rgb & 0xFF) / 255.0, 2.2);

        // 地表采样生物群系草木 tint，避免玩家在地底洞穴注册方块时将地表草木误染成洞穴灰暗色
        BlockPos rawPlayerPos = (mc.player != null) ? mc.player.blockPosition() : BlockPos.ZERO;
        BlockPos tintSamplePos = (rawPlayerPos.getY() < 60)
                ? new BlockPos(rawPlayerPos.getX(), 76, rawPlayerPos.getZ())
                : rawPlayerPos;
        List<BlockStateModelPart> parts = new ArrayList<>(4);
        boolean modelTranslucent = false;
        boolean modelCutout = false;
        try {
            BlockStateModelSet modelSet = mc.getModelManager().getBlockStateModelSet();
            BlockStateModel model = modelSet.get(state);
            if (model != null) {
                model.collectParts(RandomSource.create(id), parts);
            }
        } catch (Throwable ignored) {
        }

        boolean isLeaves = state.is(BlockTags.LEAVES);
        boolean isStainedGlassBlock = (state.getBlock() instanceof StainedGlassBlock);
        boolean isStainedGlassPane = (state.getBlock() instanceof StainedGlassPaneBlock);
        boolean isTintedGlass = state.is(Blocks.TINTED_GLASS);
        boolean isClearGlassBlock = state.is(Blocks.GLASS);
        boolean isIceBlock = state.is(Blocks.ICE) || state.is(Blocks.FROSTED_ICE);
        boolean isSlimeBlock = state.is(Blocks.SLIME_BLOCK);
        boolean isHoneyBlock = state.is(Blocks.HONEY_BLOCK);
        boolean isNetherPortal = state.is(Blocks.NETHER_PORTAL);
        boolean isEndPortal = state.is(Blocks.END_PORTAL);
        boolean isEndGateway = state.is(Blocks.END_GATEWAY);
        boolean isPureFluidBlock = state.is(Blocks.WATER) || state.is(Blocks.LAVA);

        String blockPath = BuiltInRegistries.BLOCK.getKey(state.getBlock()).getPath();
        boolean isFireBlock = state.is(Blocks.FIRE) || blockPath.equals("fire");
        boolean isSoulFireBlock = state.is(Blocks.SOUL_FIRE) || blockPath.equals("soul_fire");
        boolean isCampfire = blockPath.equals("campfire");
        boolean isSoulCampfire = blockPath.equals("soul_campfire");
        boolean isRedstoneWire = state.is(Blocks.REDSTONE_WIRE);

        // 严格区分“真满立方体”与“非完整/不规则方块”（半砖/楼梯/耕地/草径/雪层/附魔台/讲台/伸出活塞/漏斗/铁砧/围墙/栅栏/玻璃板/红石元件等
        // 均因为 useShapeForLightOcclusion() 或 !isSolidRender() 全部进入精准 BakedQuad CustomMesh，彻底消除变成实心大方块的 bug！）
        boolean isFullTransparentCube = isClearGlassBlock || isStainedGlassBlock || isTintedGlass
                || isIceBlock || isSlimeBlock || isHoneyBlock;
        boolean isTrueSolidCube = state.canOcclude() && !state.useShapeForLightOcclusion() && state.isSolidRender();
        boolean isFullCubeLike = isPureFluidBlock || isTrueSolidCube || isLeaves || isFullTransparentCube;

        // 1. 独立设计：末地传送门（y = 0.75 水平深空星海面）与末地折跃门（6 面无限宇宙虚空立方体）
        if (isEndPortal || isEndGateway) {
            int epMat = getOrCreateMaterial(
                    ALPHA_OPAQUE, MAT_FLAG_DOUBLE_SIDED | MAT_FLAG_END_PORTAL, 0,
                    0.02f, 0.05f, 0.08f, 0.08f,
                    0.45f, 2.20f, 2.60f, 0.0f,
                    0.0f, 0.0f, 0.0f, 1.50f,
                    -1, 15);
            customMeshBuf.clear();
            int triCount = 0;
            if (isEndPortal) {
                org.joml.Vector3f a = new org.joml.Vector3f(0, 0.75f, 1);
                org.joml.Vector3f b = new org.joml.Vector3f(1, 0.75f, 1);
                org.joml.Vector3f c = new org.joml.Vector3f(1, 0.75f, 0);
                org.joml.Vector3f d = new org.joml.Vector3f(0, 0.75f, 0);
                putCustomTriangle(customMeshBuf, a, b, c, 0, 1, 0, 0, 0, 1, 0, 1, 1, epMat);
                putCustomTriangle(customMeshBuf, a, c, d, 0, 1, 0, 0, 0, 1, 1, 0, 1, epMat);
                triCount = 2;
            } else {
                triCount = emitCustomBoxToBuf(customMeshBuf, 0, 0, 0, 1, 1, 1, epMat);
            }
            customMeshBuf.flip();
            PresentBridge.nativeSceneRegisterBlockCustomMesh(id, 0, triCount, customMeshBuf);
            return id;
        }

        // 2. 独立设计：地狱传送门（保留真实 32 帧原版动态漩涡纹理 + 薄能量膜折射发光！）
        if (isNetherPortal) {
            int portalTex = resolveOrUploadBlockResourceTile(mc, "textures/block/nether_portal.png");
            int npMat = getOrCreateMaterial(
                    ALPHA_TRANSMISSIVE, MAT_FLAG_DOUBLE_SIDED | MAT_FLAG_NETHER_PORTAL, portalTex,
                    0.85f, 0.35f, 1.00f, 0.06f,
                    9.5f, 2.2f, 18.0f, 0.0f,
                    0.18f, 0.75f, 0.08f, 1.14f,
                    -1, 11);
            boolean alongZ = state.hasProperty(BlockStateProperties.HORIZONTAL_AXIS)
                    && state.getValue(BlockStateProperties.HORIZONTAL_AXIS) == Direction.Axis.Z;
            customMeshBuf.clear();
            int triCount = alongZ
                    ? emitCustomBoxToBuf(customMeshBuf, 0.375f, 0.0f, 0.0f, 0.625f, 1.0f, 1.0f, npMat)
                    : emitCustomBoxToBuf(customMeshBuf, 0.0f, 0.0f, 0.375f, 1.0f, 1.0f, 0.625f, npMat);
            customMeshBuf.flip();
            PresentBridge.nativeSceneRegisterBlockCustomMesh(id, 0, triCount, customMeshBuf);
            return id;
        }

        // 2.5 纯 BlockEntity 驱动或不可见技术方块（箱子/床/告示牌/旗帜/头颅/陶罐/屏障/光方块/结构空位等 parts 为空）：
        // 绝不误落入下方 FullCube 分支生成 1x1x1 实心色块掩埋真实 3D 模型！
        if (!isFullCubeLike && parts.isEmpty()) {
            if (!fluid.isEmpty() && fluid.is(FluidTags.WATER)) {
                int wTex = resolveOrUploadBlockResourceTile(mc, "textures/block/water_still.png");
                int wlMat = getOrCreateMaterial(
                        ALPHA_TRANSMISSIVE, MAT_FLAG_DOUBLE_SIDED | MAT_FLAG_TINT_WATER, wTex,
                        1.0f, 1.0f, 1.0f, 0.03f,
                        0, 0, 0, 0.0f,
                        0.48f, 0.14f, 0.04f, 1.333f,
                        -1, 0);
                float wh = Math.max(0.125f, Math.min(0.875f, fluid.getOwnHeight()));
                customMeshBuf.clear();
                org.joml.Vector3f w0 = new org.joml.Vector3f(0, wh, 1);
                org.joml.Vector3f w1 = new org.joml.Vector3f(1, wh, 1);
                org.joml.Vector3f w2 = new org.joml.Vector3f(1, wh, 0);
                org.joml.Vector3f w3 = new org.joml.Vector3f(0, wh, 0);
                putCustomTriangle(customMeshBuf, w0, w1, w2, 0, 1, 0, 0, 0, 1, 0, 1, 1, wlMat);
                putCustomTriangle(customMeshBuf, w0, w2, w3, 0, 1, 0, 0, 0, 1, 1, 0, 1, wlMat);
                customMeshBuf.flip();
                PresentBridge.nativeSceneRegisterBlockCustomMesh(id, 0, 2, customMeshBuf);
            } else {
                PresentBridge.nativeSceneRegisterBlockCustomMesh(id, 0, 0, null);
            }
            return id;
        }

        // 3. 完整精准的 MC 26.3 全发光方块物理光色与辐射通量表（彻底修复红石火把变橙、红石灯变血红、各种发光方块颜色错乱与照距不足！）
        int emission = state.getLightEmission();
        int redstonePower = 0;
        if (isRedstoneWire && state.hasProperty(RedstoneWireBlock.POWER)) {
            redstonePower = state.getValue(RedstoneWireBlock.POWER);
        }
        float er = 0.0f, eg = 0.0f, eb = 0.0f;
        int extraFlags = 0;
        if (isFireBlock || (isCampfire && emission > 0)) extraFlags |= MAT_FLAG_FIRE;
        if (isSoulFireBlock || (isSoulCampfire && emission > 0)) extraFlags |= MAT_FLAG_SOUL_FIRE;

        if (emission > 0) {
            // 小型非立方体光源（火把/灯笼/蜡烛/末地烛/火焰）与满立方体光源物理通量标定（结合全向光源聚合实现 12~16 格真实照距！）
            float areaBoost = (!isFullCubeLike) ? 24.0f : 11.5f;
            float power = (emission / 15.0f) * areaBoost;

            if (blockPath.contains("redstone_lamp")) {
                // 红石灯（亮）：温暖琥珀金白灯光（绝不能误判成红石血红！）
                er = 1.00f * power; eg = 0.72f * power; eb = 0.32f * power;
            } else if (blockPath.contains("redstone") || blockPath.equals("repeater") || blockPath.equals("comparator")) {
                // 红石火把/激活中继器/激活比较器/红石矿：纯正宝石绯红光（必须在普通 torch 之前判断！）
                er = 1.00f * power * 1.15f; eg = 0.09f * power; eb = 0.07f * power;
            } else if (blockPath.contains("soul_")) {
                // 灵魂火把/灵魂灯笼/灵魂火/灵魂篝火：幽邃青蓝鬼火光
                er = 0.24f * power; eg = 0.88f * power; eb = 1.00f * power;
            } else if (blockPath.equals("ochre_froglight")) {
                // 赭黄蛙明灯：柔暖鹅黄奶油光
                er = 1.00f * power; eg = 0.86f * power; eb = 0.50f * power;
            } else if (blockPath.equals("verdant_froglight")) {
                // 青翠蛙明灯：清新薄荷翡翠绿光
                er = 0.45f * power; eg = 1.00f * power; eb = 0.58f * power;
            } else if (blockPath.equals("pearlescent_froglight")) {
                // 珠光蛙明灯：梦幻淡粉熏衣草珠光
                er = 0.96f * power; eg = 0.72f * power; eb = 1.00f * power;
            } else if (blockPath.equals("sea_lantern") || blockPath.equals("conduit")) {
                // 海晶灯/潮涌核心：清澈海洋冰蓝白光
                er = 0.62f * power; eg = 0.94f * power; eb = 1.00f * power;
            } else if (blockPath.equals("beacon")) {
                // 信标：高能纯净冰白光
                er = 0.88f * power * 1.3f; eg = 0.98f * power * 1.3f; eb = 1.00f * power * 1.3f;
            } else if (blockPath.equals("end_rod")) {
                // 末地烛：洁净象牙珠白光
                er = 1.00f * power; eg = 0.96f * power; eb = 0.90f * power;
            } else if (blockPath.contains("amethyst")) {
                // 紫水晶簇：柔和紫罗兰晶光
                er = 0.76f * power; eg = 0.38f * power; eb = 1.00f * power;
            } else if (blockPath.equals("crying_obsidian") || blockPath.equals("respawn_anchor")) {
                // 哭泣的黑曜石/重生锚：神秘品红紫光
                er = 0.78f * power; eg = 0.20f * power; eb = 1.00f * power;
            } else if (blockPath.contains("sculk")) {
                // 幽匿催发体/感测体：深邃幽青光
                er = 0.14f * power; eg = 0.72f * power; eb = 0.82f * power;
            } else if (blockPath.contains("copper_bulb")) {
                // 铜灯：暖橙古铜钨丝光
                er = 1.00f * power; eg = 0.56f * power; eb = 0.18f * power;
            } else if (blockPath.equals("magma_block")) {
                // 岩浆块：炽暗熔岩红橙光
                er = 1.00f * power * 1.25f; eg = 0.32f * power; eb = 0.06f * power;
            } else if (blockPath.equals("shroomlight")) {
                // 菌光体：温润金橘孢子光
                er = 1.00f * power; eg = 0.60f * power; eb = 0.20f * power;
            } else if (blockPath.equals("glowstone") || blockPath.equals("jack_o_lantern") || blockPath.equals("ochre")) {
                // 萤石/南瓜灯：饱和金黄暖光
                er = 1.00f * power; eg = 0.74f * power; eb = 0.28f * power;
            } else if (blockPath.contains("torch") || blockPath.contains("lantern") || blockPath.contains("campfire")
                    || blockPath.contains("fire") || blockPath.contains("candle") || blockPath.equals("furnace")
                    || blockPath.equals("blast_furnace") || blockPath.equals("smoker")) {
                // 火把/灯笼/火焰/篝火/蜡烛/熔炉：2200K 真实炽热暖橘火光
                er = 1.00f * power; eg = 0.58f * power; eb = 0.20f * power;
            } else if (blockPath.equals("glow_lichen") || blockPath.equals("sea_pickle")) {
                // 发光地衣/海泡菜：柔和冷青绿微光
                er = 0.55f * power; eg = 0.90f * power; eb = 0.72f * power;
            } else if (blockPath.equals("ender_chest") || blockPath.equals("enchanting_table")) {
                // 末影箱/附魔台：微弱神秘靛紫光
                er = 0.42f * power; eg = 0.22f * power; eb = 0.85f * power;
            } else {
                er = Math.max(0.40f, fallbackR) * power;
                eg = Math.max(0.32f, fallbackG) * power;
                eb = Math.max(0.22f, fallbackB) * power;
            }
        } else if (isRedstoneWire && redstonePower > 0) {
            // 激活状态的红石粉自带柔和绯红自发光（强度严格随 1..15 能量等级递增，直观呈现红石电路通断状态！）
            float pFrac = redstonePower / 15.0f;
            er = 4.2f * pFrac; eg = 0.22f * pFrac; eb = 0.14f * pFrac;
        } else if (blockPath.equals("redstone_block")) {
            er = 1.4f; eg = 0.10f; eb = 0.08f;
        }

        // 分支 A：真实非立方体/不规则方块（楼梯/半砖/栅栏/围墙/玻璃板/红石粉/中继器/比较器/活塞/拉杆/花草/火把/灯笼/火焰/门/铁砧/含水方块等）
        if (!isFullCubeLike && !parts.isEmpty()) {
            customMeshBuf.clear();
            int triCount = 0;
            Direction[] dirsWithNull = new Direction[]{
                Direction.EAST, Direction.WEST, Direction.UP, Direction.DOWN, Direction.SOUTH, Direction.NORTH, null
            };
            float paneRough = (isStainedGlassPane || blockPath.equals("glass_pane")) ? 0.03f
                    : ((blockPath.contains("iron") || blockPath.contains("anvil") || blockPath.contains("chain")
                        || blockPath.contains("bell") || blockPath.contains("copper") || blockPath.contains("lantern")) ? 0.28f : 0.82f);
            float paneMetal = (blockPath.contains("iron_bars") || blockPath.contains("chain") || blockPath.contains("anvil")
                    || blockPath.contains("bell") || blockPath.contains("hopper") || blockPath.contains("cauldron")) ? 0.85f : 0.0f;

            // 若是染色玻璃板，提取精确染料颜色与彩色吸收率 + MAT_FLAG_STAINED_GLASS 赋予室内彩色环境光！
            float dyeR = 1.0f, dyeG = 1.0f, dyeB = 1.0f;
            float absR = 0.0f, absG = 0.0f, absB = 0.0f;
            if (isStainedGlassPane) {
                int dRgb = ((StainedGlassPaneBlock) state.getBlock()).getColor().getTextureDiffuseColor();
                dyeR = (float) Math.pow(((dRgb >> 16) & 0xFF) / 255.0, 2.2);
                dyeG = (float) Math.pow(((dRgb >> 8) & 0xFF) / 255.0, 2.2);
                dyeB = (float) Math.pow((dRgb & 0xFF) / 255.0, 2.2);
                absR = (1.0f - dyeR) * 1.45f;
                absG = (1.0f - dyeG) * 1.45f;
                absB = (1.0f - dyeB) * 1.45f;
            }

            for (BlockStateModelPart part : parts) {
                for (Direction d : dirsWithNull) {
                    List<BakedQuad> quads = part.getQuads(d);
                    for (BakedQuad q : quads) {
                        if (triCount + 2 > MAX_CUSTOM_TRIS) break;
                        TextureAtlasSprite spr = q.materialInfo().sprite();
                        // 红石粉跳过半透明灰白 overlay 覆层，仅保留精准镂空红石粉线与节点并统一按能量等级着色，彻底杜绝灰蓝实心板！
                        if (isRedstoneWire && spr != null && spr.contents() != null
                                && spr.contents().name().getPath().contains("overlay")) {
                            continue;
                        }
                        int texId = resolveOrUploadSprite(spr);
                        int tintIdx = q.materialInfo().tintIndex();
                        int dynTintFlag = classifyDynamicBiomeTintFlag(blockPath, isLeaves, tintIdx);
                        int tintRgb = -1;
                        if (isRedstoneWire) {
                            tintRgb = RedstoneWireBlock.getColorForPower(redstonePower);
                        } else if (dynTintFlag == 0) {
                            tintRgb = resolveTintRgb(mc, state, tintSamplePos, tintIdx);
                        }

                        ChunkSectionLayer layer = q.materialInfo().layer();
                        String spName = (spr != null && spr.contents() != null) ? spr.contents().name().getPath() : "";
                        boolean isClearGlassPane = blockPath.equals("glass_pane");
                        boolean isBeaconGlass = blockPath.equals("beacon") && spName.contains("glass");
                        boolean isOpticalGlassOrIce = isStainedGlassPane || isClearGlassPane || isBeaconGlass
                                || blockPath.contains("glass") || blockPath.contains("ice");
                        int qAlpha = isOpticalGlassOrIce
                                ? ALPHA_TRANSMISSIVE
                                : ((layer == ChunkSectionLayer.CUTOUT || layer == ChunkSectionLayer.TRANSLUCENT
                                        || isFireBlock || isSoulFireBlock || isRedstoneWire)
                                        ? ALPHA_CUTOUT : ALPHA_OPAQUE);
                        int qFlags = MAT_FLAG_DOUBLE_SIDED | extraFlags | dynTintFlag;
                        if (isStainedGlassPane) qFlags |= MAT_FLAG_STAINED_GLASS;

                        float qEr = er, qEg = eg, qEb = eb;
                        if ((qEr + qEg + qEb) > 0.01f && !spName.isEmpty()) {
                            boolean nonGlowingPart = ((blockPath.equals("repeater") || blockPath.equals("comparator"))
                                            && !spName.contains("torch") && !spName.contains("_on"))
                                    || ((isCampfire || isSoulCampfire) && !spName.contains("fire") && !spName.contains("log_lit"))
                                    || (blockPath.equals("beacon") && (spName.contains("glass") || spName.contains("obsidian")));
                            if (nonGlowingPart) {
                                qEr = 0.0f; qEg = 0.0f; qEb = 0.0f;
                                qFlags &= ~(MAT_FLAG_FIRE | MAT_FLAG_SOUL_FIRE);
                            }
                        }

                        float qr = isStainedGlassPane ? dyeR : ((texId > 0) ? 1.0f : fallbackR);
                        float qg = isStainedGlassPane ? dyeG : ((texId > 0) ? 1.0f : fallbackG);
                        float qb = isStainedGlassPane ? dyeB : ((texId > 0) ? 1.0f : fallbackB);
                        if (!isStainedGlassPane && texId > 0 && tintRgb != -1) {
                            qr = (float) Math.pow(((tintRgb >> 16) & 0xFF) / 255.0, 2.2);
                            qg = (float) Math.pow(((tintRgb >> 8) & 0xFF) / 255.0, 2.2);
                            qb = (float) Math.pow((tintRgb & 0xFF) / 255.0, 2.2);
                        }
                        int matId = getOrCreateMaterial(
                                qAlpha, qFlags, texId,
                                qr, qg, qb, paneRough,
                                qEr, qEg, qEb, paneMetal,
                                absR, absG, absB, isOpticalGlassOrIce ? 1.015f : 1.50f,
                                (dynTintFlag != 0) ? (-100 - dynTintFlag) : tintRgb,
                                (qEr + qEg + qEb) > 0.01f ? Math.max(emission, 1) : 0);

                        Vector3fc p0 = q.position(0);
                        Vector3fc p1 = q.position(1);
                        Vector3fc p2 = q.position(2);
                        Vector3fc p3 = q.position(3);

                        // 对红石粉与 coplanar overlay 面片做微小防 Z-fighting 抬升，确保红石粉线清晰显眼不被地面或透明覆盖层吞噬！
                        if (isRedstoneWire) {
                            boolean isOverlay = (spr != null && spr.contents() != null
                                    && spr.contents().name().getPath().contains("overlay"));
                            float lift = isOverlay ? 0.008f : 0.005f;
                            p0 = new org.joml.Vector3f(p0.x(), p0.y() + lift, p0.z());
                            p1 = new org.joml.Vector3f(p1.x(), p1.y() + lift, p1.z());
                            p2 = new org.joml.Vector3f(p2.x(), p2.y() + lift, p2.z());
                            p3 = new org.joml.Vector3f(p3.x(), p3.y() + lift, p3.z());
                        }

                        float e1x = p1.x() - p0.x(), e1y = p1.y() - p0.y(), e1z = p1.z() - p0.z();
                        float e2x = p2.x() - p0.x(), e2y = p2.y() - p0.y(), e2z = p2.z() - p0.z();
                        float nx = e1y * e2z - e1z * e2y;
                        float ny = e1z * e2x - e1x * e2z;
                        float nz = e1x * e2y - e1y * e2x;
                        float nlen = (float) Math.sqrt(nx * nx + ny * ny + nz * nz);
                        if (nlen > 1e-5f) {
                            nx /= nlen; ny /= nlen; nz /= nlen;
                        } else {
                            Direction fd = q.direction();
                            nx = (fd != null) ? fd.getStepX() : 0.0f;
                            ny = (fd != null) ? fd.getStepY() : 1.0f;
                            nz = (fd != null) ? fd.getStepZ() : 0.0f;
                        }

                        float uMin = (spr != null) ? spr.getU0() : 0.0f;
                        float uSpan = (spr != null) ? (spr.getU1() - uMin) : 1.0f;
                        float vMin = (spr != null) ? spr.getV0() : 0.0f;
                        float vSpan = (spr != null) ? (spr.getV1() - vMin) : 1.0f;
                        if (Math.abs(uSpan) < 1e-6f) uSpan = 1.0f;
                        if (Math.abs(vSpan) < 1e-6f) vSpan = 1.0f;

                        float[] lu = new float[4], lv = new float[4];
                        for (int k = 0; k < 4; k++) {
                            long puv = q.packedUV(k);
                            lu[k] = Math.max(0.0f, Math.min(1.0f, (UVPair.unpackU(puv) - uMin) / uSpan));
                            lv[k] = Math.max(0.0f, Math.min(1.0f, (UVPair.unpackV(puv) - vMin) / vSpan));
                        }

                        putCustomTriangle(customMeshBuf, p0, p1, p2, nx, ny, nz, lu[0], lv[0], lu[1], lv[1], lu[2], lv[2], matId);
                        putCustomTriangle(customMeshBuf, p0, p2, p3, nx, ny, nz, lu[0], lv[0], lu[2], lv[2], lu[3], lv[3], matId);
                        triCount += 2;
                    }
                }
            }
            // 含水非完整方块（含水楼梯/半砖/栅栏/海草/海带）：附加顶部水面确保水下不出现诡异空气洞！
            if (!fluid.isEmpty() && fluid.is(FluidTags.WATER) && triCount + 2 <= MAX_CUSTOM_TRIS) {
                int wTex = resolveOrUploadBlockResourceTile(mc, "textures/block/water_still.png");
                int wlMat = getOrCreateMaterial(
                        ALPHA_TRANSMISSIVE, MAT_FLAG_DOUBLE_SIDED | MAT_FLAG_TINT_WATER, wTex,
                        1.0f, 1.0f, 1.0f, 0.03f,
                        0, 0, 0, 0.0f,
                        0.48f, 0.14f, 0.04f, 1.333f,
                        -1, 0);
                float wh = Math.max(0.125f, Math.min(0.875f, fluid.getOwnHeight()));
                org.joml.Vector3f w0 = new org.joml.Vector3f(0, wh, 1);
                org.joml.Vector3f w1 = new org.joml.Vector3f(1, wh, 1);
                org.joml.Vector3f w2 = new org.joml.Vector3f(1, wh, 0);
                org.joml.Vector3f w3 = new org.joml.Vector3f(0, wh, 0);
                putCustomTriangle(customMeshBuf, w0, w1, w2, 0, 1, 0, 0, 0, 1, 0, 1, 1, wlMat);
                putCustomTriangle(customMeshBuf, w0, w2, w3, 0, 1, 0, 0, 0, 1, 1, 0, 1, wlMat);
                triCount += 2;
            }
            customMeshBuf.flip();
            PresentBridge.nativeSceneRegisterBlockCustomMesh(id, 0, triCount, customMeshBuf);
            return id;
        }

        // 分支 B：满立方体 / 树叶 / 玻璃 / 染色玻璃 / 冰 / 粘液块 / 蜂蜜块 / 纯流体
        int[] faceTexIds = new int[6];
        int[] faceTints = new int[]{-1, -1, -1, -1, -1, -1};
        int[] faceExtraFlags = new int[6];
        int[] faceUvCode = new int[6];
        BakedQuad[] faceBaseQuad = new BakedQuad[6];
        TextureAtlasSprite fallbackSprite = null;
        int fallbackTint = -1;

        for (Direction dir : Direction.values()) {
            int f = faceIndex(dir);
            List<BakedQuad> allFaceQuads = new ArrayList<>(2);
            for (BlockStateModelPart part : parts) {
                List<BakedQuad> pq = part.getQuads(dir);
                if (!pq.isEmpty()) allFaceQuads.addAll(pq);
            }
            if (allFaceQuads.isEmpty()) continue;

            BakedQuad q0 = allFaceQuads.get(0);
            faceBaseQuad[f] = q0;
            faceUvCode[f] = computeCubeFaceUvCode(q0, f);
            for (BakedQuad fq : allFaceQuads) {
                ChunkSectionLayer layer = fq.materialInfo().layer();
                if (layer == ChunkSectionLayer.TRANSLUCENT) modelTranslucent = true;
                else if (layer == ChunkSectionLayer.CUTOUT) modelCutout = true;
            }

            int tint0 = q0.materialInfo().tintIndex();
            if (allFaceQuads.size() >= 2 && tint0 < 0 && allFaceQuads.get(1).materialInfo().tintIndex() >= 0) {
                BakedQuad q1 = allFaceQuads.get(1);
                if (blockPath.equals("grass_block")) {
                    faceTexIds[f] = resolveOrUploadGrassSideSprite(q0.materialInfo().sprite(), q1.materialInfo().sprite());
                    faceExtraFlags[f] |= MAT_FLAG_GRASS_SIDE_OV;
                    faceTints[f] = -1;
                } else {
                    int ovTint = resolveTintRgb(mc, state, tintSamplePos, q1.materialInfo().tintIndex());
                    faceTexIds[f] = resolveOrUploadSprite(q0.materialInfo().sprite(), q1.materialInfo().sprite(), ovTint);
                    faceTints[f] = -1;
                }
            } else {
                faceTexIds[f] = resolveOrUploadSprite(q0.materialInfo().sprite());
                faceTints[f] = tint0;
            }
            if (fallbackSprite == null && faceTexIds[f] > 0) {
                fallbackSprite = q0.materialInfo().sprite();
                fallbackTint = tint0;
            }
        }
        for (BlockStateModelPart part : parts) {
            List<BakedQuad> unculled = part.getQuads(null);
            if (!unculled.isEmpty() && fallbackSprite == null) {
                BakedQuad q = unculled.get(0);
                ChunkSectionLayer layer = q.materialInfo().layer();
                if (layer == ChunkSectionLayer.TRANSLUCENT) modelTranslucent = true;
                else if (layer == ChunkSectionLayer.CUTOUT) modelCutout = true;
                fallbackSprite = q.materialInfo().sprite();
                fallbackTint = q.materialInfo().tintIndex();
            }
        }
        if (fallbackSprite != null) {
            int fbTex = resolveOrUploadSprite(fallbackSprite);
            for (int f = 0; f < 6; f++) {
                if (faceTexIds[f] == 0) {
                    faceTexIds[f] = fbTex;
                    faceTints[f] = fallbackTint;
                }
            }
        }

        int alphaMode = ALPHA_OPAQUE;
        int modelKind = MODEL_KIND_FULL_CUBE;
        int occlusionMask = isTrueSolidCube ? 0x3F : 0x00;
        int matFlags = extraFlags;
        float roughness = 0.88f;
        float metallic = 0.0f;
        float ior = 1.50f;
        float ar = 0.0f, ag = 0.0f, ab = 0.0f;
        float fluidHeight = 0.875f;
        boolean forceDyeTint = false;
        float dyeR = 1.0f, dyeG = 1.0f, dyeB = 1.0f;

        if (isPureFluidBlock) {
            modelKind = MODEL_KIND_FLUID;
            occlusionMask = 0x00;
            fluidHeight = Math.max(0.125f, Math.min(1.0f, fluid.getOwnHeight()));
            if (fluid.is(FluidTags.WATER)) {
                alphaMode = ALPHA_TRANSMISSIVE;
                matFlags |= MAT_FLAG_TINT_WATER;
                fallbackR = 1.0f; fallbackG = 1.0f; fallbackB = 1.0f;
                roughness = 0.03f; ior = 1.333f;
                ar = 0.42f; ag = 0.13f; ab = 0.05f;
                int wStill = resolveOrUploadBlockResourceTile(mc, "textures/block/water_still.png");
                int wFlow  = resolveOrUploadBlockResourceTile(mc, "textures/block/water_flow.png");
                for (int f = 0; f < 6; f++) {
                    faceTexIds[f] = (f == 2 || f == 3) ? wStill : (wFlow > 0 ? wFlow : wStill);
                }
            } else {
                alphaMode = ALPHA_OPAQUE;
                matFlags |= MAT_FLAG_LAVA;
                fallbackR = 1.0f; fallbackG = 1.0f; fallbackB = 1.0f;
                er = 12.5f; eg = 4.2f; eb = 0.65f; roughness = 0.55f;
                int lStill = resolveOrUploadBlockResourceTile(mc, "textures/block/lava_still.png");
                int lFlow  = resolveOrUploadBlockResourceTile(mc, "textures/block/lava_flow.png");
                for (int f = 0; f < 6; f++) {
                    faceTexIds[f] = (f == 2 || f == 3) ? lStill : (lFlow > 0 ? lFlow : lStill);
                }
            }
        } else if (isStainedGlassBlock) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            matFlags |= MAT_FLAG_STAINED_GLASS;
            int dRgb = ((StainedGlassBlock) state.getBlock()).getColor().getTextureDiffuseColor();
            dyeR = (float) Math.pow(((dRgb >> 16) & 0xFF) / 255.0, 2.2);
            dyeG = (float) Math.pow(((dRgb >> 8) & 0xFF) / 255.0, 2.2);
            dyeB = (float) Math.pow((dRgb & 0xFF) / 255.0, 2.2);
            forceDyeTint = true;
            roughness = 0.02f;
            ior = 1.015f;
            ar = 0.0f; ag = 0.0f; ab = 0.0f;
        } else if (isTintedGlass) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            matFlags |= MAT_FLAG_TINTED_GLASS;
            dyeR = 0.18f; dyeG = 0.14f; dyeB = 0.24f;
            forceDyeTint = true;
            roughness = 0.04f;
            ior = 1.015f;
            ar = 0.0f; ag = 0.0f; ab = 0.0f;
        } else if (isClearGlassBlock) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            dyeR = 0.98f; dyeG = 0.99f; dyeB = 1.00f;
            forceDyeTint = true;
            roughness = 0.02f;
            ior = 1.015f;
            ar = 0.0f; ag = 0.0f; ab = 0.0f;
        } else if (isIceBlock) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            dyeR = 0.78f; dyeG = 0.90f; dyeB = 1.00f;
            forceDyeTint = true;
            roughness = 0.08f;
            ior = 1.31f;
            ar = 0.35f; ag = 0.14f; ab = 0.04f;
        } else if (isSlimeBlock) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            matFlags |= MAT_FLAG_JELLY;
            dyeR = 0.46f; dyeG = 0.94f; dyeB = 0.42f;
            forceDyeTint = true;
            roughness = 0.10f;
            ior = 1.18f;
            ar = 0.95f; ag = 0.18f; ab = 0.90f;
        } else if (isHoneyBlock) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            matFlags |= MAT_FLAG_JELLY;
            dyeR = 0.98f; dyeG = 0.68f; dyeB = 0.16f;
            forceDyeTint = true;
            roughness = 0.12f;
            ior = 1.46f;
            ar = 0.12f; ag = 0.42f; ab = 1.45f;
        } else if (modelTranslucent && !blockPath.equals("grass_block")) {
            alphaMode = ALPHA_TRANSMISSIVE;
            occlusionMask = 0x00;
            roughness = 0.08f;
            ior = 1.45f;
            ar = (1.0f - fallbackR) * 0.8f;
            ag = (1.0f - fallbackG) * 0.8f;
            ab = (1.0f - fallbackB) * 0.8f;
        } else if (isLeaves || (modelCutout && !blockPath.equals("grass_block")) || !state.canOcclude()) {
            alphaMode = ALPHA_CUTOUT;
            occlusionMask = 0x00;
            roughness = 0.90f;
        } else if (blockPath.endsWith("_ore") || blockPath.equals("ancient_debris") || blockPath.equals("gilded_blackstone")) {
            matFlags |= MAT_FLAG_ORE_VEIN;
            roughness = 0.90f;
            metallic = 0.0f;
        } else if (blockPath.equals("iron_block") || blockPath.equals("gold_block")
                || blockPath.equals("netherite_block") || blockPath.equals("raw_iron_block")
                || blockPath.equals("raw_gold_block") || blockPath.equals("raw_copper_block")
                || ((blockPath.contains("copper")) && !blockPath.startsWith("oxidized_") && !blockPath.startsWith("weathered_"))) {
            metallic = blockPath.startsWith("exposed_") ? 0.62f : 0.88f;
            roughness = blockPath.startsWith("exposed_") ? 0.42f : 0.28f;
        } else if (blockPath.startsWith("weathered_") || blockPath.startsWith("oxidized_")) {
            metallic = 0.25f;
            roughness = 0.72f;
        } else if (blockPath.contains("diamond") || blockPath.contains("emerald")
                || blockPath.contains("amethyst") || blockPath.contains("obsidian")) {
            roughness = 0.30f;
            metallic = 0.0f;
        } else if (blockPath.contains("polished") || blockPath.contains("quartz")
                || blockPath.contains("glazed_terracotta") || blockPath.contains("packed_ice")
                || blockPath.contains("blue_ice")) {
            roughness = 0.42f;
            metallic = 0.0f;
        } else if (blockPath.contains("planks") || blockPath.contains("log") || blockPath.contains("wood")) {
            roughness = 0.84f;
        } else if (blockPath.contains("wool") || blockPath.contains("dirt") || blockPath.contains("grass")
                || blockPath.contains("sand") || blockPath.contains("snow")) {
            roughness = 0.94f;
        }

        int uvCodes18 = 0;
        int[] faceMats = new int[6];
        for (int f = 0; f < 6; f++) {
            uvCodes18 |= ((faceUvCode[f] & 7) << (f * 3));
            int texId = faceTexIds[f];
            int fFlags = matFlags | faceExtraFlags[f];
            int dynTintFlag = ((fFlags & MAT_FLAG_GRASS_SIDE_OV) == 0)
                    ? classifyDynamicBiomeTintFlag(blockPath, isLeaves, faceTints[f])
                    : 0;
            fFlags |= dynTintFlag;

            float r = forceDyeTint ? dyeR : ((texId > 0) ? 1.0f : fallbackR);
            float g = forceDyeTint ? dyeG : ((texId > 0) ? 1.0f : fallbackG);
            float b = forceDyeTint ? dyeB : ((texId > 0) ? 1.0f : fallbackB);
            int tintRgb = (!forceDyeTint && texId > 0 && dynTintFlag == 0)
                    ? resolveTintRgb(mc, state, tintSamplePos, faceTints[f]) : -1;
            if (!forceDyeTint && texId > 0 && tintRgb != -1) {
                r = (float) Math.pow(((tintRgb >> 16) & 0xFF) / 255.0, 2.2);
                g = (float) Math.pow(((tintRgb >> 8) & 0xFF) / 255.0, 2.2);
                b = (float) Math.pow((tintRgb & 0xFF) / 255.0, 2.2);
            }

            float fEr = er, fEg = eg, fEb = eb;
            if ((fEr + fEg + fEb) > 0.01f && faceBaseQuad[f] != null && faceBaseQuad[f].materialInfo().sprite() != null) {
                String fSp = faceBaseQuad[f].materialInfo().sprite().contents().name().getPath();
                if ((blockPath.equals("furnace") || blockPath.equals("blast_furnace")
                        || blockPath.equals("smoker") || blockPath.equals("jack_o_lantern"))
                        && !fSp.contains("_on") && !fSp.contains("jack_o_lantern")) {
                    fEr = 0.0f; fEg = 0.0f; fEb = 0.0f;
                }
            }

            faceMats[f] = getOrCreateMaterial(
                    alphaMode, fFlags, texId,
                    r, g, b, roughness,
                    fEr, fEg, fEb, metallic,
                    ar, ag, ab, ior,
                    (dynTintFlag != 0 || (fFlags & MAT_FLAG_GRASS_SIDE_OV) != 0) ? (-100 - fFlags) : tintRgb,
                    (fEr + fEg + fEb) > 0.01f ? emission : 0);
        }

        int packedOccAndUv = (occlusionMask & 0x3F) | ((uvCodes18 & 0x3FFFF) << 8);
        PresentBridge.nativeSceneRegisterBlockCube(id, faceMats, packedOccAndUv, modelKind, fluidHeight);
        return id;
    }

    /** 输出一个 12 三角形的局部空间轴对齐盒体到 customMeshBuf（供地狱传送门薄能量膜与末地折跃门使用）。 */
    private static int emitCustomBoxToBuf(
            ByteBuffer buf, float x0, float y0, float z0, float x1, float y1, float z1, int matId) {
        final float[][][] faces = {
            {{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, { 1, 0, 0}},
            {{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1, 0, 0}},
            {{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, { 0, 1, 0}},
            {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, { 0,-1, 0}},
            {{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, { 0, 0, 1}},
            {{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, { 0, 0,-1}},
        };
        int tris = 0;
        for (float[][] f : faces) {
            org.joml.Vector3f p0 = new org.joml.Vector3f(f[0][0], f[0][1], f[0][2]);
            org.joml.Vector3f p1 = new org.joml.Vector3f(f[1][0], f[1][1], f[1][2]);
            org.joml.Vector3f p2 = new org.joml.Vector3f(f[2][0], f[2][1], f[2][2]);
            org.joml.Vector3f p3 = new org.joml.Vector3f(f[3][0], f[3][1], f[3][2]);
            float nx = f[4][0], ny = f[4][1], nz = f[4][2];
            putCustomTriangle(buf, p0, p1, p2, nx, ny, nz, 0, 1, 1, 1, 1, 0, matId);
            putCustomTriangle(buf, p0, p2, p3, nx, ny, nz, 0, 1, 1, 0, 0, 0, matId);
            tris += 2;
        }
        return tris;
    }
}
