// 分页 Device-Local GPU Arena 与 Stable Slot 子分配器。
// 职责：
// 1. 将成千上万个 section 顶点缓冲 / BLAS 存储缓冲合并进少量大页（如 16 MiB/页）Vulkan 显存，
//    彻底避免触及驱动 maxMemoryAllocationCount(4096) 上限；
// 2. 每页维护按偏移有序的自由区间合并分配器，为对象提供稳定偏移（Stable Slot）与精确对齐（如 256B AS 对齐）；
// 3. 配合 DeferredReclaimQueue 按 GPU 完成序号延迟归还槽位，杜绝覆写在途 GPU 数据；
// 4. 纳入 VramLedger 统一显存账本并受最大页数预算约束。
#pragma once

#include "device/rt_device.h"
#include "diagnostics/diagnostics.h"
#include "resource/gpu_timeline.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mcptracer::resource {

// 分页 Arena 分配出的稳定 GPU 槽句柄（含代次用于防双重释放）
struct StableSlotHandle {
    uint32_t pageIndex = UINT32_MAX;
    uint32_t offsetBytes = 0;
    uint32_t allocatedBytes = 0;      // 对齐后实际占用区间长度
    uint32_t requestedBytes = 0;      // 调用方请求有效字节数
    uint64_t generation = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceAddress deviceAddress = 0;

    bool valid() const { return pageIndex != UINT32_MAX && buffer != VK_NULL_HANDLE; }
};

class PagedGpuArena {
public:
    PagedGpuArena() = default;
    ~PagedGpuArena();

    PagedGpuArena(const PagedGpuArena&) = delete;
    PagedGpuArena& operator=(const PagedGpuArena&) = delete;

    // 初始化分页 Arena。
    // pageSizeBytes: 单页字节大小（如 16 MiB）；maxPages: 显存预算页数上限（0 表示默认 64 页）。
    bool init(device::RtDevice& device,
              VkBufferUsageFlags usage,
              diagnostics::VramCategory category,
              uint32_t pageSizeBytes,
              uint32_t maxPages = 64,
              std::string* outError = nullptr);

    void shutdown();

    // 分配一块对齐的稳定 GPU 槽。单次请求不得超过 pageSizeBytes。
    bool allocate(uint32_t sizeBytes,
                  uint32_t alignment,
                  StableSlotHandle& outHandle,
                  std::string* outError = nullptr);

    // 立即归还槽位（仅在确认 GPU 不再读取该槽后直接调用，例如初始化失败或 shutdown 期间）。
    void freeImmediate(StableSlotHandle& handle);

    // 按 GPU 完成序号延迟归还槽位：在 retireSerial 完成前该区间保持保留，不会被后续分配复用。
    void freeDeferred(DeferredReclaimQueue& reclaim,
                      uint64_t retireSerial,
                      StableSlotHandle& handle);

    // 统计信息（供显存账本与单元测试核验）
    uint32_t pageCount() const { return static_cast<uint32_t>(pages_.size()); }
    uint32_t pageSizeBytes() const { return pageSizeBytes_; }
    uint64_t allocatedVramBytes() const { return totalVramBytes_; }
    uint64_t liveSlotBytes() const { return liveSlotBytes_; }
    uint64_t liveSlotCount() const { return liveSlotCount_; }
    uint32_t freeRangeCount() const;

private:
    struct FreeRange {
        uint32_t offset = 0;
        uint32_t size = 0;
    };

    struct Page {
        device::GpuBuffer buffer{};
        VkDeviceAddress baseAddress = 0;
        std::vector<FreeRange> freeList;
    };

    bool addPage(std::string* outError);
    void releaseRegion(uint32_t pageIndex, uint32_t offsetBytes, uint32_t allocatedBytes);

    device::RtDevice* device_ = nullptr;
    VkBufferUsageFlags usage_ = 0;
    diagnostics::VramCategory category_ = diagnostics::VramCategory::GeometryArena;
    uint32_t pageSizeBytes_ = 0;
    uint32_t maxPages_ = 0;
    uint64_t nextGeneration_ = 1;
    uint64_t totalVramBytes_ = 0;
    uint64_t liveSlotBytes_ = 0;
    uint64_t liveSlotCount_ = 0;
    std::vector<Page> pages_;
};

}  // namespace mcptracer::resource
