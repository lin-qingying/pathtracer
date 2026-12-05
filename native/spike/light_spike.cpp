// Light & sky spike (M2): verifies sun shadow rays, emissive blocks
// (surface radiance + point-light NEE), and day/night continuity.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <vector>

#undef max
#undef min

using namespace mcptracer::rt;
using namespace mcptracer::world;
using mcptracer::render::CameraUbo;
using mcptracer::render::Renderer;
using mcptracer::render::EmissiveEntry;
using mcptracer::render::PointLight;

constexpr uint32_t W = 128, H = 128;

bool loadSpv(const char* path, std::vector<uint32_t>& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    std::streamsize size = f.tellg();
    if (size <= 0 || size % 4 != 0) return false;
    out.resize(static_cast<size_t>(size) / 4);
    f.seekg(0);
    f.read(reinterpret_cast<char*>(out.data()), size);
    return f.good();
}

// Grass floor + stone pillar at (8, 1..4, 8) + optional glowstone on top
// of the pillar at (8, 5, 8) -- dead center of the camera frustum.
struct Scene {
    bool glow = false;
    int8_t at(int x, int y, int z) const {
        if (y == 0) return 1;  // grass
        if (x == 8 && z == 8 && y >= 1 && y <= 4) return 2;  // stone pillar
        if (glow && x == 8 && z == 8 && y == 5) return 4;    // glowstone cap
        if (glow && x == 11 && z == 11 && y == 1) return 4;  // ground glowstone
        return 0;
    }
};

static void pushWorld(SectionManager& mgr, const Scene& sc) {
    std::array<int8_t, 4096> blocks{};
    for (int cz = 0; cz < 2; ++cz)
    for (int cy = 0; cy < 2; ++cy)
    for (int cx = 0; cx < 2; ++cx) {
        for (int y = 0; y < 16; ++y)
        for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            blocks[x + 16*z + 256*y] = sc.at(cx*16 + x, cy*16 + y, cz*16 + z);
        mgr.setSection(cx*16, cy*16, cz*16, blocks.data());
    }
}

static void setupCamera(CameraUbo& cam, uint32_t w, uint32_t h) {
    std::memset(&cam, 0, sizeof(cam));
    cam.camPos[0] = 8.0f; cam.camPos[1] = 6.0f; cam.camPos[2] = 18.0f;
    cam.camPos[3] = 0.5774f;
    float tx = 8.0f - cam.camPos[0], ty = 1.5f - cam.camPos[1], tz = 8.0f - cam.camPos[2];
    float l = std::sqrt(tx*tx + ty*ty + tz*tz);
    float fwd[3] = {tx/l, ty/l, tz/l};
    float right[3] = {1.0f, 0.0f, 0.0f};
    float up[3] = {
        right[1]*fwd[2] - right[2]*fwd[1],
        right[2]*fwd[0] - right[0]*fwd[2],
        right[0]*fwd[1] - right[1]*fwd[0]};
    std::memcpy(cam.basisX, right, 12);
    std::memcpy(cam.basisY, up, 12);
    std::memcpy(cam.basisZ, fwd, 12);
    cam.viewport[0] = float(w); cam.viewport[1] = float(h);
    cam.viewport[2] = 200.0f;
}

