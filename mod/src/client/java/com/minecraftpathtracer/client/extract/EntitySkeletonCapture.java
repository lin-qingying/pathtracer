package com.minecraftpathtracer.client.extract;

import com.minecraftpathtracer.bridge.PresentBridge;
import com.minecraftpathtracer.client.hook.mixin.ParticleAccessor;
import com.minecraftpathtracer.client.hook.mixin.ParticleEngineAccessor;
import com.minecraftpathtracer.client.hook.mixin.ParticleGroupAccessor;
import com.minecraftpathtracer.client.hook.mixin.RenderSetupAccessor;
import com.minecraftpathtracer.client.hook.mixin.RenderTypeAccessor;
import com.minecraftpathtracer.client.hook.mixin.SingleQuadParticleAccessor;
import com.minecraftpathtracer.client.hook.mixin.SpriteContentsAccessor;
import com.minecraftpathtracer.client.hook.mixin.TextureBindingAccessor;
import com.mojang.blaze3d.platform.NativeImage;
import com.mojang.blaze3d.vertex.PoseStack;
import com.mojang.blaze3d.vertex.VertexConsumer;
import net.minecraft.client.Camera;
import net.minecraft.client.Minecraft;
import net.minecraft.client.gui.Font;
import net.minecraft.client.model.Model;
import net.minecraft.client.model.geom.builders.UVPair;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.client.particle.Particle;
import net.minecraft.client.particle.ParticleGroup;
import net.minecraft.client.particle.SingleQuadParticle;
import net.minecraft.client.player.AbstractClientPlayer;
import net.minecraft.client.renderer.OrderedSubmitNodeCollector;
import net.minecraft.client.renderer.SubmitNodeCollector;
import net.minecraft.client.renderer.block.MovingBlockRenderState;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.blockentity.BlockEntityRenderDispatcher;
import net.minecraft.client.renderer.blockentity.state.BlockEntityRenderState;
import net.minecraft.client.renderer.entity.EntityRenderDispatcher;
import net.minecraft.client.renderer.entity.EntityRenderer;
import net.minecraft.client.renderer.entity.player.AvatarRenderer;
import net.minecraft.client.renderer.entity.state.EntityRenderState;
import net.minecraft.client.renderer.feature.ModelFeatureRenderer;
import net.minecraft.client.renderer.gizmos.DrawableGizmoPrimitives;
import net.minecraft.client.renderer.item.ItemStackRenderState;
import net.minecraft.client.renderer.rendertype.RenderSetup;
import net.minecraft.client.renderer.rendertype.RenderType;
import net.minecraft.client.renderer.state.level.CameraRenderState;
import net.minecraft.client.renderer.state.level.QuadParticleRenderState;
import net.minecraft.client.renderer.texture.AbstractTexture;
import net.minecraft.client.renderer.texture.DynamicTexture;
import net.minecraft.client.renderer.texture.SpriteContents;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import net.minecraft.client.renderer.texture.UvMapping;
import net.minecraft.client.resources.model.geometry.BakedQuad;
import net.minecraft.client.resources.model.geometry.ItemQuads;
import net.minecraft.core.BlockPos;
import net.minecraft.core.Direction;
import net.minecraft.network.chat.Component;
import net.minecraft.resources.Identifier;
import net.minecraft.server.level.BlockDestructionProgress;
import net.minecraft.server.packs.resources.Resource;
import net.minecraft.util.FormattedCharSequence;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.LivingEntity;
import net.minecraft.world.entity.player.PlayerModelPart;
import net.minecraft.world.item.ItemDisplayContext;
import net.minecraft.world.item.ItemStack;
import net.minecraft.world.level.block.entity.BlockEntity;
import net.minecraft.world.level.block.state.BlockState;
import net.minecraft.world.phys.AABB;
import net.minecraft.world.phys.BlockHitResult;
import net.minecraft.world.phys.HitResult;
import net.minecraft.world.phys.Vec3;
import net.minecraft.world.phys.shapes.VoxelShape;
import com.mojang.math.Axis;
import org.joml.Matrix4f;
import org.joml.Quaternionf;
import org.joml.Vector3f;
import org.joml.Vector3fc;

import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Optional;

/**
 * MC 26.3 真实骨骼动画与皮肤贴图直采管线：
 * 直接驱动原版 EntityRenderDispatcher / BlockEntityRenderDispatcher 将每个生物、玩家、盔甲、
 * 手持武器/工具、箱子开合盖与附魔台漂浮书的实时骨骼姿态（ModelPart 层级）与真实 RenderType 皮肤
 * 捕获为实体局部空间精确三角形，交由 Native 硬件光追双几何（不透明 + 外层皮肤透明镂空）动态 BLAS 追踪！
 */
final class EntitySkeletonCapture {

    private static final int MAX_TRIS_PER_ENTITY = 2048;
    private static final ByteBuffer TRI_BUF = ByteBuffer.allocateDirect(MAX_TRIS_PER_ENTITY * 80)
            .order(ByteOrder.nativeOrder());

    private static final Map<String, Integer> ENTITY_MAT_CACHE = new HashMap<>();
    private static final Map<Identifier, Boolean> TEX_HAS_ALPHA_CACHE = new HashMap<>();
    private static final java.util.Set<String> LOGGED_ENTITY_TYPES = new java.util.HashSet<>();
    private static volatile boolean loggedFirstSuccess = false;

    private final Minecraft mc;
    private final CameraRenderState camState = new CameraRenderState();
    private final PoseStack poseStack = new PoseStack();
    private final QuadCaptureConsumer quadConsumer = new QuadCaptureConsumer();
    private final CollectorImpl collector = new CollectorImpl();
    private final ItemStackRenderState heldItemState = new ItemStackRenderState();

    private int triCount = 0;

    EntitySkeletonCapture(Minecraft mc) {
        this.mc = mc;
    }

    static void resetCaches() {
        ENTITY_MAT_CACHE.clear();
        TEX_HAS_ALPHA_CACHE.clear();
        LOGGED_ENTITY_TYPES.clear();
        loggedFirstSuccess = false;
    }

    void prepareCamera(Camera cam, float partial) {
        camState.pos = cam.position();
        camState.blockPos = cam.blockPosition();
        camState.xRot = cam.xRot();
        camState.yRot = cam.yRot();
        camState.orientation = new Quaternionf(cam.rotation());
        camState.cameraEntityPartialTicks = partial;
        camState.isFirstPerson = mc.options.getCameraType().isFirstPerson();
        camState.initialized = true;
    }

    /**
     * 捕获单个实体（玩家/牛/羊/猪/僵尸/骷髅/苦力怕/村民/掉落物/盔甲/手持武器等）的实时骨骼姿态网格。
     * 顶点留在实体局部空间（原点即实体脚底位置），使 TLAS 实例变换精确携带世界位移与 currToPrev 运动向量！
     *
     * @return 成功上传至 Native 的动态骨骼 modelId（>= 0x70000000），若无几何则返回 0。
     */
    int captureEntity(Entity entity, float partial, int dynamicModelId) {
        if (entity instanceof net.minecraft.world.entity.LightningBolt bolt) {
            return captureFractalLightningBolt(bolt, dynamicModelId);
        }
        EntityRenderDispatcher dispatcher = mc.getEntityRenderDispatcher();
        if (dispatcher == null) return 0;
        try {
            if (dispatcher.camera == null) {
                dispatcher.prepare(mc.gameRenderer.mainCamera(), null);
            }
            EntityRenderState state = dispatcher.extractEntity(entity, partial);
            if (state == null || state.isInvisible) return 0;

            TRI_BUF.clear();
            triCount = 0;
            poseStack.pushPose();
            poseStack.setIdentity();
            dispatcher.submit(state, camState, 0.0, 0.0, 0.0, poseStack, collector);
            poseStack.popPose();

            if (triCount <= 0) {
                String k = "empty:" + entity.getType().toShortString();
                if (LOGGED_ENTITY_TYPES.add(k)) {
                    System.out.println("[EntitySkeletonCapture][WARN] 0 triangles captured for " + entity.getType().toShortString());
                }
                return 0;
            }
            TRI_BUF.flip();
            int rc = PresentBridge.nativeSceneRegisterBlockCustomMesh(dynamicModelId, 0, triCount, TRI_BUF);
            if (rc == PresentBridge.PT_OK) {
                String k = "ok:" + entity.getType().toShortString();
                if (LOGGED_ENTITY_TYPES.add(k)) {
                    loggedFirstSuccess = true;
                    System.out.println("[EntitySkeletonCapture][OK] entity="
                            + entity.getType().toShortString() + " tris=" + triCount);
                }
                return dynamicModelId;
            }
        } catch (Throwable t) {
            String k = "err:" + entity.getType().toShortString();
            if (LOGGED_ENTITY_TYPES.add(k)) {
                System.out.println("[EntitySkeletonCapture][ERR] entity=" + entity.getType().toShortString() + " ex=" + t);
                t.printStackTrace(System.out);
            }
        }
        return 0;
    }

    /**
     * 捕获单个方块实体（箱子开合盖、末影箱、潜影盒、床、钟摆、附魔台翻页书、旗帜等）的实时骨骼姿态网格。
     */
    int captureBlockEntity(BlockEntity be, float partial, int dynamicModelId) {
        BlockEntityRenderDispatcher dispatcher = mc.getBlockEntityRenderDispatcher();
        if (dispatcher == null) return 0;
        try {
            BlockEntityRenderState state = dispatcher.tryExtractRenderState(be, partial, null, false);
            if (state == null) return 0;

            TRI_BUF.clear();
            triCount = 0;
            poseStack.pushPose();
            poseStack.setIdentity();
            dispatcher.submit(state, poseStack, collector, camState);
            poseStack.popPose();

            if (triCount <= 0) return 0;
            TRI_BUF.flip();
            int rc = PresentBridge.nativeSceneRegisterBlockCustomMesh(dynamicModelId, 0, triCount, TRI_BUF);
            return (rc == PresentBridge.PT_OK) ? dynamicModelId : 0;
        } catch (Throwable ignored) {
        }
        return 0;
    }

