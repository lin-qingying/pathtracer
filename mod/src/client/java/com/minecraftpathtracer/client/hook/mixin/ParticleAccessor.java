package com.minecraftpathtracer.client.hook.mixin;

import net.minecraft.client.particle.Particle;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.gen.Accessor;

@Mixin(Particle.class)
public interface ParticleAccessor {
    @Accessor("x")  double pathtracer$x();
    @Accessor("y")  double pathtracer$y();
    @Accessor("z")  double pathtracer$z();
    @Accessor("xo") double pathtracer$xo();
    @Accessor("yo") double pathtracer$yo();
    @Accessor("zo") double pathtracer$zo();
    @Accessor("bbWidth") float pathtracer$bbWidth();
    @Accessor("removed") boolean pathtracer$removed();
}
