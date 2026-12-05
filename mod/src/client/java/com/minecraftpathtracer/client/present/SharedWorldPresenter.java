package com.minecraftpathtracer.client.present;

import com.minecraftpathtracer.bridge.PresentBridge;
import com.minecraftpathtracer.client.PathTracerClient;
import com.minecraftpathtracer.client.extract.WorldSceneExtractor;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import com.minecraftpathtracer.client.mixin.FrontendGpuDeviceAccessor;
import com.mojang.blaze3d.pipeline.RenderTarget;
import com.mojang.blaze3d.systems.RenderSystem;
import net.minecraft.client.Minecraft;
import com.mojang.renderpearl.api.commands.CommandEncoder;
import com.mojang.renderpearl.api.device.GpuDevice;
import com.mojang.renderpearl.api.textures.GpuTexture;
import com.mojang.renderpearl.backend.api.GpuDeviceBackend;
import com.mojang.renderpearl.backend.vulkan.VulkanCommandEncoder;
import com.mojang.renderpearl.backend.vulkan.VulkanDevice;
import com.mojang.renderpearl.backend.vulkan.VulkanGpuTexture;
import com.mojang.renderpearl.frontend.FrontendCommandEncoder;
import com.mojang.renderpearl.frontend.FrontendGpuDevice;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.vulkan.VK12;
import org.lwjgl.vulkan.VK13;
import org.lwjgl.vulkan.VkCommandBuffer;
import org.lwjgl.vulkan.VkImageBlit;
import org.lwjgl.vulkan.VkImageMemoryBarrier;

/**
 * 游戏 UI 侧共享世界输出呈现适配器（遵循 docs/p1-present-contract.md）。
 *
 * 同步与所有权规则：
 * 1. 仅在 renderpearl 合法的 VulkanCommandEncoder 边界排队 waitSemaphore(ready) ->
 *    execute(acquire + blit + release) -> signalSemaphore(released)，绝不私自调用 vkQueueSubmit 或 vkQueueWaitIdle；
 * 2. 旧 Epoch 的 UI 导入对象通过 encoder.queueForDestroy(...) 绑定真实 GPU 完成后才销毁并通知 Native 延迟回收；
 * 3. 任何能力缺失、同物理 GPU 不匹配或 GPU 超时立即转入 RendererSessionState.enterFault(...)，绝不回退原版。
 */
public final class SharedWorldPresenter {
    private static final int DEFAULT_SLOTS = 3;  // 三缓冲跨设备共享输出池：消除 RT 与 UI 队列交替等待气泡，助力 80+ FPS！
    private static final int DEFAULT_FENCE_TIMEOUT_MS = 2000;
    private static final long SMOKE_EXIT_FRAMES =
            Long.getLong("pathtracer.present.smokeFrames", 0L);
    private static final long CAPTURE_FRAME =
            Long.getLong("pathtracer.present.captureFrame", 0L);
    private static final String CAPTURE_PATH =
            System.getProperty("pathtracer.present.capturePath", "");
    private static final long RESIZE_FRAME =
            Long.getLong("pathtracer.present.resizeFrame", 0L);
    private static final int RESIZE_WIDTH =
            Integer.getInteger("pathtracer.present.resizeWidth", 1280);
    private static final int RESIZE_HEIGHT =
            Integer.getInteger("pathtracer.present.resizeHeight", 720);
    private static final boolean ENABLE_VALIDATION =
            Boolean.getBoolean("pathtracer.present.validation");

    private static boolean initialized = false;
    private static boolean smokeStopRequested = false;
    private static boolean resizeTriggered = false;
    private static long activeEpoch = 0;
    private static int activeWidth = 0;
    private static int activeHeight = 0;
    private static long frameSequence = 0;
    private static long composedWorldFrames = 0;
    private static long telemetryWindowStartNs = 0;
    private static long telemetryWindowStartFrames = 0;

    private static long cachedInstance = 0;
    private static long cachedPhysical = 0;
    private static long cachedDevice = 0;
    private static int cachedQueueFamily = 0;

    private SharedWorldPresenter() {}

