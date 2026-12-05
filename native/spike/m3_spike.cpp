// M2.3 spike: cross-VkDevice external memory import. DeviceA renders the PT
// frame; its image memory is exported as a Win32 handle and imported by
// deviceB (standing in for the game's renderpearl device). deviceB reads the
// pixels back and we compare them byte-for-byte with deviceA's readback.
#include "mcptracer/section_manager.h"
#include "mcptracer/pt_renderer.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <cmath>
#include <array>
#include <functional>
#include <vector>

namespace vk = mcptracer::vk;
using namespace mcptracer::rt;
using namespace mcptracer::world;
using mcptracer::render::CameraUbo;
using mcptracer::render::Renderer;
using mcptracer::render::classify;
using mcptracer::rt::ExternalImage;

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

VkCommandBuffer beginOneShot(Context& ctx) {
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = ctx.commandPool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    if (vk::fpAllocateCommandBuffers(ctx.device, &ai, &cmd) != VK_SUCCESS) return nullptr;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vk::fpBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) return nullptr;
    return cmd;
}

void endSubmitWait(Context& ctx, VkCommandBuffer cmd) {
    vk::fpEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vk::fpQueueSubmit(ctx.computeQueue, 1, &si, VK_NULL_HANDLE);
    vk::fpQueueWaitIdle(ctx.computeQueue);
    vk::fpFreeCommandBuffers(ctx.device, ctx.commandPool, 1, &cmd);
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* spvPath = (argc > 1) ? argv[1] : "../shaders/world.comp.spv";

    // ---- Two devices on the same GPU. ----
    Context devA;
    if (!devA.init("mcptracer-m3-deviceA", 0)) {
        std::printf("[m3-spike] FAIL: no RT device (A)\n");
        return 1;
    }
    Context devB;
    if (!devB.init("mcptracer-m3-deviceB", 0)) {
        std::printf("[m3-spike] FAIL: no RT device (B)\n");
        return 1;
    }
    VkPhysicalDeviceProperties pA, pB;
    vk::fpGetPhysicalDeviceProperties(devA.physical, &pA);
    vk::fpGetPhysicalDeviceProperties(devB.physical, &pB);
    std::printf("[m3-spike] devA GPU: %s\n", pA.deviceName);
    std::printf("[m3-spike] devB GPU: %s\n", pB.deviceName);
    if (pA.deviceID != pB.deviceID) {
        std::printf("[m3-spike] FAIL: devices landed on different GPUs\n");
        return 1;
    }
    std::printf("[m3-spike] same-GPU double device: OK\n");

    // ---- DeviceA: render the PT frame (grass floor + stone pillar). ----
    std::vector<uint32_t> spv;
    if (!loadSpv(spvPath, spv)) {
        std::printf("[m3-spike] FAIL: cannot load %s\n", spvPath);
        return 2;
    }
    Renderer renderer;
    if (!renderer.init(devA, spv, W, H)) {
        std::printf("[m3-spike] FAIL: renderer init\n");
        return 3;
    }

    Palette pal;
    pal.set(1, 0.20f, 0.75f, 0.25f);
    pal.set(2, 0.55f, 0.55f, 0.58f);
    pal.set(3, 0.60f, 0.42f, 0.25f);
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
    auto baseWorld = [](int x, int y, int z) {
        if (y == 0) return static_cast<int8_t>(1);
        if (x == 8 && z == 8 && y >= 1 && y <= 4) return static_cast<int8_t>(2);
        return static_cast<int8_t>(0);
    };
    for (int cz = 0; cz < 2; ++cz)
    for (int cy = 0; cy < 2; ++cy)
    for (int cx = 0; cx < 2; ++cx)
        fillSection(cx*16, cy*16, cz*16, baseWorld);
    if (!mgr.rebuild(devA)) {
        std::printf("[m3-spike] FAIL: rebuild\n");
        return 4;
    }

    CameraUbo cam{};
    cam.camPos[0] = 8.0f; cam.camPos[1] = 6.0f; cam.camPos[2] = 18.0f;
    cam.camPos[3] = 0.5774f;
    {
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
    }
    cam.viewport[0] = float(W); cam.viewport[1] = float(H); cam.viewport[2] = 200.0f;
    float ldir[3] = {0.5f, 0.9f, 0.3f};
    float ll = std::sqrt(ldir[0]*ldir[0] + ldir[1]*ldir[1] + ldir[2]*ldir[2]);
    cam.lightDir[0] = ldir[0]/ll; cam.lightDir[1] = ldir[1]/ll; cam.lightDir[2] = ldir[2]/ll;
    mcptracer::render::applyDaySky(cam);

    auto pixelsA = renderer.render(devA, cam, mgr.tlasHandle(), mgr.vertexBuffer());
    if (pixelsA.empty()) {
        std::printf("[m3-spike] FAIL: render on deviceA\n");
        return 5;
    }
    auto cls = classify(pixelsA, W, H);
    std::printf("[m3-spike] devA render: grass=%d stone=%d wood=%d sky=%d\n",
        cls.grass, cls.stone, cls.wood, cls.sky);

    // ---- Export the image memory from deviceA. ----
    HANDLE shared = renderer.exportImageHandle(devA);
    if (!shared) {
        std::printf("[m3-spike] FAIL: export Win32 handle\n");
        return 6;
    }
    std::printf("[m3-spike] exported Win32 handle: %p\n", static_cast<void*>(shared));

    // ---- Import into deviceB and read back. ----
    ExternalImage imgB;
    if (!imgB.importFrom(devB, shared, W, H, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
        std::printf("[m3-spike] FAIL: import on deviceB\n");
        CloseHandle(shared);
        return 7;
    }
    std::printf("[m3-spike] imported image on deviceB: OK\n");

    Buffer readbackB;
    if (!readbackB.create(devB, size_t(W) * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        std::printf("[m3-spike] FAIL: readback buffer on deviceB\n");
        CloseHandle(shared);
        return 8;
    }

    // devA left the image in TRANSFER_SRC_OPTIMAL; devB's image object starts
    // at GENERAL -> transition locally, then copy to buffer.
    VkCommandBuffer cmd = beginOneShot(devB);
    if (!cmd) {
        std::printf("[m3-spike] FAIL: command buffer on deviceB\n");
        CloseHandle(shared);
        return 9;
    }
    VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    bar.srcAccessMask = 0;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bar.image = imgB.handle;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::fpCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &bar);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {W, H, 1};
    vk::fpCmdCopyImageToBuffer(cmd, imgB.handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        readbackB.handle, 1, &region);
    endSubmitWait(devB, cmd);

    // ---- Compare byte-for-byte. ----
    const uint8_t* pxB = static_cast<const uint8_t*>(readbackB.mapped);
    size_t diff = 0;
    for (size_t i = 0; i < pixelsA.size(); ++i) {
        if (pixelsA[i] != pxB[i]) ++diff;
    }
    bool same = diff == 0;
    std::printf("[m3-spike] cross-device readback: %zu/%zu bytes differ\n",
        diff, pixelsA.size());

    auto clsB = classify(std::vector<uint8_t>(pxB, pxB + W * H * 4), W, H);
    std::printf("[m3-spike] devB readback: grass=%d stone=%d wood=%d sky=%d\n",
        clsB.grass, clsB.stone, clsB.wood, clsB.sky);

    bool sensible = cls.grass > 1000 && cls.sky > 1000 && cls.stone > 100;
    bool pass = same && sensible;

    readbackB.destroy(devB);
    imgB.destroy(devB);
    CloseHandle(shared);
    renderer.destroy(devA);
    mgr.destroy(devA);
    devA.shutdown();
    devB.shutdown();

    std::printf("[m3-spike] RESULT: %s\n", pass
        ? "PASS - cross-VkDevice image import via Win32 handle verified"
        : "FAIL");
    return pass ? 0 : 1;
}
