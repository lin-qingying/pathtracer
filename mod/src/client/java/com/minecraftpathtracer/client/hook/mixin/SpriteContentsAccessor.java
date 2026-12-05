package com.minecraftpathtracer.client.hook.mixin;

import com.mojang.blaze3d.platform.NativeImage;
import net.minecraft.client.renderer.texture.SpriteContents;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

/** 读取原版资源包已解码的 CPU 端精灵像素（零 GPU 回读），供 Native TextureAtlas 上传。 */
@Mixin(SpriteContents.class)
public interface SpriteContentsAccessor {
    @Accessor("originalImage")
    NativeImage pathtracer$originalImage();
}
