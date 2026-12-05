package com.minecraftpathtracer.client.mixin;

import java.util.LinkedHashSet;
import java.util.Set;

import com.minecraftpathtracer.client.present.UiDeviceCapabilityProbe;
import com.mojang.renderpearl.backend.vulkan.VulkanFeatureSets;
import com.mojang.renderpearl.backend.vulkan.init.FeatureSet;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

/**
 * ADR-006：游戏设备负责二维 UI 与呈现；硬件 RT 由 Native 独立设备拥有。
 * 创建期可选集合只负责请求能力，不能据此宣布实际启用或允许正式接管。
 * Vulkan 1.2 已包含 external memory/semaphore、capability 与专用分配依赖；
 * Win32 扩展仍须显式启用，binary semaphore 不需要额外 feature 位。
 */
@Mixin(VulkanFeatureSets.class)
public abstract class VulkanFeatureSetsMixin {

    @Inject(method = "optionalFeatureSets", at = @At("RETURN"), cancellable = true)
    private static void pathtracer$addSharedOutputFeatureSet(CallbackInfoReturnable<Set<FeatureSet>> cir) {
        Set<FeatureSet> merged = new LinkedHashSet<>(cir.getReturnValue());
        merged.add(new FeatureSet("UI Shared World Output", UiDeviceCapabilityProbe.SHARED_EXTENSIONS, Set.of()));
        cir.setReturnValue(Set.copyOf(merged));
    }
}
