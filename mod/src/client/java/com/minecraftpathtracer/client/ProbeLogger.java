package com.minecraftpathtracer.client;

import net.minecraft.client.Minecraft;
import net.minecraft.client.multiplayer.ClientLevel;
import net.minecraft.resources.ResourceKey;
import net.minecraft.world.level.Level;
import net.minecraft.world.level.dimension.DimensionType;

import java.util.Locale;

/** Throttled, read-only probe output for M0.2. */
public final class ProbeLogger {

    private static final int LOG_EVERY_FRAMES = 120;
    private static int frame = 0;
    private static boolean firstDumpDone = false;

    private ProbeLogger() {}

    /** First in-world frame always logs; then throttle. Called once per frame by the mixin. */
    public static boolean shouldDump() {
        frame++;
        if (!firstDumpDone) {
            firstDumpDone = true;
            return true;
        }
        // M3 in-game validation: one dump is enough; verbose dumps can be
        // re-enabled with -Dpathtracer.probe.verbose=true.
        return Boolean.getBoolean("pathtracer.probe.verbose")
                && frame % LOG_EVERY_FRAMES == 0;
    }

    public static void dumpCamera(
            double x, double y, double z,
            float xRot, float yRot,
            float[] projection, float[] viewRot) {
        PathTracerClient.LOGGER.info(
                "[M0.2][camera] pos=({},{},{}) rot=({},{}) proj={} viewRot={}",
                fmt(x), fmt(y), fmt(z), fmt(xRot), fmt(yRot),
                matrix(projection), matrix(viewRot));
    }

    public static void dumpEnvironment(
            long gameTime, float partialTicks,
            DimensionType.Skybox skybox,
            float sunAngle, float rainBrightness, float starBrightness,
            float weatherIntensity) {
        PathTracerClient.LOGGER.info(
                "[M0.2][env] gameTime={} partial={} dimension={} skybox={} sunAngle={} rainBright={} starBright={} weather={}",
                gameTime, fmt(partialTicks), dimension(), skybox,
                fmt(sunAngle), fmt(rainBrightness), fmt(starBrightness), fmt(weatherIntensity));
    }

    private static String dimension() {
        Minecraft mc = Minecraft.getInstance();
        ClientLevel level = mc.level;
        if (level == null) {
            return "none";
        }
        ResourceKey<Level> key = level.dimension();
        return key != null ? key.identifier().toString() : "unknown";
    }

    private static String fmt(float v) {
        return String.format(Locale.ROOT, "%.4f", v);
    }

    private static String fmt(double v) {
        return String.format(Locale.ROOT, "%.4f", v);
    }

    private static String matrix(float[] m) {
        if (m == null || m.length != 16) {
            return "null";
        }
        StringBuilder sb = new StringBuilder(16 * 8);
        sb.append('[');
        for (int i = 0; i < 16; i++) {
            if (i > 0) sb.append(',');
            sb.append(fmt(m[i]));
        }
        return sb.append(']').toString();
    }
}
