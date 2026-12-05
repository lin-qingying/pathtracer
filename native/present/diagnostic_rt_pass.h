// 独立 RT 设备上的真实硬件 rayQueryEXT 诊断渲染通道。
// 用于在完整场景契约与积分器就绪前验证：
// 1. 硬件 BLAS / TLAS 构建（含规范 BDA 内存标志与共享复用 Scratch 缓冲）；
// 2. 重心插值精确命中点 + 多材质着色 + 硬件阴影射线；
// 3. 零回读直接写入 SharedOutputPool 的共享输出槽。
#pragma once

#include "device/rt_device.h"
#include "present/shared_output_pool.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace mcptracer::present {

class DiagnosticRtPass {
public:
    DiagnosticRtPass() = default;
    ~DiagnosticRtPass();

    DiagnosticRtPass(const DiagnosticRtPass&) = delete;
    DiagnosticRtPass& operator=(const DiagnosticRtPass&) = delete;

    // 初始化硬件 RT 诊断场景（几何缓冲、BLAS、TLAS 与计算管线）。
    PtStatus init(device::RtDevice& device, uint32_t maxSlots, std::string* outError = nullptr);

    // 将本帧硬件 ray-query 渲染命令录制到已获取的共享输出槽命令缓冲中（按 Epoch 隔离描述符集）。
    PtStatus record(const RtSlotAcquire& acq, uint64_t frameSequence);

    // 当旧 Epoch 完成双端 GPU 回收时，安全销毁该 Epoch 对应的描述符池。
    void releaseEpoch(uint64_t epoch);

    void shutdown();

    bool initialized() const { return pipeline_ != VK_NULL_HANDLE; }

private:
    struct EpochDescriptors {
        VkDescriptorPool pool = VK_NULL_HANDLE;
        VkDescriptorSet sets[PT_MAX_OUTPUT_SLOTS] = {};
        bool bound[PT_MAX_OUTPUT_SLOTS] = {};
    };

    bool buildAccelerationStructures(std::string* outError);
    EpochDescriptors* ensureEpochDescriptors(uint64_t epoch);

    device::RtDevice* device_ = nullptr;
    uint32_t maxSlots_ = 0;

    // 诊断场景几何与加速结构资源
    device::GpuBuffer vertexBuffer_{};
    device::GpuBuffer blasBacking_{};
    device::GpuBuffer tlasBacking_{};
    device::GpuBuffer instanceBuffer_{};
    VkAccelerationStructureKHR blas_ = VK_NULL_HANDLE;
    VkAccelerationStructureKHR tlas_ = VK_NULL_HANDLE;

    // 计算管线与按 Epoch 隔离的描述符池（杜绝在途描述符更新引发的 VUID-03047）
    VkDescriptorSetLayout descSetLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout_ = VK_NULL_HANDLE;
    VkShaderModule shaderModule_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    std::unordered_map<uint64_t, EpochDescriptors> epochDescs_;
};

}  // namespace mcptracer::present
