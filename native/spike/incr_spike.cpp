// Incremental-rebuild spike: verifies that dirty-only meshing + BLAS
// rebuild produces byte-identical renders to a forced full rebuild, and
// that clean sections keep their BLAS (blasKept > 0 on partial updates).
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <vector>

using namespace mcptracer::rt;
using namespace mcptracer::world;
using mcptracer::render::CameraUbo;
using mcptracer::render::Renderer;
using mcptracer::render::classify;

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

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-incr-spike")) {
        std::printf("[incr-spike] FAIL: no RT device\n");
        return 1;
    }
    std::printf("[incr-spike] device ready\n");

    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) {
        std::printf("[incr-spike] FAIL: cannot load %s\n", spvPath);
        return 2;
    }
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) {
        std::printf("[incr-spike] FAIL: renderer init\n");
        return 3;
    }

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);  // grass
    pal.set(2, 0.55f, 0.55f, 0.58f);  // stone
    pal.set(3, 0.60f, 0.42f, 0.25f);  // wood

    SectionManager mgr;
    mgr.setPalette(pal);

    auto fillAll = [&](int pillarId) {
        auto baseWorld = [&](int x, int y, int z) {
            if (y == 0) return static_cast<int8_t>(1);
            if (x == 8 && z == 8 && y >= 1 && y <= 4) return static_cast<int8_t>(pillarId);
            return static_cast<int8_t>(0);
        };
        std::array<int8_t, 4096> blocks{};
        for (int cz = 0; cz < 2; ++cz)
        for (int cy = 0; cy < 2; ++cy)
        for (int cx = 0; cx < 2; ++cx) {
            for (int y = 0; y < 16; ++y)
            for (int z = 0; z < 16; ++z)
            for (int x = 0; x < 16; ++x)
                blocks[x + 16*z + 256*y] =
                    baseWorld(cx*16 + x, cy*16 + y, cz*16 + z);
            mgr.setSection(cx*16, cy*16, cz*16, blocks.data());
        }
    };

    CameraUbo cam{};
    cam.camPos[0] = 8.0f; cam.camPos[1] = 6.0f; cam.camPos[2] = 18.0f;
    cam.camPos[3] = 0.5774f;
    {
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
        cam.viewport[0] = static_cast<float>(W);
        cam.viewport[1] = static_cast<float>(H);
        cam.viewport[2] = 200.0f;  // tMax (ray clipping distance)
        cam.lightDir[0] = 0.4f; cam.lightDir[1] = 0.8f; cam.lightDir[2] = 0.3f;
        float ll = std::sqrt(cam.lightDir[0]*cam.lightDir[0] +
                             cam.lightDir[1]*cam.lightDir[1] +
                             cam.lightDir[2]*cam.lightDir[2]);
        cam.lightDir[0] /= ll; cam.lightDir[1] /= ll; cam.lightDir[2] /= ll;
        mcptracer::render::applyDaySky(cam);
    }

    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[incr-spike] %-46s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };
    auto diffCount = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        size_t n = 0;
        for (size_t i = 0; i < a.size(); ++i) if (a[i] != b[i]) n++;
        return n;
    };

    auto renderNow = [&]() {
        mgr.rebuild(ctx);
        return renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    };
    auto renderForcedFull = [&]() {
        mgr.markAllDirty();
        mgr.rebuild(ctx);
        return renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    };

    // Frame 1: initial world (grass + stone pillar). First rebuild does the
    // one-time full layout.
    fillAll(2);
    mgr.resetStats();
    std::vector<uint8_t> ref1 = renderNow();
    const SectionManager::Stats s1 = mgr.stats();
    std::printf("[incr-spike] frame1: relayouts=%u blasBuilt=%u kept=%u verts=%zu\n",
                s1.relayouts, s1.blasBuilt, s1.blasKept, mgr.vertexCount());
    check(s1.relayouts == 1, "frame1 does one-time layout");
    check(s1.blasBuilt > 0, "frame1 builds BLAS");

    std::vector<uint8_t> full1 = renderForcedFull();
    check(diffCount(ref1, full1) == 0, "frame1: forced-full == incremental");

    // Frame 2: stone pillar -> wood (single dirty section expected).
    fillAll(3);
    mgr.resetStats();
    std::vector<uint8_t> ref2 = renderNow();
    const SectionManager::Stats s2 = mgr.stats();
    std::printf("[incr-spike] frame2: remeshed=%u blasBuilt=%u kept=%u uploads=%lluB\n",
                s2.remeshed, s2.blasBuilt, s2.blasKept,
                static_cast<unsigned long long>(s2.uploadBytes));
    check(s2.remeshed == 8 && s2.blasBuilt == 4,
          "frame2: 8 dirty (fillAll), 4 non-empty BLAS rebuilt");
    std::vector<uint8_t> full2 = renderForcedFull();
    check(diffCount(ref2, full2) == 0, "frame2: forced-full == incremental");

    // Frame 3: targeted delta -- only the pillar section changes.
    {
        // Rewrite just section (0,0,0) with pillar removed (grass floor only).
        std::array<int8_t, 4096> blocks{};
        for (int y = 0; y < 16; ++y)
        for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            blocks[x + 16*z + 256*y] = (y == 0) ? int8_t{1} : int8_t{0};
        mgr.setSection(0, 0, 0, blocks.data());
    }
    mgr.resetStats();
    std::vector<uint8_t> ref3 = renderNow();
    const SectionManager::Stats s3 = mgr.stats();
    std::printf("[incr-spike] frame3: remeshed=%u blasBuilt=%u kept=%u uploads=%lluB meshMs=%.3f blasMs=%.3f\n",
                s3.remeshed, s3.blasBuilt, s3.blasKept,
                static_cast<unsigned long long>(s3.uploadBytes),
                s3.meshMs, s3.blasMs);
    check(s3.remeshed == 1, "frame3: only 1 section re-meshed");
    check(s3.blasBuilt == 1, "frame3: only 1 BLAS rebuilt");
    check(s3.blasKept == 3, "frame3: 3 clean BLAS kept");
    check(s3.relayouts == 0, "frame3: no relayout (append fits)");
    std::vector<uint8_t> full3 = renderForcedFull();
    check(diffCount(ref3, full3) == 0, "frame3: forced-full == incremental");

    // Visual classes: pillar removed -> more grass/sky visible than frame2.
    auto c2 = classify(ref2, W, H);
    auto c3 = classify(ref3, W, H);
    std::printf("[incr-spike] frame2 classes: grass=%u stone=%u wood=%u sky=%u\n",
                c2.grass, c2.stone, c2.wood, c2.sky);
    std::printf("[incr-spike] frame3 classes: grass=%u stone=%u wood=%u sky=%u\n",
                c3.grass, c3.stone, c3.wood, c3.sky);
    check(c2.wood > 0 && c2.stone == 0, "frame2 shows wood pillar");
    check(c3.wood == 0 && c3.grass > c2.grass, "frame3 pillar removed");

    // Frame 4: restore pillar (growth path: section had shrunk to floor-only
    // mesh, restoring the pillar must grow its slot -> append, no relayout).
    {
        std::array<int8_t, 4096> blocks{};
        for (int y = 0; y < 16; ++y)
        for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            blocks[x + 16*z + 256*y] =
                (y == 0) ? int8_t{1}
                         : ((x == 8 && z == 8 && y >= 1 && y <= 4) ? int8_t{2} : int8_t{0});
        mgr.setSection(0, 0, 0, blocks.data());
    }
    mgr.resetStats();
    std::vector<uint8_t> ref4 = renderNow();
    const SectionManager::Stats s4 = mgr.stats();
    std::printf("[incr-spike] frame4: remeshed=%u blasBuilt=%u kept=%u relayouts=%u\n",
                s4.remeshed, s4.blasBuilt, s4.blasKept, s4.relayouts);
    check(s4.blasKept == 3, "frame4: stable slot keeps clean BLAS");
    std::vector<uint8_t> full4 = renderForcedFull();
    check(diffCount(ref4, full4) == 0, "frame4: forced-full == incremental");
    check(diffCount(ref4, ref1) == 0, "frame4 == frame1 (pillar restored)");

    // Frame 5: grow the pillar taller than any previous mesh (y=1..10).
    // The section slot must grow -> append at buffer end, no relayout.
    {
        std::array<int8_t, 4096> blocks{};
        for (int y = 0; y < 16; ++y)
        for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            blocks[x + 16*z + 256*y] =
                (y == 0) ? int8_t{1}
                         : ((x == 8 && z == 8 && y >= 1 && y <= 10) ? int8_t{2} : int8_t{0});
        mgr.setSection(0, 0, 0, blocks.data());
    }
    mgr.resetStats();
    std::vector<uint8_t> ref5 = renderNow();
    const SectionManager::Stats s5 = mgr.stats();
    std::printf("[incr-spike] frame5: remeshed=%u blasBuilt=%u kept=%u relayouts=%u uploads=%lluB\n",
                s5.remeshed, s5.blasBuilt, s5.blasKept, s5.relayouts,
                static_cast<unsigned long long>(s5.uploadBytes));
    check(s5.remeshed == 1 && s5.blasBuilt == 1, "frame5: only pillar section reworked");
    check(s5.blasKept == 3, "frame5: append keeps clean BLAS");
    check(s5.relayouts == 0, "frame5: growth appends, no relayout");
    std::vector<uint8_t> full5 = renderForcedFull();
    check(diffCount(ref5, full5) == 0, "frame5: forced-full == incremental");

    std::printf("[incr-spike] RESULT: %s (%d failures)\n",
                failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