    /** 在世界帧入口执行：确保初始化/缩放同步，并将 Native 共享输出合成至主目标（供后续二维 UI 叠加）。 */
    public static synchronized void renderAndComposeFrame(RenderTarget mainTarget) {
        if (!RendererSessionState.blocksVanillaWorld() || RendererSessionState.isFaulted()) {
            return;
        }
        if (mainTarget == null || mainTarget.width <= 0 || mainTarget.height <= 0) {
            return;
        }

        VulkanDevice vkDev = resolveVulkanDevice();
        if (vkDev == null) {
            RendererSessionState.enterFault("当前游戏后端不是 Vulkan，无法启用独立硬件 RT 设备");
            return;
        }

        if (!initialized) {
            if (!initializeSession(vkDev, mainTarget.width, mainTarget.height)) {
                return;
            }
        }

        VulkanCommandEncoder encoder = resolveCommandEncoder(vkDev);
        if (encoder == null) {
            RendererSessionState.enterFault("无法获取 renderpearl VulkanCommandEncoder");
            return;
        }

        // 窗口主目标尺寸变更 -> 切换新 Epoch，旧 Epoch 挂入 encoder.queueForDestroy 等待真实 GPU 完成
        if (mainTarget.width != activeWidth || mainTarget.height != activeHeight) {
            if (!handleResize(encoder, mainTarget.width, mainTarget.height)) {
                return;
            }
        }

        GpuTexture colorTex = mainTarget.getColorTexture();
        if (!(colorTex instanceof VulkanGpuTexture vkColorTex)) {
            RendererSessionState.enterFault("主目标颜色纹理不是 VulkanGpuTexture");
            return;
        }

        // 1. 若在世界中则驱动真实世界流式提取 + 完整帧图（PT + NRD RELAX + FSR 2），否则提交诊断帧
        long seq = ++frameSequence;
        long[] epochAndSlot = new long[2];
        Minecraft mc = Minecraft.getInstance();
        int rc;
        if (mc.level != null && mc.player != null) {
            if (CAPTURE_FRAME > 0 && !CAPTURE_PATH.isEmpty() && composedWorldFrames + 1 == CAPTURE_FRAME) {
                PresentBridge.nativeRequestDiagnosticCapture(CAPTURE_PATH);
            }
            rc = WorldSceneExtractor.syncAndSubmitWorldFrame(
                    mc, mainTarget.width, mainTarget.height, seq, epochAndSlot);
        } else {
            rc = PresentBridge.nativeSubmitDiagnosticFrame(seq, epochAndSlot);
        }
        if (rc == PresentBridge.PT_ERR_NO_FREE_SLOT) {
            RendererSessionState.recordAudit("present.backpressure.noFreeSlot");
            return;
        }
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("世界帧提交失败 rc=" + rc);
            return;
        }

