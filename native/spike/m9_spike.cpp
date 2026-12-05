// M9 development-side stability harness: deterministic gold-image regression,
// frame-time statistics (avg/p95/max) and repeated scene updates.
// Full 2h in-game soak remains a runtime task.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#undef max
#undef min

using namespace mcptracer;
using namespace mcptracer::rt;
using namespace mcptracer::world;
using mcptracer::render::CameraUbo;
using mcptracer::render::Renderer;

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

struct Scene {
    int pillarTop = 4;
    int8_t at(int x, int y, int z) const {
        if (y == 0) return 1;
        if (x == 8 && z == 8 && y >= 1 && y <= pillarTop) return 2;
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

static void setupCamera(CameraUbo& cam) {
    std::memset(&cam, 0, sizeof(cam));
    cam.camPos[0] = 8.0f; cam.camPos[1] = 6.0f; cam.camPos[2] = 18.0f;
    cam.camPos[3] = 0.5774f;
    float tx = 0.0f, ty = 1.5f - cam.camPos[1], tz = 8.0f - cam.camPos[2];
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
    cam.viewport[0] = float(W); cam.viewport[1] = float(H);
    cam.viewport[2] = 200.0f;
    cam.sun[0] = 1.0f; cam.sun[1] = 0.95f; cam.sun[2] = 0.85f;
    cam.skyZen[0] = 0.20f; cam.skyZen[1] = 0.38f; cam.skyZen[2] = 0.85f;
    cam.skyHor[0] = 0.55f; cam.skyHor[1] = 0.72f; cam.skyHor[2] = 1.00f;
    cam.lightDir[0] = 0.4f; cam.lightDir[1] = 0.8f; cam.lightDir[2] = 0.25f;
    float ll = std::sqrt(0.4f*0.4f + 0.8f*0.8f + 0.25f*0.25f);
    cam.lightDir[0] /= ll; cam.lightDir[1] /= ll; cam.lightDir[2] /= ll;
}

static double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    double mse = 0;
    for (size_t i = 0; i < a.size(); i += 4)
        for (int c = 0; c < 3; ++c) {
            double d = double(a[i+c]) - double(b[i+c]);
            mse += d * d;
        }
    mse /= double(a.size() / 4 * 3);
    return mse <= 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-stability-spike")) return 1;
    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) return 2;
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) return 3;

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);
    pal.set(2, 0.55f, 0.55f, 0.58f);
    SectionManager mgr;
    mgr.setPalette(pal);
    Scene sc;
    pushWorld(mgr, sc);
    mgr.rebuild(ctx);
    CameraUbo cam{};
    setupCamera(cam);

    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[m9] %-50s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };

    // ---- Gold image + deterministic stability (120 frames). ----
    auto gold = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    std::vector<double> times;
    double worstPsnr = 99.0;
    for (int f = 0; f < 120; ++f) {
        auto t0 = std::chrono::high_resolution_clock::now();
        auto frame = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
        auto t1 = std::chrono::high_resolution_clock::now();
        times.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        worstPsnr = std::min(worstPsnr, psnr(frame, gold));
    }
    std::sort(times.begin(), times.end());
    double avg = 0;
    for (double t : times) avg += t;
    avg /= times.size();
    double p95 = times[size_t(times.size() * 0.95)];
    std::printf("[m9] frame ms: avg=%.2f p95=%.2f max=%.2f\n",
                avg, p95, times.back());
    std::printf("[m9] worst PSNR vs gold over 120 frames: %.2f dB\n", worstPsnr);
    check(worstPsnr > 60.0, "M9: deterministic frames match gold image");
    check(avg < 100.0, "M9: average frame time < 100 ms (128^2 baseline)");

    // ---- Repeated scene updates (every 30 frames) must not drift after reset. ----
    for (int cycle = 0; cycle < 4; ++cycle) {
        sc.pillarTop = (cycle % 2 == 0) ? 5 : 4;
        pushWorld(mgr, sc);
        mgr.rebuild(ctx);
        for (int f = 0; f < 30; ++f)
            renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    }
    sc.pillarTop = 4;
    pushWorld(mgr, sc);
    mgr.rebuild(ctx);
    auto finalFrame = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    double pFinal = psnr(finalFrame, gold);
    std::printf("[m9] after 4 update cycles, restored scene PSNR = %.2f dB\n", pFinal);
    check(pFinal > 60.0, "M9: state restoration after repeated updates");

    std::printf("[m9] RESULT: %s (%d failures)\n",
                failures == 0 ? "PASS" : "FAIL", failures);
    renderer.destroy(ctx);
    ctx.shutdown();
    return failures == 0 ? 0 : 1;
}
