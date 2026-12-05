package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.bridge.PresentBridge;
import com.minecraftpathtracer.client.config.RendererSettings;
import com.minecraftpathtracer.client.config.RendererSettingsStore;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import net.minecraft.client.DeltaTracker;
import net.minecraft.client.Minecraft;
import net.minecraft.client.gui.Font;
import net.minecraft.client.gui.GuiGraphicsExtractor;
import net.minecraft.client.gui.Hud;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 故障态二维 HUD 显式诊断覆盖屏 + 运行态实时设备/画质状态条（受配置页 showDeviceDetails 控制）。
 */
@Mixin(Hud.class)
public abstract class FaultBannerHudMixin {
    private static final long[] hudDiag = new long[10];
    private static final byte[] hudErr = new byte[32];
    private static long lastQueryNs = 0L;
    private static String cachedStatusLine = "";

    @Inject(method = "extractRenderState", at = @At("TAIL"))
    private void pathtracer$renderFaultOrTelemetryOverlay(
            GuiGraphicsExtractor graphics, DeltaTracker deltaTracker, CallbackInfo ci) {
        if (graphics == null) return;
        Minecraft mc = Minecraft.getInstance();
        Font font = mc.font;
        if (font == null) return;

        if (RendererSessionState.isFaulted()) {
            int x = 16;
            int y = 16;
            int w = Math.max(360, mc.getWindow().getGuiScaledWidth() - 32);
            int h = 68;
            graphics.fill(x - 2, y - 2, x + w + 2, y + h + 2, 0xFFE53935);
            graphics.fill(x, y, x + w, y + h, 0xEE2B0B0E);
            graphics.text(font, "[PathTracer FAULTED] 硬件路径追踪渲染会话已停止（严禁自动回退原版）",
                    x + 10, y + 10, 0xFFFFCDD2);
            String reason = RendererSessionState.faultReason();
            if (reason.length() > 96) reason = reason.substring(0, 96) + "...";
            graphics.text(font, "原因: " + reason, x + 10, y + 28, 0xFFFFFFFF);
            graphics.text(font, "请检查显卡驱动、Vulkan 扩展与 latest.log 诊断详情后重启会话。",
                    x + 10, y + 46, 0xFFFFE082);
            return;
        }

        if (RendererSessionState.isActive()) {
            RendererSettings s = RendererSettingsStore.instance().activeSettings();
            if (!s.showPerfHud()) return;
            long now = System.nanoTime();
            if (now - lastQueryNs > 250_000_000L) {
                lastQueryNs = now;
                if (PresentBridge.nativeGetDiagnostics(hudDiag, hudErr) == PresentBridge.PT_OK) {
                    int outW = mc.getWindow().getWidth();
                    int outH = mc.getWindow().getHeight();
                    int rW = s.resolutionScale().scaledExtent(outW);
                    int rH = s.resolutionScale().scaledExtent(outH);
                    int guiW = mc.getWindow().getGuiScaledWidth();
                    if (guiW < 520) {
                        cachedStatusLine = String.format(
                                "PT %dx%d | %d FPS | %dMiB",
                                outW, outH, mc.getFps(), hudDiag[8] / (1024 * 1024));
                    } else {
                        cachedStatusLine = String.format(
                                "PT RT+NRD+FSR2 | %dx%d->%dx%d | %d FPS | VRAM %d/%dMiB",
                                rW, rH, outW, outH, mc.getFps(),
                                hudDiag[8] / (1024 * 1024), hudDiag[9] / (1024 * 1024));
                    }
                }
            }
            if (!cachedStatusLine.isEmpty()) {
                int guiW = mc.getWindow().getGuiScaledWidth();
                int maxW = Math.max(120, guiW - 12);
                int tw = Math.min(font.width(cachedStatusLine) + 10, maxW);
                // 停靠右上角，彻底避开 MC 原版左上角 FPS / F3 调试文本，零重叠！
                int x = Math.max(6, guiW - tw - 6);
                graphics.fill(x, 6, x + tw, 19, 0x77000000);
                graphics.text(font, cachedStatusLine, x + 5, 9, 0xFFE0F7FA);
            }
        }
    }
}