// Sets sun direction + intensity + sky colors from a normalized sun dir and
// a daylight factor in [0,1] (0 = night, 1 = noon).
static void setSun(CameraUbo& cam, float dx, float dy, float dz, float day) {
    float l = std::sqrt(dx*dx + dy*dy + dz*dz);
    cam.lightDir[0] = dx/l; cam.lightDir[1] = dy/l; cam.lightDir[2] = dz/l;
    cam.sun[0] = 1.0f * day;
    cam.sun[1] = 0.95f * day;
    cam.sun[2] = 0.85f * day;
    cam.skyZen[0] = 0.20f * day; cam.skyZen[1] = 0.38f * day; cam.skyZen[2] = 0.85f * day;
    cam.skyHor[0] = 0.55f * day; cam.skyHor[1] = 0.72f * day; cam.skyHor[2] = 1.00f * day;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-light-spike")) {
        std::printf("[light-spike] FAIL: no RT device\n");
        return 1;
    }
    std::printf("[light-spike] device ready\n");

    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) {
        std::printf("[light-spike] FAIL: cannot load %s\n", spvPath);
        return 2;
    }
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) {
        std::printf("[light-spike] FAIL: renderer init\n");
        return 3;
    }

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);   // grass
    pal.set(2, 0.55f, 0.55f, 0.58f);   // stone
    pal.set(4, 1.00f, 0.85f, 0.55f);   // glowstone surface tint
    renderer.setEmissive(ctx, nullptr, 0);  // default: all off
    EmissiveEntry em[1] = {{4.0f, 3.2f, 2.0f, 4}};
    renderer.setEmissive(ctx, em, 1);
    PointLight pl[1] = {{11.5f, 2.25f, 11.5f, 1.0f, 4.0f, 3.2f, 2.0f, 0}};
    renderer.setPointLights(ctx, pl, 1);

    SectionManager mgr;
    mgr.setPalette(pal);

    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[light-spike] %-46s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };

    auto avgLum = [](const std::vector<uint8_t>& px) {
        double s = 0;
        for (size_t i = 0; i < px.size(); i += 4)
            s += 0.2126 * px[i] + 0.7152 * px[i+1] + 0.0722 * px[i+2];
        return s / double(px.size() / 4);
    };

    // Grass brightness stats: bright vs dark grass pixels (g > r*1.3).
    auto grassStats = [](const std::vector<uint8_t>& px,
                         double& brightMean, double& darkMean,
                         int& nBright, int& nDark) {
        double sb = 0, sd = 0;
        nBright = nDark = 0;
        for (size_t i = 0; i < px.size(); i += 4) {
            float r = px[i] / 255.0f, g = px[i+1] / 255.0f, b = px[i+2] / 255.0f;
            if (g > r * 1.3f && g > b * 1.3f && g > 0.15f) {
                double lum = 0.2126*r + 0.7152*g + 0.0722*b;
                if (g > 0.45f) { sb += lum; nBright++; }
                else { sd += lum; nDark++; }
            }
        }
        brightMean = nBright ? sb / nBright : 0;
        darkMean = nDark ? sd / nDark : 0;
    };

    // ---- 1. Day scene with shadow. ----
    Scene day;
    pushWorld(mgr, day);
    mgr.rebuild(ctx);
    CameraUbo cam{};
    setupCamera(cam, W, H);
    setSun(cam, 0.5f, 0.9f, 0.3f, 1.0f);
    auto px1 = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    double bMean = 0, dMean = 0;
    int nB = 0, nD = 0;
    grassStats(px1, bMean, dMean, nB, nD);
    std::printf("[light-spike] day: grass bright=%.3f(n=%d) dark=%.3f(n=%d) lum=%.3f\n",
                bMean, nB, dMean, nD, avgLum(px1));
    check(nB > 500 && nD > 100, "shadowed + lit grass both present");
    check(bMean > dMean * 1.8, "sun shadow: lit grass > 1.8x shadowed");

    // ---- 2. Emissive glowstone surface is unlit (radiance, not shaded). ----
    Scene glow; glow.glow = true;
    pushWorld(mgr, glow);
    mgr.resetStats();
    mgr.rebuild(ctx);
    std::printf("[dbg] glow: verts=%zu remeshed=%u blasBuilt=%u relayouts=%u\n",
                mgr.vertexCount(), mgr.stats().remeshed,
                mgr.stats().blasBuilt, mgr.stats().relayouts);
    auto px2 = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    mcptracer::render::saveBmp("../../build/light_glow.bmp", px2, W, H);
    int glowPix = 0;
    for (size_t i = 0; i < px2.size(); i += 4) {
        float r = px2[i] / 255.0f, g = px2[i+1] / 255.0f, b = px2[i+2] / 255.0f;
        if (r > 0.95f && g > 0.75f && b > 0.4f) glowPix++;  // hot warm pixel
    }
    std::printf("[light-spike] glowstone surface pixels: %d\n", glowPix);
    check(glowPix > 30, "glowstone face renders at full radiance");

    // ---- 3. Day/night continuity: 6 steps; brightness must fall
    //         monotonically and step differences stay even (no jump). ----
    Scene base;  // no glowstone
    pushWorld(mgr, base);
    mgr.rebuild(ctx);
    double prev = -1, prevDiff = -1;
    double maxDiff = 0, minDiff = 1e9;
    bool monotonic = true, even = true;
    for (int step = 0; step < 6; ++step) {
        float day = 1.0f - step * 0.19f;  // 1.0 -> 0.05
        setSun(cam, 0.5f, 0.9f, 0.3f, day);
        auto px = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
        double lum = avgLum(px);
        std::printf("[light-spike] t%d day=%.2f avgLum=%.4f\n", step, day, lum);
        if (prev >= 0 && lum > prev) monotonic = false;
        if (prev >= 0) {
            double diff = prev - lum;
            maxDiff = fmax(maxDiff, diff);
            minDiff = fmin(minDiff, diff);
            if (prevDiff >= 0 && diff > prevDiff * 1.3 + 1e-6) even = false;
            prevDiff = diff;
        }
        prev = lum;
    }
    std::printf("[light-spike] step diffs: max=%.3f min=%.3f\n", maxDiff, minDiff);
    check(monotonic, "day/night brightness strictly decreasing");
    check(even && maxDiff / minDiff < 1.3, "no brightness jump between time steps");

    // ---- 4. Night: glowstone point light illuminates nearby grass. ----
    Scene night; night.glow = true;
    pushWorld(mgr, night);
    mgr.rebuild(ctx);
    setSun(cam, 0.5f, 0.9f, 0.3f, 0.02f);  // nearly dark
    auto px3 = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    // Compare grass near the light (right side of image) vs far (left side).
    double nearSum = 0, farSum = 0;
    int nNear = 0, nFar = 0;
    for (uint32_t y = 0; y < H; ++y)
    for (uint32_t x = 0; x < W; ++x) {
        const uint8_t* p = &px3[(y * W + x) * 4];
        float r = p[0] / 255.0f, g = p[1] / 255.0f, b = p[2] / 255.0f;
        if (!(g > r * 1.3f && g > b * 1.3f && g > 0.02f)) continue;
        double lum = 0.2126*r + 0.7152*g + 0.0722*b;
        if (x >= W * 3 / 4) { nearSum += lum; nNear++; }
        else if (x < W / 4) { farSum += lum; nFar++; }
    }
    double nearMean = nNear ? nearSum / nNear : 0;
    double farMean = nFar ? farSum / nFar : 0;
    std::printf("[light-spike] night: near-light grass=%.4f(n=%d) far=%.4f(n=%d)\n",
                nearMean, nNear, farMean, nFar);
    check(nNear > 10 && nFar > 10, "night grass visible on both sides");
    check(nearMean > farMean * 1.5, "glowstone lights nearby grass at night");

    std::printf("[light-spike] RESULT: %s (%d failures)\n",
                failures == 0 ? "PASS" : "FAIL", failures);
    renderer.destroy(ctx);
    mgr.destroy(ctx);
    ctx.shutdown();
    return failures == 0 ? 0 : 1;
}
