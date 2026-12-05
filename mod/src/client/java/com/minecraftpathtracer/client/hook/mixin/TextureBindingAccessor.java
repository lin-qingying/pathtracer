package com.minecraftpathtracer.client.hook.mixin;

import net.minecraft.resources.Identifier;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** 零反射合法访问包私有 RenderSetup$TextureBinding.location 字段，提取实体/生物/玩家真实皮肤纹理路径。 */
@Mixin(targets = "net.minecraft.client.renderer.rendertype.RenderSetup$TextureBinding")
public interface TextureBindingAccessor {
    @Accessor("location")
    Identifier pathtracer$location();
}
