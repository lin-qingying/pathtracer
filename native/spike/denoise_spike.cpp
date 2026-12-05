// Denoise & temporal accumulation spike (M3): enables stochastic sampling
// (jitter + 1 GI bounce), then verifies A-Trous denoising quality and
// temporal convergence against a long-integration reference.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"
#include "mcptracer/post_fx.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#undef max
#undef min

using namespace mcptracer::rt;
using namespace mcptracer::world;
using mcptracer::render::CameraUbo;
using mcptracer::render::Renderer;
using mcptracer::render::PostFX;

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

// Grass floor + stone pillar (same as light_spike, no glowstone).
struct Scene {
    int8_t at(int x, int y, int z) const {
        if (y == 0) return 1;  // grass
        if (x == 8 && z == 8 && y >= 1 && y <= 4) return 2;  // stone pillar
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
    cam.lightDir[0] = 0.4f; cam.lightDir[1] = 0.8f; cam.lightDir[2] = 0.25f;
    float ll = std::sqrt(0.4f*0.4f + 0.8f*0.8f + 0.25f*0.25f);
    cam.lightDir[0] /= ll; cam.lightDir[1] /= ll; cam.lightDir[2] /= ll;
    cam.sun[0] = 1.0f; cam.sun[1] = 0.95f; cam.sun[2] = 0.85f;
    cam.skyZen[0] = 0.20f; cam.skyZen[1] = 0.38f; cam.skyZen[2] = 0.85f;
    cam.skyHor[0] = 0.55f; cam.skyHor[1] = 0.72f; cam.skyHor[2] = 1.00f;
}

static double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size() || a.empty()) return -1.0;
    double mse = 0;
    size_t n = a.size();
    for (size_t i = 0; i < n; ++i) {
        double d = double(a[i]) - double(b[i]);
        mse += d * d;
    }
    mse /= double(n * 3);  // compare color channels only (alpha constant)
    if (mse <= 0) return 99.0;
    return 10.0 * std::log10(255.0 * 255.0 / mse);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";
    const char* accumPath = (argc > 2) ? argv[2] : "../shaders/accum.comp.spv";
    const char* denoisePath = (argc > 3) ? argv[3] : "../shaders/denoise.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-denoise-spike")) {
        std::printf("[dn-spike] FAIL: no RT device\n");
        return 1;
    }
    std::printf("[dn-spike] device ready\n");

    std::vector<uint32_t> spv, aSpv, dSpv;
    if (!loadSpv(spvPath, spv) || !loadSpv(accumPath, aSpv) ||
        !loadSpv(denoisePath, dSpv)) {
        std::printf("[dn-spike] FAIL: cannot load shaders\n");
        return 2;
    }
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) {
        std::printf("[dn-spike] FAIL: renderer init\n");
        return 3;
    }
    PostFX postfx;
    std::printf("[dn-spike] postfx init...\n");
    if (!postfx.init(ctx, aSpv, dSpv, renderer)) {
        std::printf("[dn-spike] FAIL: postfx init\n");
        return 4;
    }
    std::printf("[dn-spike] postfx init OK\n");

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);
    pal.set(2, 0.55f, 0.55f, 0.58f);
    SectionManager mgr;
    mgr.setPalette(pal);
    Scene sc;
    pushWorld(mgr, sc);
    mgr.rebuild(ctx);

    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[dn-spike] %-48s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };

    // Stochastic mode: jitter + 1 bounce, per-frame seed.
    CameraUbo cam{};
    setupCamera(cam, W, H);
    cam.opt[1] = 1.0f;  // bounce
    cam.opt[2] = 1.0f;  // jitter

    // One render pass feeds the PostFX images (GPU-side, no copies).
    auto renderFrame = [&]() {
        renderer.renderEx(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    };

    // ---- 0. Reference: long integration (256 frames). ----
    postfx.resetHistory(ctx);
    std::printf("[dn-spike] resetHistory OK\n");
    std::vector<uint8_t> ref;
    for (uint32_t f = 0; f < 256; ++f) {
        cam.opt[0] = float(f + 1);
        renderFrame();
        ref = postfx.accumulateDenoise(ctx, cam, 1.0f / float(f + 1), 0);
        if (f == 0) std::printf("[dn-spike] first accumulate OK\n");
    }
    std::printf("[dn-spike] reference: 256 frames integrated\n");

    // ---- 1. Noisy 1-frame baseline. ----
    postfx.resetHistory(ctx);
    cam.opt[0] = 999.0f;
    renderFrame();
    auto noisy = postfx.accumulateDenoise(ctx, cam, 1.0f, 0);
    double pNoisy = psnr(noisy, ref);
    std::printf("[dn-spike] noisy 1-frame PSNR = %.2f dB\n", pNoisy);

    // ---- 2. A-Trous denoised single frame. ----
    postfx.resetHistory(ctx);
    renderFrame();
    auto denoised = postfx.accumulateDenoise(ctx, cam, 1.0f, 3);
    double pDenoised = psnr(denoised, ref);
    std::printf("[dn-spike] denoised 1-frame PSNR = %.2f dB (+%.2f dB)\n",
                pDenoised, pDenoised - pNoisy);
    check(pDenoised > pNoisy + 2.0, "denoise gain > 2 dB on 1-frame");

    // ---- 3. Temporal convergence (no denoise). ----
    bool mono = true;
    double prev = -1;
    std::vector<std::pair<int, double>> curve;
    for (int frames : {1, 4, 16, 64, 256}) {
        postfx.resetHistory(ctx);
        std::vector<uint8_t> acc;
        for (int f = 0; f < frames; ++f) {
            cam.opt[0] = float(f + 1);
            renderFrame();
            acc = postfx.accumulateDenoise(ctx, cam, 1.0f / float(f + 1), 0);
        }
        double p = psnr(acc, ref);
        curve.push_back({frames, p});
        std::printf("[dn-spike] accumulate %3d frames: PSNR = %.2f dB\n", frames, p);
        if (prev >= 0 && p < prev - 0.001) mono = false;
        prev = p;
    }
    check(mono, "temporal PSNR monotonically improves");
    check(curve.back().second > curve.front().second + 6.0,
          "256-frame accumulation > 1-frame + 6 dB");

    mcptracer::render::saveBmp("../../build/denoise_noisy.bmp", noisy, W, H);
    mcptracer::render::saveBmp("../../build/denoise_denoised.bmp", denoised, W, H);
    mcptracer::render::saveBmp("../../build/denoise_ref.bmp", ref, W, H);

    std::printf("[dn-spike] RESULT: %s (%d failures)\n",
                failures == 0 ? "PASS" : "FAIL", failures);
    postfx.destroy(ctx);
    renderer.destroy(ctx);
    ctx.shutdown();
    return failures == 0 ? 0 : 1;
}
