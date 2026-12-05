// 官方 NVIDIA RTXDI（ReSTIR DI / GI）运行时上下文与 GPU Reservoir 管理器。
// 遵循方案 §8 与 ADR-006：
// 1. 直接链接锁定版本 native/third_party/rtxdi (Rtxdi.lib) 的官方 ReSTIRDIContext 与 ReSTIRGIContext；
// 2. 分配并管理 packed DI/GI Reservoir 显存缓冲与 Halton 邻域偏移表，统一计入 VramLedger；
// 3. 调度由 DXC 编译的官方 RTXDI HLSL->SPIR-V 时空重采样计算管线。
#pragma once

#include "device/rt_device.h"

#include <cstdint>
#include <string>

namespace mcptracer::render {

class RtxdiSampler {
public:
    RtxdiSampler();
    ~RtxdiSampler();

    RtxdiSampler(const RtxdiSampler&) = delete;
    RtxdiSampler& operator=(const RtxdiSampler&) = delete;

    bool init(device::RtDevice& device,
              uint32_t width,
              uint32_t height,
              std::string* outError = nullptr,
              bool allocateGiBuffer = true);

    void shutdown();

    bool initialized() const;

    // 录制一帧官方 ReSTIR DI 时空重采样至 cmd，返回本帧写入的 Reservoir 槽索引。
    bool recordDiResample(VkCommandBuffer cmd,
                          uint32_t frameIndex,
                          VkBuffer emissiveLightBuf,
                          uint32_t emissiveLightCount,
                          uint32_t initialCandidates,
                          bool enableTemporalReuse,
                          uint32_t* outCurrBufferIndex = nullptr,
                          std::string* outError = nullptr);

    VkBuffer diReservoirBuffer() const;
    VkDeviceSize diReservoirBufferSize() const;
    VkBuffer giReservoirBuffer() const;
    VkBuffer neighborOffsetBuffer() const;
    uint32_t reservoirArrayPitch() const;
    uint32_t reservoirBlockRowPitch() const;
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
};

}  // namespace mcptracer::render
