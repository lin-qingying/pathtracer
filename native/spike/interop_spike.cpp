// M1 interop spike: verify RT-capable VkDevice creation and VK_KHR_external_memory
// (Win32 handle) export. Dynamically loads the Vulkan loader (no vulkan-1.lib needed).
// Reports hardware capability; does not require an actual RTX card to run.

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

HMODULE g_loader = nullptr;
VkInstance g_instance = VK_NULL_HANDLE;
PFN_vkGetInstanceProcAddr g_gipa = nullptr;

// Global-level functions
PFN_vkCreateInstance fpCreateInstance = nullptr;
PFN_vkEnumeratePhysicalDevices fpEnumeratePhysicalDevices = nullptr;
PFN_vkGetPhysicalDeviceProperties fpGetPhysicalDeviceProperties = nullptr;
PFN_vkEnumerateDeviceExtensionProperties fpEnumerateDeviceExtensionProperties = nullptr;
PFN_vkGetPhysicalDeviceFeatures2 fpGetPhysicalDeviceFeatures2 = nullptr;
PFN_vkGetPhysicalDeviceQueueFamilyProperties fpGetPhysicalDeviceQueueFamilyProperties = nullptr;
PFN_vkGetPhysicalDeviceMemoryProperties fpGetPhysicalDeviceMemoryProperties = nullptr;
PFN_vkCreateDevice fpCreateDevice = nullptr;
PFN_vkDestroyInstance fpDestroyInstance = nullptr;

// Device-level functions (fetched via device proc addr)
PFN_vkCreateBuffer fpCreateBuffer = nullptr;
PFN_vkDestroyBuffer fpDestroyBuffer = nullptr;
PFN_vkGetBufferMemoryRequirements fpGetBufferMemoryRequirements = nullptr;
PFN_vkAllocateMemory fpAllocateMemory = nullptr;
PFN_vkFreeMemory fpFreeMemory = nullptr;
PFN_vkBindBufferMemory fpBindBufferMemory = nullptr;
PFN_vkGetMemoryWin32HandleKHR fpGetMemoryWin32HandleKHR = nullptr;
PFN_vkDestroyDevice fpDestroyDevice = nullptr;

template <typename T>
T getGlobal(const char* name) {
    return reinterpret_cast<T>(g_gipa(nullptr, name));
}

template <typename T>
T getDevice(VkDevice dev, const char* name) {
    return reinterpret_cast<T>(g_gipa(g_instance, name));  // instance query works for device fns
}

void log(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::putchar('\n');
    std::fflush(stdout);
}

