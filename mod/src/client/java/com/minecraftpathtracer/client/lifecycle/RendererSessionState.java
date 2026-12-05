package com.minecraftpathtracer.client.lifecycle;

import com.minecraftpathtracer.client.PathTracerClient;
import java.util.Map;
import java.util.TreeMap;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.atomic.AtomicLong;

/**
 * 全场景所有权运行状态机与零计数审计器（依据方案 §5 与 docs/p0-ownership-matrix.md）。
 *
 * 硬约束：
 * 1. 显式原版基准模式（VANILLA_BASELINE）与正式新渲染器模式互斥；
 * 2. 一旦进入正式新渲染器会话（INITIALIZING / ACTIVE / FAULTED / SHUTDOWN），
 *    原版世界生产与绘制入口全部阻断；
 * 3. 初始化失败或运行故障转入 FAULTED 并记录显式错误供二维 UI 展示，严禁自动恢复原版世界绘制。
 */
public final class RendererSessionState {
    public enum Mode {
        VANILLA_BASELINE,
        INITIALIZING,
        ACTIVE,
        FAULTED,
        SHUTDOWN
    }

    private static volatile Mode mode = Mode.VANILLA_BASELINE;
    private static volatile String faultReason = "";
    private static final ConcurrentHashMap<String, AtomicLong> auditCounters = new ConcurrentHashMap<>();

    private RendererSessionState() {}

    /** 在客户端初始化阶段按系统属性冻结会话模式；能力专项会话强制保持原版隔离。 */
    public static synchronized void configureOnStartup() {
        auditCounters.clear();
        faultReason = "";
        if (Boolean.getBoolean("pathtracer.capabilities.only")) {
            mode = Mode.VANILLA_BASELINE;
            return;
        }
        if (Boolean.getBoolean("pathtracer.present.enabled")) {
            mode = Mode.INITIALIZING;
            PathTracerClient.LOGGER.info("[lifecycle] 进入正式路径追踪渲染器初始化态（原版世界生产/绘制已阻断）");
        } else {
            mode = Mode.VANILLA_BASELINE;
        }
    }

    public static Mode mode() {
        return mode;
    }

    public static String faultReason() {
        return faultReason;
    }

    /** 仅原版基准会话允许原版世界生产与绘制；初始化/正式/故障/关闭态一律阻断。 */
    public static boolean blocksVanillaWorld() {
        return mode != Mode.VANILLA_BASELINE;
    }

    public static boolean isActive() {
        return mode == Mode.ACTIVE;
    }

    public static boolean isFaulted() {
        return mode == Mode.FAULTED;
    }

    public static synchronized void markActive() {
        if (mode == Mode.INITIALIZING) {
            mode = Mode.ACTIVE;
            PathTracerClient.LOGGER.info("[lifecycle] 独立硬件 RT 设备与共享输出槽就绪，原子激活全场景接管");
        }
    }

    /** 显式转入故障态；禁止任何调用方借此恢复原版世界绘制。 */
    public static synchronized void enterFault(String reason) {
        if (mode == Mode.VANILLA_BASELINE) return;
        mode = Mode.FAULTED;
        faultReason = (reason == null || reason.isBlank()) ? "未知渲染器故障" : reason;
        PathTracerClient.LOGGER.error("[lifecycle] 渲染会话转入 FAULTED（绝不回退原版）: {}", faultReason);
    }

    public static synchronized void markShutdown() {
        if (mode != Mode.VANILLA_BASELINE) {
            mode = Mode.SHUTDOWN;
            PathTracerClient.LOGGER.info("[lifecycle] 路径追踪渲染会话已安全关闭");
        }
    }

    public static void recordAudit(String key) {
        auditCounters.computeIfAbsent(key, k -> new AtomicLong()).incrementAndGet();
    }

    public static long auditCount(String key) {
        AtomicLong v = auditCounters.get(key);
        return v == null ? 0L : v.get();
    }

    public static Map<String, Long> snapshotAuditCounters() {
        Map<String, Long> snap = new TreeMap<>();
        auditCounters.forEach((k, v) -> snap.put(k, v.get()));
        return snap;
    }
}
