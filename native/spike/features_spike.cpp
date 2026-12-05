// Feature spike (M4/M5/M7): translucent blocks, entity proxy instances with
// animated TLAS transforms, and one-bounce GI (already wired as opt.y).
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

#include <array>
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
using mcptracer::render::Classes;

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

// Grass floor + stone pillar (8,1..4,8) + optional glass wall at z=12.
struct Scene {
    bool glass = false;
    int8_t at(int x, int y, int z) const {
        if (y == 0) return 1;
        if (x == 8 && z == 8 && y >= 1 && y <= 4) return 2;
        if (glass && z == 12 && x >= 4 && x <= 12 && y >= 1 && y <= 4) return 5;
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
    cam.viewport[0] = float(W); cam.viewport[1] = float(H);
    cam.viewport[2] = 200.0f;
    cam.lightDir[0] = 0.4f; cam.lightDir[1] = 0.8f; cam.lightDir[2] = 0.25f;
    float ll = std::sqrt(0.4f*0.4f + 0.8f*0.8f + 0.25f*0.25f);
    cam.lightDir[0] /= ll; cam.lightDir[1] /= ll; cam.lightDir[2] /= ll;
    cam.sun[0] = 1.0f; cam.sun[1] = 0.95f; cam.sun[2] = 0.85f;
    cam.skyZen[0] = 0.20f; cam.skyZen[1] = 0.38f; cam.skyZen[2] = 0.85f;
    cam.skyHor[0] = 0.55f; cam.skyHor[1] = 0.72f; cam.skyHor[2] = 1.00f;
}

static size_t diffCount(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i += 4)
        if (a[i] != b[i] || a[i+1] != b[i+1] || a[i+2] != b[i+2]) ++n;
    return n;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-feature-spike")) {
        std::printf("[feat] FAIL: no RT device\n");
        return 1;
    }
    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) return 2;
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) return 3;

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);
    pal.set(2, 0.55f, 0.55f, 0.58f);
    pal.set(5, 0.65f, 0.85f, 1.00f);   // glass tint
    SectionManager mgr;
    mgr.setPalette(pal);

    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[feat] %-50s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };
    CameraUbo cam{};
    setupCamera(cam);

    // ---- M4: glass wall hides the pillar when opaque; transparent path
    // reveals it. ----
    Scene glassScene; glassScene.glass = true;
    pushWorld(mgr, glassScene);
    mgr.rebuild(ctx);
    cam.opt[3] = 0.0f;
    auto opaque = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    Classes cOpaque = mcptracer::render::classify(opaque, W, H);
    cam.opt[3] = 1.0f;
    auto transparent = renderer.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    Classes cTrans = mcptracer::render::classify(transparent, W, H);
    std::printf("[feat] glass classes: opaque[g=%d s=%d w=%d sky=%d] transparent[g=%d s=%d w=%d sky=%d]\n",
                cOpaque.grass, cOpaque.stone, cOpaque.wood, cOpaque.sky,
                cTrans.grass, cTrans.stone, cTrans.wood, cTrans.sky);
    check(diffCount(opaque, transparent) > 1000,
          "M4: transparency changes a substantial pixel region");
    check(cTrans.sky < cOpaque.sky,
          "M4: glass lets background geometry replace sky-classified pixels");

    // ---- M5: animated entity proxy = duplicate pillar-section BLAS with a
    // translation transform in a custom TLAS. ----
    Scene plain;
    pushWorld(mgr, plain);
    mgr.rebuild(ctx);
    std::vector<VkDeviceAddress> addrs;
    std::vector<uint32_t> customs;
    std::vector<float> transforms;
    auto addInstance = [&](int sx, int sy, int sz, float tx) {
        VkAccelerationStructureKHR blas = mgr.blasAt(sx, sy, sz);
        if (!blas) return;
        VkAccelerationStructureDeviceAddressInfoKHR ai{
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
        ai.accelerationStructure = blas;
        addrs.push_back(vk::fpGetAccelerationStructureDeviceAddressKHR(ctx.device, &ai));
        customs.push_back(mgr.slotOffsetAt(sx, sy, sz));
        float m[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};  // row-major 3x4
        m[3] = tx;  // translate along x
        transforms.insert(transforms.end(), m, m + 12);
    };
    addInstance(0, 0, 0, 0.0f);
    addInstance(16, 0, 0, 0.0f);
    addInstance(0, 0, 16, 0.0f);
    addInstance(16, 0, 16, 0.0f);

    Tlas entityTlas;
    std::vector<std::vector<uint8_t>> frames;
    for (int step = 0; step < 3; ++step) {
        addInstance(0, 0, 0, float(step) * 4.0f);  // moving proxy
        entityTlas.destroy(ctx);
        if (!entityTlas.build(ctx, addrs, customs, transforms)) {
            std::printf("[feat] FAIL: custom TLAS build %d\n", step);
            return 4;
        }
        cam.opt[3] = 0.0f;
        frames.push_back(renderer.render(ctx, cam, entityTlas.handle, mgr.vertexBuffer()));
        addrs.pop_back(); customs.pop_back();
        transforms.resize(transforms.size() - 12);
    }
    size_t d01 = diffCount(frames[0], frames[1]);
    size_t d12 = diffCount(frames[1], frames[2]);
    std::printf("[feat] entity proxy diffs: step0->1=%zu step1->2=%zu pixels\n", d01, d12);
    check(d01 > 50 && d12 > 50, "M5: animated TLAS instance changes render");

    // ---- M7: GI bounce increases brightness in shadowed regions. ----
    cam.opt[1] = 0.0f;
    auto noBounce = renderer.render(ctx, cam, entityTlas.handle, mgr.vertexBuffer());
    cam.opt[1] = 1.0f;
    cam.opt[0] = 123.0f;
    auto withBounce = renderer.render(ctx, cam, entityTlas.handle, mgr.vertexBuffer());
    auto avgLum = [](const std::vector<uint8_t>& px) {
        double s = 0;
        for (size_t i = 0; i < px.size(); i += 4)
            s += 0.2126 * px[i] + 0.7152 * px[i+1] + 0.0722 * px[i+2];
        return s / double(px.size() / 4);
    };
    double l0 = avgLum(noBounce), l1 = avgLum(withBounce);
    std::printf("[feat] GI bounce: no=%.4f with=%.4f\n", l0, l1);
    check(l1 > l0, "M7: one-bounce GI adds indirect light");

    std::printf("[feat] RESULT: %s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    entityTlas.destroy(ctx);
    renderer.destroy(ctx);
    ctx.shutdown();
    return failures == 0 ? 0 : 1;
}
