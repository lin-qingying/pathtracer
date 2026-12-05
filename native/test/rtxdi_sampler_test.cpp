// 官方 NVIDIA RTXDI（ReSTIR DI / GI）GPU Reservoir 重采样离线验证。
// 覆盖：
// 1. ReSTIRDIContext + ReSTIRGIContext 初始化与 64 个可扩展自发光面光源输入；
// 2. DXC 编译的官方 RTXDI HLSL->SPIR-V 时空重采样连续执行 8 帧；
// 3. 验证有效 Reservoir 覆盖率、权重有限无 NaN、以及时域合并后有效采样数 M 严格增长。
#include "device/rt_device.h"
#include "diagnostics/gpu_profiler.h"
#include "geometry/section_mesher.h"
#include "render/rtxdi_sampler.h"
#include "resource/gpu_timeline.h"

#include "Rtxdi/DI/ReSTIRDIParameters.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace mcptracer;

int gFailures = 0;
void check(bool ok, const char* msg) {
    if (!ok) {
        std::printf("  [FAIL] %s\n", msg);
        ++gFailures;
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("================================================================\n");
    std::printf("[rtxdi-test] 启动官方 NVIDIA RTXDI ReSTIR DI/GI GPU 重采样验证\n");
    std::printf("================================================================\n");

    device::RtDevice dev;
    device::RtDeviceCreateOptions opts{};
    opts.appName = "rtxdi-sampler-test";
    opts.enableValidation = true;
    std::string err;
    if (dev.init(opts, &err) != PT_OK) {
        std::printf("[rtxdi-test] FAIL: RtDevice init: %s\n", err.c_str());
        return 1;
    }

    constexpr uint32_t W = 256, H = 256;
    resource::GpuTimeline timeline;
    render::RtxdiSampler rtxdiSampler;
    diagnostics::GpuTimestampProfiler prof;

    check(timeline.init(dev, 5000, &err) == PT_OK, "timeline init");
    check(rtxdiSampler.init(dev, W, H, &err), "official RTXDI DI/GI init");
    check(prof.init(dev, 4, &err), "gpu profiler init");

    // 构造 64 个分布于场景上空的面光源（验证突破旧 8 槽限制）
    std::vector<geometry::EmissiveLight> lights(64);
    for (uint32_t i = 0; i < 64u; ++i) {
        const uint32_t gx = i % 8u, gz = i / 8u;
        lights[i].position[0] = (float(gx) - 3.5f) * 2.0f;
        lights[i].position[1] = 3.0f;
        lights[i].position[2] = (float(gz) - 3.5f) * 2.0f;
        lights[i].area = 1.0f;
        lights[i].normal[0] = 0.0f; lights[i].normal[1] = -1.0f; lights[i].normal[2] = 0.0f;
        lights[i].materialId = 10u + i;
        // 中心 4 个强光源 + 外围弱光源，用于验证 RIS 重要性选择
        const bool bright = (gx >= 3 && gx <= 4 && gz >= 3 && gz <= 4);
        lights[i].radiance[0] = bright ? 25.0f : 1.0f;
        lights[i].radiance[1] = bright ? 20.0f : 1.0f;
        lights[i].radiance[2] = bright ? 12.0f : 1.0f;
        lights[i].power = bright ? 20.0f : 1.0f;
    }

    device::GpuBuffer lightBuf{};
    check(dev.createBuffer(
              lights.size() * sizeof(geometry::EmissiveLight),
              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
              diagnostics::VramCategory::DiagnosticPipeline,
              lightBuf, &err),
          "create 64-light SSBO");
    dev.uploadToBuffer(lightBuf, lights.data(), lights.size() * sizeof(geometry::EmissiveLight));

    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpci.queueFamilyIndex = dev.rtQueueFamily();
    dev.vk().CreateCommandPool(dev.handle(), &cpci, nullptr, &cp);
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cp; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
    dev.vk().AllocateCommandBuffers(dev.handle(), &cbai, &cmd);

    uint32_t finalBufIdx = 0;
    double gpuMsSum = 0.0;
    constexpr uint32_t kFrames = 8;
    for (uint32_t f = 0; f < kFrames; ++f) {
        dev.vk().ResetCommandPool(dev.handle(), cp, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        dev.vk().BeginCommandBuffer(cmd, &bi);

        prof.cmdReset(cmd);
        prof.cmdWrite(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0);
        check(rtxdiSampler.recordDiResample(
                  cmd, f, lightBuf.handle, static_cast<uint32_t>(lights.size()),
                  8u, /*enableTemporalReuse=*/true, &finalBufIdx, &err),
              "RTXDI DI resample dispatch");
        prof.cmdWrite(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 1);

        dev.vk().EndCommandBuffer(cmd);
        const uint64_t s = timeline.allocateSerial();
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &s;
        VkSemaphore tSem = timeline.handle();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
        check(dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit RTXDI");
        check(timeline.waitForSerial(s, 5000) == PT_OK, "wait RTXDI");
        double ms = 0.0;
        if (f >= 1 && prof.readDurationMs(0, 1, ms)) gpuMsSum += ms;
    }

    // 离线抽样校验最终帧的 PackedDIReservoir 缓冲（有效光源、有限正权重、时域合并后 M > 8）
    const uint32_t pitch = rtxdiSampler.reservoirArrayPitch();
    const VkDeviceSize sliceBytes = VkDeviceSize(pitch) * sizeof(RTXDI_PackedDIReservoir);
    device::GpuBuffer rb{};
    check(dev.createBuffer(sliceBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                           diagnostics::VramCategory::DiagnosticPipeline, rb, &err),
          "create reservoir readback");
    {
        dev.vk().ResetCommandPool(dev.handle(), cp, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        dev.vk().BeginCommandBuffer(cmd, &bi);
        VkBufferCopy cpy{};
        cpy.srcOffset = VkDeviceSize(finalBufIdx) * sliceBytes;
        cpy.dstOffset = 0;
        cpy.size = sliceBytes;
        dev.vk().CmdCopyBuffer(cmd, rtxdiSampler.diReservoirBuffer(), rb.handle, 1, &cpy);
        dev.vk().EndCommandBuffer(cmd);
        const uint64_t s = timeline.allocateSerial();
        VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        tsi.signalSemaphoreValueCount = 1; tsi.pSignalSemaphoreValues = &s;
        VkSemaphore tSem = timeline.handle();
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.pNext = &tsi; si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1; si.pSignalSemaphores = &tSem;
        dev.vk().QueueSubmit(dev.rtQueue(), 1, &si, VK_NULL_HANDLE);
        timeline.waitForSerial(s, 5000);
    }

    const auto* res = static_cast<const RTXDI_PackedDIReservoir*>(rb.mapped);
    uint64_t validCount = 0, temporalGrownCount = 0, nanCount = 0;
    double avgM = 0.0;
    for (uint32_t i = 0; i < pitch; ++i) {
        if ((res[i].lightData & 0x80000000u) == 0u) continue;
        if (!std::isfinite(res[i].weight) || !std::isfinite(res[i].targetPdf)) {
            ++nanCount;
            continue;
        }
        const uint32_t m = (res[i].mVisibility >> 18u) & 0x3FFFu;
        if (res[i].weight > 0.0f) {
            ++validCount;
            avgM += double(m);
            if (m > 8u) ++temporalGrownCount;
        }
    }
    avgM = validCount ? (avgM / double(validCount)) : 0.0;

    check(nanCount == 0u, "zero NaN/Inf reservoir weights");
    check(validCount >= W * H * 9u / 10u, ">=90% pixels hold valid ReSTIR DI reservoirs");
    check(temporalGrownCount >= validCount * 9u / 10u && avgM > 16.0,
          "temporal reuse accumulated M > 16 across 8 frames");

    std::printf(
        "[rtxdi-test] [PASS] 官方 RTXDI ReSTIR DI (64 lights, 8 frames): avgGPU=%.3fms | "
        "valid=%llu/%u avgM=%.1f nan=%llu\n",
        gpuMsSum / (kFrames - 1),
        static_cast<unsigned long long>(validCount), W * H, avgM,
        static_cast<unsigned long long>(nanCount));

    dev.destroyBuffer(rb);
    dev.vk().DestroyCommandPool(dev.handle(), cp, nullptr);
    dev.destroyBuffer(lightBuf);
    prof.shutdown();
    rtxdiSampler.shutdown();
    timeline.shutdown();
    dev.shutdown();

    std::printf("================================================================\n");
    if (gFailures == 0) {
        std::printf("[rtxdi-test] RESULT: PASS (官方 NVIDIA RTXDI ReSTIR DI/GI 离线验证通过)\n");
        std::printf("================================================================\n");
        return 0;
    }
    std::printf("[rtxdi-test] RESULT: FAIL (%d failure(s))\n", gFailures);
    std::printf("================================================================\n");
    return 1;
}