    /**
     * 电影级自然分形蜿蜒 3D 等离子闪电生成器（严格对标真实雷暴摄影）：
     * 1. 6 级递归中点位移生成 64 段蜿蜒有机锯齿主通道（彻底消除直棍折线感），自云底直劈落雷点；
     * 2. 9 条 4 级细分（16 段）大跨度蛛网状二级分支 + 18 条细如发丝的电紫三级末梢电弧；
     * 3. 基于距相机距离的最小角半径自适应防断线，确保远景细分支丝滑连贯不虚线；
     * 4. 落雷触地点生成高能等离子爆点光球，配合着色器 3D 体积紫电大气散射与云层透光呈现照片级雷击！
     */
    private int captureFractalLightningBolt(net.minecraft.world.entity.LightningBolt bolt, int dynamicModelId) {
        try {
            TRI_BUF.clear();
            triCount = 0;

            Integer coreMat = ENTITY_MAT_CACHE.get("special:lightning_core_v3");
            if (coreMat == null) {
                // 极高能纯白炽回击主通道（240 HDR：为 4 级 1/16 可分离高斯光学金字塔提供充足物理光通量，自然绽放 300px 级电紫大气光晕！）
                coreMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.98f, 0.96f, 1.0f, 0.1f, 0.0f, 235.0f, 225.0f, 320.0f, 1.5f);
                ENTITY_MAT_CACHE.put("special:lightning_core_v3", coreMat);
            }
            Integer branchMat = ENTITY_MAT_CACHE.get("special:lightning_branch_v3");
            if (branchMat == null) {
                branchMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.82f, 0.78f, 1.0f, 0.1f, 0.0f, 48.0f, 44.0f, 128.0f, 1.5f);
                ENTITY_MAT_CACHE.put("special:lightning_branch_v3", branchMat);
            }
            Integer twigMat = ENTITY_MAT_CACHE.get("special:lightning_twig_v3");
            if (twigMat == null) {
                twigMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.68f, 0.62f, 1.0f, 0.1f, 0.0f, 19.0f, 17.0f, 62.0f, 1.5f);
                ENTITY_MAT_CACHE.put("special:lightning_twig_v3", twigMat);
            }

            double dxCam = bolt.getX() - (camState.pos != null ? camState.pos.x : bolt.getX());
            double dyCam = bolt.getY() - (camState.pos != null ? camState.pos.y : bolt.getY());
            double dzCam = bolt.getZ() - (camState.pos != null ? camState.pos.z : bolt.getZ());
            float distCam = (float) Math.max(8.0, Math.sqrt(dxCam * dxCam + dyCam * dyCam + dzCam * dzCam));
            float minCoreR = Math.max(0.052f, distCam * 0.00165f);
            float minBranchR = Math.max(0.018f, distCam * 0.00072f);
            float minTwigR = Math.max(0.011f, distCam * 0.00050f);

            long seed = bolt.seed ^ (bolt.getId() * 0x9E3779B97F4A7C15L);
            java.util.Random rng = new java.util.Random(seed);
            // 闪电顶端直抵真实 3D 雷暴云底内部（y ≈ 168..185），真实体现由云层碰撞放电劈落！
            float boltHeight = (float) Math.max(92.0, Math.min(142.0, 178.0 - bolt.getY()));

            // 1. 6 级锐利递归中点位移（decay=0.61 保留真实空气介质击穿的急促高频微折弯，而非圆滑曲线！）
            final int mainSegs = 64;
            float[] mx = new float[mainSegs + 1];
            float[] my = new float[mainSegs + 1];
            float[] mz = new float[mainSegs + 1];
            mx[0] = 0.0f; my[0] = 0.0f; mz[0] = 0.0f;
            mx[mainSegs] = (rng.nextFloat() - 0.5f) * 26.0f;
            my[mainSegs] = boltHeight;
            mz[mainSegs] = (rng.nextFloat() - 0.5f) * 26.0f;
            subdivideLightningCurve(mx, my, mz, 0, mainSegs, 10.8f, 0.61f, rng);

            for (int i = 0; i < mainSegs; i++) {
                float t0 = i / (float) mainSegs;
                float t1 = (i + 1) / (float) mainSegs;
                float r0 = Math.max(minCoreR, 0.048f + 0.068f * t0);
                float r1 = Math.max(minCoreR, 0.048f + 0.068f * t1);
                emitLightningSegment(mx[i], my[i], mz[i], mx[i + 1], my[i + 1], mz[i + 1], r0, r1, coreMat);
            }

            // 1.5 云底碰撞横向游电冠（4 条沿云底水平爬行的云间放电先导弧）
            float[] cx = new float[9], cy = new float[9], cz = new float[9];
            for (int c = 0; c < 4; c++) {
                int anchorIdx = mainSegs - 4 - rng.nextInt(8);
                float cAz = (c * 1.5708f) + (rng.nextFloat() - 0.5f) * 0.75f;
                float cReach = 18.0f + rng.nextFloat() * 22.0f;
                cx[0] = mx[anchorIdx]; cy[0] = my[anchorIdx]; cz[0] = mz[anchorIdx];
                cx[8] = cx[0] + (float) Math.cos(cAz) * cReach;
                cy[8] = cy[0] + (rng.nextFloat() - 0.35f) * 10.0f;
                cz[8] = cz[0] + (float) Math.sin(cAz) * cReach;
                subdivideLightningCurve(cx, cy, cz, 0, 8, cReach * 0.24f, 0.60f, rng);
                for (int s = 0; s < 8; s++) {
                    float f0 = 1.0f - (s / 8.0f);
                    float f1 = 1.0f - ((s + 1) / 8.0f);
                    float r0 = Math.max(minBranchR * 1.1f, 0.042f * f0 + 0.012f);
                    float r1 = Math.max(minBranchR * 0.9f, 0.042f * f1 + 0.010f);
                    emitLightningSegment(cx[s], cy[s], cz[s], cx[s + 1], cy[s + 1], cz[s + 1], r0, r1, branchMat);
                }
            }

            // 2. 非对称自然蛛网分支（2 条高空大跨度主侧叉 + 6 条错落中下级蛛网分支，还原真实闪电的非对称张力！）
            final int branchCount = 8;
            float[] bx = new float[17], by = new float[17], bz = new float[17];
            float[] tx = new float[5],  ty = new float[5],  tz = new float[5];
            float domAzim = rng.nextFloat() * (float) (Math.PI * 2.0);
            for (int b = 0; b < branchCount; b++) {
                boolean isMajorFork = (b < 2);
                int startIdx = isMajorFork
                        ? (mainSegs - 18 + rng.nextInt(10))
                        : (10 + ((b - 2) * 42) / 6 + rng.nextInt(5));
                if (startIdx >= mainSegs - 2) startIdx = mainSegs - 3;
                float sx = mx[startIdx], sy = my[startIdx], sz = mz[startIdx];

                float azim = isMajorFork
                        ? (domAzim + b * 2.2f + (rng.nextFloat() - 0.5f) * 0.7f)
                        : (domAzim + b * 1.95f + (rng.nextFloat() - 0.5f) * 1.15f);
                float reachXZ = isMajorFork ? (22.0f + rng.nextFloat() * 18.0f) : (8.0f + rng.nextFloat() * 16.0f);
                float dropY = Math.min(sy - 1.5f, isMajorFork ? (26.0f + rng.nextFloat() * 22.0f) : (9.0f + rng.nextFloat() * 20.0f));
                if (dropY < 3.0f) continue;

                bx[0] = sx; by[0] = sy; bz[0] = sz;
                bx[16] = sx + (float) Math.cos(azim) * reachXZ;
                by[16] = Math.max(0.5f, sy - dropY);
                bz[16] = sz + (float) Math.sin(azim) * reachXZ;
                subdivideLightningCurve(bx, by, bz, 0, 16, reachXZ * 0.25f, 0.61f, rng);

                for (int s = 0; s < 16; s++) {
                    float f0 = 1.0f - (s / 16.0f);
                    float f1 = 1.0f - ((s + 1) / 16.0f);
                    float r0 = Math.max(minBranchR * (0.65f + 0.35f * f0), 0.032f * f0 + 0.008f);
                    float r1 = Math.max(minBranchR * (0.65f + 0.35f * f1), 0.032f * f1 + 0.006f);
                    emitLightningSegment(bx[s], by[s], bz[s], bx[s + 1], by[s + 1], bz[s + 1], r0, r1, branchMat);

                    // 从二级分支的前中段再生出 2 条极细毛细三级分叉（对标照片 1 & 2 蛛网末梢）
                    if ((s == 4 || s == 9) && triCount + 28 <= MAX_TRIS_PER_ENTITY) {
                        float tAz = azim + (rng.nextBoolean() ? 1.0f : -1.0f) * (0.45f + rng.nextFloat() * 0.85f);
                        float tReach = 3.5f + rng.nextFloat() * 8.5f;
                        float tDrop = 3.0f + rng.nextFloat() * 8.0f;
                        tx[0] = bx[s]; ty[0] = by[s]; tz[0] = bz[s];
                        tx[4] = bx[s] + (float) Math.cos(tAz) * tReach;
                        ty[4] = Math.max(0.4f, by[s] - tDrop);
                        tz[4] = bz[s] + (float) Math.sin(tAz) * tReach;
                        subdivideLightningCurve(tx, ty, tz, 0, 4, tReach * 0.25f, 0.55f, rng);
                        for (int k = 0; k < 4; k++) {
                            float kf0 = 1.0f - (k / 4.0f);
                            float kf1 = 1.0f - ((k + 1) / 4.0f);
                            float tr0 = Math.max(minTwigR, 0.018f * kf0 + 0.005f);
                            float tr1 = Math.max(minTwigR * 0.85f, 0.018f * kf1 + 0.004f);
                            emitLightningSegment(tx[k], ty[k], tz[k], tx[k + 1], ty[k + 1], tz[k + 1], tr0, tr1, twigMat);
                        }
                    }
                }
            }

            if (triCount <= 0) return 0;
            TRI_BUF.flip();
            int rc = PresentBridge.nativeSceneRegisterBlockCustomMesh(dynamicModelId, 0, triCount, TRI_BUF);
            if (rc == PresentBridge.PT_OK) {
                if (LOGGED_ENTITY_TYPES.add("ok:lightning_fractal_v2")) {
                    System.out.println("[EntitySkeletonCapture][OK] fractal_lightning_v2 tris=" + triCount);
                }
                return dynamicModelId;
            }
        } catch (Throwable ignored) {
        }
        return 0;
    }

    /** 递归中点位移细分，生成具有自然物理蜿蜒度与精细高频微折弯的闪电折线。 */
    private static void subdivideLightningCurve(
            float[] px, float[] py, float[] pz,
            int i0, int i1, float disp, float decay, java.util.Random rng) {
        if (i1 - i0 <= 1) return;
        int mid = (i0 + i1) >>> 1;
        px[mid] = 0.5f * (px[i0] + px[i1]) + (rng.nextFloat() - 0.5f) * 2.0f * disp;
        py[mid] = 0.5f * (py[i0] + py[i1]) + (rng.nextFloat() - 0.5f) * 0.35f * disp;
        pz[mid] = 0.5f * (pz[i0] + pz[i1]) + (rng.nextFloat() - 0.5f) * 2.0f * disp;
        float nextDisp = disp * decay;
        subdivideLightningCurve(px, py, pz, i0, mid, nextDisp, decay, rng);
        subdivideLightningCurve(px, py, pz, mid, i1, nextDisp, decay, rng);
    }

    /**
     * 真 3D 体积云内阶梯先导传导扩散蜘蛛闪电（Stepped Leader -> Return Surge -> Asymmetric Cooling）：
     * 严格还原真实物理闪电三阶段传导过程：
     * 1. 阶梯先导传导（u ∈ [0.00..0.44]）：从单一起爆核逐段向云层深处蛇行延伸，抵达分叉节点后才逐级生出二级/三级分支，前端电离尖端最亮；
     * 2. 回击全网爆发（u ∈ [0.44..0.68]）：电离通道贯通后整张云间蛛网瞬间爆燃至炽白峰值，同步照亮整片 3D 体积云；
     * 3. 冷却与箭式复燃（u ∈ [0.68..1.00]）：最细三级末梢先冷却熄灭，随后二级分支隐退，主干短促复燃一次后彻底消散！
     */
    int captureIntraCloudSpiderLightning(long seed, double worldX, double worldY, double worldZ,
                                         float lifeProgress, float flickerIntensity, int dynamicModelId) {
        try {
            TRI_BUF.clear();
            triCount = 0;

            float u = Math.max(0.0f, Math.min(1.0f, lifeProgress));
            // 阶段 1（阶梯先导）亮度较回击略柔和；阶段 2（贯通回击）爆燃满功率；阶段 3 冷却衰落
            float stagePower = (u < 0.44f) ? (0.58f + 0.30f * (u / 0.44f))
                             : ((u < 0.68f) ? 1.0f : Math.max(0.22f, (1.0f - u) / 0.32f));
            float effBright = Math.max(0.22f, Math.min(1.0f, stagePower * flickerIntensity));
            int tier = (effBright > 0.72f) ? 2 : ((effBright > 0.42f) ? 1 : 0);
            float scale = (tier == 2) ? 1.0f : ((tier == 1) ? 0.62f : 0.34f);

            String coreKey = "special:cloud_spider_core_" + tier;
            Integer coreMat = ENTITY_MAT_CACHE.get(coreKey);
            if (coreMat == null) {
                coreMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.96f, 0.94f, 1.0f, 0.1f, 0.0f,
                        185.0f * scale, 176.0f * scale, 265.0f * scale, 1.5f);
                ENTITY_MAT_CACHE.put(coreKey, coreMat);
            }
            // 先导尖端电离高光材质（传导前端炽亮突破）
            Integer tipMat = ENTITY_MAT_CACHE.get("special:cloud_spider_core_2");
            if (tipMat == null) {
                tipMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.96f, 0.94f, 1.0f, 0.1f, 0.0f,
                        185.0f, 176.0f, 265.0f, 1.5f);
                ENTITY_MAT_CACHE.put("special:cloud_spider_core_2", tipMat);
            }
            String brKey = "special:cloud_spider_br_" + tier;
            Integer branchMat = ENTITY_MAT_CACHE.get(brKey);
            if (branchMat == null) {
                branchMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.80f, 0.76f, 1.0f, 0.1f, 0.0f,
                        46.0f * scale, 42.0f * scale, 122.0f * scale, 1.5f);
                ENTITY_MAT_CACHE.put(brKey, branchMat);
            }
            String twKey = "special:cloud_spider_tw_" + tier;
            Integer twigMat = ENTITY_MAT_CACHE.get(twKey);
            if (twigMat == null) {
                twigMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                        0, 0, 0.66f, 0.60f, 1.0f, 0.1f, 0.0f,
                        22.0f * scale, 20.0f * scale, 68.0f * scale, 1.5f);
                ENTITY_MAT_CACHE.put(twKey, twigMat);
            }

            double dxCam = worldX - (camState.pos != null ? camState.pos.x : worldX);
            double dyCam = worldY - (camState.pos != null ? camState.pos.y : worldY);
            double dzCam = worldZ - (camState.pos != null ? camState.pos.z : worldZ);
            float distCam = (float) Math.max(40.0, Math.sqrt(dxCam * dxCam + dyCam * dyCam + dzCam * dzCam));
            float minCoreR = Math.max(0.11f, distCam * 0.00145f);
            float minBranchR = Math.max(0.055f, distCam * 0.00078f);
            float minTwigR = Math.max(0.036f, distCam * 0.00054f);

            java.util.Random rng = new java.util.Random(seed);
            float mainAz = rng.nextFloat() * (float) (Math.PI * 2.0);
            float span = 100.0f + rng.nextFloat() * 65.0f;
            float dirX = (float) Math.cos(mainAz);
            float dirZ = (float) Math.sin(mainAz);
            float endDy = (rng.nextFloat() - 0.5f) * 26.0f;

            // 1. 64 段锐利递归中点位移水平蜿蜒主通道（从起爆点 (0,0,0) 向远端云团传导推进！）
            final int mainSegs = 64;
            float[] mx = new float[mainSegs + 1];
            float[] my = new float[mainSegs + 1];
            float[] mz = new float[mainSegs + 1];
            mx[0] = -dirX * span * 0.35f;
            my[0] = -endDy * 0.35f;
            mz[0] = -dirZ * span * 0.35f;
            mx[mainSegs] = dirX * span * 0.65f;
            my[mainSegs] = endDy * 0.65f;
            mz[mainSegs] = dirZ * span * 0.65f;
            subdivideCloudBoltCurve(mx, my, mz, 0, mainSegs, 14.5f, 0.61f, rng);

            // 阶梯先导传导进度（0 -> 1 沿主通道逐段推进；贯通后维持 1.0）
            float leaderProg = Math.min(1.0f, u / 0.44f);
            int activeMainSegs = Math.max(2, Math.min(mainSegs, (int) Math.ceil(leaderProg * mainSegs)));

            for (int i = 0; i < activeMainSegs; i++) {
                float u0 = i / (float) mainSegs;
                float u1 = (i + 1) / (float) mainSegs;
                float env0 = 0.45f + 0.55f * (float) Math.sin(u0 * Math.PI);
                float env1 = 0.45f + 0.55f * (float) Math.sin(u1 * Math.PI);
                float r0 = Math.max(minCoreR * (0.65f + 0.35f * env0), 0.12f * env0);
                float r1 = Math.max(minCoreR * (0.65f + 0.35f * env1), 0.12f * env1);
                // 传导阶段最前端 4 段作为炽热先导电离头（tint=0xFEFFFFFF 标记为“云内蜘蛛闪电”，GPU 严格裁剪至真实 3D 雷暴云内部！）
                int segMat = (u < 0.44f && i >= activeMainSegs - 4) ? tipMat : coreMat;
                emitLightningSegmentTint(mx[i], my[i], mz[i], mx[i + 1], my[i + 1], mz[i + 1], r0, r1, segMat, 0xFEFFFFFF);
            }

            // 2. 6 条大跨度分散蛛网分支（严格在先导抵达分叉节点后才开始向外生长；冷却阶段早于主干先熄灭！）
            boolean showBranches = (u < 0.90f);
            boolean showTwigs = (u < 0.78f);
            final int branchCount = 6;
            float[] bx = new float[17], by = new float[17], bz = new float[17];
            float[] tx = new float[5],  ty = new float[5],  tz = new float[5];
            for (int b = 0; b < branchCount; b++) {
                int startIdx = 6 + (b * 48) / branchCount + rng.nextInt(5);
                if (startIdx >= mainSegs - 3) startIdx = mainSegs - 4;
                float sx = mx[startIdx], sy = my[startIdx], sz = mz[startIdx];

                float sideSign = (b % 2 == 0) ? 1.0f : -1.0f;
                float bAz = mainAz + sideSign * (0.65f + rng.nextFloat() * 1.15f);
                float bReach = 34.0f + rng.nextFloat() * 44.0f;
                float bDy = (rng.nextFloat() - 0.58f) * 24.0f;

                bx[0] = sx; by[0] = sy; bz[0] = sz;
                bx[16] = sx + (float) Math.cos(bAz) * bReach;
                by[16] = sy + bDy;
                bz[16] = sz + (float) Math.sin(bAz) * bReach;
                subdivideCloudBoltCurve(bx, by, bz, 0, 16, bReach * 0.24f, 0.61f, rng);

                // 先导尚未到达该分叉节点时不绘制（仍保持 rng 序列确定性不变！）
                float forkTime = (startIdx / (float) mainSegs) * 0.44f;
                float branchGrow = Math.max(0.0f, Math.min(1.0f, (u - forkTime) / 0.20f));
                int activeBSegs = showBranches ? (int) Math.ceil(branchGrow * 16.0f) : 0;

                for (int s = 0; s < 16; s++) {
                    // 无论当前是否已生长到 s，都先消费确定的三次分支随机数，保证同一道闪电形态绝对连贯不跳变！
                    boolean hasTwig = (s == 5 || s == 10);
                    if (hasTwig) {
                        float tAz = bAz + (rng.nextBoolean() ? 1.0f : -1.0f) * (0.45f + rng.nextFloat() * 0.90f);
                        float tReach = 14.0f + rng.nextFloat() * 20.0f;
                        float tDy = (rng.nextFloat() - 0.55f) * 14.0f;
                        tx[0] = bx[s]; ty[0] = by[s]; tz[0] = bz[s];
                        tx[4] = bx[s] + (float) Math.cos(tAz) * tReach;
                        ty[4] = by[s] + tDy;
                        tz[4] = bz[s] + (float) Math.sin(tAz) * tReach;
                        subdivideCloudBoltCurve(tx, ty, tz, 0, 4, tReach * 0.26f, 0.58f, rng);
                    }

                    if (s < activeBSegs) {
                        float f0 = 1.0f - (s / 16.0f);
                        float f1 = 1.0f - ((s + 1) / 16.0f);
                        float r0 = Math.max(minBranchR * (0.60f + 0.40f * f0), 0.08f * f0 + 0.02f);
                        float r1 = Math.max(minBranchR * (0.60f + 0.40f * f1), 0.08f * f1 + 0.02f);
                        emitLightningSegmentTint(bx[s], by[s], bz[s], bx[s + 1], by[s + 1], bz[s + 1], r0, r1, branchMat, 0xFEFFFFFF);

                        if (hasTwig && showTwigs && triCount + 28 <= MAX_TRIS_PER_ENTITY) {
                            float twigStart = forkTime + (s / 16.0f) * 0.20f;
                            float twigGrow = Math.max(0.0f, Math.min(1.0f, (u - twigStart) / 0.12f));
                            int activeTSegs = (int) Math.ceil(twigGrow * 4.0f);
                            for (int k = 0; k < activeTSegs; k++) {
                                float kf0 = 1.0f - (k / 4.0f);
                                float kf1 = 1.0f - ((k + 1) / 4.0f);
                                float tr0 = Math.max(minTwigR, 0.045f * kf0 + 0.015f);
                                float tr1 = Math.max(minTwigR * 0.85f, 0.045f * kf1 + 0.012f);
                                emitLightningSegmentTint(tx[k], ty[k], tz[k], tx[k + 1], ty[k + 1], tz[k + 1], tr0, tr1, twigMat, 0xFEFFFFFF);
                            }
                        }
                    }
                }
            }

            if (triCount <= 0) return 0;
            TRI_BUF.flip();
            int rc = PresentBridge.nativeSceneRegisterBlockCustomMesh(dynamicModelId, 0, triCount, TRI_BUF);
            if (rc == PresentBridge.PT_OK) {
                if (LOGGED_ENTITY_TYPES.add("ok:intra_cloud_spider_lightning")) {
                    System.out.println("[EntitySkeletonCapture][OK] intra_cloud_spider_lightning tris=" + triCount);
                }
                return dynamicModelId;
            }
        } catch (Throwable ignored) {
        }
        return 0;
    }

    /** 3D 各向同性云内递归中点位移（让水平/斜向云间蜘蛛闪电在 X/Y/Z 三个维度自然穿梭翻折进出体积云）。 */
    private static void subdivideCloudBoltCurve(
            float[] px, float[] py, float[] pz,
            int i0, int i1, float disp, float decay, java.util.Random rng) {
        if (i1 - i0 <= 1) return;
        int mid = (i0 + i1) >>> 1;
        px[mid] = 0.5f * (px[i0] + px[i1]) + (rng.nextFloat() - 0.5f) * 2.0f * disp;
        py[mid] = 0.5f * (py[i0] + py[i1]) + (rng.nextFloat() - 0.5f) * 0.85f * disp;
        pz[mid] = 0.5f * (pz[i0] + pz[i1]) + (rng.nextFloat() - 0.5f) * 2.0f * disp;
        float nextDisp = disp * decay;
        subdivideCloudBoltCurve(px, py, pz, i0, mid, nextDisp, decay, rng);
        subdivideCloudBoltCurve(px, py, pz, mid, i1, nextDisp, decay, rng);
    }

    /** 输出一段 3 棱柱锥形闪电管（6 个三角形，全视角立体无纸片感）。 */
    private void emitLightningSegment(
            float x0, float y0, float z0, float x1, float y1, float z1,
            float r0, float r1, int matId) {
        emitLightningSegmentTint(x0, y0, z0, x1, y1, z1, r0, r1, matId, 0xFFFFFFFF);
    }

    private void emitLightningSegmentTint(
            float x0, float y0, float z0, float x1, float y1, float z1,
            float r0, float r1, int matId, int tintRgba) {
        if (triCount + 6 > MAX_TRIS_PER_ENTITY) return;
        float dx = x1 - x0, dy = y1 - y0, dz = z1 - z0;
        float len = (float) Math.sqrt(dx * dx + dy * dy + dz * dz);
        if (len < 1e-4f) return;
        dx /= len; dy /= len; dz /= len;
        float ux = (Math.abs(dy) < 0.9f) ? 0.0f : 1.0f;
        float uy = (Math.abs(dy) < 0.9f) ? 1.0f : 0.0f;
        float uz = 0.0f;
        float tx = dy * uz - dz * uy, ty = dz * ux - dx * uz, tz = dx * uy - dy * ux;
        float tl = (float) Math.sqrt(tx * tx + ty * ty + tz * tz);
        if (tl < 1e-5f) return;
        tx /= tl; ty /= tl; tz /= tl;
        float bx = dy * tz - dz * ty, by = dz * tx - dx * tz, bz = dx * ty - dy * tx;

        final float[] ca = {1.0f, -0.5f, -0.5f};
        final float[] sa = {0.0f, 0.8660254f, -0.8660254f};
        for (int k = 0; k < 3; k++) {
            int kn = (k + 1) % 3;
            float ox0 = (tx * ca[k] + bx * sa[k]), oy0 = (ty * ca[k] + by * sa[k]), oz0 = (tz * ca[k] + bz * sa[k]);
            float ox1 = (tx * ca[kn] + bx * sa[kn]), oy1 = (ty * ca[kn] + by * sa[kn]), oz1 = (tz * ca[kn] + bz * sa[kn]);
            float nx = ox0 + ox1, ny = oy0 + oy1, nz = oz0 + oz1;
            emitTriangle(
                    x0 + ox0 * r0, y0 + oy0 * r0, z0 + oz0 * r0, 0, 0,
                    x0 + ox1 * r0, y0 + oy1 * r0, z0 + oz1 * r0, 1, 0,
                    x1 + ox1 * r1, y1 + oy1 * r1, z1 + oz1 * r1, 1, 1,
                    nx, ny, nz, matId, tintRgba);
            emitTriangle(
                    x0 + ox0 * r0, y0 + oy0 * r0, z0 + oz0 * r0, 0, 0,
                    x1 + ox1 * r1, y1 + oy1 * r1, z1 + oz1 * r1, 1, 1,
                    x1 + ox0 * r1, y1 + oy0 * r1, z1 + oz0 * r1, 0, 1,
                    nx, ny, nz, matId, tintRgba);
        }
    }

    /**
     * 直接调用 MC 26.3 官方 FirstPersonHandsAndItemsRenderer.submitHandsWithItems：
     * 100% 原版一致地渲染空手右臂、副手、剑/镐/方块、弓拉弦蓄力震动、弩双手上弦/瞄准、三叉戟蓄力、盾牌格挡、
     * 吃喝动作、刷子、地图、切栏高度过渡与挥臂弧线，零手写假动画！
     */
    int captureVanillaFirstPersonHands(int dynamicModelId) {
        try {
            var gameState = mc.gameRenderer.gameRenderState();
            if (gameState == null || gameState.levelRenderState == null) return 0;
            var playerState = gameState.levelRenderState.playerRenderState;
            var camRenderState = gameState.levelRenderState.cameraRenderState;
            if (playerState == null || !playerState.hasPlayer || playerState.firstPersonHandsAndItems == null) {
                return 0;
            }
            if ((gameState.guiRenderState != null && gameState.guiRenderState.isHudHidden)
                    || (mc.gameMode != null && mc.gameMode.getPlayerMode() == net.minecraft.world.level.GameType.SPECTATOR)) {
                return 0;
            }

            float partial = (camRenderState != null)
                    ? camRenderState.cameraEntityPartialTicks
                    : mc.getDeltaTracker().getGameTimeDeltaPartialTick(true);

            TRI_BUF.clear();
            triCount = 0;
            poseStack.pushPose();
            poseStack.setIdentity();

            // 严格复刻原版 GameRenderer.bobView（使用 backwardsInterpolatedWalkDistance 与 bob，彻底消除此前 walkAnimation*PI 的 16Hz 高频异常抖动！）
            if (Boolean.TRUE.equals(mc.options.bobView().get())
                    && camRenderState != null
                    && camRenderState.entityRenderState != null
                    && camRenderState.entityRenderState.isPlayer) {
                float wd = camRenderState.entityRenderState.backwardsInterpolatedWalkDistance;
                float bob = camRenderState.entityRenderState.bob;
                if (bob > 1e-4f) {
                    poseStack.translate(
                            (float) Math.sin(wd * Math.PI) * bob * 0.5f,
                            -Math.abs((float) Math.cos(wd * Math.PI) * bob),
                            0.0f);
                }
            }

            mc.gameRenderer.firstPersonHandsAndItemsRenderer.submitHandsWithItems(
                    partial, poseStack, collector, playerState, playerState.firstPersonHandsAndItems);
            poseStack.popPose();

            if (triCount <= 0) return 0;
            TRI_BUF.flip();
            int rc = PresentBridge.nativeSceneRegisterBlockCustomMesh(dynamicModelId, 0, triCount, TRI_BUF);
            return (rc == PresentBridge.PT_OK) ? dynamicModelId : 0;
        } catch (Throwable t) {
            if (LOGGED_ENTITY_TYPES.add("fpHandsErr")) {
                System.out.println("[EntitySkeletonCapture][FP_HANDS_ERR] ex=" + t);
                t.printStackTrace(System.out);
            }
            return 0;
        }
    }

    /**
     * 捕获全场景动态特效网格（统一打包至单个动态模型槽，零额外 BLAS 开销）：
     * 1. 原版 ParticleEngine 全部真实贴图朝向相机广告牌粒子（破坏方块碎屑子 UV、火焰/灵魂火/熔岩火星、水花、烟雾、爱心等，彻底消灭白色小方块！）；
     * 2. 原版 10 阶段 3D 方块破坏裂纹贴图（destroy_stage_0..9.png）；
     * 3. 准星瞄准方块的 3D 线框高亮轮廓（让放置与挖掘方块手感清晰自然）。
     */
    int captureWorldFxMesh(ClientLevel level, Camera cam, float partial, int dynamicModelId) {
        if (level == null || cam == null) return 0;
        try {
            TRI_BUF.clear();
            triCount = 0;

            Vec3 camPos = cam.position();
            Vector3fc leftV = cam.leftVector();
            Vector3fc upV = cam.upVector();
            Vector3fc fwdV = cam.forwardVector();
            float rx = -leftV.x(), ry = -leftV.y(), rz = -leftV.z();
            float ux = upV.x(),    uy = upV.y(),    uz = upV.z();
            float nx = -fwdV.x(),  ny = -fwdV.y(),  nz = -fwdV.z();

            // 1. 真实贴图广告牌粒子（最多 160 个，保留原版 4x4 方块碎屑子纹理、颜色与火焰自发光！）
            if (mc.particleEngine != null) {
                var pMap = ((ParticleEngineAccessor) mc.particleEngine).pathtracer$particles();
                int pCount = 0;
                for (ParticleGroup<?> group : pMap.values()) {
                    if (pCount >= 160 || triCount + 2 > MAX_TRIS_PER_ENTITY) break;
                    var queue = ((ParticleGroupAccessor) group).pathtracer$groupParticles();
                    for (Particle pt : queue) {
                        if (pCount >= 160 || triCount + 2 > MAX_TRIS_PER_ENTITY) break;
                        if (!(pt instanceof SingleQuadParticle sqp)) continue;
                        ParticleAccessor pa = (ParticleAccessor) pt;
                        if (pa.pathtracer$removed()) continue;

                        double px = pa.pathtracer$xo() + (pa.pathtracer$x() - pa.pathtracer$xo()) * partial;
                        double py = pa.pathtracer$yo() + (pa.pathtracer$y() - pa.pathtracer$yo()) * partial;
                        double pz = pa.pathtracer$zo() + (pa.pathtracer$z() - pa.pathtracer$zo()) * partial;
                        double d2 = (px - camPos.x) * (px - camPos.x)
                                  + (py - camPos.y) * (py - camPos.y)
                                  + (pz - camPos.z) * (pz - camPos.z);
                        if (d2 > 44.0 * 44.0 || d2 < 0.04) continue;

                        SingleQuadParticleAccessor acc = (SingleQuadParticleAccessor) sqp;
                        TextureAtlasSprite sp = acc.pathtracer$sprite();
                        if (sp == null) continue;
                        int texId = WorldSceneExtractor.resolveOrUploadSpritePublic(sp);
                        if (texId <= 0) continue;

                        float sz = Math.max(0.025f, Math.min(0.45f, sqp.getQuadSize(partial)));
                        String pName = pt.getClass().getSimpleName();
                        boolean glowing = pName.contains("Flame") || pName.contains("Lava")
                                || pName.contains("Soul") || pName.contains("Portal")
                                || pName.contains("EndRod") || pName.contains("Glow")
                                || pName.contains("Enchant") || pName.contains("Firework");

                        String mk = "ptcl:" + texId + ":" + (glowing ? 1 : 0);
                        Integer matId = ENTITY_MAT_CACHE.get(mk);
                        if (matId == null) {
                            float em = glowing ? 10.0f : 0.0f;
                            matId = WorldSceneExtractor.registerCapturedEntityMaterial(
                                    1, texId, 1.0f, 1.0f, 1.0f, 0.85f, 0.0f, em, em * 0.85f, em * 0.65f, 1.5f);
                            ENTITY_MAT_CACHE.put(mk, matId);
                        }

                        // 计算粒子在子精灵内的归一化局部 UV（支持破坏方块 TerrainParticle 的 4x4 随机碎屑子区域！）
                        float su0 = sp.getU0(), su1 = sp.getU1();
                        float sv0 = sp.getV0(), sv1 = sp.getV1();
                        float du = Math.max(Math.abs(su1 - su0), 1e-6f);
                        float dv = Math.max(Math.abs(sv1 - sv0), 1e-6f);
                        float u0 = Math.max(0.0f, Math.min(1.0f, (acc.pathtracer$u0() - su0) / du));
                        float u1 = Math.max(0.0f, Math.min(1.0f, (acc.pathtracer$u1() - su0) / du));
                        float v0 = Math.max(0.0f, Math.min(1.0f, (acc.pathtracer$v0() - sv0) / dv));
                        float v1 = Math.max(0.0f, Math.min(1.0f, (acc.pathtracer$v1() - sv0) / dv));

                        int cr = Math.max(0, Math.min(255, Math.round(acc.pathtracer$rCol() * 255.0f)));
                        int cg = Math.max(0, Math.min(255, Math.round(acc.pathtracer$gCol() * 255.0f)));
                        int cb = Math.max(0, Math.min(255, Math.round(acc.pathtracer$bCol() * 255.0f)));
                        int tintRgba = 0xFF000000 | (cb << 16) | (cg << 8) | cr;

                        float cx = (float) px, cy = (float) py, cz = (float) pz;
                        float dxR = rx * sz, dyR = ry * sz, dzR = rz * sz;
                        float dxU = ux * sz, dyU = uy * sz, dzU = uz * sz;

                        float x0 = cx - dxR - dxU, y0 = cy - dyR - dyU, z0 = cz - dzR - dzU;
                        float x1 = cx + dxR - dxU, y1 = cy + dyR - dyU, z1 = cz + dzR - dzU;
                        float x2 = cx + dxR + dxU, y2 = cy + dyR + dyU, z2 = cz + dzR + dzU;
                        float x3 = cx - dxR + dxU, y3 = cy - dyR + dyU, z3 = cz - dzR + dzU;

                        emitTriangle(x0, y0, z0, u0, v1, x1, y1, z1, u1, v1, x2, y2, z2, u1, v0, nx, ny, nz, matId, tintRgba);
                        emitTriangle(x0, y0, z0, u0, v1, x2, y2, z2, u1, v0, x3, y3, z3, u0, v0, nx, ny, nz, matId, tintRgba);
                        pCount++;
                    }
                }
            }

            // 2. 原版 10 阶段 3D 方块挖掘破坏裂纹（destroy_stage_0..9.png，实时贴合正在挖掘的方块六面！）
            var destrMap = level.destructionProgress();
            if (destrMap != null && !destrMap.isEmpty()) {
                for (var set : destrMap.values()) {
                    if (set == null || set.isEmpty() || triCount + 12 > MAX_TRIS_PER_ENTITY) break;
                    BlockDestructionProgress prog = set.last();
                    int stage = Math.max(0, Math.min(9, prog.getProgress()));
                    BlockPos bp = prog.getPos();
                    int crackMat = resolveDestroyStageMaterial(stage);
                    if (crackMat > 0) {
                        BlockState bs = level.getBlockState(bp);
                        AABB box = bs.isAir() ? new AABB(0, 0, 0, 1, 1, 1)
                                : (bs.getShape(level, bp).isEmpty() ? new AABB(0, 0, 0, 1, 1, 1) : bs.getShape(level, bp).bounds());
                        float eps = 0.004f;
                        emitTexturedBox(
                                (float) (bp.getX() + box.minX - eps), (float) (bp.getY() + box.minY - eps), (float) (bp.getZ() + box.minZ - eps),
                                (float) (bp.getX() + box.maxX + eps), (float) (bp.getY() + box.maxY + eps), (float) (bp.getZ() + box.maxZ + eps),
                                crackMat, 0xFF282828);
                    }
                }
            }

            // 3. 准星瞄准方块的 3D 细线框轮廓（让放置/破坏方块有清晰精准的目标落点反馈！）
            if (mc.hitResult instanceof BlockHitResult bhr && bhr.getType() == HitResult.Type.BLOCK
                    && triCount + 144 <= MAX_TRIS_PER_ENTITY) {
                BlockPos bp = bhr.getBlockPos();
                BlockState bs = level.getBlockState(bp);
                if (!bs.isAir()) {
                    VoxelShape shape = bs.getShape(level, bp);
                    AABB box = shape.isEmpty() ? new AABB(0, 0, 0, 1, 1, 1) : shape.bounds();
                    Integer lineMat = ENTITY_MAT_CACHE.get("special:outline");
                    if (lineMat == null) {
                        lineMat = WorldSceneExtractor.registerCapturedEntityMaterial(
                                0, 0, 0.04f, 0.04f, 0.04f, 0.95f, 0.0f, 0, 0, 0, 1.5f);
                        ENTITY_MAT_CACHE.put("special:outline", lineMat);
                    }
                    float e = 0.004f;
                    float x0 = (float) (bp.getX() + box.minX - e), y0 = (float) (bp.getY() + box.minY - e), z0 = (float) (bp.getZ() + box.minZ - e);
                    float x1 = (float) (bp.getX() + box.maxX + e), y1 = (float) (bp.getY() + box.maxY + e), z1 = (float) (bp.getZ() + box.maxZ + e);
                    float t = 0.006f;
                    // 12 条细棱边
                    emitTexturedBox(x0, y0, z0, x1, y0 + t, z0 + t, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y0, z1 - t, x1, y0 + t, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y1 - t, z0, x1, y1, z0 + t, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y1 - t, z1 - t, x1, y1, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y0, z0, x0 + t, y1, z0 + t, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x1 - t, y0, z0, x1, y1, z0 + t, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y0, z1 - t, x0 + t, y1, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x1 - t, y0, z1 - t, x1, y1, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y0, z0, x0 + t, y0 + t, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x1 - t, y0, z0, x1, y0 + t, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x0, y1 - t, z0, x0 + t, y1, z1, lineMat, 0xFFFFFFFF);
                    emitTexturedBox(x1 - t, y1 - t, z0, x1, y1, z1, lineMat, 0xFFFFFFFF);
                }
            }

            if (triCount <= 0) return 0;
            TRI_BUF.flip();
            int rc = PresentBridge.nativeSceneRegisterBlockCustomMesh(dynamicModelId, 0, triCount, TRI_BUF);
            return (rc == PresentBridge.PT_OK) ? dynamicModelId : 0;
        } catch (Throwable ignored) {
            return 0;
        }
    }

    private int resolveDestroyStageMaterial(int stage) {
        String mk = "destroy:" + stage;
        Integer cached = ENTITY_MAT_CACHE.get(mk);
        if (cached != null) return cached;
        Identifier id = Identifier.withDefaultNamespace("textures/block/destroy_stage_" + stage + ".png");
        int texId = uploadIdentifierTexture(id);
        if (texId <= 0) return 0;
        int matId = WorldSceneExtractor.registerCapturedEntityMaterial(
                1, texId, 0.15f, 0.15f, 0.15f, 0.90f, 0.0f, 0, 0, 0, 1.5f);
        ENTITY_MAT_CACHE.put(mk, matId);
        return matId;
    }

    private void emitTexturedBox(float x0, float y0, float z0, float x1, float y1, float z1, int matId, int tintRgba) {
        if (triCount + 12 > MAX_TRIS_PER_ENTITY) return;
        final float[][][] faces = {
            {{x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, { 1, 0, 0}},
            {{x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1, 0, 0}},
            {{x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, { 0, 1, 0}},
            {{x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, { 0,-1, 0}},
            {{x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, { 0, 0, 1}},
            {{x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, { 0, 0,-1}},
        };
        for (float[][] f : faces) {
            float nx = f[4][0], ny = f[4][1], nz = f[4][2];
            emitTriangle(f[0][0], f[0][1], f[0][2], 0, 1, f[1][0], f[1][1], f[1][2], 1, 1, f[2][0], f[2][1], f[2][2], 1, 0, nx, ny, nz, matId, tintRgba);
            emitTriangle(f[0][0], f[0][1], f[0][2], 0, 1, f[2][0], f[2][1], f[2][2], 1, 0, f[3][0], f[3][1], f[3][2], 0, 0, nx, ny, nz, matId, tintRgba);
        }
    }

    /** 从 MC 26.3 RenderType 中零反射开销提取主采样器（Sampler0）对应的 Identifier 纹理路径。 */
    private static Identifier extractPrimaryTexture(RenderType renderType) {
        if (renderType == null) return null;
        try {
            RenderSetup setup = ((RenderTypeAccessor) renderType).pathtracer$state();
            if (setup == null) return null;
            Map<String, ?> texMap = ((RenderSetupAccessor) (Object) setup).pathtracer$textures();
            if (texMap == null || texMap.isEmpty()) return null;
            Object binding = texMap.get("Sampler0");
            if (binding == null) {
                binding = texMap.values().iterator().next();
            }
            if (binding instanceof TextureBindingAccessor tba) {
                return tba.pathtracer$location();
            }
            return null;
        } catch (Throwable t) {
            if (LOGGED_ENTITY_TYPES.add("texErr:" + renderType)) {
                System.out.println("[EntitySkeletonCapture][TEX_ERR] rt=" + renderType + " ex=" + t);
            }
            return null;
        }
    }

    /** 解析/上传实体贴图并返回对应 Native materialId（支持外层皮肤透明镂空、发光眼睛、金属盔甲与无纹理高能雷电！）。 */
    private int resolveMaterialForRenderType(RenderType renderType, UvMapping uvMapping) {
        String rtName = (renderType != null) ? renderType.toString().toLowerCase() : "";
        // 原版 LightningBoltRenderer 使用无纹理顶点色 RenderTypes.lightning()，赋予强蓝白电光自发光材质！
        if (rtName.contains("lightning")) {
            Integer cached = ENTITY_MAT_CACHE.get("special:lightning");
            if (cached != null) return cached;
            int matId = WorldSceneExtractor.registerCapturedEntityMaterial(
                    0, 0, 0.85f, 0.94f, 1.0f, 0.15f, 0.0f, 32.0f, 40.0f, 68.0f, 1.5f);
            ENTITY_MAT_CACHE.put("special:lightning", matId);
            return matId;
        }

        boolean isSprite = (uvMapping instanceof TextureAtlasSprite);
        int texId = 0;
        boolean hasTransparentPixels = false;
        String texKey;

        if (isSprite) {
            TextureAtlasSprite sprite = (TextureAtlasSprite) uvMapping;
            SpriteContents contents = sprite.contents();
            texKey = "spr:" + contents.name();
            texId = uploadSpriteToEntityAtlas(sprite);
            hasTransparentPixels = spriteHasTransparency(contents);
        } else {
            Identifier id = extractPrimaryTexture(renderType);
            if (id == null) return 0;
            texKey = "id:" + id;
            texId = uploadIdentifierTexture(id);
            hasTransparentPixels = Boolean.TRUE.equals(TEX_HAS_ALPHA_CACHE.get(id));
        }

        if (texId <= 0) return 0;

        boolean isEyes = rtName.contains("eyes") || texKey.contains("eyes");
        boolean isArmor = texKey.contains("armor") || texKey.contains("equipment");
        boolean isSlimeOuter = (renderType != null && renderType.hasBlending()) && texKey.contains("slime");
        boolean isTranslucent = (renderType != null && renderType.hasBlending())
                && (isSlimeOuter || texKey.contains("glass") || texKey.contains("beacon"));
        boolean isCutout = !isTranslucent && (hasTransparentPixels
                || rtName.contains("cutout")
                || rtName.contains("translucent")
                || rtName.contains("armor")
                || rtName.contains("eyes"));

        int alphaMode = isTranslucent ? 2 : (isCutout ? 1 : 0);
        int matFlags = isSlimeOuter ? 256 : 0;  // bit8 (256) = 半透明果冻凝胶（史莱姆外层：柔折射+晶莹翠绿凝胶光泽+清晰透出内芯双眼与嘴巴！）
        String matKey = texKey + "|a=" + alphaMode + "|e=" + (isEyes ? 1 : 0) + "|m=" + (isArmor ? 1 : 0) + "|f=" + matFlags;
        Integer cached = ENTITY_MAT_CACHE.get(matKey);
        if (cached != null) return cached;

        float rough = isArmor ? 0.30f : (isSlimeOuter ? 0.08f : (isTranslucent ? 0.10f : 0.78f));
        float metal = isArmor ? 0.72f : 0.0f;
        float em = isEyes ? 5.5f : 0.0f;
        float ior = isSlimeOuter ? 1.12f : (isTranslucent ? 1.45f : 1.5f);
        int matId = WorldSceneExtractor.registerCapturedEntityMaterialWithFlags(
                alphaMode, matFlags, texId, 1.0f, 1.0f, 1.0f, rough, metal, em, em, em,
                isSlimeOuter ? 0.75f : 0.0f, isSlimeOuter ? 0.14f : 0.0f, isSlimeOuter ? 0.72f : 0.0f, ior);
        ENTITY_MAT_CACHE.put(matKey, matId);
        return matId;
    }

    private static boolean spriteHasTransparency(SpriteContents contents) {
        try {
            NativeImage img = ((SpriteContentsAccessor) contents).pathtracer$originalImage();
            if (img == null) return false;
            int w = Math.min(contents.width(), img.getWidth());
            int h = Math.min(contents.height(), img.getHeight());
            int stepX = Math.max(1, w / 16);
            int stepY = Math.max(1, h / 16);
            for (int y = 0; y < h; y += stepY) {
                for (int x = 0; x < w; x += stepX) {
                    int a = (img.getPixel(x, y) >>> 24) & 0xFF;
                    if (a < 128) return true;
                }
            }
        } catch (Throwable ignored) {
        }
        return false;
    }

    private int uploadSpriteToEntityAtlas(TextureAtlasSprite sprite) {
        SpriteContents contents = sprite.contents();
        if (contents.width() <= 16 && contents.height() <= 16) {
            return WorldSceneExtractor.resolveOrUploadSpritePublic(sprite);
        }
        try {
            NativeImage img = ((SpriteContentsAccessor) contents).pathtracer$originalImage();
            if (img == null) return 0;
            return WorldSceneExtractor.uploadSkinNativeImage(
                    "spr64:" + contents.name(), img, contents.width(), contents.height());
        } catch (Throwable ignored) {
            return 0;
        }
    }

    /** 优先从 ResourceManager 加载皮肤；对动态下载的玩家皮肤自动回退读取 TextureManager 中的 DynamicTexture。 */
    private int uploadIdentifierTexture(Identifier id) {
        String cacheKey = "skin64:" + id;
        Integer existing = WorldSceneExtractor.findCachedTexture(cacheKey);
        if (existing != null) return existing;

        // 1. 先检查资源包（涵盖全部生物、默认 Steve/Alex、盔甲、箱子、马铠等）
        try {
            Optional<Resource> res = mc.getResourceManager().getResource(id);
            if (res.isPresent()) {
                try (InputStream is = res.get().open(); NativeImage img = NativeImage.read(is)) {
                    TEX_HAS_ALPHA_CACHE.put(id, imageHasTransparency(img, img.getWidth(), img.getHeight()));
                    return WorldSceneExtractor.uploadSkinNativeImage(cacheKey, img, img.getWidth(), img.getHeight());
                }
            }
        } catch (Throwable ignored) {
        }

        // 2. 对联机/自定义玩家皮肤等运行时动态贴图，直接读取 DynamicTexture 像素
        try {
            AbstractTexture tex = mc.getTextureManager().getTexture(id);
            if (tex instanceof DynamicTexture dyn) {
                NativeImage img = dyn.getPixels();
                if (img != null && img.getWidth() > 0 && img.getHeight() > 0) {
                    TEX_HAS_ALPHA_CACHE.put(id, imageHasTransparency(img, img.getWidth(), img.getHeight()));
                    return WorldSceneExtractor.uploadSkinNativeImage(cacheKey, img, img.getWidth(), img.getHeight());
                }
            }
        } catch (Throwable ignored) {
        }

        // 3. 回退默认玩家皮肤（避免自定义皮肤未下载完毕时隐形）
        if (id.getPath().contains("skin") || id.getPath().contains("player")) {
            Identifier steve = Identifier.withDefaultNamespace("textures/entity/player/wide/steve.png");
            if (!steve.equals(id)) {
                return uploadIdentifierTexture(steve);
            }
        }
        return 0;
    }

    private static boolean imageHasTransparency(NativeImage img, int w, int h) {
        int stepX = Math.max(1, w / 32);
        int stepY = Math.max(1, h / 32);
        for (int y = 0; y < h; y += stepY) {
            for (int x = 0; x < w; x += stepX) {
                int a = (img.getPixel(x, y) >>> 24) & 0xFF;
                if (a < 128) return true;
            }
        }
        return false;
    }

    private static boolean shouldSkipRenderType(RenderType rt) {
        if (rt == null) return true;
        if (rt.isOutline()) return true;
        String n = rt.toString().toLowerCase();
        // 仅检查 RenderType 名称前缀（不含 state 中的 "textures=" 路径），且保留 entity_solid_glint 等附魔实体模型！
        int br = n.indexOf('[');
        if (br > 0) n = n.substring(0, br);
        boolean isPureGlintOverlay = n.equals("glint") || n.equals("glint_translucent")
                || n.equals("entity_glint") || n.equals("armor_entity_glint")
                || n.contains("glint_direct");
        return n.contains("shadow") || n.contains("crumbling") || isPureGlintOverlay
                || n.contains("lines") || n.contains("debug") || n.contains("text");
    }

    private void emitTriangle(
            float x0, float y0, float z0, float u0, float v0,
            float x1, float y1, float z1, float u1, float v1,
            float x2, float y2, float z2, float u2, float v2,
            float nx, float ny, float nz,
            int materialId, int tintRgba) {
        if (triCount >= MAX_TRIS_PER_ENTITY) return;
        // 计算几何法线并剔除退化零面积三角形
        float e1x = x1 - x0, e1y = y1 - y0, e1z = z1 - z0;
        float e2x = x2 - x0, e2y = y2 - y0, e2z = z2 - z0;
        float cx = e1y * e2z - e1z * e2y;
        float cy = e1z * e2x - e1x * e2z;
        float cz = e1x * e2y - e1y * e2x;
        float area2 = cx * cx + cy * cy + cz * cz;
        if (area2 < 1e-10f) return;

        float nLen2 = nx * nx + ny * ny + nz * nz;
        if (nLen2 < 1e-6f) {
            float invA = (float) (1.0 / Math.sqrt(area2));
            nx = cx * invA;
            ny = cy * invA;
            nz = cz * invA;
        } else {
            float invN = (float) (1.0 / Math.sqrt(nLen2));
            nx *= invN;
            ny *= invN;
            nz *= invN;
        }

        TRI_BUF.putFloat(x0).putFloat(y0).putFloat(z0);
        TRI_BUF.putFloat(x1).putFloat(y1).putFloat(z1);
        TRI_BUF.putFloat(x2).putFloat(y2).putFloat(z2);
        TRI_BUF.putFloat(nx).putFloat(ny).putFloat(nz);
        TRI_BUF.putFloat(u0).putFloat(v0);
        TRI_BUF.putFloat(u1).putFloat(v1);
        TRI_BUF.putFloat(u2).putFloat(v2);
        TRI_BUF.putInt(materialId);
        TRI_BUF.putInt(tintRgba);
        triCount++;
    }

    /** 将 4 顶点四边形流（ModelPart / CustomGeometryRenderer 输出）无分配转换为 2 个光追三角形。 */
    private final class QuadCaptureConsumer implements VertexConsumer {
        private final float[] px = new float[4];
        private final float[] py = new float[4];
        private final float[] pz = new float[4];
        private final float[] pu = new float[4];
        private final float[] pv = new float[4];
        private final float[] pnx = new float[4];
        private final float[] pny = new float[4];
        private final float[] pnz = new float[4];
        private final int[] pTint = new int[4];

        private int vertIdx = -1;
        private int activeMaterialId = 0;
        private boolean hurtOverlay = false;

        void begin(int materialId, int overlay) {
            this.vertIdx = -1;
            this.activeMaterialId = materialId;
            // MC OverlayTexture: v < 8 表示受伤红闪
            int ovV = (overlay >>> 16) & 0xFFFF;
            this.hurtOverlay = (ovV < 8);
        }

        void flush() {
            if (vertIdx == 3) {
                emitQuad();
            }
            vertIdx = -1;
        }

        private void emitQuad() {
            if (activeMaterialId <= 0) return;
            float nx = pnx[0] + pnx[1] + pnx[2] + pnx[3];
            float ny = pny[0] + pny[1] + pny[2] + pny[3];
            float nz = pnz[0] + pnz[1] + pnz[2] + pnz[3];
            int tint = pTint[0];
            emitTriangle(
                    px[0], py[0], pz[0], pu[0], pv[0],
                    px[1], py[1], pz[1], pu[1], pv[1],
                    px[2], py[2], pz[2], pu[2], pv[2],
                    nx, ny, nz, activeMaterialId, tint);
            emitTriangle(
                    px[0], py[0], pz[0], pu[0], pv[0],
                    px[2], py[2], pz[2], pu[2], pv[2],
                    px[3], py[3], pz[3], pu[3], pv[3],
                    nx, ny, nz, activeMaterialId, tint);
        }

        @Override
        public VertexConsumer addVertex(float x, float y, float z) {
            if (vertIdx == 3) {
                emitQuad();
                vertIdx = 0;
            } else {
                vertIdx++;
            }
            px[vertIdx] = x;
            py[vertIdx] = y;
            pz[vertIdx] = z;
            pu[vertIdx] = 0.0f;
            pv[vertIdx] = 0.0f;
            pnx[vertIdx] = 0.0f;
            pny[vertIdx] = 0.0f;
            pnz[vertIdx] = 0.0f;
            pTint[vertIdx] = hurtOverlay ? 0xFF4040FF : 0xFFFFFFFF;
            return this;
        }

        @Override
        public VertexConsumer setColor(int r, int g, int b, int a) {
            if (vertIdx >= 0 && vertIdx < 4) {
                if (hurtOverlay) {
                    r = Math.min(255, (r + 255) / 2);
                    g = g / 2;
                    b = b / 2;
                }
                pTint[vertIdx] = ((a & 0xFF) << 24) | ((b & 0xFF) << 16) | ((g & 0xFF) << 8) | (r & 0xFF);
            }
            return this;
        }

        @Override
        public VertexConsumer setColor(int argb) {
            int a = (argb >>> 24) & 0xFF;
            int r = (argb >>> 16) & 0xFF;
            int g = (argb >>> 8) & 0xFF;
            int b = argb & 0xFF;
            return setColor(r, g, b, a);
        }

        @Override
        public VertexConsumer setUv(float u, float v) {
            if (vertIdx >= 0 && vertIdx < 4) {
                pu[vertIdx] = u;
                pv[vertIdx] = v;
            }
            return this;
        }

        @Override public VertexConsumer setUv1(int u, int v) { return this; }
        @Override public VertexConsumer setUv2(int u, int v) { return this; }
        @Override public VertexConsumer setUv3(float u, float v) { return this; }

        @Override
        public VertexConsumer setNormal(float nx, float ny, float nz) {
            if (vertIdx >= 0 && vertIdx < 4) {
                pnx[vertIdx] = nx;
                pny[vertIdx] = ny;
                pnz[vertIdx] = nz;
            }
            return this;
        }

        @Override public VertexConsumer setLineWidth(float w) { return this; }
    }

    /** 实现 MC 26.3 SubmitNodeCollector，零 OpenGL/Vulkan 副作用直接截获所有实体骨骼、物品与方块模型几何。 */
    private final class CollectorImpl implements SubmitNodeCollector {
        private final Vector3f tmpP0 = new Vector3f();
        private final Vector3f tmpP1 = new Vector3f();
        private final Vector3f tmpP2 = new Vector3f();
        private final Vector3f tmpP3 = new Vector3f();
        private final Vector3f tmpN  = new Vector3f();

        @Override
        public OrderedSubmitNodeCollector order(int order) {
            return this;
        }

        @Override
        public <S> void submitModel(Model<? super S> model, S renderState, PoseStack ps, RenderType renderType,
                                    int light, int overlay, int tintColor, UvMapping uvMapping, int outlineColor) {
            if (model == null || shouldSkipRenderType(renderType) || triCount >= MAX_TRIS_PER_ENTITY) return;
            int matId = resolveMaterialForRenderType(renderType, uvMapping);
            if (matId <= 0) return;

            try {
                model.setupAnim(renderState);
                quadConsumer.begin(matId, overlay);
                model.renderToBuffer(ps, quadConsumer, light, overlay, tintColor);
                quadConsumer.flush();
            } catch (Throwable t) {
                quadConsumer.flush();
                if (LOGGED_ENTITY_TYPES.add("modelErr:" + model.getClass().getSimpleName())) {
                    System.out.println("[EntitySkeletonCapture][MODEL_ERR] " + model.getClass().getSimpleName() + " ex=" + t);
                }
            }
        }

        @Override
        public void submitCustomGeometry(PoseStack ps, RenderType renderType, CustomGeometryRenderer renderer) {
            if (renderer == null || shouldSkipRenderType(renderType) || triCount >= MAX_TRIS_PER_ENTITY) return;
            int matId = resolveMaterialForRenderType(renderType, null);
            if (matId <= 0) return;
            try {
                quadConsumer.begin(matId, 0x000A0000);
                renderer.render(ps.last(), quadConsumer);
                quadConsumer.flush();
            } catch (Throwable ignored) {
                quadConsumer.flush();
            }
        }

        @Override
        public void submitItem(PoseStack ps, ItemDisplayContext ctx, int light, int overlay, int outlineColor,
                               int[] tintLayers, ItemQuads quads, ItemStackRenderState.FoilType foilType) {
            if (quads == null || quads.isEmpty() || triCount >= MAX_TRIS_PER_ENTITY) return;
            emitBakedQuads(ps, quads.all(), tintLayers);
        }

        @Override
        public void submitBlockModel(PoseStack ps, RenderType renderType, List<BlockStateModelPart> parts,
                                     int[] tintLayers, int light, int overlay, int outlineColor) {
            if (parts == null || parts.isEmpty() || triCount >= MAX_TRIS_PER_ENTITY) return;
            for (BlockStateModelPart part : parts) {
                for (Direction d : Direction.values()) {
                    emitBakedQuads(ps, part.getQuads(d), tintLayers);
                }
                emitBakedQuads(ps, part.getQuads(null), tintLayers);
            }
        }

        private void emitBakedQuads(PoseStack ps, List<BakedQuad> quads, int[] tintLayers) {
            if (quads == null || quads.isEmpty()) return;
            Matrix4f mat = ps.last().pose();
            for (BakedQuad q : quads) {
                if (triCount + 2 > MAX_TRIS_PER_ENTITY) return;
                TextureAtlasSprite sp = q.materialInfo().sprite();
                int texId = WorldSceneExtractor.resolveOrUploadSpritePublic(sp);
                if (texId <= 0) continue;

                int tintRgb = 0xFFFFFF;
                int ti = q.materialInfo().tintIndex();
                if (ti >= 0 && tintLayers != null && ti < tintLayers.length) {
                    tintRgb = tintLayers[ti] & 0xFFFFFF;
                }
                int tintRgba = 0xFF000000
                        | ((tintRgb & 0xFF) << 16)
                        | (tintRgb & 0xFF00)
                        | ((tintRgb >>> 16) & 0xFF);

                String mk = "itemSpr:" + texId;
                Integer matId = ENTITY_MAT_CACHE.get(mk);
                if (matId == null) {
                    matId = WorldSceneExtractor.registerCapturedEntityMaterial(
                            1, texId, 1.0f, 1.0f, 1.0f, 0.55f, 0.0f, 0, 0, 0, 1.5f);
                    ENTITY_MAT_CACHE.put(mk, matId);
                }

                Vector3fc v0 = q.position0();
                Vector3fc v1 = q.position1();
                Vector3fc v2 = q.position2();
                Vector3fc v3 = q.position3();
                mat.transformPosition(v0.x(), v0.y(), v0.z(), tmpP0);
                mat.transformPosition(v1.x(), v1.y(), v1.z(), tmpP1);
                mat.transformPosition(v2.x(), v2.y(), v2.z(), tmpP2);
                mat.transformPosition(v3.x(), v3.y(), v3.z(), tmpP3);

                Direction dir = q.direction();
                ps.last().transformNormal(dir.getStepX(), dir.getStepY(), dir.getStepZ(), tmpN);
                if (tmpN.lengthSquared() > 1e-6f) tmpN.normalize();
                // 对草方块侧面草缘等带 tintIndex 的叠加层沿法线微移 0.0015 格，杜绝光追共面 Z-fighting
                if (ti >= 0) {
                    float eps = 0.0015f;
                    tmpP0.fma(eps, tmpN);
                    tmpP1.fma(eps, tmpN);
                    tmpP2.fma(eps, tmpN);
                    tmpP3.fma(eps, tmpN);
                }

                float su0 = sp.getU0(), su1 = sp.getU1();
                float sv0 = sp.getV0(), sv1 = sp.getV1();
                float du = Math.max(Math.abs(su1 - su0), 1e-6f);
                float dv = Math.max(Math.abs(sv1 - sv0), 1e-6f);
                float u0 = clamp01((UVPair.unpackU(q.packedUV0()) - su0) / du);
                float lv0 = clamp01((UVPair.unpackV(q.packedUV0()) - sv0) / dv);
                float u1 = clamp01((UVPair.unpackU(q.packedUV1()) - su0) / du);
                float lv1 = clamp01((UVPair.unpackV(q.packedUV1()) - sv0) / dv);
                float u2 = clamp01((UVPair.unpackU(q.packedUV2()) - su0) / du);
                float lv2 = clamp01((UVPair.unpackV(q.packedUV2()) - sv0) / dv);
                float u3 = clamp01((UVPair.unpackU(q.packedUV3()) - su0) / du);
                float lv3 = clamp01((UVPair.unpackV(q.packedUV3()) - sv0) / dv);

                emitTriangle(
                        tmpP0.x, tmpP0.y, tmpP0.z, u0, lv0,
                        tmpP1.x, tmpP1.y, tmpP1.z, u1, lv1,
                        tmpP2.x, tmpP2.y, tmpP2.z, u2, lv2,
                        tmpN.x, tmpN.y, tmpN.z, matId, tintRgba);
                emitTriangle(
                        tmpP0.x, tmpP0.y, tmpP0.z, u0, lv0,
                        tmpP2.x, tmpP2.y, tmpP2.z, u2, lv2,
                        tmpP3.x, tmpP3.y, tmpP3.z, u3, lv3,
                        tmpN.x, tmpN.y, tmpN.z, matId, tintRgba);
            }
        }

        private static float clamp01(float v) {
            return Math.max(0.0f, Math.min(1.0f, v));
        }

        // 跳过原版伪阴影贴片、名牌文字、轮廓线等（阴影由硬件路径追踪真实生成）
        @Override public void submitShadow(PoseStack ps, float r, List<EntityRenderState.ShadowPiece> pieces) {}
        @Override public void submitNameTag(PoseStack ps, Vec3 o, int y, Component c, boolean s, int l, CameraRenderState cam) {}
        @Override public void submitText(PoseStack ps, float x, float y, FormattedCharSequence t, boolean s, Font.DisplayMode m, int l, int c, int b, int o) {}
        @Override public void submitTextBackground(PoseStack ps, float x0, float y0, float x1, float y1, int bg, Font.DisplayMode m, int l) {}
        @Override public void submitFlame(PoseStack ps, EntityRenderState s, Quaternionf r) {}
        @Override public void submitLeash(PoseStack ps, EntityRenderState.LeashState s) {}
        @Override public <S> void submitCrumblingOverlay(Model<? super S> m, S s, PoseStack ps, RenderType rt, int l, int o, int t, ModelFeatureRenderer.CrumblingOverlay c) {}
        @Override public void submitMovingBlock(PoseStack ps, MovingBlockRenderState s, int o) {}
        @Override public void submitBreakingBlockModel(PoseStack ps, List<BlockStateModelPart> p, int o, boolean b) {}
        @Override public void submitShapeOutline(PoseStack ps, VoxelShape s, RenderType rt, int c, float w, boolean b) {}
        @Override public void submitQuadParticleGroup(QuadParticleRenderState s) {}
        @Override public void submitGizmoPrimitives(DrawableGizmoPrimitives.Group g, CameraRenderState c, boolean b) {}
    }
}