        // 2. UI 侧认领已就绪世界帧并查询导入句柄
        long[] frameInfo = new long[5];
        rc = PresentBridge.nativeAcquireUiFrame(frameInfo);
        if (rc == PresentBridge.PT_ERR_NO_READY_FRAME) {
            return;
        }
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("nativeAcquireUiFrame 失败 rc=" + rc);
            return;
        }

        long frameEpoch = frameInfo[0];
        int slotIndex = (int) frameInfo[2];
        int srcW = (int) frameInfo[3];
        int srcH = (int) frameInfo[4];

        long[] handles = new long[4];
        rc = PresentBridge.nativeUiGetHandles(frameEpoch, slotIndex, handles);
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("nativeUiGetHandles 失败 rc=" + rc);
            return;
        }
        long srcImage = handles[0];
        long readySem = handles[2];
        long releasedSem = handles[3];
        long dstImage = vkColorTex.vkImage();

        // 3. 在 renderpearl 合法编码器边界排入：wait(ready) -> acquire + blit + release -> signal(released)
        try {
            encoder.waitSemaphore(readySem, 0L, VK13.VK_PIPELINE_STAGE_2_TRANSFER_BIT);
            RendererSessionState.recordAudit("shared.ready.wait");

            VkCommandBuffer cmd = encoder.allocateAndBeginTransientCommandBuffer();
            if (PresentBridge.nativeUiCmdAcquire(cmd.address(), frameEpoch, slotIndex) != PresentBridge.PT_OK) {
                failWithNativeDiagnostics("nativeUiCmdAcquire 失败");
                return;
            }
            recordBlitSharedToMainTarget(cmd, srcImage, srcW, srcH, dstImage, mainTarget.width, mainTarget.height);
            if (PresentBridge.nativeUiCmdRelease(cmd.address(), frameEpoch, slotIndex) != PresentBridge.PT_OK) {
                failWithNativeDiagnostics("nativeUiCmdRelease 失败");
                return;
            }
            int endVr = VK12.vkEndCommandBuffer(cmd);
            if (endVr != VK12.VK_SUCCESS) {
                RendererSessionState.enterFault("UI 合成命令缓冲 vkEndCommandBuffer 失败: " + endVr);
                return;
            }

            encoder.execute(cmd);
            encoder.signalSemaphore(releasedSem, 0L, VK13.VK_PIPELINE_STAGE_2_TRANSFER_BIT);
            RendererSessionState.recordAudit("shared.released.signal");
            RendererSessionState.recordAudit("newWorld.compose");

            rc = PresentBridge.nativeMarkUiSubmitted(frameEpoch, slotIndex);
            if (rc != PresentBridge.PT_OK) {
                failWithNativeDiagnostics("nativeMarkUiSubmitted 失败 rc=" + rc);
                return;
            }
            PresentBridge.nativePollReclaim();

            if (mc.level != null && mc.player != null) {
                composedWorldFrames++;
                if (composedWorldFrames == 1 || composedWorldFrames % 60 == 0 ||
                        (SMOKE_EXIT_FRAMES > 0 && composedWorldFrames == SMOKE_EXIT_FRAMES)) {
                    logTelemetrySnapshot(composedWorldFrames);
                }
                if (RESIZE_FRAME > 0 && composedWorldFrames == RESIZE_FRAME && !resizeTriggered) {
                    resizeTriggered = true;
                    PathTracerClient.LOGGER.info(
                            "[present.smoke] 触发实时窗口缩放专项验证 ({}x{} -> {}x{})",
                            activeWidth, activeHeight, RESIZE_WIDTH, RESIZE_HEIGHT);
                    mc.execute(() -> mc.getWindow().setWindowed(RESIZE_WIDTH, RESIZE_HEIGHT));
                }
                if (SMOKE_EXIT_FRAMES > 0 && composedWorldFrames >= SMOKE_EXIT_FRAMES && !smokeStopRequested) {
                    smokeStopRequested = true;
                    PathTracerClient.LOGGER.info(
                            "[present.smoke] 已完成 {} 帧真实世界 RT+NRD+FSR2 共享输出合成，请求游戏正常退出",
                            composedWorldFrames);
                    mc.stop();
                }
            }
        } catch (Throwable t) {
            RendererSessionState.enterFault("UI 编码器合成异常: " + t);
        }
    }

    private static void logTelemetrySnapshot(long worldFrames) {
        long nowNs = System.nanoTime();
        String perfStr = "warmup";
        if (telemetryWindowStartNs > 0 && worldFrames > telemetryWindowStartFrames) {
            long df = worldFrames - telemetryWindowStartFrames;
            double dtMs = (nowNs - telemetryWindowStartNs) / 1_000_000.0;
            double avgMs = dtMs / df;
            double fps = (avgMs > 0.01) ? (1000.0 / avgMs) : 0.0;
            perfStr = String.format("%.2fms(%.1fFPS)", avgMs, fps);
        }
        telemetryWindowStartNs = nowNs;
        telemetryWindowStartFrames = worldFrames;

        long[] c = new long[10];
        byte[] err = new byte[256];
        PresentBridge.nativeGetDiagnostics(c, err);
        PathTracerClient.LOGGER.info(
                "[present.telemetry] worldFrames={} size={}x{} perf={} epoch={} retired={} submitted={} consumed={} " +
                "state={} vram={}/{}MiB audit={}",
                worldFrames, activeWidth, activeHeight, perfStr, c[0], c[1], c[2], c[3], c[4],
                String.format("%.1f", c[8] / (1024.0 * 1024.0)),
                String.format("%.1f", c[9] / (1024.0 * 1024.0)),
                RendererSessionState.snapshotAuditCounters());
    }

    /** 游戏退出或 UI 设备销毁前安全关闭共享呈现资源。 */
    public static synchronized void shutdown() {
        if (!initialized) return;
        try {
            if (activeEpoch != 0) {
                PresentBridge.nativeUiDestroyEpoch(activeEpoch);
            }
            PresentBridge.nativeShutdown();
        } catch (Throwable t) {
            PathTracerClient.LOGGER.warn("[present] 关闭共享呈现会话时出现异常: {}", t.toString());
        } finally {
            WorldSceneExtractor.resetAll();
            initialized = false;
            activeEpoch = 0;
            activeWidth = 0;
            activeHeight = 0;
            RendererSessionState.markShutdown();
        }
    }

    private static boolean initializeSession(VulkanDevice vkDev, int width, int height) {
        if (!UiDeviceCapabilityProbe.deviceStatus().sharedExtensionsEnabled()) {
            RendererSessionState.enterFault(
                    "游戏 UI 设备创建期未启用 VK_KHR_external_memory_win32 / VK_KHR_external_semaphore_win32");
            return false;
        }
        if (!PresentBridge.ensureLoaded()) {
            RendererSessionState.enterFault("无法加载 present_bridge.dll: " + PresentBridge.lastLoadError());
            return false;
        }

        cachedInstance = vkDev.instance().vkInstance().address();
        cachedPhysical = vkDev.vkDevice().getPhysicalDevice().address();
        cachedDevice = vkDev.vkDevice().address();
        cachedQueueFamily = vkDev.graphicsQueue().queueFamilyIndex();

        ByteBuffer idBuf = PresentBridge.allocateIdentityBuffer();
        int rc = PresentBridge.nativeQueryPhysicalDeviceIdentity(cachedInstance, cachedPhysical, idBuf);
        if (rc != PresentBridge.PT_OK) {
            RendererSessionState.enterFault("查询 UI 物理设备身份失败 rc=" + rc);
            return false;
        }

        rc = PresentBridge.nativeInit(
                idBuf, width, height,
                PresentBridge.VK_FORMAT_R8G8B8A8_UNORM,
                DEFAULT_SLOTS, DEFAULT_FENCE_TIMEOUT_MS, ENABLE_VALIDATION);
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("独立硬件 RT 设备初始化失败 rc=" + rc);
            return false;
        }

        long[] counters = new long[10];
        byte[] errBytes = new byte[256];
        PresentBridge.nativeGetDiagnostics(counters, errBytes);
        long initialEpoch = counters[0];

        rc = PresentBridge.nativeUiAttachEpoch(
                cachedInstance, cachedPhysical, cachedDevice,
                cachedQueueFamily, initialEpoch, DEFAULT_SLOTS);
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("UI 侧规范导入初始 Epoch 失败 rc=" + rc);
            PresentBridge.nativeShutdown();
            return false;
        }

        activeEpoch = initialEpoch;
        activeWidth = width;
        activeHeight = height;
        initialized = true;
        RendererSessionState.markActive();
        PathTracerClient.LOGGER.info(
                "[present] 共享输出呈现会话激活: epoch={} size={}x{} queueFamily={}",
                activeEpoch, activeWidth, activeHeight, cachedQueueFamily);
        return true;
    }

    private static boolean handleResize(VulkanCommandEncoder encoder, int newWidth, int newHeight) {
        long oldEpoch = activeEpoch;
        long[] outEpoch = new long[1];
        int rc = PresentBridge.nativeResize(newWidth, newHeight, PresentBridge.VK_FORMAT_R8G8B8A8_UNORM, outEpoch);
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("nativeResize 失败 rc=" + rc);
            return false;
        }
        long newEpoch = outEpoch[0];
        rc = PresentBridge.nativeUiAttachEpoch(
                cachedInstance, cachedPhysical, cachedDevice,
                cachedQueueFamily, newEpoch, DEFAULT_SLOTS);
        if (rc != PresentBridge.PT_OK) {
            failWithNativeDiagnostics("缩放后 UI 导入新 Epoch 失败 rc=" + rc);
            return false;
        }

        activeEpoch = newEpoch;
        activeWidth = newWidth;
        activeHeight = newHeight;

        // 将旧 Epoch 的 UI 销毁与归还挂入 encoder.queueForDestroy，严格等待游戏队列 GPU 完成证明！
        encoder.queueForDestroy(() -> {
            PresentBridge.nativeUiDestroyEpoch(oldEpoch);
            PresentBridge.nativeReleaseUiEpoch(oldEpoch);
            PresentBridge.nativePollReclaim();
        });
        PathTracerClient.LOGGER.info(
                "[present] 共享输出缩放重建: epoch {} -> {} ({}x{})",
                oldEpoch, newEpoch, newWidth, newHeight);
        return true;
    }

    private static void recordBlitSharedToMainTarget(
            VkCommandBuffer cmd,
            long srcImage, int srcW, int srcH,
            long dstImage, int dstW, int dstH) {
        try (MemoryStack stack = MemoryStack.stackPush()) {
            VkImageMemoryBarrier.Buffer toDst = VkImageMemoryBarrier.calloc(1, stack);
            toDst.get(0)
                    .sType$Default()
                    .srcAccessMask(0)
                    .dstAccessMask(VK12.VK_ACCESS_TRANSFER_WRITE_BIT)
                    .oldLayout(VK12.VK_IMAGE_LAYOUT_UNDEFINED)
                    .newLayout(VK12.VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
                    .srcQueueFamilyIndex(VK12.VK_QUEUE_FAMILY_IGNORED)
                    .dstQueueFamilyIndex(VK12.VK_QUEUE_FAMILY_IGNORED)
                    .image(dstImage);
            toDst.get(0).subresourceRange()
                    .aspectMask(VK12.VK_IMAGE_ASPECT_COLOR_BIT)
                    .baseMipLevel(0).levelCount(1)
                    .baseArrayLayer(0).layerCount(1);
            VK12.vkCmdPipelineBarrier(cmd,
                    VK12.VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK12.VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, null, null, toDst);

            VkImageBlit.Buffer region = VkImageBlit.calloc(1, stack);
            region.get(0).srcSubresource()
                    .aspectMask(VK12.VK_IMAGE_ASPECT_COLOR_BIT)
                    .mipLevel(0).baseArrayLayer(0).layerCount(1);
            region.get(0).srcOffsets(0).set(0, 0, 0);
            region.get(0).srcOffsets(1).set(srcW, srcH, 1);
            region.get(0).dstSubresource()
                    .aspectMask(VK12.VK_IMAGE_ASPECT_COLOR_BIT)
                    .mipLevel(0).baseArrayLayer(0).layerCount(1);
            // renderpearl 的 mainRenderTarget 沿用 OpenGL 底向顶（Y=0 在底部）约定并在交换链呈递时翻转；
            // Native 共享输出槽采用标准 Vulkan 顶向底（Y=0 在顶部）约定，此处由硬件 vkCmdBlitImage 零开销垂直翻转对齐
            region.get(0).dstOffsets(0).set(0, dstH, 0);
            region.get(0).dstOffsets(1).set(dstW, 0, 1);

            int blitFilter = (srcW == dstW && srcH == dstH) ? VK12.VK_FILTER_NEAREST : VK12.VK_FILTER_LINEAR;
            VK12.vkCmdBlitImage(cmd,
                    srcImage, VK12.VK_IMAGE_LAYOUT_GENERAL,
                    dstImage, VK12.VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    region, blitFilter);

            // renderpearl 全部 VulkanGpuTexture 统一保持在 VK_IMAGE_LAYOUT_GENERAL 供后续二维 UI 与交换链 blit 使用
            VkImageMemoryBarrier.Buffer toGeneral = VkImageMemoryBarrier.calloc(1, stack);
            toGeneral.get(0)
                    .sType$Default()
                    .srcAccessMask(VK12.VK_ACCESS_TRANSFER_WRITE_BIT)
                    .dstAccessMask(VK12.VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                            | VK12.VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                            | VK12.VK_ACCESS_SHADER_READ_BIT
                            | VK12.VK_ACCESS_TRANSFER_READ_BIT)
                    .oldLayout(VK12.VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
                    .newLayout(VK12.VK_IMAGE_LAYOUT_GENERAL)
                    .srcQueueFamilyIndex(VK12.VK_QUEUE_FAMILY_IGNORED)
                    .dstQueueFamilyIndex(VK12.VK_QUEUE_FAMILY_IGNORED)
                    .image(dstImage);
            toGeneral.get(0).subresourceRange()
                    .aspectMask(VK12.VK_IMAGE_ASPECT_COLOR_BIT)
                    .baseMipLevel(0).levelCount(1)
                    .baseArrayLayer(0).layerCount(1);
            VK12.vkCmdPipelineBarrier(cmd,
                    VK12.VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK12.VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                            | VK12.VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                            | VK12.VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, null, null, toGeneral);
        }
    }

    private static VulkanDevice resolveVulkanDevice() {
        GpuDevice dev = RenderSystem.getDevice();
        if (!(dev instanceof FrontendGpuDevice frontend)) return null;
        GpuDeviceBackend backend = ((FrontendGpuDeviceAccessor) frontend).pathtracer$backend();
        return (backend instanceof VulkanDevice vkDev) ? vkDev : null;
    }

    private static VulkanCommandEncoder resolveCommandEncoder(VulkanDevice vkDev) {
        CommandEncoder enc = RenderSystem.getDevice().createCommandEncoder();
        if (enc instanceof FrontendCommandEncoder fe && fe.backend() instanceof VulkanCommandEncoder vkEnc) {
            return vkEnc;
        }
        return vkDev.createCommandEncoder();
    }

    private static void failWithNativeDiagnostics(String prefix) {
        long[] counters = new long[10];
        byte[] errBytes = new byte[256];
        String nativeMsg = "";
        try {
            if (PresentBridge.available() && PresentBridge.nativeGetDiagnostics(counters, errBytes) == PresentBridge.PT_OK) {
                int len = 0;
                while (len < errBytes.length && errBytes[len] != 0) len++;
                nativeMsg = new String(errBytes, 0, len, StandardCharsets.UTF_8);
            }
        } catch (Throwable ignored) {
        }
        RendererSessionState.enterFault(nativeMsg.isEmpty() ? prefix : (prefix + " | native=" + nativeMsg));
    }
}
