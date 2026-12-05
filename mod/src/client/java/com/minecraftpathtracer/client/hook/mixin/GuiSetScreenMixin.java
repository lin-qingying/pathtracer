package com.minecraftpathtracer.client.hook.mixin;

import com.minecraftpathtracer.client.ui.UnifiedVideoSettingsScreen;
import net.minecraft.client.Minecraft;
import net.minecraft.client.gui.Gui;
import net.minecraft.client.gui.screens.Screen;
import net.minecraft.client.gui.screens.options.VideoSettingsScreen;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.ModifyVariable;

/**
 * 完全接管原版视频设置页入口：任何打开 VideoSettingsScreen 的路径均直接进入统一重写的
 * UnifiedVideoSettingsScreen，不再保留独立的“渲染器设置”二级按钮入口。
 */
@Mixin(Gui.class)
public abstract class GuiSetScreenMixin {
    @ModifyVariable(method = "setScreen", at = @At("HEAD"), argsOnly = true)
    private Screen pathtracer$replaceVideoSettingsScreen(Screen screen) {
        if (screen != null && screen.getClass() == VideoSettingsScreen.class) {
            Screen parent = ((OptionsSubScreenAccessor) screen).pathtracer$lastScreen();
            return new UnifiedVideoSettingsScreen(parent, Minecraft.getInstance().options);
        }
        return screen;
    }
}
