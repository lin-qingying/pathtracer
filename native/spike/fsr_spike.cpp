// FSR upscaling spike (M6): faithful CPU port of AMD FidelityFX-FSR 1.0
// (ffx_fsr1.h, MIT) EASU + RCAS fp32 path. Renders the world scene at the
// internal resolution (128^2, jitter+bounce accumulated), upscales to 256^2,
// and compares against a ground-truth 256^2 render.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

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

constexpr uint32_t IW = 128, IH = 128;   // internal resolution
constexpr uint32_t OW = 256, OH = 256;   // output resolution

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

// ---------------------------------------------------------------------------
// FSR 1.0 fp32 port (from GPUOpen FidelityFX-FSR ffx_fsr1.h, MIT license).
// ---------------------------------------------------------------------------
using F1 = float;
using F2 = std::array<float, 2>;
using F3 = std::array<float, 3>;

static F1 sat1(F1 v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
// AMD's APrxLoRcpF1 / APrxLoRsqF1 / APrxMedRcpF1 return large FINITE values
// near zero (no inf/NaN cascade on flat regions); emulate that behavior.
static F1 rcpLo(F1 v) {
    if (std::abs(v) < 1e-6f) return v >= 0 ? 1e6f : -1e6f;
    return 1.0f / v;
}
static F1 rsqLo(F1 v) {
    if (v < 1e-6f) return 1e3f;
    return 1.0f / std::sqrt(v);
}
static F1 rcpMed(F1 v) {
    if (std::abs(v) < 1e-4f) return v >= 0 ? 1e4f : -1e4f;
    return 1.0f / v;
}
static F3 min3f(F3 a, F3 b) { return {std::min(a[0], b[0]), std::min(a[1], b[1]), std::min(a[2], b[2])}; }
static F3 max3f(F3 a, F3 b) { return {std::max(a[0], b[0]), std::max(a[1], b[1]), std::max(a[2], b[2])}; }

struct FsrCon {
    float con0[4], con1[4], con2[4], con3[4];
};

static void fsrEasuCon(FsrCon& c) {
    c.con0[0] = float(IW) / float(OW);
    c.con0[1] = float(IH) / float(OH);
    c.con0[2] = 0.5f * float(IW) / float(OW) - 0.5f;
    c.con0[3] = 0.5f * float(IH) / float(OH) - 0.5f;
    c.con1[0] = 1.0f / IW; c.con1[1] = 1.0f / IH;
    c.con1[2] = 1.0f / IW; c.con1[3] = -1.0f / IH;
    c.con2[0] = -1.0f / IW; c.con2[1] = 2.0f / IH;
    c.con2[2] = 1.0f / IW; c.con2[3] = 2.0f / IH;
    c.con3[0] = 0.0f; c.con3[1] = 4.0f / IH;
    c.con3[3] = 0.0f; c.con3[2] = 0.0f;
}

// Input image accessor: rgba8, clamped at borders. Returns [0,1] floats.
struct Img {
    const uint8_t* data;
    uint32_t w, h;
    F3 at(int x, int y) const {
        x = x < 0 ? 0 : (x >= int(w) ? int(w) - 1 : x);
        y = y < 0 ? 0 : (y >= int(h) ? int(h) - 1 : y);
        const uint8_t* p = data + (size_t(y) * w + x) * 4;
        return {p[0] / 255.0f, p[1] / 255.0f, p[2] / 255.0f};
    }
};

// gather4 semantics: q in NORMALIZED uv; returns (i0,j1),(i1,j1),(i1,j0),(i0,j0)
// of the 2x2 texel quad (matches the FSR gather4 naming used in ffx_fsr1.h).
static void gatherRgba(const Img& img, F2 q, F3& x, F3& y, F3& z, F3& w) {
    float qx = q[0] * float(img.w);
    float qy = q[1] * float(img.h);
    int i0 = int(std::floor(qx - 0.5f));
    int j0 = int(std::floor(qy - 0.5f));
    x = img.at(i0, j0 + 1);
    y = img.at(i0 + 1, j0 + 1);
    z = img.at(i0 + 1, j0);
    w = img.at(i0, j0);
}

static void fsrEasuTap(F3& aC, F1& aW, F2 off, F2 dir, F2 len, F1 lob, F1 clp, F3 c) {
    F2 v;
    v[0] = off[0] * dir[0] + off[1] * dir[1];
    v[1] = off[0] * -dir[1] + off[1] * dir[0];
    v[0] *= len[0]; v[1] *= len[1];
    F1 d2 = v[0] * v[0] + v[1] * v[1];
    d2 = std::min(d2, clp);
    F1 wB = (2.0f / 5.0f) * d2 + (-1.0f);
    F1 wA = lob * d2 + (-1.0f);
    wB *= wB;
    wA *= wA;
    wB = (25.0f / 16.0f) * wB + (-(25.0f / 16.0f - 1.0f));
    F1 w = wB * wA;
    aC[0] += c[0] * w; aC[1] += c[1] * w; aC[2] += c[2] * w;
    aW += w;
}

static void fsrEasuSet(F2& dir, F1& len, F2 pp,
                       bool biS, bool biT, bool biU, bool biV,
                       F1 lA, F1 lB, F1 lC, F1 lD, F1 lE) {
    F1 w = 0.0f;
    if (biS) w = (1.0f - pp[0]) * (1.0f - pp[1]);
    if (biT) w = pp[0] * (1.0f - pp[1]);
    if (biU) w = (1.0f - pp[0]) * pp[1];
    if (biV) w = pp[0] * pp[1];
    F1 dc = lD - lC;
    F1 cb = lC - lB;
    F1 lenX = std::max(std::abs(dc), std::abs(cb));
    lenX = rcpLo(lenX);
    F1 dirX = lD - lB;
    dir[0] += dirX * w;
    lenX = sat1(std::abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;
    F1 ec = lE - lC;
    F1 ca = lC - lA;
    F1 lenY = std::max(std::abs(ec), std::abs(ca));
    lenY = rcpLo(lenY);
    F1 dirY = lE - lA;
    dir[1] += dirY * w;
    lenY = sat1(std::abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    Context ctx;
    if (!ctx.init("mcptracer-fsr-spike")) {
        std::printf("[fsr-spike] FAIL: no RT device\n");
        return 1;
    }
    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) return 2;

    Renderer rInternal, rTruth;
    if (!rInternal.init(ctx, spv, IW, IH) || !rTruth.init(ctx, spv, OW, OH)) {
        std::printf("[fsr-spike] FAIL: renderer init\n");
        return 3;
    }

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);
    pal.set(2, 0.55f, 0.55f, 0.58f);
    SectionManager mgr;
    mgr.setPalette(pal);
    Scene sc;
    pushWorld(mgr, sc);
    mgr.rebuild(ctx);

    auto accumRender = [&](Renderer& r, uint32_t w, uint32_t h) {
        CameraUbo cam{};
        setupCamera(cam, w, h);
        cam.opt[1] = 1.0f;
        cam.opt[2] = 1.0f;
        std::vector<double> sum(size_t(w) * h * 3, 0.0);
        for (uint32_t f = 0; f < 64; ++f) {
            cam.opt[0] = float(f + 1);
            auto px = r.render(ctx, cam, mgr.tlasHandle(), mgr.vertexBuffer());
            if (px.empty()) { std::fprintf(stderr, "[fsr] render EMPTY at f=%u\n", f); break; }
            for (size_t i = 0; i < sum.size(); ++i)
                sum[i] += px[i / 3 * 4 + i % 3];
        }
        std::vector<uint8_t> out(size_t(w) * h * 4);
        for (size_t i = 0; i < size_t(w) * h; ++i) {
            for (int c = 0; c < 3; ++c)
                out[i * 4 + c] = uint8_t(sum[i * 3 + c] / 64.0 + 0.5);
            out[i * 4 + 3] = 255;
        }
        return out;
    };

    std::printf("[fsr-spike] rendering internal %ux%u (64 frames)...\n", IW, IH);
    auto internal = accumRender(rInternal, IW, IH);
    std::printf("[fsr-spike] rendering ground truth %ux%u (64 frames)...\n", OW, OH);
    auto truth = accumRender(rTruth, OW, OH);

    // ------------------------------------------------------------------
    // Upscale paths: bilinear / EASU / EASU+RCAS.
    // ------------------------------------------------------------------
    Img img{internal.data(), IW, IH};
    FsrCon con;
    fsrEasuCon(con);

    auto psnr = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        double mse = 0;
        for (size_t i = 0; i < a.size(); i += 4) {
            for (int c = 0; c < 3; ++c) {
                double d = double(a[i + c]) - double(b[i + c]);
                mse += d * d;
            }
        }
        mse /= double(a.size() / 4 * 3);
        return mse <= 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
    };

    // Bilinear.
    std::vector<uint8_t> bilin(size_t(OW) * OH * 4);
    for (uint32_t y = 0; y < OH; ++y)
    for (uint32_t x = 0; x < OW; ++x) {
        float fx = (x + 0.5f) * float(IW) / OW - 0.5f;
        float fy = (y + 0.5f) * float(IH) / OH - 0.5f;
        int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
        float tx = fx - x0, ty = fy - y0;
        for (int c = 0; c < 3; ++c) {
            F3 a = img.at(x0, y0), b = img.at(x0 + 1, y0);
            F3 cc = img.at(x0, y0 + 1), d = img.at(x0 + 1, y0 + 1);
            float v = (a[c] * (1 - tx) + b[c] * tx) * (1 - ty) +
                      (cc[c] * (1 - tx) + d[c] * tx) * ty;
            bilin[(size_t(y) * OW + x) * 4 + c] = uint8_t(v * 255 + 0.5f);
        }
        bilin[(size_t(y) * OW + x) * 4 + 3] = 255;
    }

    // EASU (full implementation, no placeholders).
    std::vector<uint8_t> easuImg(size_t(OW) * OH * 4);
    for (uint32_t y = 0; y < OH; ++y)
    for (uint32_t x = 0; x < OW; ++x) {
        F2 pp{float(x) * con.con0[0] + con.con0[2],
              float(y) * con.con0[1] + con.con0[3]};
        F2 fp{std::floor(pp[0]), std::floor(pp[1])};
        pp[0] -= fp[0]; pp[1] -= fp[1];

        F2 p0{fp[0] * con.con1[0] + con.con1[2],
              fp[1] * con.con1[1] + con.con1[3]};
        F2 p1{p0[0] + con.con2[0], p0[1] + con.con2[1]};
        F2 p2{p0[0] + con.con2[2], p0[1] + con.con2[3]};
        F2 p3{p0[0] + con.con3[0], p0[1] + con.con3[1]};

        F3 zz;
        F3 b, c, zb1, zb2; gatherRgba(img, p0, b, c, zb1, zb2);        // b c z z
        F3 i, j, f, e;     gatherRgba(img, p1, i, j, f, e);            // i j f e
        F3 k, l, h, g;     gatherRgba(img, p2, k, l, h, g);            // k l h g
        F3 z3, z4, o, n;   gatherRgba(img, p3, z3, z4, o, n);          // z z o n

        auto lum = [](F3 v) { return v[2] * 0.5f + (v[0] * 0.5f + v[1]); };
        F1 bL = lum(b), cL = lum(c), iL = lum(i), jL = lum(j), fL = lum(f),
           eL = lum(e), kL = lum(k), lL = lum(l), hL = lum(h), gL = lum(g),
           oL = lum(o), nL = lum(n);

        F2 dir{0.0f, 0.0f};
        F1 len = 0.0f;
        fsrEasuSet(dir, len, pp, true, false, false, false, bL, eL, fL, gL, jL);
        fsrEasuSet(dir, len, pp, false, true, false, false, cL, fL, gL, hL, kL);
        fsrEasuSet(dir, len, pp, false, false, true, false, fL, iL, jL, kL, nL);
        fsrEasuSet(dir, len, pp, false, false, false, true, gL, jL, kL, lL, oL);

        F1 dirR = dir[0] * dir[0] + dir[1] * dir[1];
        bool zro = dirR < 1.0f / 32768.0f;
        F1 dirRs = zro ? 1.0f : rsqLo(dirR);
        dir[0] = zro ? 1.0f : dir[0] * dirRs;
        dir[1] = zro ? 0.0f : dir[1] * dirRs;
        len = len * 0.5f;
        len *= len;
        F1 stretch = (dir[0] * dir[0] + dir[1] * dir[1]) *
                     rcpLo(std::max(std::abs(dir[0]), std::abs(dir[1])));
        F2 len2{1.0f + (stretch - 1.0f) * len, 1.0f + (-0.5f) * len};
        F1 lob = 0.5f + ((1.0f / 4.0f - 0.04f) - 0.5f) * len;
        F1 clp = rcpLo(lob);

        F3 min4 = min3f(min3f(min3f(f, g), j), k);
        F3 max4 = max3f(max3f(max3f(f, g), j), k);

        F3 aC{0.0f, 0.0f, 0.0f};
        F1 aW = 0.0f;
        auto tap = [&](F2 off, F3 col) {
            fsrEasuTap(aC, aW, {off[0] - pp[0], off[1] - pp[1]},
                       dir, len2, lob, clp, col);
        };
        tap({0.0f, -1.0f}, b);
        tap({1.0f, -1.0f}, c);
        tap({-1.0f, 1.0f}, i);
        tap({0.0f, 1.0f}, j);
        tap({0.0f, 0.0f}, f);
        tap({-1.0f, 0.0f}, e);
        tap({1.0f, 1.0f}, k);
        tap({2.0f, 1.0f}, l);
        tap({2.0f, 0.0f}, h);
        tap({1.0f, 0.0f}, g);
        tap({1.0f, 2.0f}, o);
        tap({0.0f, 2.0f}, n);

        F1 aWr = 1.0f / aW;
        uint8_t* dst = &easuImg[(size_t(y) * OW + x) * 4];
        for (int ch = 0; ch < 3; ++ch) {
            float v = std::min(max4[ch], std::max(min4[ch], aC[ch] * aWr));
            dst[ch] = uint8_t(sat1(v) * 255.0f + 0.5f);
        }
        dst[3] = 255;
    }

    // RCAS on top of EASU output (sharpness 0.2 stops).
    constexpr float FSR_RCAS_LIMIT = (0.25f - (1.0f / 16.0f));
    float sharp = std::exp2f(-0.2f);
    std::vector<uint8_t> rcasImg(size_t(OW) * OH * 4);
    Img src{easuImg.data(), OW, OH};
    for (uint32_t y = 0; y < OH; ++y)
    for (uint32_t x = 0; x < OW; ++x) {
        F3 b = src.at(int(x), int(y) - 1);
        F3 d = src.at(int(x) - 1, int(y));
        F3 e = src.at(int(x), int(y));
        F3 f = src.at(int(x) + 1, int(y));
        F3 h = src.at(int(x), int(y) + 1);
        auto lum = [](F3 v) { return v[2] * 0.5f + (v[0] * 0.5f + v[1]); };
        float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);
        float nz = 0.25f * bL + 0.25f * dL + 0.25f * fL + 0.25f * hL - eL;
        float mnL = std::min(std::min(std::min(bL, dL), eL), std::min(fL, hL));
        float mxL = std::max(std::max(std::max(bL, dL), eL), std::max(fL, hL));
        nz = sat1(std::abs(nz) * rcpMed(std::max(mxL - mnL, 1e-4f)));
        nz = -0.5f * nz + 1.0f;
        uint8_t* dst = &rcasImg[(size_t(y) * OW + x) * 4];
        for (int ch = 0; ch < 3; ++ch) {
            float mn4 = std::min(std::min(std::min(b[ch], d[ch]), e[ch]),
                                 std::min(f[ch], h[ch]));
            float mx4 = std::max(std::max(std::max(b[ch], d[ch]), e[ch]),
                                 std::max(f[ch], h[ch]));
            float hitMin = std::min(mn4, e[ch]) * (1.0f / (4.0f * mx4));
            float hitMax = (1.0f - std::max(mx4, e[ch])) /
                           (4.0f * mn4 - 4.0f);
            float lobe = std::max(-hitMin, hitMax);
            lobe = std::max(-FSR_RCAS_LIMIT,
                            std::min(lobe, 0.0f)) * sharp;
            float v = (lobe * (b[ch] + d[ch] + h[ch] + f[ch]) + e[ch]) *
                      rcpMed(4.0f * lobe + 1.0f);
            dst[ch] = uint8_t(sat1(v) * 255.0f + 0.5f);
        }
        dst[3] = 255;
    }

    double pBilin = psnr(bilin, truth);
    double pEasu = psnr(easuImg, truth);
    double pRcas = psnr(rcasImg, truth);
    std::printf("[fsr-spike] bilinear    PSNR = %.2f dB\n", pBilin);
    std::printf("[fsr-spike] EASU        PSNR = %.2f dB\n", pEasu);
    std::printf("[fsr-spike] EASU + RCAS PSNR = %.2f dB\n", pRcas);

    mcptracer::render::saveBmp("../../build/fsr_bilinear.bmp", bilin, OW, OH);
    mcptracer::render::saveBmp("../../build/fsr_easu.bmp", easuImg, OW, OH);
    mcptracer::render::saveBmp("../../build/fsr_easu_rcas.bmp", rcasImg, OW, OH);
    mcptracer::render::saveBmp("../../build/fsr_truth.bmp", truth, OW, OH);

    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        std::printf("[fsr-spike] %-46s %s\n", what, ok ? "OK" : "FAIL");
        if (!ok) failures++;
    };
    check(pEasu > pBilin + 0.3, "EASU beats bilinear by > 0.3 dB");
    check(pRcas > pBilin, "EASU+RCAS beats bilinear");

    std::printf("[fsr-spike] RESULT: %s (%d failures)\n",
                failures == 0 ? "PASS" : "FAIL", failures);
    rInternal.destroy(ctx);
    rTruth.destroy(ctx);
    ctx.shutdown();
    return failures == 0 ? 0 : 1;
}
