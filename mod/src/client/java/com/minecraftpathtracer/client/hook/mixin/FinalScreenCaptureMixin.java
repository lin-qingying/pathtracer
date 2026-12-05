package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.PathTracerClient;
import java.io.File;
import net.minecraft.client.CameraType;
import net.minecraft.client.Minecraft;
import net.minecraft.client.Screenshot;
import net.minecraft.client.renderer.GameRenderer;
import net.minecraft.core.registries.BuiltInRegistries;
import net.minecraft.resources.Identifier;
import net.minecraft.server.MinecraftServer;
import net.minecraft.server.level.ServerLevel;
import net.minecraft.server.level.ServerPlayer;
import net.minecraft.world.entity.Entity;
import net.minecraft.world.entity.EntitySpawnReason;
import net.minecraft.world.entity.EntityType;
import net.minecraft.world.entity.Mob;
import net.minecraft.world.level.levelgen.Heightmap;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 最终上屏画面（含世界 + 二维 HUD/准星/快捷栏）自动自检抓图器。
 * 支持第一人称、第三人称正面/背面骨骼及多生物同屏对比（-Dpathtracer.mobShowcase=true）。
 */
@Mixin(GameRenderer.class)
public abstract class FinalScreenCaptureMixin {
    private static final long CAPTURE_FRAME = Long.getLong("pathtracer.screenCaptureFrame", 0L);
    private static final String CAPTURE_FILE = System.getProperty("pathtracer.screenCaptureFile", "");
    private static final long THIRD_PERSON_FRAME = Long.getLong("pathtracer.thirdPersonFrame", 0L);
    private static final String THIRD_PERSON_FILE = System.getProperty("pathtracer.thirdPersonFile", "");
    private static final boolean MOB_SHOWCASE = Boolean.getBoolean("pathtracer.mobShowcase");
    private static final boolean TEST_HOLD_GRASS = Boolean.getBoolean("pathtracer.testHoldGrass");
    private static final boolean TEST_PLACE_AND_TRIDENT = Boolean.getBoolean("pathtracer.testPlaceAndTrident");
    private static final boolean TEST_STORM = Boolean.getBoolean("pathtracer.testStorm");
    private static final boolean SHOWCASE_DAY = Boolean.getBoolean("pathtracer.showcaseDay");
    private static final boolean SHOWCASE_NIGHT = Boolean.getBoolean("pathtracer.showcaseNight");
    private static final boolean SHOWCASE_END = Boolean.getBoolean("pathtracer.showcaseEnd");
    private static final boolean SHOWCASE_NETHER = Boolean.getBoolean("pathtracer.showcaseNether");
    private static final String TEST_VIDEO_UI = System.getProperty("pathtracer.testVideoUi", "");
    private static final long VANILLA_EXIT_FRAME = Long.getLong("pathtracer.vanillaExitFrame", 0L);
    private static long worldFrameCount = 0L;
    private static boolean captured = false;
    private static boolean switchedThirdPerson = false;
    private static boolean capturedThirdPerson = false;
    private static boolean spawnedShowcase = false;
    private static boolean exitRequested = false;
    private static net.minecraft.core.BlockPos ghostTestLightPos = null;