bool hasExtension(const std::vector<VkExtensionProperties>& exts, const char* name) {
    for (const auto& e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

bool loadLoader() {
    g_loader = LoadLibraryA("vulkan-1.dll");
    if (!g_loader) {
        log("[spike] FAIL: vulkan-1.dll not found (GetLastError=%lu)", GetLastError());
        return false;
    }
    g_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(g_loader, "vkGetInstanceProcAddr"));
    if (!g_gipa) {
        log("[spike] FAIL: vkGetInstanceProcAddr missing");
        return false;
    }
    fpCreateInstance = getGlobal<PFN_vkCreateInstance>("vkCreateInstance");
    log("[spike] Vulkan loader loaded (header v%d)", VK_HEADER_VERSION);
    return true;
}

// All non-global entry points must be queried with a live VkInstance.
void loadInstanceFunctions() {
    fpEnumeratePhysicalDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(g_gipa(g_instance, "vkEnumeratePhysicalDevices"));
    fpGetPhysicalDeviceProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(g_gipa(g_instance, "vkGetPhysicalDeviceProperties"));
    fpEnumerateDeviceExtensionProperties = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(g_gipa(g_instance, "vkEnumerateDeviceExtensionProperties"));
    fpGetPhysicalDeviceFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(g_gipa(g_instance, "vkGetPhysicalDeviceFeatures2"));
    fpGetPhysicalDeviceQueueFamilyProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(g_gipa(g_instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    fpGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(g_gipa(g_instance, "vkGetPhysicalDeviceMemoryProperties"));
    fpCreateDevice = reinterpret_cast<PFN_vkCreateDevice>(g_gipa(g_instance, "vkCreateDevice"));
    fpDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(g_gipa(g_instance, "vkDestroyInstance"));
}

void loadDeviceFunctions(VkDevice dev) {
    fpCreateBuffer = getDevice<PFN_vkCreateBuffer>(dev, "vkCreateBuffer");
    fpDestroyBuffer = getDevice<PFN_vkDestroyBuffer>(dev, "vkDestroyBuffer");
    fpGetBufferMemoryRequirements = getDevice<PFN_vkGetBufferMemoryRequirements>(dev, "vkGetBufferMemoryRequirements");
    fpAllocateMemory = getDevice<PFN_vkAllocateMemory>(dev, "vkAllocateMemory");
    fpFreeMemory = getDevice<PFN_vkFreeMemory>(dev, "vkFreeMemory");
    fpBindBufferMemory = getDevice<PFN_vkBindBufferMemory>(dev, "vkBindBufferMemory");
    fpGetMemoryWin32HandleKHR = getDevice<PFN_vkGetMemoryWin32HandleKHR>(dev, "vkGetMemoryWin32HandleKHR");
    fpDestroyDevice = getDevice<PFN_vkDestroyDevice>(dev, "vkDestroyDevice");
}

}  // namespace

int main() {
    if (!loadLoader()) return 1;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "mcptracer-interop-spike";
    app.apiVersion = VK_API_VERSION_1_3;
    const char* instanceExts[] = {VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = instanceExts;

    VkResult vr = fpCreateInstance(&ici, nullptr, &g_instance);
    if (vr != VK_SUCCESS) {
        log("[spike] FAIL vkCreateInstance: %d", vr);
        return 1;
    }
    log("[spike] instance created");
    loadInstanceFunctions();

    uint32_t gpuCount = 0;
    fpEnumeratePhysicalDevices(g_instance, &gpuCount, nullptr);
    std::vector<VkPhysicalDevice> gpus(gpuCount);
    fpEnumeratePhysicalDevices(g_instance, &gpuCount, gpus.data());
    log("[spike] physical devices: %u", gpuCount);

    VkPhysicalDevice chosen = VK_NULL_HANDLE;
    for (VkPhysicalDevice gpu : gpus) {
        VkPhysicalDeviceProperties props{};
        fpGetPhysicalDeviceProperties(gpu, &props);
        uint32_t ec = 0;
        fpEnumerateDeviceExtensionProperties(gpu, nullptr, &ec, nullptr);
        std::vector<VkExtensionProperties> exts(ec);
        fpEnumerateDeviceExtensionProperties(gpu, nullptr, &ec, exts.data());
        bool rt = hasExtension(exts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
                  hasExtension(exts, VK_KHR_RAY_QUERY_EXTENSION_NAME);
        bool extmem = hasExtension(exts, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME);
        log("[spike] GPU: %s | RT=%s external_memory_win32=%s",
            props.deviceName, rt ? "YES" : "NO", extmem ? "YES" : "NO");
        if (rt && extmem && chosen == VK_NULL_HANDLE) chosen = gpu;
    }
    if (chosen == VK_NULL_HANDLE) {
        log("[spike] RESULT: NO GPU with RT + external memory (on RTX 2060+ expect YES)");
        fpDestroyInstance(g_instance, nullptr);
        return 2;
    }

    VkPhysicalDeviceAccelerationStructureFeaturesKHR asFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rqFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    rqFeat.pNext = &asFeat;
    asFeat.accelerationStructure = VK_TRUE;
    rqFeat.rayQuery = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    f2.pNext = &rqFeat;
    fpGetPhysicalDeviceFeatures2(chosen, &f2);
    log("[spike] RT features: rayQuery=%d accelStruct=%d", rqFeat.rayQuery, asFeat.accelerationStructure);

    uint32_t qfc = 0;
    fpGetPhysicalDeviceQueueFamilyProperties(chosen, &qfc, nullptr);
    std::vector<VkQueueFamilyProperties> qfams(qfc);
    fpGetPhysicalDeviceQueueFamilyProperties(chosen, &qfc, qfams.data());
    uint32_t computeQueue = 0;
    for (uint32_t i = 0; i < qfc; ++i) {
        if (qfams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { computeQueue = i; break; }
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = computeQueue;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    const char* devExts[] = {
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
    };
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &f2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 5;
    dci.ppEnabledExtensionNames = devExts;

    VkDevice device = VK_NULL_HANDLE;
    vr = fpCreateDevice(chosen, &dci, nullptr, &device);
    if (vr != VK_SUCCESS) {
        log("[spike] FAIL vkCreateDevice(RT): %d", vr);
        fpDestroyInstance(g_instance, nullptr);
        return 3;
    }
    log("[spike] RT device created");
    loadDeviceFunctions(device);

    VkExternalMemoryBufferCreateInfo embci{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    embci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.pNext = &embci;
    bci.size = 4096;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer buffer = VK_NULL_HANDLE;
    vr = fpCreateBuffer(device, &bci, nullptr, &buffer);
    if (vr != VK_SUCCESS) { log("[spike] FAIL vkCreateBuffer: %d", vr); return 4; }

    VkMemoryRequirements memReq{};
    fpGetBufferMemoryRequirements(device, buffer, &memReq);
    VkExportMemoryAllocateInfo emai{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    emai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &emai;
    mai.allocationSize = memReq.size;

    VkPhysicalDeviceMemoryProperties memProps{};
    fpGetPhysicalDeviceMemoryProperties(chosen, &memProps);
    uint32_t memType = 0;
    for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i) {
        if ((memReq.memoryTypeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            memType = i; break;
        }
    }
    mai.memoryTypeIndex = memType;

    VkDeviceMemory memory = VK_NULL_HANDLE;
    vr = fpAllocateMemory(device, &mai, nullptr, &memory);
    if (vr != VK_SUCCESS) { log("[spike] FAIL vkAllocateMemory(exportable): %d", vr); return 5; }
    fpBindBufferMemory(device, buffer, memory, 0);

    if (!fpGetMemoryWin32HandleKHR) {
        log("[spike] FAIL vkGetMemoryWin32HandleKHR unavailable");
        return 6;
    }
    VkMemoryGetWin32HandleInfoKHR hinfo{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    hinfo.memory = memory;
    hinfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    HANDLE handle = nullptr;
    vr = fpGetMemoryWin32HandleKHR(device, &hinfo, &handle);
    if (vr != VK_SUCCESS || !handle) { log("[spike] FAIL export handle: %d", vr); return 7; }
    log("[spike] exported Win32 memory handle OK: %p", (void*)handle);
    CloseHandle(handle);

    // Explicit teardown is intentionally skipped: a spike process exit releases
    // all Vulkan resources via the loader. Avoids a loader/allocator teardown
    // crash seen on this driver while keeping the capability verdict exact.
    log("[spike] RESULT: PASS - RT device + external memory export available");
    return 0;
}
