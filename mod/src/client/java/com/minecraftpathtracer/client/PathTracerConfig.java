package com.minecraftpathtracer.client;

/** Runtime switches (system properties, e.g. -Dpathtracer.enabled=true). */
public final class PathTracerConfig {
    private PathTracerConfig() {}

    /** Master takeover switch. Default OFF: original game rendering untouched. */
    public static boolean enabled() {
        return Boolean.getBoolean("pathtracer.enabled");
    }

    /** Path to world.comp.spv (relative to the game working dir). */
    public static String shaderPath() {
        return System.getProperty("pathtracer.shader", "native/shaders/world.comp.spv");
    }

    /** Compose path requires renderpearl device/queue/image handles (M3 runtime). */
    public static boolean composeEnabled() {
        return Boolean.getBoolean("pathtracer.compose");
    }

    /**
     * Enables the frame-time instrument independently of the takeover, so the
     * vanilla baseline can be measured with the exact same sampler
     * (`-Dpathtracer.profiling=true` with `pathtracer.enabled=false`).
     */
    public static boolean profilingEnabled() {
        return Boolean.getBoolean("pathtracer.profiling");
    }

    /**
     * Terrain takeover path: render the world through renderpearl's public
     * pipeline API into the game's own level pass. No external device, no GPU
     * readback. Off by default; enable together with pathtracer.enabled.
     */
    public static boolean terrainTakeover() {
        return Boolean.getBoolean("pathtracer.terrain.renderpearl");
    }

    /** Diagnostic: take over (cancel vanilla terrain) but skip our draw. */
    public static boolean terrainNoDraw() {
        return Boolean.getBoolean("pathtracer.terrain.nodraw");
    }

    /**
     * Diagnostic: stop the vanilla section compiler so only our mesh exists.
     * Off by default — with the compile pass gone and our mesh not drawn yet,
     * the screen has no terrain at all. Used to measure the memory the vanilla
     * compile pass costs at view distance 32.
     */
    public static boolean skipVanillaTerrainCompile() {
        return Boolean.getBoolean("pathtracer.terrain.skipVanillaCompile");
    }
}
