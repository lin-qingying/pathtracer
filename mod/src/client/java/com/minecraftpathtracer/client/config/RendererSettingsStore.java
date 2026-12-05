package com.minecraftpathtracer.client.config;

import com.minecraftpathtracer.client.PathTracerClient;
import java.io.IOException;
import java.io.StringReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.HexFormat;
import java.util.Optional;
import java.util.Properties;
import java.util.Set;

/**
 * 配置文件唯一所有者：UTF-8、严格版本/字段校验、同目录原子替换、编辑版本冲突检测，
 * 以及供统一视频设置页使用的零持久化实时预览覆盖通道（离开取消时自动回滚至已保存快照）。
 */
public final class RendererSettingsStore {
    private static final Set<String> KEYS = Set.of(
            "schemaVersion",
            "quality.resolutionScale",
            "quality.samplesPerPixel",
            "quality.maximumBounces",
            "quality.denoiserQuality",
            "quality.radianceCache",
            "atmosphere.cloudQuality",
            "atmosphere.godRays",
            "atmosphere.weatherEffects",
            "atmosphere.dimensionAtmosphere",
            "lighting.coloredGlassGi",
            "lighting.shadowQuality",
            "lighting.contactAo",
            "lighting.microRelief",
            "lighting.waterCaustics",
            "lighting.emissiveAntiPollution",
            "lighting.portalAndFireFx",
            "post.bloomIntensity",
            "post.exposureCompensation",
            "post.sharpening",
            "interface.showPerfHud",
            "diagnostics.automaticReports");

    private static RendererSettingsStore instance;
    private final Path path;
    private volatile State state;
    private volatile RendererSettings livePreview;
    private String diskFingerprint;
    private long revision;

    public record State(Optional<RendererSettings> settings, Optional<String> error, Path path, long revision) {
        public boolean valid() { return settings.isPresent(); }
    }

    RendererSettingsStore(Path path) {
        this.path = path.toAbsolutePath();
        reload();
    }

    public static synchronized void initialize(Path configDirectory) {
        if (instance != null) throw new IllegalStateException("渲染器配置存储已经初始化");
        instance = new RendererSettingsStore(configDirectory.resolve("minecraft-pathtracer.properties"));
    }

    public static synchronized RendererSettingsStore instance() {
        if (instance == null) throw new IllegalStateException("渲染器配置存储尚未初始化");
        return instance;
    }

    /** 自动诊断开关只影响落盘；设备能力始终查询，专项探针仍强制输出证据。 */
    public static synchronized boolean automaticReportsEnabled() {
        if (instance == null) return false;
        return instance.state.settings().map(RendererSettings::automaticReports).orElse(false);
    }

    public synchronized State state() { return state; }

    /** 设置实时预览草稿（仅影响实时画面，不写入磁盘；关闭/取消页面时清除）。 */
    public void setLivePreview(RendererSettings preview) {
        this.livePreview = preview;
    }

    /** 清除实时预览草稿，画面立即回到已保存配置。 */
    public void clearLivePreview() {
        this.livePreview = null;
    }

    /** 获取当前生效渲染配置：若视频设置页正在实时预览草稿则优先返回预览值，否则返回已保存配置。 */
    public RendererSettings activeSettings() {
        RendererSettings preview = this.livePreview;
        if (preview != null) return preview;
        return state.settings().orElseGet(RendererSettings::defaults);
    }

    public synchronized State reload() {
        revision++;
        try {
            if (Files.notExists(path)) {
                diskFingerprint = "absent";
                state = new State(Optional.of(RendererSettings.defaults()), Optional.empty(), path, revision);
            } else {
                byte[] bytes = Files.readAllBytes(path);
                diskFingerprint = fingerprint(bytes);
                Properties values = new Properties();
                values.load(new StringReader(StandardCharsets.UTF_8.newDecoder()
                        .onMalformedInput(java.nio.charset.CodingErrorAction.REPORT)
                        .onUnmappableCharacter(java.nio.charset.CodingErrorAction.REPORT)
                        .decode(java.nio.ByteBuffer.wrap(bytes)).toString()));
                RendererSettings settings = decode(values);
                state = new State(Optional.of(settings), Optional.empty(), path, revision);
            }
        } catch (IOException | IllegalArgumentException error) {
            state = new State(Optional.empty(), Optional.of(error.getMessage() == null ? error.toString() : error.getMessage()), path, revision);
            PathTracerClient.LOGGER.error("[config] 渲染器配置读取失败，保留原文件 {}", path, error);
        }
        return state;
    }

    public synchronized State save(RendererSettings candidate, long expectedRevision) throws IOException {
        if (!state.valid()) throw new IOException("当前配置无效；请显式恢复默认值或修正原文件后重新加载");
        checkRevision(expectedRevision);
        write(candidate);
        return state;
    }

    /** 只由配置页的明确恢复确认触发；读取失败绝不自动调用该入口。 */
    public synchronized State restoreDefaults(long expectedRevision) throws IOException {
        checkRevision(expectedRevision);
        write(RendererSettings.defaults());
        return state;
    }

    private void checkRevision(long expected) throws IOException {
        if (expected != revision) throw new IOException("配置已在其他页面修改，请重新加载");
        String actual = Files.notExists(path) ? "absent" : fingerprint(Files.readAllBytes(path));
        if (diskFingerprint == null || !actual.equals(diskFingerprint)) {
            throw new IOException("配置文件已在页面外修改，请重新加载后再保存");
        }
    }

