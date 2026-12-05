// M2 spike: SectionManager incremental rebuild. Renders the world, applies
// block changes (simulating Java SectionDelta), rebuilds, re-renders, and
// verifies the render changed accordingly.
// Renderer lives in the shared render library since M2.2.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <cmath>
#include <array>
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
    if (!ctx.init("mcptracer-m2-spike")) {
        std::printf("[m2-spike] FAIL: no RT device\n");
        return 1;
    }
    std::printf("[m2-spike] device ready\n");

    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) {
        std::printf("[m2-spike] FAIL: cannot load %s\n", spvPath);
        return 2;
    }
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) {
        std::printf("[m2-spike] FAIL: renderer init\n");
        return 3;
    }

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);  // grass
    pal.set(2, 0.55f, 0.55f, 0.58f);  // stone
    pal.set(3, 0.60f, 0.42f, 0.25f);  // wood

    SectionManager mgr;
    mgr.setPalette(pal);

    auto fillSection = [&](int sx, int sy, int sz,
                           const std::function<int8_t(int,int,int)>& fn) {
        std::array<int8_t, 4096> blocks{};
        for (int y = 0; y < 16; ++y)
        for (int z = 0; z < 16; ++z)
        for (int x = 0; x < 16; ++x)
            blocks[x + 16*z + 256*y] = fn(sx + x, sy + y, sz + z);
        mgr.setSection(sx, sy, sz, blocks.data());
    };

    // World: grass floor + a stone pillar at (8, 1..4, 8).
    auto baseWorld = [](int x, int y, int z) {
        if (y == 0) return static_cast<int8_t>(1);
        if (x == 8 && z == 8 && y >= 1 && y <= 4) return static_cast<int8_t>(2);
        return static_cast<int8_t>(0);
    };
    // 2x2x2 sections cover 32^3.
    for (int cz = 0; cz < 2; ++cz)
    for (int cy = 0; cy < 2; ++cy)
    for (int cx = 0; cx < 2; ++cx)
        fillSection(cx*16, cy*16, cz*16, baseWorld);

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
    }
    cam.viewport[0] = float(W); cam.viewport[1] = float(H); cam.viewport[2] = 200.0f;
    float ldir[3] = {0.5f, 0.9f, 0.3f};
    float ll = std::sqrt(ldir[0]*ldir[0] + ldir[1]*ldir[1] + ldir[2]*ldir[2]);
    cam.lightDir[0] = ldir[0]/ll; cam.lightDir[1] = ldir[1]/ll; cam.lightDir[2] = ldir[2]/ll;
    mcptracer::render::applyDaySky(cam);

    // ---- Frame 1: initial world. ----
    if (!mgr.rebuild(ctx)) {
        std::printf("[m2-spike] FAIL: rebuild 1\n");
        return 4;
    }
    auto f1 = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    auto c1 = classify(f1, W, H);
    std::printf("[m2-spike] frame1: grass=%d stone=%d wood=%d sky=%d verts=%zu\n",
        c1.grass, c1.stone, c1.wood, c1.sky, mgr.vertexCount());

    // ---- Simulate SectionDelta: swap the pillar from stone to wood. ----
    auto woodPillar = [](int x, int y, int z) {
        if (y == 0) return static_cast<int8_t>(1);
        if (x == 8 && z == 8 && y >= 1 && y <= 4) return static_cast<int8_t>(3);
        return static_cast<int8_t>(0);
    };
    fillSection(0, 0, 0, woodPillar);  // pillar sits in section (0,0,0)
    if (!mgr.rebuild(ctx)) {
        std::printf("[m2-spike] FAIL: rebuild 2\n");
        return 5;
    }
    auto f2 = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    auto c2 = classify(f2, W, H);
    std::printf("[m2-spike] frame2: grass=%d stone=%d wood=%d sky=%d verts=%zu\n",
        c2.grass, c2.stone, c2.wood, c2.sky, mgr.vertexCount());

    // ---- Simulate blockChanged: remove the pillar entirely. ----
    auto noPillar = [](int x, int y, int z) {
        return (y == 0) ? static_cast<int8_t>(1) : static_cast<int8_t>(0);
    };
    fillSection(0, 0, 0, noPillar);
    if (!mgr.rebuild(ctx)) {
        std::printf("[m2-spike] FAIL: rebuild 3\n");
        return 6;
    }
    auto f3 = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    auto c3 = classify(f3, W, H);
    std::printf("[m2-spike] frame3: grass=%d stone=%d wood=%d sky=%d verts=%zu\n",
        c3.grass, c3.stone, c3.wood, c3.sky, mgr.vertexCount());

    // ---- Verify the deltas. ----
    bool ok1 = c1.stone > 100 && c1.wood < 10;
    bool ok2 = c2.wood > 5 && c2.stone < 10;
    bool ok3 = c3.stone < 10 && c3.wood < 10 && c3.grass > c1.grass;
    std::printf("[m2-spike] checks: pillar=stone %s, pillar->wood %s, pillar removed %s\n",
        ok1 ? "OK" : "BAD", ok2 ? "OK" : "BAD", ok3 ? "OK" : "BAD");
    bool pass = ok1 && ok2 && ok3;
    std::printf("[m2-spike] RESULT: %s\n",
        pass ? "PASS - incremental rebuild verified across 3 updates" : "FAIL");

    renderer.destroy(ctx);
    mgr.destroy(ctx);
    ctx.shutdown();
    return pass ? 0 : 1;
}
