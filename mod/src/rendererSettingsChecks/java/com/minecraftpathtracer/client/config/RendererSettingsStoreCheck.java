package com.minecraftpathtracer.client.config;

import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Arrays;

/** 验证 Schema v2 统一路径追踪配置持久化、位域打包、实时预览、冲突检测与 UTF-8 严校验。 */
public final class RendererSettingsStoreCheck {
    private static int checks;

    public static void main(String[] args) throws Exception {
        Path reports = Path.of(args[0]);
        Files.createDirectories(reports);
        Path workspace = Files.createTempDirectory(reports, "store-");
        Path path = workspace.resolve("renderer.properties");
        RendererSettingsStore store = new RendererSettingsStore(path);

        require(store.state().settings().orElseThrow().equals(RendererSettings.defaults()), "首次运行默认值");
        require(!Files.exists(path), "首次读取不隐式写文件");

        // 实时预览覆盖与清除校验
        RendererSettings preview = RendererSettings.defaults()
                .withCloudQuality(RendererSettings.CloudQuality.OFF)
                .withBloomIntensity(0.0)
                .withGodRays(false);
        store.setLivePreview(preview);
        require(store.activeSettings().equals(preview), "实时预览优先于已保存快照");
        int bits = preview.packRenderFeatureFlags();
        require((bits & RendererSettings.FLAG_VALID) != 0, "特性位域 VALID 位已置位");
        require((bits & RendererSettings.FLAG_GOD_RAYS) == 0, "关闭丁达尔光束正确反映至位域");
        require(((bits >> RendererSettings.SHIFT_CLOUD_QUALITY) & 3) == 0, "关闭体积云正确反映至位域");
        require(((bits >> RendererSettings.SHIFT_BLOOM_U8) & 0xFF) == 0, "关闭光学辉光正确反映至位域");
        store.clearLivePreview();
        require(store.activeSettings().equals(RendererSettings.defaults()), "清除预览后立即回滚已保存快照");

        // 5 档画质预设与独立开关保留校验
        RendererSettings configured = RendererSettings.defaults()
                .withAutomaticReports(false)
                .withExposureCompensation(0.5)
                .withPreset(RendererSettings.QualityPreset.HIGH);
        require(!configured.automaticReports() && configured.exposureCompensation() == 0.5, "预设保留独立诊断与曝光设置");
        require(configured.preset() == RendererSettings.QualityPreset.HIGH, "识别高画质预设");
        require(configured.cloudQuality() == RendererSettings.CloudQuality.HIGH, "高画质预设解锁半分辨率高云");
        require(configured.shadowQuality() == RendererSettings.ShadowQuality.HIGH, "高画质预设解锁 128m 高质阴影");
        require(configured.denoiserQuality() == RendererSettings.DenoiserQuality.BALANCED, "高画质预设启用均衡 3 轮 NRD");

        var cycle = RendererSettings.QualityPreset.PERFORMANCE;
        for (int i = 0; i < 10; i++) {
            cycle = cycle.nextApplicable();
            require(cycle != RendererSettings.QualityPreset.CUSTOM, "预设循环不能卡在空的自定义转换");
        }
        require(cycle == RendererSettings.QualityPreset.PERFORMANCE, "预设多轮循环回到性能优先方案");
        require(RendererSettings.QualityPreset.CUSTOM.nextApplicable() == RendererSettings.QualityPreset.PERFORMANCE, "自定义参数可重新选择实际预设");

        long oldRevision = store.state().revision();
        store.save(configured, oldRevision);
        require(new RendererSettingsStore(path).state().settings().orElseThrow().equals(configured), "保存后重读一致");
        require(Files.readString(path, StandardCharsets.UTF_8).contains("独立配置"), "文件按 UTF-8 保存中文说明");
        byte[] savedBytes = Files.readAllBytes(path);
        ioFailure(() -> store.save(RendererSettings.defaults(), oldRevision), "拒绝旧编辑版本");
        require(Arrays.equals(savedBytes, Files.readAllBytes(path)), "拒绝冲突后原文件不变");

        Files.writeString(path, golden().replace("schemaVersion=2", "schemaVersion=9"), StandardCharsets.UTF_8);
        ioFailure(() -> store.save(configured, store.state().revision()), "检测页面外修改");
        var invalid = store.reload();
        require(!invalid.valid() && invalid.error().isPresent(), "不支持的版本发布明确错误");
        byte[] broken = Files.readAllBytes(path);
        ioFailure(() -> store.save(RendererSettings.defaults(), invalid.revision()), "无效配置禁止直接保存");
        require(Arrays.equals(broken, Files.readAllBytes(path)), "损坏文件不被默认值自动覆盖");
        store.restoreDefaults(invalid.revision());
        require(new RendererSettingsStore(path).state().valid(), "明确恢复默认后文件可读");

        Files.writeString(path, golden().replace("atmosphere.godRays=true", "atmosphere.godRays=yes"), StandardCharsets.UTF_8);
        require(!store.reload().valid(), "非法布尔值不隐式转换为 false");
        Files.writeString(path, golden() + "unrecognized.field=1\n", StandardCharsets.UTF_8);
        require(!store.reload().valid(), "拒绝未知字段");
        Files.writeString(path, golden().replace("quality.samplesPerPixel=1", "quality.samplesPerPixel=3"), StandardCharsets.UTF_8);
        require(!store.reload().valid(), "拒绝不支持的采样值");
        Files.writeString(path, golden().replace("post.exposureCompensation=0.0", "post.exposureCompensation=NaN"), StandardCharsets.UTF_8);
        require(!store.reload().valid(), "拒绝非有限数值");
        Files.writeString(path, golden().replace("post.bloomIntensity=1.0", "post.bloomIntensity=2.5"), StandardCharsets.UTF_8);
        require(!store.reload().valid(), "拒绝越界辉光强度");
        Files.write(path, new byte[] {(byte) 0xc3, 0x28});
        require(!store.reload().valid(), "拒绝非法 UTF-8，避免乱码替换");
        require(Arrays.equals(Files.readAllBytes(path), new byte[] {(byte) 0xc3, 0x28}), "非法编码文件保持原字节");

        Files.writeString(path, golden(), StandardCharsets.UTF_8);
        require(store.reload().settings().orElseThrow().equals(RendererSettings.defaults()), "读取独立固定格式样本");
        require(RendererSettings.ResolutionScale.TWO_THIRDS.scaledExtent(1080) == 720, "精确内部比例");
        require(RendererSettings.ResolutionScale.TWO_THIRDS.scaledExtent(0) == 0, "最小化零尺寸不伪造分辨率");
        try (var files = Files.list(workspace)) {
            require(files.noneMatch(file -> file.getFileName().toString().endsWith(".tmp")), "无残留原子写入暂存文件");
        }
        Files.writeString(reports.resolve("checks.txt"), "PASS: " + checks + " independent renderer configuration checks\n", StandardCharsets.UTF_8);
        System.out.println("PASS: " + checks + " renderer configuration checks");
    }

