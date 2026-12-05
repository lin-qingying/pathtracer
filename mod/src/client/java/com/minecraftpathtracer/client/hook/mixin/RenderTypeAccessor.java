package com.minecraftpathtracer.client.hook.mixin;

import net.minecraft.client.renderer.rendertype.RenderSetup;
import net.minecraft.client.renderer.rendertype.RenderType;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** 读取 MC 26.3 RenderType 内部的 RenderSetup，用于零反射开销提取实体与方块实体的真实绑定贴图。 */
@Mixin(RenderType.class)
public interface RenderTypeAccessor {
    @Accessor("state")
    RenderSetup pathtracer$state();
}
