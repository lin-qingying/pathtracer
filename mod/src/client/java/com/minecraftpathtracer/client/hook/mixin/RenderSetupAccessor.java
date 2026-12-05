package com.minecraftpathtracer.client.hook.mixin;

import net.minecraft.client.renderer.rendertype.RenderSetup;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

import java.util.Map;

/** 读取 MC 26.3 RenderSetup 内部的纹理绑定表（Sampler0 等）。 */
@Mixin(RenderSetup.class)
public interface RenderSetupAccessor {
    @Accessor("textures")
    Map<String, ?> pathtracer$textures();
}