    private static String golden() {
        return "schemaVersion=2\n"
                + "quality.resolutionScale=FULL\n"
                + "quality.samplesPerPixel=1\n"
                + "quality.maximumBounces=6\n"
                + "quality.denoiserQuality=FAST\n"
                + "quality.radianceCache=true\n"
                + "atmosphere.cloudQuality=MEDIUM\n"
                + "atmosphere.godRays=true\n"
                + "atmosphere.weatherEffects=true\n"
                + "atmosphere.dimensionAtmosphere=true\n"
                + "lighting.coloredGlassGi=true\n"
                + "lighting.shadowQuality=PERFORMANCE\n"
                + "lighting.contactAo=true\n"
                + "lighting.microRelief=true\n"
                + "lighting.waterCaustics=true\n"
                + "lighting.emissiveAntiPollution=true\n"
                + "lighting.portalAndFireFx=true\n"
                + "post.bloomIntensity=1.0\n"
                + "post.exposureCompensation=0.0\n"
                + "post.sharpening=0.2\n"
                + "interface.showPerfHud=false\n"
                + "diagnostics.automaticReports=true\n";
    }

    private static void require(boolean condition, String label) {
        if (!condition) throw new AssertionError(label);
        checks++;
    }

    private static void ioFailure(IoOperation operation, String label) throws Exception {
        try { operation.run(); } catch (IOException expected) { checks++; return; }
        throw new AssertionError(label);
    }

    @FunctionalInterface
    private interface IoOperation { void run() throws IOException; }
}