    @Inject(method = "render", at = @At("TAIL"))
    private void pathtracer$captureFinalMonitorFrame(CallbackInfo ci) {
        if ((CAPTURE_FRAME <= 0L || CAPTURE_FILE.isEmpty())
                && (THIRD_PERSON_FRAME <= 0L || THIRD_PERSON_FILE.isEmpty())) {
            return;
        }
        Minecraft mc = Minecraft.getInstance();
        if (mc.level == null || mc.player == null) {
            return;
        }
        worldFrameCount++;

        // 统一视频设置页 UI 与实时渲染效果联动自检钩子（经原版 VideoSettingsScreen 入口触发，验证无二级入口自动接管！）
        if (!TEST_VIDEO_UI.isEmpty() && worldFrameCount == 80L) {
            if ("clouds_off".equalsIgnoreCase(TEST_VIDEO_UI)) {
                var store = com.minecraftpathtracer.client.config.RendererSettingsStore.instance();
                store.setLivePreview(com.minecraftpathtracer.client.config.RendererSettings.defaults()
                        .withCloudQuality(com.minecraftpathtracer.client.config.RendererSettings.CloudQuality.OFF)
                        .withGodRays(false)
                        .withContactAo(false)
                        .withWaterCaustics(false));
            } else {
                mc.gui.setScreen(new net.minecraft.client.gui.screens.options.VideoSettingsScreen(null, mc, mc.options));
                if (mc.gui.screen() instanceof com.minecraftpathtracer.client.ui.UnifiedVideoSettingsScreen uv) {
                    uv.selectTabForTest(TEST_VIDEO_UI);
                }
            }
        }

        // 专项综合画质验收场（白天）：不完整方块 + 红石元件状态 + 染色/遮光玻璃环境光 + 流动水/流动岩浆 + 史莱姆生物 + 粘液/蜂蜜/冰块
        if (SHOWCASE_DAY && worldFrameCount == 25L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel sl = srv.overworld();
                    srv.getCommands().performPrefixedCommand(srv.createCommandSourceStack(), "weather clear");
                    srv.getCommands().performPrefixedCommand(srv.createCommandSourceStack(), "time set 2200");
                    int cx = (sp.level() == sl) ? (int) Math.floor(sp.getX()) : 0;
                    int cz = (sp.level() == sl) ? (int) Math.floor(sp.getZ()) : 0;
                    int gy = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, cx, cz);
                    // 将玩家定位至主世界正朝北（yaw=180°）微微俯瞰整个展示台，确保全部测试项目一镜收尽
                    sp.teleportTo(sl, cx + 0.5, gy + 2.6, cz + 6.5, java.util.Set.of(), 180.0f, 16.0f, false);

                    // 铺设浅白石英演示地板（最易观察染色玻璃彩色投影与彩色环境光 GI！）
                    var quartz = BuiltInRegistries.BLOCK.getValue(Identifier.withDefaultNamespace("quartz_block")).defaultBlockState();
                    for (int dz = -6; dz <= 4; dz++) {
                        for (int dx = -8; dx <= 8; dx++) {
                            sl.setBlock(new net.minecraft.core.BlockPos(cx + dx, gy - 1, cz + dz), quartz, 3);
                            for (int dy = 0; dy <= 5; dy++) {
                                sl.setBlock(new net.minecraft.core.BlockPos(cx + dx, gy + dy, cz + dz),
                                        net.minecraft.world.level.block.Blocks.AIR.defaultBlockState(), 3);
                            }
                        }
                    }

                    // 1. 不完整方块 + 金属/矿石零镜面光泽 + 镂空活板门 + 箱子 BlockEntity 排布（dz = 1）
                    String[] irreg = {
                        "oak_stairs", "stone_brick_slab", "cobblestone_wall", "oak_fence",
                        "anvil", "enchanting_table", "hopper", "oak_trapdoor",
                        "chest", "iron_block", "gold_block", "diamond_ore", "copper_block", "oxidized_copper"
                    };
                    for (int i = 0; i < irreg.length; i++) {
                        var blk = BuiltInRegistries.BLOCK.getValue(Identifier.withDefaultNamespace(irreg[i]));
                        if (blk != null) sl.setBlock(new net.minecraft.core.BlockPos(cx - 7 + i, gy, cz + 1), blk.defaultBlockState(), 3);
                    }

                    // 2. 红石元件与实时激活/未激活状态（前排 dz = 2：红石块激活连通红石粉 15->12 + 中继器 + 亮红石灯 + 红石火把 + 伸出活塞 + 未激活红石粉）
                    sl.setBlock(new net.minecraft.core.BlockPos(cx - 5, gy, cz + 2),
                            net.minecraft.world.level.block.Blocks.REDSTONE_BLOCK.defaultBlockState(), 3);
                    for (int i = -4; i <= -1; i++) {
                        var wireState = net.minecraft.world.level.block.Blocks.REDSTONE_WIRE.defaultBlockState()
                                .setValue(net.minecraft.world.level.block.RedstoneWireBlock.EAST, net.minecraft.world.level.block.state.properties.RedstoneSide.SIDE)
                                .setValue(net.minecraft.world.level.block.RedstoneWireBlock.WEST, net.minecraft.world.level.block.state.properties.RedstoneSide.SIDE)
                                .setValue(net.minecraft.world.level.block.RedstoneWireBlock.POWER, Math.max(1, 15 - (i + 4)));
                        sl.setBlock(new net.minecraft.core.BlockPos(cx + i, gy, cz + 2), wireState, 3);
                    }
                    sl.setBlock(new net.minecraft.core.BlockPos(cx, gy, cz + 2),
                            net.minecraft.world.level.block.Blocks.REPEATER.defaultBlockState()
                                    .setValue(net.minecraft.world.level.block.state.properties.BlockStateProperties.HORIZONTAL_FACING, net.minecraft.core.Direction.WEST)
                                    .setValue(net.minecraft.world.level.block.state.properties.BlockStateProperties.POWERED, true), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 1, gy, cz + 2),
                            net.minecraft.world.level.block.Blocks.REDSTONE_LAMP.defaultBlockState()
                                    .setValue(net.minecraft.world.level.block.state.properties.BlockStateProperties.LIT, true), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 2, gy, cz + 2),
                            net.minecraft.world.level.block.Blocks.REDSTONE_TORCH.defaultBlockState(), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 3, gy, cz + 2),
                            net.minecraft.world.level.block.Blocks.PISTON.defaultBlockState()
                                    .setValue(net.minecraft.world.level.block.state.properties.BlockStateProperties.FACING, net.minecraft.core.Direction.UP)
                                    .setValue(net.minecraft.world.level.block.state.properties.BlockStateProperties.EXTENDED, true), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 3, gy + 1, cz + 2),
                            net.minecraft.world.level.block.Blocks.PISTON_HEAD.defaultBlockState()
                                    .setValue(net.minecraft.world.level.block.state.properties.BlockStateProperties.FACING, net.minecraft.core.Direction.UP), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 4, gy, cz + 2),
                            net.minecraft.world.level.block.Blocks.REDSTONE_WIRE.defaultBlockState()
                                    .setValue(net.minecraft.world.level.block.RedstoneWireBlock.EAST, net.minecraft.world.level.block.state.properties.RedstoneSide.SIDE)
                                    .setValue(net.minecraft.world.level.block.RedstoneWireBlock.WEST, net.minecraft.world.level.block.state.properties.RedstoneSide.SIDE), 3);

                    // 3. 染色玻璃彩窗墙 + 遮光玻璃 + 普通玻璃 + 冰 + 粘液块 + 蜂蜜块（中排 dz = -2, 高 3 格）
                    String[] glassRow = {
                        "red_stained_glass", "red_stained_glass", "blue_stained_glass", "blue_stained_glass",
                        "lime_stained_glass", "yellow_stained_glass", "purple_stained_glass",
                        "tinted_glass", "glass", "ice", "slime_block", "honey_block"
                    };
                    for (int i = 0; i < glassRow.length; i++) {
                        var blk = BuiltInRegistries.BLOCK.getValue(Identifier.withDefaultNamespace(glassRow[i]));
                        if (blk == null) continue;
                        for (int h = 0; h < 3; h++) {
                            sl.setBlock(new net.minecraft.core.BlockPos(cx - 6 + i, gy + h, cz - 2), blk.defaultBlockState(), 3);
                        }
                    }

                    // 4. 流动水瀑布与流动岩浆流道（右侧 dx = 5..7, dz = -4..1，高 2 格石台倾泻而下！）
                    var stone = net.minecraft.world.level.block.Blocks.STONE_BRICKS.defaultBlockState();
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 5, gy, cz - 4), stone, 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 5, gy + 1, cz - 4), stone, 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 5, gy + 2, cz - 4),
                            net.minecraft.world.level.block.Blocks.WATER.defaultBlockState(), 3);

                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 7, gy, cz - 4), stone, 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 7, gy + 1, cz - 4), stone, 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 7, gy + 2, cz - 4),
                            net.minecraft.world.level.block.Blocks.LAVA.defaultBlockState(), 3);

                    // 5. 活体史莱姆（放置在视野中近处，检验半透明果冻外壳 + 清晰内芯双眼与嘴巴！）
                    EntityType<?> slimeType = BuiltInRegistries.ENTITY_TYPE.getValue(Identifier.withDefaultNamespace("slime"));
                    if (slimeType != null) {
                        Entity slime = slimeType.create(sl, EntitySpawnReason.COMMAND);
                        if (slime != null) {
                            slime.setPos(cx + 2.5, gy, cz + 0.5);
                            slime.setYRot(0.0f);
                            slime.setYHeadRot(0.0f);
                            if (slime instanceof Mob m) m.setNoAi(true);
                            sl.addFreshEntity(slime);
                        }
                    }
                });
            }
        }

        // 专项综合画质验收场（夜晚）：全色系发光方块与照距 + 独立地狱传送门 + 独立末地传送门 + 动态火焰/灵魂火 + 瞬灭无残留测试
        if (SHOWCASE_NIGHT && worldFrameCount == 25L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel sl = srv.overworld();
                    srv.getCommands().performPrefixedCommand(srv.createCommandSourceStack(), "weather clear");
                    srv.getCommands().performPrefixedCommand(srv.createCommandSourceStack(), "time set 18000");
                    int cx = (sp.level() == sl) ? (int) Math.floor(sp.getX()) : 0;
                    int cz = (sp.level() == sl) ? (int) Math.floor(sp.getZ()) : 0;
                    int gy = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, cx, cz);
                    sp.teleportTo(sl, cx + 0.5, gy + 3.0, cz + 8.5, java.util.Set.of(), 180.0f, 18.0f, false);

                    var deepslate = net.minecraft.world.level.block.Blocks.POLISHED_DEEPSLATE.defaultBlockState();
                    for (int dz = -7; dz <= 6; dz++) {
                        for (int dx = -10; dx <= 10; dx++) {
                            sl.setBlock(new net.minecraft.core.BlockPos(cx + dx, gy - 1, cz + dz), deepslate, 3);
                            for (int dy = 0; dy <= 6; dy++) {
                                sl.setBlock(new net.minecraft.core.BlockPos(cx + dx, gy + dy, cz + dz),
                                        net.minecraft.world.level.block.Blocks.AIR.defaultBlockState(), 3);
                            }
                        }
                    }

                    // 1. 地狱传送门（左侧 dx = -7..-4, dz = -3：完整黑曜石框 + 紫晶维度漩涡能量膜）
                    var obs = net.minecraft.world.level.block.Blocks.OBSIDIAN.defaultBlockState();
                    var np = net.minecraft.world.level.block.Blocks.NETHER_PORTAL.defaultBlockState();
                    for (int y = 0; y <= 4; y++) {
                        sl.setBlock(new net.minecraft.core.BlockPos(cx - 7, gy + y, cz - 3), obs, 3);
                        sl.setBlock(new net.minecraft.core.BlockPos(cx - 4, gy + y, cz - 3), obs, 3);
                    }
                    for (int x = -6; x <= -5; x++) {
                        sl.setBlock(new net.minecraft.core.BlockPos(cx + x, gy, cz - 3), obs, 3);
                        sl.setBlock(new net.minecraft.core.BlockPos(cx + x, gy + 4, cz - 3), obs, 3);
                        for (int y = 1; y <= 3; y++) {
                            sl.setBlock(new net.minecraft.core.BlockPos(cx + x, gy + y, cz - 3), np, 3);
                        }
                    }

                    // 2. 末地传送门（中央 dx = -1..1, dz = -3..-1：3x3 6层无限星海虚空 + 末地传送门框架）
                    var ep = net.minecraft.world.level.block.Blocks.END_PORTAL.defaultBlockState();
                    var epf = net.minecraft.world.level.block.Blocks.END_PORTAL_FRAME.defaultBlockState();
                    for (int z = -3; z <= -1; z++) {
                        for (int x = -1; x <= 1; x++) {
                            sl.setBlock(new net.minecraft.core.BlockPos(cx + x, gy, cz + z), ep, 3);
                        }
                        sl.setBlock(new net.minecraft.core.BlockPos(cx - 2, gy, cz + z), epf, 3);
                        sl.setBlock(new net.minecraft.core.BlockPos(cx + 2, gy, cz + z), epf, 3);
                    }
                    for (int x = -1; x <= 1; x++) {
                        sl.setBlock(new net.minecraft.core.BlockPos(cx + x, gy, cz - 4), epf, 3);
                        sl.setBlock(new net.minecraft.core.BlockPos(cx + x, gy, cz), epf, 3);
                    }

                    // 3. 动态火焰 + 灵魂火焰 + 篝火（右侧 dx = 4..7, dz = -2）
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 4, gy, cz - 2),
                            net.minecraft.world.level.block.Blocks.NETHERRACK.defaultBlockState(), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 4, gy + 1, cz - 2),
                            net.minecraft.world.level.block.Blocks.FIRE.defaultBlockState(), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 6, gy, cz - 2),
                            net.minecraft.world.level.block.Blocks.SOUL_SOIL.defaultBlockState(), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 6, gy + 1, cz - 2),
                            net.minecraft.world.level.block.Blocks.SOUL_FIRE.defaultBlockState(), 3);
                    sl.setBlock(new net.minecraft.core.BlockPos(cx + 8, gy, cz - 2),
                            net.minecraft.world.level.block.Blocks.CAMPFIRE.defaultBlockState(), 3);

                    // 4. 全色系发光方块陈列（前排 dz = 2：火把/灵魂火把/红石火把/灯笼/灵魂灯笼/海晶灯/萤石/3色蛙明灯/末地烛/紫水晶簇）
                    String[] lights = {
                        "torch", "soul_torch", "redstone_torch", "lantern", "soul_lantern",
                        "sea_lantern", "glowstone", "ochre_froglight", "verdant_froglight",
                        "pearlescent_froglight", "end_rod", "amethyst_cluster", "crying_obsidian"
                    };
                    for (int i = 0; i < lights.length; i++) {
                        var blk = BuiltInRegistries.BLOCK.getValue(Identifier.withDefaultNamespace(lights[i]));
                        if (blk != null) sl.setBlock(new net.minecraft.core.BlockPos(cx - 6 + i, gy, cz + 2), blk.defaultBlockState(), 3);
                    }

                    // 5. 瞬灭无残留测试点（放一块高亮萤石，在抓图前 12 帧瞬间移除，验证 0 光效残留！）
                    ghostTestLightPos = new net.minecraft.core.BlockPos(cx - 5, gy, cz + 4);
                    sl.setBlock(ghostTestLightPos, net.minecraft.world.level.block.Blocks.GLOWSTONE.defaultBlockState(), 3);
                });
            }
        }
        if (SHOWCASE_NIGHT && ghostTestLightPos != null && worldFrameCount == CAPTURE_FRAME - 12L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                var posToClear = ghostTestLightPos;
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp != null) {
                        sp.level().setBlock(posToClear, net.minecraft.world.level.block.Blocks.AIR.defaultBlockState(), 3);
                    }
                });
            }
        }

        // 专项维度验收：末地深空星云穹顶 + 淡紫宇宙环境光 + 虚空浮尘粒子
        if (SHOWCASE_END && worldFrameCount == 25L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel endLevel = srv.getLevel(net.minecraft.world.level.Level.END);
                    if (endLevel != null) {
                        sp.teleportTo(endLevel, 0.5, 70.0, 26.5, java.util.Set.of(), 180.0f, -6.0f, false);
                    }
                });
            }
        }

        // 专项维度验收：下界环境光 + 群系环境色 + 3D 漂浮孢子/余烬粒子
        if (SHOWCASE_NETHER && worldFrameCount == 25L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel netherLevel = srv.getLevel(net.minecraft.world.level.Level.NETHER);
                    if (netherLevel != null) {
                        // 在下界寻找开阔半空平台供清晰观赏下界熔岩、群系雾色与 3D 漂浮粒子
                        int tx = 0, tz = 0, ty = 64;
                        for (int y = 40; y <= 96; y++) {
                            if (netherLevel.getBlockState(new net.minecraft.core.BlockPos(tx, y, tz)).isAir()
                                    && netherLevel.getBlockState(new net.minecraft.core.BlockPos(tx, y + 1, tz)).isAir()
                                    && netherLevel.getBlockState(new net.minecraft.core.BlockPos(tx, y + 2, tz)).isAir()) {
                                ty = y;
                                break;
                            }
                        }
                        sp.teleportTo(netherLevel, tx + 0.5, ty + 1.0, tz + 0.5, java.util.Set.of(), 0.0f, 8.0f, false);
                    }
                });
            }
        }

        if (TEST_STORM && worldFrameCount == 35L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel sl = srv.overworld();
                    if (sp.level() != sl) {
                        int gy = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, 0, 0);
                        sp.teleportTo(sl, 0.5, gy + 1.0, 0.5, java.util.Set.of(), 0.0f, 4.0f, false);
                    }
                    srv.getCommands().performPrefixedCommand(srv.createCommandSourceStack(), "weather thunder");
                });
            }
        }
        if (TEST_STORM && worldFrameCount == CAPTURE_FRAME - 3L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel sl = sp.level();
                    double yawRad = Math.toRadians(sp.getYRot());
                    double fx = -Math.sin(yawRad), fz = Math.cos(yawRad);
                    double lx = sp.getX() + fx * 18.0;
                    double lz = sp.getZ() + fz * 18.0;
                    int ly = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, (int) Math.floor(lx), (int) Math.floor(lz));
                    EntityType<?> boltType = BuiltInRegistries.ENTITY_TYPE.getValue(Identifier.withDefaultNamespace("lightning_bolt"));
                    if (boltType != null) {
                        Entity bolt = boltType.create(sl, EntitySpawnReason.COMMAND);
                        if (bolt != null) {
                            bolt.setPos(lx, ly, lz);
                            sl.addFreshEntity(bolt);
                        }
                    }
                });
            }
        }
        if (TEST_PLACE_AND_TRIDENT && worldFrameCount == 70L) {
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel sl = sp.level();
                    double yawRad = Math.toRadians(sp.getYRot());
                    double fx = -Math.sin(yawRad), fz = Math.cos(yawRad);
                    double rx = Math.cos(yawRad),  rz = Math.sin(yawRad);
                    int bx = (int) Math.floor(sp.getX() + fx * 4.0);
                    int bz = (int) Math.floor(sp.getZ() + fz * 4.0);
                    int by = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, bx, bz);
                    // 运行中实时放置 2 个显眼金块/钻石块，验证 ClientLevelDirtyMixin + 队首插队即时上屏！
                    net.minecraft.world.level.block.Block gold =
                            BuiltInRegistries.BLOCK.getValue(Identifier.withDefaultNamespace("gold_block"));
                    net.minecraft.world.level.block.Block diamond =
                            BuiltInRegistries.BLOCK.getValue(Identifier.withDefaultNamespace("diamond_block"));
                    if (gold != null) sl.setBlock(new net.minecraft.core.BlockPos(bx, by, bz), gold.defaultBlockState(), 3);
                    if (diamond != null) sl.setBlock(new net.minecraft.core.BlockPos(bx, by + 1, bz), diamond.defaultBlockState(), 3);
                    // 在旁边生成投掷三叉戟，验证其呈现为真实 3D 三叉戟而非黑方块！
                    EntityType<?> tridentType = BuiltInRegistries.ENTITY_TYPE.getValue(Identifier.withDefaultNamespace("trident"));
                    if (tridentType != null) {
                        double tx = sp.getX() + fx * 3.8 + rx * 1.4;
                        double tz = sp.getZ() + fz * 3.8 + rz * 1.4;
                        int ty = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, (int) Math.floor(tx), (int) Math.floor(tz));
                        Entity tr = tridentType.create(sl, EntitySpawnReason.COMMAND);
                        if (tr != null) {
                            tr.setPos(tx, ty + 0.6, tz);
                            tr.setYRot(sp.getYRot() + 45.0f);
                            tr.setXRot(-35.0f);
                            tr.setNoGravity(true);
                            sl.addFreshEntity(tr);
                        }
                    }
                });
            }
        }
        if (TEST_HOLD_GRASS && worldFrameCount == 30L) {
            net.minecraft.world.item.Item swordItem =
                    BuiltInRegistries.ITEM.getValue(Identifier.withDefaultNamespace("diamond_sword"));
            if (swordItem != null) {
                mc.player.setItemInHand(net.minecraft.world.InteractionHand.MAIN_HAND,
                        new net.minecraft.world.item.ItemStack(swordItem));
            }
        }
        // 仅在显式开启 -Dpathtracer.mobShowcase=true 时，在玩家前方放置 8 种代表性生物供原版与 PT 1:1 骨骼贴图对照
        if (MOB_SHOWCASE && !spawnedShowcase && worldFrameCount >= 25L) {
            spawnedShowcase = true;
            MinecraftServer srv = mc.getSingleplayerServer();
            if (srv != null) {
                srv.execute(() -> {
                    ServerPlayer sp = srv.getPlayerList().getPlayers().isEmpty()
                            ? null : srv.getPlayerList().getPlayers().get(0);
                    if (sp == null) return;
                    ServerLevel sl = sp.level();
                    double yawRad = Math.toRadians(sp.getYRot());
                    double fx = -Math.sin(yawRad), fz = Math.cos(yawRad);
                    double rx = Math.cos(yawRad),  rz = Math.sin(yawRad);
                    String[] names = new String[]{
                        "cow", "sheep", "pig", "chicken",
                        "villager", "creeper", "zombie", "skeleton"
                    };
                    for (int i = 0; i < names.length; i++) {
                        EntityType<?> et = BuiltInRegistries.ENTITY_TYPE.getValue(Identifier.withDefaultNamespace(names[i]));
                        if (et == null) continue;
                        double lateral = (i - 3.5) * 1.45;
                        double dist = 5.5 + (i % 2) * 1.2;
                        double mx = sp.getX() + fx * dist + rx * lateral;
                        double mz = sp.getZ() + fz * dist + rz * lateral;
                        int gy = sl.getHeight(Heightmap.Types.MOTION_BLOCKING_NO_LEAVES, (int) Math.floor(mx), (int) Math.floor(mz));
                        Entity ent = et.create(sl, EntitySpawnReason.COMMAND);
                        if (ent != null) {
                            ent.setPos(mx, gy, mz);
                            ent.setYRot(sp.getYRot() + 180.0f);
                            ent.setYHeadRot(sp.getYRot() + 180.0f);
                            if (ent instanceof Mob m) {
                                m.setNoAi(true);
                            }
                            sl.addFreshEntity(ent);
                        }
                    }
                });
            }
        }

        if (!captured && CAPTURE_FRAME > 0L && !CAPTURE_FILE.isEmpty() && worldFrameCount >= CAPTURE_FRAME) {
            captured = true;
            File outDir = new File("D:/code/minecraft-pathtracer/tools/metrics");
            outDir.mkdirs();
            Screenshot.grab(outDir, CAPTURE_FILE, ((GameRenderer) (Object) this).mainRenderTarget(), 1,
                    msg -> PathTracerClient.LOGGER.info("[self-test] 最终上屏抓图完成: {} -> {}", CAPTURE_FILE, msg.getString()));
        }
        if (THIRD_PERSON_FRAME > 0L && !THIRD_PERSON_FILE.isEmpty()) {
            if (!switchedThirdPerson && worldFrameCount >= THIRD_PERSON_FRAME - 25L) {
                switchedThirdPerson = true;
                mc.options.setCameraType(MOB_SHOWCASE ? CameraType.THIRD_PERSON_BACK : CameraType.THIRD_PERSON_FRONT);
            }
            if (!capturedThirdPerson && worldFrameCount >= THIRD_PERSON_FRAME) {
                capturedThirdPerson = true;
                File outDir = new File("D:/code/minecraft-pathtracer/tools/metrics");
                outDir.mkdirs();
                Screenshot.grab(outDir, THIRD_PERSON_FILE, ((GameRenderer) (Object) this).mainRenderTarget(), 1,
                        msg -> PathTracerClient.LOGGER.info("[self-test] 第三人称骨骼抓图完成: {} -> {}", THIRD_PERSON_FILE, msg.getString()));
                mc.options.setCameraType(CameraType.FIRST_PERSON);
            }
        }
        if (VANILLA_EXIT_FRAME > 0L && worldFrameCount >= VANILLA_EXIT_FRAME && !exitRequested) {
            exitRequested = true;
            mc.stop();
        }
    }
}
