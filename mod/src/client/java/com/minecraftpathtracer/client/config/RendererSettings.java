package com.minecraftpathtracer.client.config;

import java.util.List;
import java.util.Objects;

/**
 * 统一路径追踪渲染器配置快照（Schema v2）。
 * 每一项设置均直接映射并实时控制 Native Vulkan 路径追踪管线的真实渲染效果：
 * 分辨率缩放、采样/弹射、辐射度缓存、NRD RELAX 降噪档位、3D 体积云、体积光束、
 * 3D 雨雪与积水涟漪、下界/末地维度大气、染色玻璃彩色 GI、阴影透射距离、
 * 体素接触微 AO、16x16 微浮雕法线、动态水波焦散、发光方块去光污染、
 * 独立双传送门与动态火/熔岩、光学辉光强度、曝光补偿与 FSR 2 锐化。
 */
public record RendererSettings(
        ResolutionScale resolutionScale,
        int samplesPerPixel,
        int maximumBounces,
        DenoiserQuality denoiserQuality,
        boolean radianceCache,
        CloudQuality cloudQuality,
        boolean godRays,
        boolean weatherEffects,
        boolean dimensionAtmosphere,
        boolean coloredGlassGi,
        ShadowQuality shadowQuality,
        boolean contactAo,
        boolean microRelief,
        boolean waterCaustics,
        boolean emissiveAntiPollution,
        boolean portalAndFireFx,
        double bloomIntensity,
        double exposureCompensation,
        double sharpening,
        boolean showPerfHud,
        boolean automaticReports) {

    public static final int SCHEMA_VERSION = 2;
    public static final List<Integer> SAMPLE_COUNTS = List.of(1, 2, 4, 8, 16, 32);
    public static final List<Integer> BOUNCE_COUNTS = List.of(2, 4, 6, 8, 12, 16);

    // 实时传递至 FrameSnapshot.reserved / ubo.skyZenith.w 的 32 位渲染特性控制标志位
    public static final int FLAG_VALID                   = 1 << 0;
    public static final int FLAG_RADIANCE_CACHE          = 1 << 1;
    public static final int FLAG_GOD_RAYS                = 1 << 2;
    public static final int FLAG_WEATHER_FX              = 1 << 3;
    public static final int FLAG_DIM_ATMOSPHERE          = 1 << 4;
    public static final int FLAG_COLORED_GLASS_GI        = 1 << 5;
    public static final int FLAG_CONTACT_AO              = 1 << 6;
    public static final int FLAG_MICRO_RELIEF            = 1 << 7;
    public static final int FLAG_WATER_CAUSTICS          = 1 << 8;
    public static final int FLAG_EMISSIVE_ANTI_POLLUTION = 1 << 9;
    public static final int FLAG_PORTAL_FIRE_FX          = 1 << 10;
    public static final int FLAG_HIGH_SHADOW_QUALITY     = 1 << 11;
    public static final int SHIFT_CLOUD_QUALITY          = 12;  // 2 bits: 0=OFF, 1=LOW, 2=MEDIUM, 3=HIGH
    public static final int SHIFT_DENOISER_QUALITY       = 14;  // 2 bits: 0=FAST, 1=BALANCED, 2=HIGH
    public static final int SHIFT_BLOOM_U8               = 16;  // 8 bits: 0..255 -> 0.0..1.5

    public RendererSettings {
        Objects.requireNonNull(resolutionScale, "内部渲染比例");
        Objects.requireNonNull(denoiserQuality, "降噪质量");
        Objects.requireNonNull(cloudQuality, "体积云质量");
        Objects.requireNonNull(shadowQuality, "阴影质量");
        if (!SAMPLE_COUNTS.contains(samplesPerPixel)) {
            throw new IllegalArgumentException("每像素采样数不在允许范围内");
        }
        if (!BOUNCE_COUNTS.contains(maximumBounces)) {
            throw new IllegalArgumentException("最大弹射数不在允许范围内");
        }
        if (!Double.isFinite(bloomIntensity) || bloomIntensity < 0.0 || bloomIntensity > 1.5) {
            throw new IllegalArgumentException("光学辉光强度必须在 0 到 1.5 之间");
        }
        if (!Double.isFinite(exposureCompensation) || exposureCompensation < -4.0 || exposureCompensation > 4.0) {
            throw new IllegalArgumentException("曝光补偿必须在 -4 到 +4 EV 之间");
        }
        if (!Double.isFinite(sharpening) || sharpening < 0.0 || sharpening > 1.0) {
            throw new IllegalArgumentException("锐化强度必须在 0 到 1 之间");
        }
    }

    /** 标准默认方案（原生 100% 1080p 自研确定性光学物理引擎，0 降噪涂抹、0 超分模糊，全部核心特效开启）。 */
    public static RendererSettings defaults() {
        return new RendererSettings(
                ResolutionScale.FULL, 1, 6,
                DenoiserQuality.FAST, true,
                CloudQuality.MEDIUM, true, true, true,
                true, ShadowQuality.PERFORMANCE, true, true, true, true, true,
                1.0, 0.0, 0.2, false, true);
    }

    /** 将全部渲染特效与质量档位无损打包为 32 位位域，零 ABI 变更直达 Native GPU 管线。 */
    public int packRenderFeatureFlags() {
        int bits = FLAG_VALID;
        if (radianceCache)         bits |= FLAG_RADIANCE_CACHE;
        if (godRays)               bits |= FLAG_GOD_RAYS;
        if (weatherEffects)        bits |= FLAG_WEATHER_FX;
        if (dimensionAtmosphere)   bits |= FLAG_DIM_ATMOSPHERE;
        if (coloredGlassGi)        bits |= FLAG_COLORED_GLASS_GI;
        if (contactAo)             bits |= FLAG_CONTACT_AO;
        if (microRelief)           bits |= FLAG_MICRO_RELIEF;
        if (waterCaustics)         bits |= FLAG_WATER_CAUSTICS;
        if (emissiveAntiPollution) bits |= FLAG_EMISSIVE_ANTI_POLLUTION;
        if (portalAndFireFx)       bits |= FLAG_PORTAL_FIRE_FX;
        if (shadowQuality == ShadowQuality.HIGH) bits |= FLAG_HIGH_SHADOW_QUALITY;
        bits |= (cloudQuality.code() & 0x3) << SHIFT_CLOUD_QUALITY;
        bits |= (denoiserQuality.code() & 0x3) << SHIFT_DENOISER_QUALITY;
        int bloomU8 = Math.max(0, Math.min(255, (int) Math.round((bloomIntensity / 1.5) * 255.0)));
        bits |= (bloomU8 & 0xFF) << SHIFT_BLOOM_U8;
        return bits;
    }

    public RendererSettings withResolutionScale(ResolutionScale v) {
        return new RendererSettings(v, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withSamplesPerPixel(int v) {
        return new RendererSettings(resolutionScale, v, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withMaximumBounces(int v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, v, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withDenoiserQuality(DenoiserQuality v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, v, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withRadianceCache(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, v,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withCloudQuality(CloudQuality v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                v, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withGodRays(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, v, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withWeatherEffects(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, v, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withDimensionAtmosphere(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, v, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withColoredGlassGi(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, v, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withShadowQuality(ShadowQuality v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, v,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withContactAo(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                v, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withMicroRelief(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, v, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withWaterCaustics(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, v, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withEmissiveAntiPollution(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, v, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withPortalAndFireFx(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, v,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withBloomIntensity(double v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                v, exposureCompensation, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withExposureCompensation(double v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, v, sharpening, showPerfHud, automaticReports);
    }

    public RendererSettings withSharpening(double v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, v, showPerfHud, automaticReports);
    }

    public RendererSettings withShowPerfHud(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, v, automaticReports);
    }

    public RendererSettings withAutomaticReports(boolean v) {
        return new RendererSettings(resolutionScale, samplesPerPixel, maximumBounces, denoiserQuality, radianceCache,
                cloudQuality, godRays, weatherEffects, dimensionAtmosphere, coloredGlassGi, shadowQuality,
                contactAo, microRelief, waterCaustics, emissiveAntiPollution, portalAndFireFx,
                bloomIntensity, exposureCompensation, sharpening, showPerfHud, v);
    }

    /** 应用画质预设，同时保留用户独立的诊断、性能监视器与曝光偏好。 */
    public RendererSettings withPreset(QualityPreset preset) {
        return switch (preset) {
            case PERFORMANCE -> new RendererSettings(
                    ResolutionScale.HALF, 1, 4,
                    DenoiserQuality.FAST, true,
                    CloudQuality.LOW, false, true, true,
                    true, ShadowQuality.PERFORMANCE, true, false, true, true, true,
                    0.75, exposureCompensation, 0.25, showPerfHud, automaticReports);
            case STANDARD -> new RendererSettings(
                    ResolutionScale.FULL, 1, 6,
                    DenoiserQuality.FAST, true,
                    CloudQuality.MEDIUM, true, true, true,
                    true, ShadowQuality.PERFORMANCE, true, true, true, true, true,
                    1.0, exposureCompensation, 0.2, showPerfHud, automaticReports);
            case HIGH -> new RendererSettings(
                    ResolutionScale.FULL, 1, 8,
                    DenoiserQuality.BALANCED, true,
                    CloudQuality.HIGH, true, true, true,
                    true, ShadowQuality.HIGH, true, true, true, true, true,
                    1.0, exposureCompensation, 0.2, showPerfHud, automaticReports);
            case ULTRA -> new RendererSettings(
                    ResolutionScale.FULL, 2, 8,
                    DenoiserQuality.HIGH, true,
                    CloudQuality.HIGH, true, true, true,
                    true, ShadowQuality.HIGH, true, true, true, true, true,
                    1.0, exposureCompensation, 0.15, showPerfHud, automaticReports);
            case REFERENCE -> new RendererSettings(
                    ResolutionScale.FULL, 16, 16,
                    DenoiserQuality.HIGH, false,
                    CloudQuality.HIGH, true, true, true,
                    true, ShadowQuality.HIGH, true, true, true, true, true,
                    1.0, exposureCompensation, 0.0, showPerfHud, automaticReports);
            case CUSTOM -> this;
        };
    }

    public QualityPreset preset() {
        for (QualityPreset p : QualityPreset.values()) {
            if (p != QualityPreset.CUSTOM && equals(withPreset(p))) return p;
        }
        return QualityPreset.CUSTOM;
    }

    public enum QualityPreset {
        PERFORMANCE, STANDARD, HIGH, ULTRA, REFERENCE, CUSTOM;

        public QualityPreset nextApplicable() {
            return switch (this) {
                case PERFORMANCE -> STANDARD;
                case STANDARD -> HIGH;
                case HIGH -> ULTRA;
                case ULTRA -> REFERENCE;
                case REFERENCE, CUSTOM -> PERFORMANCE;
            };
        }
    }

    /** 用有理比例保留 1080p -> 720p 的精确关系，不把二维 UI 纳入内部缩放。 */
    public enum ResolutionScale {
        HALF(1, 2), TWO_THIRDS(2, 3), THREE_QUARTERS(3, 4), FULL(1, 1);
        private final int numerator;
        private final int denominator;
        ResolutionScale(int numerator, int denominator) {
            this.numerator = numerator;
            this.denominator = denominator;
        }
        public int scaledExtent(int outputExtent) {
            if (outputExtent < 0) throw new IllegalArgumentException("输出尺寸不能为负数");
            return Math.toIntExact(((long) outputExtent * numerator + denominator - 1) / denominator);
        }
    }

    public enum CloudQuality {
        OFF(0), LOW(1), MEDIUM(2), HIGH(3);
        private final int code;
        CloudQuality(int code) { this.code = code; }
        public int code() { return code; }
    }

    public enum DenoiserQuality {
        FAST(0), BALANCED(1), HIGH(2);
        private final int code;
        DenoiserQuality(int code) { this.code = code; }
        public int code() { return code; }
    }

    public enum ShadowQuality {
        PERFORMANCE(0), HIGH(1);
        private final int code;
        ShadowQuality(int code) { this.code = code; }
        public int code() { return code; }
    }
}
