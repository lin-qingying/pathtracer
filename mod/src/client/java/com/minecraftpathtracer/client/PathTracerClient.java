package com.minecraftpathtracer.client;

import com.minecraftpathtracer.bridge.SectionBridge;
import com.minecraftpathtracer.client.config.RendererSettingsStore;
import com.minecraftpathtracer.client.lifecycle.RendererSessionState;
import net.fabricmc.api.ClientModInitializer;
import net.fabricmc.loader.api.FabricLoader;

import org.slf4j.Logger;
import org.slf4j.LoggerFactory;

public class PathTracerClient implements ClientModInitializer {
	public static final String MOD_ID = "minecraft-pathtracer";
	public static final Logger LOGGER = LoggerFactory.getLogger(MOD_ID);

	@Override
	public void onInitializeClient() {
		RendererSettingsStore.initialize(FabricLoader.getInstance().getConfigDir());
		RendererSessionState.configureOnStartup();
		// 专项能力探查仅访问游戏 UI 设备，禁止加载 Native DLL。
		if (Boolean.getBoolean("pathtracer.capabilities.only")) {
			if (PathTracerConfig.enabled()) throw new IllegalStateException("能力探查会话不得启用旧接管路径");
			LOGGER.info("[present.capabilities] UI device 专项探查；Native 未加载");
			return;
		}
		if (RendererSessionState.blocksVanillaWorld()) {
			LOGGER.info("[client] 正式路径追踪共享呈现会话已就绪，将在渲染帧边界完成同 GPU 握手与接管");
			return;
		}
		// 显式基准模式不初始化独立渲染器，也不加载 Native DLL。
		if (!PathTracerConfig.enabled()) {
			LOGGER.info("[client] 原版基准会话；渲染器配置页可用，Native 未加载");
			return;
		}
		LOGGER.info("[M0.1] PathTracer client mod loaded. MC 26.3 / Java 25.");
		if (!SectionBridge.available()) {
			LOGGER.warn("[terrain] native bridge not loaded; takeover stays off, vanilla rendering untouched");
			return;
		}
		// The renderpearl terrain path draws through the game's own device. It still
		// needs the native section store and CPU meshes, but NOT the self-built
		// RT device — creating that here wasted VRAM and, at view distance 32,
		// exhausted a 4 GB card.
		if (PathTracerConfig.enabled() && PathTracerConfig.terrainTakeover()) {
			int rc = SectionBridge.nativeInitCpuOnly();
			LOGGER.info("[terrain] native CPU-only bridge init rc={}", rc);
			nativeInitialized = rc == 0 || rc == -10;  // -10 = already initialized
			if (nativeInitialized) {
				WorldCollector.onNativeReady();
			}
		} else if (PathTracerConfig.enabled()) {
			// Startup init is best-effort: the RT device is expensive and some
			// drivers dislike it before the game window exists. Takeover retries
			// lazily on first frame if this fails, so a failure here is not fatal.
			int rc = SectionBridge.nativeInit(PathTracerConfig.shaderPath());
			LOGGER.info("[M3] native RT bridge init rc={} shader={}", rc,
					PathTracerConfig.shaderPath());
			nativeInitialized = rc == 0 || rc == -10;  // -10 = already initialized
			if (nativeInitialized) {
				WorldCollector.onNativeReady();
			}
		}
	}

	/** True when the startup path already created the native RT bridge. */
	public static volatile boolean nativeInitialized = false;
}
