package com.minecraftpathtracer.client.hook.mixin;

import net.minecraft.client.gui.screens.Screen;
import net.minecraft.client.gui.screens.options.OptionsSubScreen;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** 读取 OptionsSubScreen.lastScreen，以便重定向原版 VideoSettingsScreen 时完整保留返回栈。 */
@Mixin(OptionsSubScreen.class)
public interface OptionsSubScreenAccessor {
    @Accessor("lastScreen")
    Screen pathtracer$lastScreen();
}
