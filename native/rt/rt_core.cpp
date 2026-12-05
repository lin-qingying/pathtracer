#include "mcptracer/rt_core.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace mcptracer::rt {

uint32_t findMemoryType(Context& ctx, uint32_t typeBits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp{};
    vk::fpGetPhysicalDeviceMemoryProperties(ctx.physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return 0xFFFFFFFF;
}

bool Context::init(const char* appName, int gpuIndex) {
    if (!vk::loadLoader()) return false;

    VkInstanceCreateInfo ici = vk::defaultInstanceInfo(appName, VK_API_VERSION_1_3);
    const char* instExts[] = {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME};
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = instExts;
    if (vk::fpCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) return false;
    vk::loadInstanceFunctions(instance);

    uint32_t gpuCount = 0;
    vk::fpEnumeratePhysicalDevices(instance, &gpuCount, nullptr);
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    vk::fpEnumeratePhysicalDevices(instance, &gpuCount, gpus.data());

    const char* required[] = {
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
    };
    std::vector<VkPhysicalDevice> rtGpus;
    for (VkPhysicalDevice gpu : gpus) {
        uint32_t ec = 0;
        vk::fpEnumerateDeviceExtensionProperties(gpu, nullptr, &ec, nullptr);
        std::vector<VkExtensionProperties> exts(ec);
        vk::fpEnumerateDeviceExtensionProperties(gpu, nullptr, &ec, exts.data());
        bool ok = true;
        for (const char* r : required) {
            bool found = false;
            for (auto& e : exts) {
                if (std::strcmp(e.extensionName, r) == 0) { found = true; break; }
            }
            if (!found) { ok = false; break; }
        }
        if (ok) rtGpus.push_back(gpu);
    }
    if (gpuIndex >= static_cast<int>(rtGpus.size())) return false;
    physical = rtGpus[static_cast<size_t>(gpuIndex)];
    if (physical == VK_NULL_HANDLE) return false;

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    VkPhysicalDeviceVulkan12Features vk12Feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    vk12Feat.pNext = &rqFeat;
    rqFeat.pNext = &asFeat;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &vk12Feat;
    vk::fpGetPhysicalDeviceFeatures2(physical, &f2);
    if (asFeat.accelerationStructure != VK_TRUE ||
        rqFeat.rayQuery != VK_TRUE ||
        vk12Feat.bufferDeviceAddress != VK_TRUE) {
        return false;
    }

    // 仅开启明确需要的特性，不回传全量查询结果
    VkPhysicalDeviceAccelerationStructureFeaturesKHR enAs{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    enAs.accelerationStructure = VK_TRUE;
    VkPhysicalDeviceRayQueryFeaturesKHR enRq{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    enRq.rayQuery = VK_TRUE;
    enRq.pNext = &enAs;
    VkPhysicalDeviceVulkan12Features enVk12{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    enVk12.bufferDeviceAddress = VK_TRUE;
    enVk12.pNext = &enRq;
    VkPhysicalDeviceFeatures2 enF2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    enF2.pNext = &enVk12;

    uint32_t qfc = 0;
    vk::fpGetPhysicalDeviceQueueFamilyProperties(physical, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfams(qfc);
    vk::fpGetPhysicalDeviceQueueFamilyProperties(physical, &qfc, qfams.data());
    for (uint32_t i = 0; i < qfc; ++i) {
        if (qfams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { computeQueueFamily = i; break; }
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = computeQueueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char* devExts[] = {
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &enF2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 4;
    dci.ppEnabledExtensionNames = devExts;

    if (vk::fpCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) return false;
    vk::loadDeviceFunctions(instance, device);
    vk::fpGetDeviceQueue(device, computeQueueFamily, 0, &computeQueue);

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = computeQueueFamily;
    vk::fpCreateCommandPool(device, &cpci, nullptr, &commandPool);

    VkPhysicalDeviceProperties props{};
    vk::fpGetPhysicalDeviceProperties(physical, &props);
    std::printf("[rt] device: %s (api %u.%u)\n", props.deviceName,
                VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion));
    return true;
}

void Context::shutdown() {
    if (commandPool) vk::fpDestroyCommandPool(device, commandPool, nullptr);
    if (device) vk::fpDestroyDevice(device, nullptr);
    // Workaround: vkDestroyInstance via the trampoline crashes with our
    // LoadLibrary-based loader. Process exit reclaims instance resources.
    // TODO(M1): re-enable once a proper loader integration (volk) lands.
    // if (instance) vk::fpDestroyInstance(instance, nullptr);
}

bool Buffer::create(Context& ctx, VkDeviceSize size_, VkBufferUsageFlags usage,
                    VkMemoryPropertyFlags props) {
    size = size_;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk::fpCreateBuffer(ctx.device, &bci, nullptr, &handle) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vk::fpGetBufferMemoryRequirements(ctx.device, handle, &req);
    uint32_t mt = findMemoryType(ctx, req.memoryTypeBits, props);
    if (mt == 0xFFFFFFFF) {
        vk::fpDestroyBuffer(ctx.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
        return false;
    }

    // 规范要求：带有 SHADER_DEVICE_ADDRESS_BIT 的缓冲必须设置 DEVICE_ADDRESS 分配标志
    VkMemoryAllocateFlagsInfo flagsInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flagsInfo.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        mai.pNext = &flagsInfo;
    }
    if (vk::fpAllocateMemory(ctx.device, &mai, nullptr, &memory) != VK_SUCCESS) {
        vk::fpDestroyBuffer(ctx.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
        return false;
    }
    if (vk::fpBindBufferMemory(ctx.device, handle, memory, 0) != VK_SUCCESS) {
        destroy(ctx);
        return false;
    }
    if (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        vk::fpMapMemory(ctx.device, memory, 0, size, 0, &mapped);
    }
    return true;
}

void Buffer::upload(Context& ctx, const void* data, VkDeviceSize byteSize) {
    if (!mapped) return;
    std::memcpy(mapped, data, static_cast<size_t>(byteSize));
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = memory;
    range.size = VK_WHOLE_SIZE;
    vk::fpFlushMappedMemoryRanges(ctx.device, 1, &range);
}

VkDeviceAddress Buffer::deviceAddress(Context& ctx) {
    VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    ai.buffer = handle;
    return vk::fpGetBufferDeviceAddressKHR(ctx.device, &ai);
}

void Buffer::destroy(Context& ctx) {
    if (handle) vk::fpDestroyBuffer(ctx.device, handle, nullptr);
    if (memory) vk::fpFreeMemory(ctx.device, memory, nullptr);
    handle = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
    mapped = nullptr;
}

bool Blas::build(Context& ctx, const std::vector<float>& vertices,
                 uint32_t vertexStride, uint32_t triangleCount) {
    // 1. Upload vertex data to a device-local buffer with AS build input usage.
    Buffer vertexBuffer;
    VkDeviceSize vbSize = vertices.size() * sizeof(float);
    if (!vertexBuffer.create(ctx, vbSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        return false;
    }
    vertexBuffer.upload(ctx, vertices.data(), vbSize);

    VkDeviceOrHostAddressConstKHR vertexData{};
    vertexData.deviceAddress = vertexBuffer.deviceAddress(ctx);

    VkAccelerationStructureGeometryTrianglesDataKHR tris{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
    tris.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    tris.vertexData = vertexData;
    tris.vertexStride = vertexStride;
    tris.maxVertex = static_cast<uint32_t>(vertices.size() / (vertexStride / sizeof(float))) - 1;
    tris.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureGeometryKHR geom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    geom.geometry.triangles = tris;

    VkAccelerationStructureBuildGeometryInfoKHR bgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bgi.geometryCount = 1;
    bgi.pGeometries = &geom;
    bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk::fpGetAccelerationStructureBuildSizesKHR(
        ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi,
        &triangleCount, &sizes);

    // 2. Create AS backing buffer (modern Vulkan: AS is built on a VkBuffer).
    if (!backing.create(ctx, sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
        vertexBuffer.destroy(ctx);
        return false;
    }
    VkAccelerationStructureCreateInfoKHR asci{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    asci.buffer = backing.handle;
    asci.offset = 0;
    asci.size = sizes.accelerationStructureSize;
    if (vk::fpCreateAccelerationStructureKHR(ctx.device, &asci, nullptr, &handle) != VK_SUCCESS) {
        vertexBuffer.destroy(ctx);
        return false;
    }
    VkAccelerationStructureDeviceAddressInfoKHR adai{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    adai.accelerationStructure = handle;
    address = vk::fpGetAccelerationStructureDeviceAddressKHR(ctx.device, &adai);

    // 3. Scratch buffer.
    if (!scratch.create(ctx, sizes.buildScratchSize,
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return false;

    // 4. Build via command buffer.
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = ctx.commandPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vk::fpAllocateCommandBuffers(ctx.device, &cbai, &cmd);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk::fpBeginCommandBuffer(cmd, &cbi);

    bgi.scratchData.deviceAddress = scratch.deviceAddress(ctx);
    bgi.dstAccelerationStructure = handle;
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = triangleCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;
    vk::fpCmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pRange);
    vk::fpEndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vk::fpQueueSubmit(ctx.computeQueue, 1, &si, VK_NULL_HANDLE);
    vk::fpQueueWaitIdle(ctx.computeQueue);
    vk::fpFreeCommandBuffers(ctx.device, ctx.commandPool, 1, &cmd);

    vertexBuffer.destroy(ctx);
    return true;
}

void Blas::destroy(Context& ctx) {
    if (handle) vk::fpDestroyAccelerationStructureKHR(ctx.device, handle, nullptr);
    backing.destroy(ctx);
    scratch.destroy(ctx);
}

bool Tlas::build(Context& ctx, const std::vector<VkDeviceAddress>& blasAddresses,
                 const std::vector<uint32_t>& customIndices,
                 const std::vector<float>& transforms) {
    // Build VkAccelerationStructureInstanceKHR array (CPU side, 64 bytes each).
    struct Instance {
        float m[12];
        uint32_t instanceId : 24;
        uint32_t mask : 8;
        uint32_t instanceOffset : 24;
        uint32_t flags : 8;
        uint64_t accelerationStructureHandle;
    };
    static_assert(sizeof(Instance) == 64, "AS instance layout");

    std::vector<Instance> instances(blasAddresses.size());
    for (size_t i = 0; i < blasAddresses.size(); ++i) {
        auto& inst = instances[i];
        std::memset(&inst, 0, sizeof(inst));
        inst.m[0] = inst.m[5] = inst.m[10] = 1.0f; // identity transform (row-major 3x4)
        if (i * 12 + 12 <= transforms.size()) {
            std::memcpy(inst.m, transforms.data() + i * 12, 12 * sizeof(float));
        }
        // NOTE: the first word's low 24 bits in VkAccelerationStructureInstanceKHR
        // are instanceCustomIndex (what the shader reads via
        // rayQueryGetIntersectionInstanceCustomIndexEXT). The `instanceId`
        // bitfield member below lands exactly there, so the section's vertex
        // offset is stored in it. The second word's low 24 bits are the SBT
        // offset, which we do not use.
        inst.instanceId = (i < customIndices.size()) ? customIndices[i]
                                                     : static_cast<uint32_t>(i);
        inst.mask = 0xFF;
        inst.instanceOffset = 0;
        inst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        inst.accelerationStructureHandle = blasAddresses[i];
    }

    VkDeviceSize instSize = instances.size() * sizeof(Instance);
    if (!instanceBuffer.create(ctx, instSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        return false;
    }
    instanceBuffer.upload(ctx, instances.data(), instSize);

    VkAccelerationStructureGeometryInstancesDataKHR instData{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = instanceBuffer.deviceAddress(ctx);

    VkAccelerationStructureGeometryKHR geom{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
    geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR bgi{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bgi.geometryCount = 1;
    bgi.pGeometries = &geom;
    bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;

    uint32_t primCount = static_cast<uint32_t>(instances.size());
    VkAccelerationStructureBuildSizesInfoKHR sizes{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vk::fpGetAccelerationStructureBuildSizesKHR(
        ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bgi,
        &primCount, &sizes);

    if (!backing.create(ctx, sizes.accelerationStructureSize,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return false;
    VkAccelerationStructureCreateInfoKHR asci{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    asci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    asci.buffer = backing.handle;
    asci.offset = 0;
    asci.size = sizes.accelerationStructureSize;
    if (vk::fpCreateAccelerationStructureKHR(ctx.device, &asci, nullptr, &handle) != VK_SUCCESS) {
        return false;
    }
    VkAccelerationStructureDeviceAddressInfoKHR adai{
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    adai.accelerationStructure = handle;
    address = vk::fpGetAccelerationStructureDeviceAddressKHR(ctx.device, &adai);

    if (!scratch.create(ctx, sizes.buildScratchSize,
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return false;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = ctx.commandPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vk::fpAllocateCommandBuffers(ctx.device, &cbai, &cmd);
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk::fpBeginCommandBuffer(cmd, &cbi);
    bgi.scratchData.deviceAddress = scratch.deviceAddress(ctx);
    bgi.dstAccelerationStructure = handle;
    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = primCount;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;
    vk::fpCmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &pRange);
    vk::fpEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vk::fpQueueSubmit(ctx.computeQueue, 1, &si, VK_NULL_HANDLE);
    vk::fpQueueWaitIdle(ctx.computeQueue);
    vk::fpFreeCommandBuffers(ctx.device, ctx.commandPool, 1, &cmd);
    return true;
}

void Tlas::destroy(Context& ctx) {
    if (handle) vk::fpDestroyAccelerationStructureKHR(ctx.device, handle, nullptr);
    backing.destroy(ctx);
    scratch.destroy(ctx);
    instanceBuffer.destroy(ctx);
}

// ---------------------------------------------------------------------------
// External memory: cross-VkDevice sharing via opaque Win32 handles (M2.3).
// ---------------------------------------------------------------------------

bool Buffer::createExportable(Context& ctx, VkDeviceSize size_, VkBufferUsageFlags usage) {
    size = size_;
    VkExternalMemoryBufferCreateInfoKHR emb{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO_KHR};
    emb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &emb;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk::fpCreateBuffer(ctx.device, &bci, nullptr, &handle) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vk::fpGetBufferMemoryRequirements(ctx.device, handle, &req);
    uint32_t mt = findMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFF) return false;

    VkExportMemoryAllocateInfoKHR emai{
        VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO_KHR};
    emai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &emai;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk::fpAllocateMemory(ctx.device, &mai, nullptr, &memory) != VK_SUCCESS) return false;
    if (vk::fpBindBufferMemory(ctx.device, handle, memory, 0) != VK_SUCCESS) return false;
    return true;
}

HANDLE Buffer::exportWin32(Context& ctx) {
    VkMemoryGetWin32HandleInfoKHR ghi{
        VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    ghi.memory = memory;
    ghi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE out = nullptr;
    if (vk::fpGetMemoryWin32HandleKHR(ctx.device, &ghi, &out) != VK_SUCCESS) return nullptr;
    return out;
}

bool Buffer::importWin32(Context& ctx, HANDLE foreign, VkDeviceSize byteSize) {
    size = byteSize;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk::fpCreateBuffer(ctx.device, &bci, nullptr, &handle) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vk::fpGetBufferMemoryRequirements(ctx.device, handle, &req);

    // 遵守 VUID-00666：严禁对 OPAQUE_WIN32 调用 vkGetMemoryWin32HandlePropertiesKHR；
    // 同物理 GPU 导入应按兼容性选择 DEVICE_LOCAL 内存类型（正式路径已迁移至 native/present）。
    uint32_t mt = findMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFF) {
        vk::fpDestroyBuffer(ctx.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
        return false;
    }

    VkImportMemoryWin32HandleInfoKHR imai{
        VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imai.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    imai.handle = foreign;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &imai;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk::fpAllocateMemory(ctx.device, &mai, nullptr, &memory) != VK_SUCCESS) return false;
    if (vk::fpBindBufferMemory(ctx.device, handle, memory, 0) != VK_SUCCESS) return false;
    return true;
}

bool ExternalImage::createExportable(Context& ctx, uint32_t w, uint32_t hgt,
                                     VkFormat fmt, VkImageUsageFlags usage) {
    width = w;
    height = hgt;
    format = fmt;
    VkExternalMemoryImageCreateInfoKHR emi{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO_KHR};
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &emi;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, hgt, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk::fpCreateImage(ctx.device, &ici, nullptr, &handle) != VK_SUCCESS) return false;

    VkMemoryRequirements req{};
    vk::fpGetImageMemoryRequirements(ctx.device, handle, &req);
    uint32_t mt = findMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFF) return false;
    VkExportMemoryAllocateInfoKHR emai{
        VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO_KHR};
    emai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &emai;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    if (vk::fpAllocateMemory(ctx.device, &mai, nullptr, &memory) != VK_SUCCESS) return false;
    if (vk::fpBindImageMemory(ctx.device, handle, memory, 0) != VK_SUCCESS) return false;

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = handle;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk::fpCreateImageView(ctx.device, &vci, nullptr, &view) != VK_SUCCESS) return false;
    return true;
}

HANDLE ExternalImage::exportWin32(Context& ctx) {
    VkMemoryGetWin32HandleInfoKHR ghi{
        VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    ghi.memory = memory;
    ghi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE out = nullptr;
    if (vk::fpGetMemoryWin32HandleKHR(ctx.device, &ghi, &out) != VK_SUCCESS) return nullptr;
    return out;
}

bool ExternalImage::importFrom(Context& ctx, HANDLE foreign, uint32_t w, uint32_t hgt,
                               VkFormat fmt, VkImageUsageFlags usage) {
    width = w;
    height = hgt;
    format = fmt;
    VkExternalMemoryImageCreateInfoKHR emi{
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO_KHR};
    emi.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &emi;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, hgt, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult vr = vk::fpCreateImage(ctx.device, &ici, nullptr, &handle);
    if (vr != VK_SUCCESS) {
        std::fprintf(stderr, "[extimg] importFrom: createImage failed %d\n", int(vr));
        return false;
    }

    VkMemoryRequirements req{};
    vk::fpGetImageMemoryRequirements(ctx.device, handle, &req);
    // 遵守 VUID-00666：严禁对 OPAQUE_WIN32 调用 vkGetMemoryWin32HandlePropertiesKHR
    uint32_t mt = findMemoryType(ctx, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == 0xFFFFFFFF) {
        vk::fpDestroyImage(ctx.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
        return false;
    }

    VkImportMemoryWin32HandleInfoKHR imai{
        VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
    imai.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    imai.handle = foreign;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &imai;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mt;
    vr = vk::fpAllocateMemory(ctx.device, &mai, nullptr, &memory);
    if (vr != VK_SUCCESS) {
        std::fprintf(stderr, "[extimg] importFrom: allocateMemory failed %d\n", int(vr));
        return false;
    }
    if (vk::fpBindImageMemory(ctx.device, handle, memory, 0) != VK_SUCCESS) {
        std::fprintf(stderr, "[extimg] importFrom: bindImageMemory failed\n");
        return false;
    }

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = handle;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = fmt;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk::fpCreateImageView(ctx.device, &vci, nullptr, &view) != VK_SUCCESS) {
        std::fprintf(stderr, "[extimg] importFrom: createImageView failed\n");
        return false;
    }
    return true;
}

void ExternalImage::destroy(Context& ctx) {
    if (view) vk::fpDestroyImageView(ctx.device, view, nullptr);
    if (handle) vk::fpDestroyImage(ctx.device, handle, nullptr);
    if (memory) vk::fpFreeMemory(ctx.device, memory, nullptr);
    view = VK_NULL_HANDLE;
    handle = VK_NULL_HANDLE;
    memory = VK_NULL_HANDLE;
}

}  // namespace mcptracer::rt