    private void write(RendererSettings settings) throws IOException {
        Files.createDirectories(path.getParent());
        Path temporary = Files.createTempFile(path.getParent(), "minecraft-pathtracer-", ".tmp");
        try {
            Properties values = encode(settings);
            try (var writer = Files.newBufferedWriter(temporary, StandardCharsets.UTF_8)) {
                writer.write("# Minecraft Path Tracer 独立配置（Schema v2）；所有选项均实时控制硬件路径追踪管线\n");
                values.store(writer, null);
            }
            byte[] bytes = Files.readAllBytes(temporary);
            Files.move(temporary, path, StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING);
            diskFingerprint = fingerprint(bytes);
            revision++;
            state = new State(Optional.of(settings), Optional.empty(), path, revision);
            PathTracerClient.LOGGER.info("[config] 渲染器配置已保存 {}", path);
        } finally {
            Files.deleteIfExists(temporary);
        }
    }

    static Properties encode(RendererSettings s) {
        Properties v = new Properties();
        v.setProperty("schemaVersion", Integer.toString(RendererSettings.SCHEMA_VERSION));
        v.setProperty("quality.resolutionScale", s.resolutionScale().name());
        v.setProperty("quality.samplesPerPixel", Integer.toString(s.samplesPerPixel()));
        v.setProperty("quality.maximumBounces", Integer.toString(s.maximumBounces()));
        v.setProperty("quality.denoiserQuality", s.denoiserQuality().name());
        v.setProperty("quality.radianceCache", Boolean.toString(s.radianceCache()));
        v.setProperty("atmosphere.cloudQuality", s.cloudQuality().name());
        v.setProperty("atmosphere.godRays", Boolean.toString(s.godRays()));
        v.setProperty("atmosphere.weatherEffects", Boolean.toString(s.weatherEffects()));
        v.setProperty("atmosphere.dimensionAtmosphere", Boolean.toString(s.dimensionAtmosphere()));
        v.setProperty("lighting.coloredGlassGi", Boolean.toString(s.coloredGlassGi()));
        v.setProperty("lighting.shadowQuality", s.shadowQuality().name());
        v.setProperty("lighting.contactAo", Boolean.toString(s.contactAo()));
        v.setProperty("lighting.microRelief", Boolean.toString(s.microRelief()));
        v.setProperty("lighting.waterCaustics", Boolean.toString(s.waterCaustics()));
        v.setProperty("lighting.emissiveAntiPollution", Boolean.toString(s.emissiveAntiPollution()));
        v.setProperty("lighting.portalAndFireFx", Boolean.toString(s.portalAndFireFx()));
        v.setProperty("post.bloomIntensity", Double.toString(s.bloomIntensity()));
        v.setProperty("post.exposureCompensation", Double.toString(s.exposureCompensation()));
        v.setProperty("post.sharpening", Double.toString(s.sharpening()));
        v.setProperty("interface.showPerfHud", Boolean.toString(s.showPerfHud()));
        v.setProperty("diagnostics.automaticReports", Boolean.toString(s.automaticReports()));
        return v;
    }

    static RendererSettings decode(Properties v) {
        if (!v.stringPropertyNames().equals(KEYS)) {
            throw new IllegalArgumentException("配置字段缺失或包含未知字段");
        }
        if (!Integer.toString(RendererSettings.SCHEMA_VERSION).equals(v.getProperty("schemaVersion"))) {
            throw new IllegalArgumentException("不支持的渲染器配置版本：" + v.getProperty("schemaVersion"));
        }
        return new RendererSettings(
                RendererSettings.ResolutionScale.valueOf(v.getProperty("quality.resolutionScale")),
                Integer.parseInt(v.getProperty("quality.samplesPerPixel")),
                Integer.parseInt(v.getProperty("quality.maximumBounces")),
                RendererSettings.DenoiserQuality.valueOf(v.getProperty("quality.denoiserQuality")),
                booleanValue(v, "quality.radianceCache"),
                RendererSettings.CloudQuality.valueOf(v.getProperty("atmosphere.cloudQuality")),
                booleanValue(v, "atmosphere.godRays"),
                booleanValue(v, "atmosphere.weatherEffects"),
                booleanValue(v, "atmosphere.dimensionAtmosphere"),
                booleanValue(v, "lighting.coloredGlassGi"),
                RendererSettings.ShadowQuality.valueOf(v.getProperty("lighting.shadowQuality")),
                booleanValue(v, "lighting.contactAo"),
                booleanValue(v, "lighting.microRelief"),
                booleanValue(v, "lighting.waterCaustics"),
                booleanValue(v, "lighting.emissiveAntiPollution"),
                booleanValue(v, "lighting.portalAndFireFx"),
                Double.parseDouble(v.getProperty("post.bloomIntensity")),
                Double.parseDouble(v.getProperty("post.exposureCompensation")),
                Double.parseDouble(v.getProperty("post.sharpening")),
                booleanValue(v, "interface.showPerfHud"),
                booleanValue(v, "diagnostics.automaticReports"));
    }

    private static boolean booleanValue(Properties values, String key) {
        String value = values.getProperty(key);
        if (!"true".equals(value) && !"false".equals(value)) {
            throw new IllegalArgumentException(key + " 必须为 true 或 false");
        }
        return "true".equals(value);
    }

    private static String fingerprint(byte[] bytes) {
        try {
            return HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(bytes));
        } catch (NoSuchAlgorithmException error) {
            throw new IllegalStateException("SHA-256 不可用", error);
        }
    }
}
