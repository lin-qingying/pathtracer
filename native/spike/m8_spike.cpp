// M8 spike: particle proxies via animated TLAS instances.
// MC 26.3 exposes particle groups only as opaque submit objects (P6), so the
// first version uses proxy instances; real per-particle positions require P8.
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

static void setupCamera(CameraUbo& cam) {
    std::memset(&cam, 0, sizeof(cam));
    cam.camPos[0] = 8.0f; cam.camPos[1] = 5.0f; cam.camPos[2] = 18.0f;
    cam.camPos[3] = 0.5774f;
    float tx = 0.0f, ty = 4.0f - cam.camPos[1], tz = 8.0f - cam.camPos[2];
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
    if (!ctx.init("mcptracer-m8-spike")) return 1;
    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) return 2;
    Renderer renderer;
    if (!renderer.init(ctx, spv, W, H)) return 3;

    // One stone block (the proxy particle) in section (0,0,0).
    Palette pal;
    pal.set(2, 0.75f, 0.75f, 0.78f);
    SectionManager mgr;
    mgr.setPalette(pal);
    std::array<int8_t, 4096> blocks{};
    blocks[8 + 16 * 8 + 256 * 4] = 2;
    mgr.setSection(0, 0, 0, blocks.data());
    mgr.rebuild(ctx);

    VkAccelerationStructureKHR blas = mgr.blasAt(0, 0, 0);
    if (!blas) { std::printf("[m8] FAIL: proxy BLAS missing\n"); return 4; }
    VkAccelerationStructureDeviceAddressInfoKHR ai{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ai.accelerationStructure = blas;
    VkDeviceAddress proxyAddr =
        vk::fpGetAccelerationStructureDeviceAddressKHR(ctx.device, &ai);
    uint32_t proxySlot = mgr.slotOffsetAt(0, 0, 0);

    Tlas particleTlas;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[m8] %-48s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };

    CameraUbo cam{};
    setupCamera(cam);
    // Baseline: no proxy instances (empty TLAS).
    std::vector<std::vector<uint8_t>> frames;
    for (int step = 0; step < 3; ++step) {
        std::vector<VkDeviceAddress> addrs;
        std::vector<uint32_t> customs;
        std::vector<float> transforms;
        constexpr int N = 16;
        for (int i = 0; i < N; ++i) {
            addrs.push_back(proxyAddr);
            customs.push_back(proxySlot);
            float phase = float(i) * 0.7f + float(step) * 0.9f;
            // Scatter proxies in the camera frustum; animate positions.
            float tx = 5.0f + float(i % 4) * 1.6f + std::sin(phase) * 0.8f;
            float ty = 2.0f + float(i / 4) * 1.2f + std::cos(phase) * 0.5f;
            float m[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
            m[3] = tx - 8.0f;  // BLAS block sits at x=8,y=4,z=8
            m[7] = ty - 4.0f;
            transforms.insert(transforms.end(), m, m + 12);
        }
        particleTlas.destroy(ctx);
        if (!particleTlas.build(ctx, addrs, customs, transforms)) {
            std::printf("[m8] FAIL: TLAS build\n");
            return 5;
        }
        frames.push_back(renderer.render(ctx, cam, particleTlas.handle,
                                         mgr.vertexBuffer()));
    }
    size_t d01 = diffCount(frames[0], frames[1]);
    size_t d12 = diffCount(frames[1], frames[2]);
    std::printf("[m8] proxy animation diffs: %zu / %zu pixels\n", d01, d12);
    check(d01 > 100 && d12 > 100, "M8: 16 proxy particles animate");

    auto stoneCount = [](const std::vector<uint8_t>& px) {
        int n = 0;
        for (size_t i = 0; i < px.size(); i += 4) {
            float r = px[i]/255.0f, g = px[i+1]/255.0f, b = px[i+2]/255.0f;
            float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b));
            if (mx > 0.14f && mx < 0.92f && (mx - mn) < mx * 0.25f) n++;
        }
        return n;
    };
    std::printf("[m8] visible proxy pixels (stone-like) = %d\n", stoneCount(frames[0]));
    check(stoneCount(frames[0]) > 50, "M8: proxies are visible");

    std::printf("[m8] RESULT: %s (%d failures)\n",
                failures == 0 ? "PASS" : "FAIL", failures);
    particleTlas.destroy(ctx);
    renderer.destroy(ctx);
    ctx.shutdown();
    return failures == 0 ? 0 : 1;
}
