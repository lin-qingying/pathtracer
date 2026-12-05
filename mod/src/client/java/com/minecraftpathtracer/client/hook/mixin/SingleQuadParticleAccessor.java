package com.minecraftpathtracer.client.hook.mixin;

import net.minecraft.client.particle.SingleQuadParticle;
import net.minecraft.client.renderer.texture.TextureAtlasSprite;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;
import org.spongepowered.asm.mixin.gen.Invoker;

/** 读取原版 SingleQuadParticle 的真实精灵贴图、子 UV（支持破坏方块碎屑 4x4 子纹理）、颜色与尺寸。 */
@Mixin(SingleQuadParticle.class)
public interface SingleQuadParticleAccessor {
    @Accessor("sprite")
    TextureAtlasSprite pathtracer$sprite();

    @Accessor("rCol")
    float pathtracer$rCol();

    @Accessor("gCol")
    float pathtracer$gCol();

    @Accessor("bCol")
    float pathtracer$bCol();

    @Accessor("alpha")
    float pathtracer$alpha();

    @Invoker("getU0")
    float pathtracer$u0();

    @Invoker("getU1")
    float pathtracer$u1();

    @Invoker("getV0")
    float pathtracer$v0();

    @Invoker("getV1")
    float pathtracer$v1();
}
