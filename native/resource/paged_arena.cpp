#include "resource/paged_arena.h"

#include <algorithm>

namespace mcptracer::resource {

namespace {

uint32_t alignUp(uint32_t value, uint32_t alignment) {
    if (alignment <= 1) return value;
    return (value + alignment - 1u) & ~(alignment - 1u);
}

}  // namespace

PagedGpuArena::~PagedGpuArena() {
    shutdown();
}

bool PagedGpuArena::init(device::RtDevice& device,
                         VkBufferUsageFlags usage,
                         diagnostics::VramCategory category,
                         uint32_t pageSizeBytes,
                         uint32_t maxPages,
                         std::string* outError) {
    shutdown();
    if (!device.initialized() || pageSizeBytes < 4096u) {
        if (outError) *outError = "PagedGpuArena::init 参数无效";
        return false;
    }
    device_ = &device;
    // 统一追加 TRANSFER_DST 与 BDA 支持以便局部上传和 GPU 直接寻址
    usage_ = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    category_ = category;
    pageSizeBytes_ = pageSizeBytes;
    maxPages_ = (maxPages == 0) ? 64u : maxPages;
    nextGeneration_ = 1;
    totalVramBytes_ = 0;
    liveSlotBytes_ = 0;
    liveSlotCount_ = 0;
    return true;
}

void PagedGpuArena::shutdown() {
    if (device_ && device_->initialized()) {
        for (auto& p : pages_) {
            device_->destroyBuffer(p.buffer);
        }
    }
    pages_.clear();
    device_ = nullptr;
    totalVramBytes_ = 0;
    liveSlotBytes_ = 0;
    liveSlotCount_ = 0;
}

bool PagedGpuArena::addPage(std::string* outError) {
    if (!device_ || !device_->initialized()) {
        if (outError) *outError = "PagedGpuArena: 设备未初始化";
        return false;
    }
    if (pages_.size() >= maxPages_) {
        if (outError) *outError = "PagedGpuArena 达到显存预算最大页数上限";
        return false;
    }

    Page page{};
    if (!device_->createBuffer(
            pageSizeBytes_,
            usage_,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            category_,
            page.buffer,
            outError)) {
        return false;
    }
    page.baseAddress = device_->bufferDeviceAddress(page.buffer);
    page.freeList.push_back(FreeRange{0u, pageSizeBytes_});
    totalVramBytes_ += page.buffer.allocatedSize;
    pages_.push_back(std::move(page));
    return true;
}

bool PagedGpuArena::allocate(uint32_t sizeBytes,
                             uint32_t alignment,
                             StableSlotHandle& outHandle,
                             std::string* outError) {
    outHandle = StableSlotHandle{};
    if (!device_ || sizeBytes == 0) {
        if (outError) *outError = "PagedGpuArena::allocate 参数无效";
        return false;
    }
    const uint32_t align = std::max(alignment, 16u);
    const uint32_t alignedSize = alignUp(sizeBytes, align);
    if (alignedSize > pageSizeBytes_) {
        if (outError) *outError = "单次分配字节数超过 Arena 单页容量";
        return false;
    }

    auto tryAllocInPage = [&](uint32_t pIdx) -> bool {
        Page& page = pages_[pIdx];
        for (size_t i = 0; i < page.freeList.size(); ++i) {
            const FreeRange r = page.freeList[i];
            const uint32_t alignedOff = alignUp(r.offset, align);
            const uint32_t prefix = alignedOff - r.offset;
            if (prefix > r.size || (r.size - prefix) < alignedSize) {
                continue;
            }

            const uint32_t endOff = alignedOff + alignedSize;
            const uint32_t suffix = (r.offset + r.size) - endOff;

            // 更新自由表：按偏移有序保留前导碎片与尾随碎片
            page.freeList.erase(page.freeList.begin() + static_cast<ptrdiff_t>(i));
            size_t insertPos = i;
            if (prefix > 0) {
                page.freeList.insert(page.freeList.begin() + static_cast<ptrdiff_t>(insertPos),
                                     FreeRange{r.offset, prefix});
                ++insertPos;
            }
            if (suffix > 0) {
                page.freeList.insert(page.freeList.begin() + static_cast<ptrdiff_t>(insertPos),
                                     FreeRange{endOff, suffix});
            }

            outHandle.pageIndex = pIdx;
            outHandle.offsetBytes = alignedOff;
            outHandle.allocatedBytes = alignedSize;
            outHandle.requestedBytes = sizeBytes;
            outHandle.generation = nextGeneration_++;
            outHandle.buffer = page.buffer.handle;
            outHandle.deviceAddress = page.baseAddress + alignedOff;

            liveSlotBytes_ += alignedSize;
            ++liveSlotCount_;
            return true;
        }
        return false;
    };

    for (uint32_t p = 0; p < pages_.size(); ++p) {
        if (tryAllocInPage(p)) return true;
    }

    // 现有页均放不下，申请新页
    if (!addPage(outError)) {
        return false;
    }
    return tryAllocInPage(static_cast<uint32_t>(pages_.size() - 1));
}

void PagedGpuArena::releaseRegion(uint32_t pageIndex, uint32_t offsetBytes, uint32_t allocatedBytes) {
    if (pageIndex >= pages_.size() || allocatedBytes == 0) return;

    auto& list = pages_[pageIndex].freeList;
    auto it = std::lower_bound(list.begin(), list.end(), offsetBytes,
                               [](const FreeRange& r, uint32_t off) { return r.offset < off; });
    it = list.insert(it, FreeRange{offsetBytes, allocatedBytes});

    // 向后合并相邻自由区间
    auto next = it + 1;
    if (next != list.end() && it->offset + it->size == next->offset) {
        it->size += next->size;
        list.erase(next);
    }
    // 向前合并相邻自由区间
    if (it != list.begin()) {
        auto prev = it - 1;
        if (prev->offset + prev->size == it->offset) {
            prev->size += it->size;
            list.erase(it);
        }
    }

    liveSlotBytes_ = (liveSlotBytes_ >= allocatedBytes) ? (liveSlotBytes_ - allocatedBytes) : 0;
    if (liveSlotCount_ > 0) --liveSlotCount_;
}

void PagedGpuArena::freeImmediate(StableSlotHandle& handle) {
    if (!handle.valid()) return;
    releaseRegion(handle.pageIndex, handle.offsetBytes, handle.allocatedBytes);
    handle = StableSlotHandle{};
}

void PagedGpuArena::freeDeferred(DeferredReclaimQueue& reclaim,
                                 uint64_t retireSerial,
                                 StableSlotHandle& handle) {
    if (!handle.valid()) return;
    const uint32_t pIdx = handle.pageIndex;
    const uint32_t off = handle.offsetBytes;
    const uint32_t bytes = handle.allocatedBytes;
    handle = StableSlotHandle{};
    reclaim.enqueue(retireSerial, [this, pIdx, off, bytes]() {
        releaseRegion(pIdx, off, bytes);
    });
}

uint32_t PagedGpuArena::freeRangeCount() const {
    uint32_t n = 0;
    for (const auto& p : pages_) {
        n += static_cast<uint32_t>(p.freeList.size());
    }
    return n;
}

}  // namespace mcptracer::resource
