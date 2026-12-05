package com.minecraftpathtracer.client.present;

import com.minecraftpathtracer.client.PathTracerClient;
import com.minecraftpathtracer.client.config.RendererSettingsStore;
import com.minecraftpathtracer.client.mixin.FrontendGpuDeviceAccessor;
import com.minecraftpathtracer.client.mixin.FrontendGpuSurfaceAccessor;
import com.minecraftpathtracer.client.mixin.VulkanGpuSurfaceAccessor;
import com.mojang.blaze3d.pipeline.RenderTarget;
import com.mojang.blaze3d.systems.RenderSystem;
import com.mojang.renderpearl.backend.vulkan.VulkanDevice;
import com.mojang.renderpearl.backend.vulkan.VulkanUtils;
import com.mojang.renderpearl.backend.vulkan.init.FeatureSet;
import com.mojang.renderpearl.frontend.FrontendGpuDevice;
import com.mojang.renderpearl.frontend.FrontendGpuSurface;
import java.io.IOException;
import java.io.UncheckedIOException;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.time.OffsetDateTime;
import java.time.ZoneId;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HexFormat;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.Optional;
import java.util.TreeMap;
import java.util.TreeSet;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import net.minecraft.client.Minecraft;
import org.lwjgl.PointerBuffer;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.system.Struct;
import org.lwjgl.vulkan.*;

import static org.lwjgl.vulkan.VK12.*;

/**
 * UI 设备能力证据边界。只查询游戏设备，不创建 Native 设备、不导入图像、不提交队列。
 * 创建参数在 vkCreateDevice 的栈内复制，成功结果与设备句柄关联；物理支持查询绝不
 * 冒充逻辑设备启用状态。报告只在创建、目标变化和首批 present 时写出，不参与渲染调度。
 */
public final class UiDeviceCapabilityProbe {
    public static final Set<String> SHARED_EXTENSIONS = Set.of(
            KHRExternalMemoryWin32.VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
            KHRExternalSemaphoreWin32.VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME);
    private static final int TRACE_PRESENTS = 3;
    private static final long EXIT_AFTER_PRESENTS = exitAfterPresents();
    private static final String RUN_ID = "ui-device-" + System.currentTimeMillis();
    private static final StringBuilder evidence = new StringBuilder();
    private static final List<String> trace = new ArrayList<>();
    private static final Map<String, Long> counts = new TreeMap<>();
    private static long deviceHandle;
    private static long presents;
    private static volatile boolean encoderTraceComplete;
    private static String target = "未出现渲染帧";
    private static boolean runtimeDeviceRecorded;
    private static boolean inWorldRecorded;
    private static boolean exitRequested;
    private static DeviceIdentity deviceIdentity;
    private static String runtimeBackend = "pending";
    private static boolean sharedExtensionsEnabled;
    private static boolean deviceIsClosed;
    private static int targetWidth = -1, targetHeight = -1;
    private static Object targetColor, targetDepth;
    private static int surfaceWidth = -1, surfaceHeight = -1, surfaceFormat = -1, surfaceImages = -1;

    private UiDeviceCapabilityProbe() {}

    private static long exitAfterPresents() {
        long limit = Long.parseLong(System.getProperty("pathtracer.capabilities.exitAfterPresents", "0"));
        if (limit < 0 || (limit > 0 && !Boolean.getBoolean("pathtracer.capabilities.only")))
            throw new IllegalArgumentException("能力专项自动结束参数必须非负，且正值只允许 capabilities.only 会话");
        return limit;
    }

    /** 不保留 MemoryStack 指针；所有字符串和 feature 位均在驱动调用前复制。 */
    public record CreationEvidence(String markdown, Set<String> extensions, DeviceIdentity identity) {}

    /** 供二维配置页读取的不可变身份；不是 Native 共享 ABI，也不引用栈上 Vulkan 结构。 */
    public record DeviceIdentity(String name, String driver, String api, String deviceUuid,
            String driverUuid, String luid, boolean luidValid) {}

    public record DeviceStatus(String backend, Optional<DeviceIdentity> identity, boolean created,
            boolean sharedExtensionsEnabled, boolean closed, Path reportPath) {}

    public static synchronized DeviceStatus deviceStatus() {
        return new DeviceStatus(runtimeBackend, Optional.ofNullable(deviceIdentity), deviceHandle != 0,
                sharedExtensionsEnabled, deviceIsClosed, reportPath());
    }

    public static CreationEvidence copyCreationParameters(VkPhysicalDevice physical, VkDeviceCreateInfo info,
            FeatureSet selected) {
        StringBuilder out = new StringBuilder();
        DeviceIdentity identity;
        Set<String> enabled = new TreeSet<>();
        PointerBuffer names = info.ppEnabledExtensionNames();
        if (names != null) for (int i = names.position(); i < names.limit(); i++) enabled.add(names.getStringUTF8(i));
        if (!enabled.equals(selected.extensions())) throw new IllegalStateException("renderpearl 选中扩展与 vkCreateDevice 参数不一致");
        out.append("## 真实设备创建参数\n\n");
        out.append("来源：`VulkanBackend.createDevice(FeatureSet,VulkanPhysicalDevice)` 的 `VK12.vkCreateDevice` 调用边界。\n\n");
        out.append("物理设备句柄：").append(hex(physical.address())).append("。\n\n");
        try (MemoryStack stack = MemoryStack.stackPush()) {
            VkPhysicalDeviceIDProperties id = VkPhysicalDeviceIDProperties.calloc(stack).sType$Default();
            VkPhysicalDeviceDriverProperties driver = VkPhysicalDeviceDriverProperties.calloc(stack).sType$Default();
            id.pNext(driver.address());
            VkPhysicalDeviceProperties2 props = VkPhysicalDeviceProperties2.calloc(stack).sType$Default().pNext(id.address());
            vkGetPhysicalDeviceProperties2(physical, props);
            VkPhysicalDeviceProperties base = props.properties();
            identity = new DeviceIdentity(base.deviceNameString(), driver.driverInfoString(), version(base.apiVersion()),
                    bytes(id.deviceUUID()), bytes(id.driverUUID()), bytes(id.deviceLUID()), id.deviceLUIDValid());
            out.append("| 属性 | 实测值 |\n|---|---|\n");
            row(out, "GPU", base.deviceNameString());
            row(out, "API", version(base.apiVersion()));
            row(out, "vendorID/deviceID", hex(base.vendorID()) + "/" + hex(base.deviceID()));
            row(out, "deviceUUID", bytes(id.deviceUUID()));
            row(out, "driverUUID", bytes(id.driverUUID()));
            row(out, "deviceLUIDValid", id.deviceLUIDValid());
            row(out, "deviceLUID（原始字节序）", bytes(id.deviceLUID()));
            row(out, "deviceNodeMask", id.deviceNodeMask());
            row(out, "driverVersion（原始 uint32）", Integer.toUnsignedString(base.driverVersion()));
            row(out, "driverID", driver.driverID());
            row(out, "driverName", driver.driverNameString());
            row(out, "driverInfo", driver.driverInfoString());
            out.append("\n### 物理设备支持的扩展\n\n");
            try { list(out, new TreeSet<>(VulkanUtils.enumerateExtensions(physical))); }
            catch (com.mojang.renderpearl.api.device.BackendCreationException error) { throw new IllegalStateException("查询设备扩展失败", error); }
            out.append("\n### ppEnabledExtensionNames（成功创建后才属于实际 enabled）\n\n");
            list(out, enabled);
            out.append("\n### pEnabledFeatures 与 pNext 的全部 VkBool32\n\n| 结构字段 | 创建参数值 |\n|---|---|\n");
            if (info.pEnabledFeatures() != null) boolFields(out, info.pEnabledFeatures());
            Map<Integer, Class<?>> structures = new HashMap<>();
            for (var feature : selected.features()) structures.put(feature.struct().sType(), feature.struct().pNextStructClass());
            Set<Long> visited = new java.util.HashSet<>();
            long pointer = info.pNext();
            while (pointer != 0) {
                if (!visited.add(pointer)) throw new IllegalStateException("设备创建 pNext 链存在环");
                VkBaseInStructure baseIn = VkBaseInStructure.create(pointer);
                Class<?> type = structures.get(baseIn.sType());
                if (type == null) throw new IllegalStateException("设备创建出现未登记结构 sType=" + baseIn.sType());
                try { boolFields(out, (Struct<?>) type.getMethod("create", long.class).invoke(null, pointer)); }
                catch (ReflectiveOperationException error) { throw new IllegalStateException("无法读取 LWJGL feature 结构 " + type.getName(), error); }
                VkBaseInStructure next = baseIn.pNext();
                pointer = next == null ? 0 : next.address();
            }
            out.append("\n### 实际请求队列与物理队列族\n\n");
            var queues = info.pQueueCreateInfos();
            if (queues == null) throw new IllegalStateException("设备创建未提供队列");
            for (int i = queues.position(); i < queues.limit(); i++) {
                var queue = queues.get(i);
                float[] priorities = new float[queue.queueCount()];
                queue.pQueuePriorities().duplicate().get(priorities);
                out.append("- requested family=").append(queue.queueFamilyIndex()).append(" count=").append(queue.queueCount())
                        .append(" flags=").append(queue.flags()).append(" priorities=").append(java.util.Arrays.toString(priorities)).append('\n');
            }
            var count = stack.ints(0);
            vkGetPhysicalDeviceQueueFamilyProperties(physical, count, null);
            var families = VkQueueFamilyProperties.calloc(count.get(0), stack);
            vkGetPhysicalDeviceQueueFamilyProperties(physical, count, families);
            for (int i = 0; i < count.get(0); i++) {
                var family = families.get(i);
                out.append("- supported family=").append(i).append(" flags=").append(hex(family.queueFlags()))
                        .append(" count=").append(family.queueCount()).append(" timestampValidBits=").append(family.timestampValidBits()).append('\n');
            }
            externalSupport(out, physical, stack);
        }
        return new CreationEvidence(out.toString(), Set.copyOf(enabled), identity);
    }

    /** LWJGL 生成结构的所有无参 boolean getter 对应 VkBool32；反射不访问 MC 私有实现。 */
    private static void boolFields(StringBuilder out, Struct<?> structure) {
        List<Method> fields = new ArrayList<>();
        for (Method method : structure.getClass().getDeclaredMethods()) {
            if (Modifier.isPublic(method.getModifiers()) && !Modifier.isStatic(method.getModifiers())
                    && method.getParameterCount() == 0 && method.getReturnType() == boolean.class) fields.add(method);
        }
        fields.sort(java.util.Comparator.comparing(Method::getName));
        for (Method field : fields) {
            try { row(out, structure.getClass().getSimpleName() + "." + field.getName(), field.invoke(structure)); }
            catch (ReflectiveOperationException error) { throw new IllegalStateException("读取实际 feature 位失败", error); }
        }
    }

    private static void externalSupport(StringBuilder out, VkPhysicalDevice physical, MemoryStack stack) {
        out.append("\n### OPAQUE_WIN32 物理支持查询\n\n");
        var semaphoreInfo = VkPhysicalDeviceExternalSemaphoreInfo.calloc(stack).sType$Default()
                .handleType(VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT);
        var semaphore = VkExternalSemaphoreProperties.calloc(stack).sType$Default();
        vkGetPhysicalDeviceExternalSemaphoreProperties(physical, semaphoreInfo, semaphore);
        out.append("binary semaphore: importable=").append((semaphore.externalSemaphoreFeatures() & VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0)
                .append(" exportable=").append((semaphore.externalSemaphoreFeatures() & VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0)
                .append(" compatibleHandleTypes=").append(hex(semaphore.compatibleHandleTypes()))
                .append(" exportFromImportedHandleTypes=").append(hex(semaphore.exportFromImportedHandleTypes())).append("。\n\n");
        out.append("图像候选为 2D / optimal / flags=0 / samples=1；usage 是查询组合，不是已经冻结的共享契约。\n\n")
                .append("| VkFormat | usage | VkResult | importable | exportable | dedicatedOnly | compatibleHandleTypes |\n|---|---|---|---|---|---|---|\n");
        for (int format : new int[] {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT}) {
            for (int usage : new int[] {VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT,
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT}) {
                var external = VkPhysicalDeviceExternalImageFormatInfo.calloc(stack).sType$Default()
                        .handleType(VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT);
                var info = VkPhysicalDeviceImageFormatInfo2.calloc(stack).sType$Default().pNext(external.address())
                        .format(format).type(VK_IMAGE_TYPE_2D).tiling(VK_IMAGE_TILING_OPTIMAL).usage(usage).flags(0);
                var resultExternal = VkExternalImageFormatProperties.calloc(stack).sType$Default();
                var properties = VkImageFormatProperties2.calloc(stack).sType$Default().pNext(resultExternal.address());
                int status = vkGetPhysicalDeviceImageFormatProperties2(physical, info, properties);
                if (status == VK_ERROR_FORMAT_NOT_SUPPORTED) {
                    out.append('|').append(format).append('|').append(hex(usage)).append('|').append(status).append("|无有效结果|无有效结果|无有效结果|无有效结果|\n");
                    continue;
                }
                if (status != VK_SUCCESS) throw new IllegalStateException("查询外部图像失败 VkResult=" + status);
                int features = resultExternal.externalMemoryProperties().externalMemoryFeatures();
                out.append('|').append(format).append('|').append(hex(usage)).append('|').append(status).append('|')
                        .append((features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0).append('|')
                        .append((features & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT) != 0).append('|')
                        .append((features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0).append('|')
                        .append(hex(resultExternal.externalMemoryProperties().compatibleHandleTypes())).append("|\n");
            }
        }
    }

    public static synchronized void deviceCreated(CreationEvidence creation, int status, long handle) {
        evidence.append(creation.markdown()).append("\nvkCreateDevice VkResult=").append(status).append(" device=").append(hex(handle)).append("。\n\n");
        deviceHandle = handle;
        deviceIdentity = creation.identity();
        runtimeBackend = "Vulkan";
        deviceIsClosed = false;
        boolean enabled = status == VK_SUCCESS && creation.extensions().containsAll(SHARED_EXTENSIONS);
        sharedExtensionsEnabled = enabled;
        evidence.append("共享输出所需逻辑设备扩展已实际启用：").append(enabled).append("。\n\n");
        PathTracerClient.LOGGER.info("[present.capabilities] vkCreateDevice result={} device={} external memory/semaphore enabled={} extensions={}",
                status, hex(handle), enabled, creation.extensions());
        writeReport();
    }

    public static synchronized void swapchainCreated(long device, VkSwapchainCreateInfoKHR info, int status, long handle) {
        evidence.append("## 交换链创建证据\n\n");
        evidence.append("device=").append(hex(device)).append(" swapchain=").append(hex(handle)).append(" VkResult=").append(status)
                .append(" extent=").append(info.imageExtent().width()).append('x').append(info.imageExtent().height())
                .append(" format=").append(info.imageFormat()).append(" colorSpace=").append(info.imageColorSpace())
                .append(" usage=").append(hex(info.imageUsage())).append(" presentMode=").append(info.presentMode())
                .append(" minImageCount=").append(info.minImageCount()).append(" sharingMode=").append(info.imageSharingMode())
                .append(" preTransform=").append(info.preTransform()).append(" compositeAlpha=").append(info.compositeAlpha()).append("。\n\n");
        writeReport();
    }

    public static synchronized void frameStarted(RenderTarget renderTarget) {
        var frontend = RenderSystem.getDevice();
        if (!runtimeDeviceRecorded) {
            if (!(frontend instanceof FrontendGpuDevice device)) throw new IllegalStateException("UI 设备不是 MC 26.3 FrontendGpuDevice");
            var backend = ((FrontendGpuDeviceAccessor) device).pathtracer$backend();
            runtimeBackend = backend instanceof VulkanDevice ? "Vulkan" : backend.getClass().getSimpleName();
            evidence.append("## 实际后端与队列\n\nbackend=").append(backend.getClass().getName()).append("。\n\n");
            if (backend instanceof VulkanDevice vk) {
                if (vk.vkDevice().address() != deviceHandle) throw new IllegalStateException("运行设备不匹配创建证据");
                var caps = vk.vkDevice().getCapabilities();
                evidence.append("LWJGL Vulkan12=").append(caps.Vulkan12)
                        .append(" VK_KHR_external_memory_win32=").append(caps.VK_KHR_external_memory_win32)
                        .append(" VK_KHR_external_semaphore_win32=").append(caps.VK_KHR_external_semaphore_win32).append("。\n\n");
                for (var queue : List.of(vk.graphicsQueue(), vk.computeQueue(), vk.transferQueue())) {
                    evidence.append("- runtime queue=").append(hex(queue.vkQueue().address())).append(" family=").append(queue.queueFamilyIndex()).append('\n');
                }
                evidence.append("\n顺序依次为 graphics、compute、transfer；同句柄表示队列别名。\n\n");
            }
            runtimeDeviceRecorded = true;
        }
        var color = renderTarget.getColorTexture();
        var depth = renderTarget.getDepthTexture();
        int sw = -1, sh = -1, sf = -1, si = -1;
        var surface = Minecraft.getInstance().windowSurface();
        if (surface instanceof FrontendGpuSurface fs) {
            var backend = ((FrontendGpuSurfaceAccessor) fs).pathtracer$backend();
            if (backend instanceof VulkanGpuSurfaceAccessor vk) {
                sw = vk.pathtracer$swapchainWidth(); sh = vk.pathtracer$swapchainHeight();
                sf = vk.pathtracer$swapchainImageFormat(); si = vk.pathtracer$swapchainImages().size();
            }
        }
        boolean firstWorld = !inWorldRecorded && Minecraft.getInstance().level != null;
        if (renderTarget.width != targetWidth || renderTarget.height != targetHeight || color != targetColor || depth != targetDepth
                || sw != surfaceWidth || sh != surfaceHeight || sf != surfaceFormat || si != surfaceImages || firstWorld) {
            targetWidth = renderTarget.width; targetHeight = renderTarget.height;
            targetColor = color; targetDepth = depth;
            surfaceWidth = sw; surfaceHeight = sh; surfaceFormat = sf; surfaceImages = si;
            String current = "size=" + targetWidth + "x" + targetHeight
                    + " color=" + (color == null ? "未分配" : color.getFormat()) + " depth=" + (depth == null ? "无" : depth.getFormat())
                    + " swapchain=" + sw + "x" + sh + " format=" + sf + " images=" + si;
            target = current;
            if (firstWorld) inWorldRecorded = true;
            evidence.append("## 渲染目标观察\n\n").append(current).append(" worldLoaded=").append(Minecraft.getInstance().level != null).append("。\n\n");
            writeReport();
        }
    }

    public static synchronized void encoderEvent(String event) {
        if (encoderTraceComplete) return;
        String kind = event.split(" ", 2)[0];
        counts.merge(kind, 1L, Long::sum);
        if (presents < TRACE_PRESENTS) trace.add(event);
    }

    public static synchronized void presented() {
        encoderEvent("surface.present.return");
        presents++;
        if (presents <= TRACE_PRESENTS) writeReport();
        if (presents == TRACE_PRESENTS) encoderTraceComplete = true;
        if (!exitRequested && EXIT_AFTER_PRESENTS > 0 && presents >= EXIT_AFTER_PRESENTS
                && Minecraft.getInstance().isGameLoadFinished()) {
            if (!Boolean.getBoolean("pathtracer.capabilities.only")) throw new IllegalStateException("自动结束仅允许能力专项会话");
            exitRequested = true;
            evidence.append("## 专项会话结束请求\n\n资源加载完成，已观察 ").append(presents).append(" 次 present 返回；调用 Minecraft.stop() 请求正常关闭。\n\n");
            writeReport();
            Minecraft.getInstance().stop();
        }
    }

    /** 游戏设备正常销毁返回只证明 UI 生命周期；尚无跨设备资源可据此验收。 */
    public static synchronized void deviceClosed(long handle) {
        if (handle != deviceHandle) throw new IllegalStateException("销毁设备不匹配创建证据");
        deviceIsClosed = true;
        evidence.append("## UI 设备关闭证据\n\nVulkanDevice.close() 正常返回，device=").append(hex(handle)).append("；本次没有 Native 共享资源。\n\n");
        writeReport();
    }

    /** 首批呈现之后，普通帧不再分配编码器跟踪字符串。 */
    public static boolean tracingEncoder() { return !encoderTraceComplete; }

    /** 写出明确边界：能力查询成功不等于共享导入、GPU 同步或正式所有权验收。 */
    private static void writeReport() {
        writeReport(false);
    }

    /** 用户主动导出始终生成真实证据，不受自动诊断落盘开关影响。 */
    public static synchronized Path exportReport() {
        writeReport(true);
        return reportPath();
    }

    private static Path reportPath() {
        Path archive = Path.of("pathtracer", RUN_ID, "ui-device-capabilities.md").toAbsolutePath();
        return Path.of(System.getProperty("pathtracer.capabilities.report", archive.toString())).toAbsolutePath();
    }

    private static void writeReport(boolean force) {
        if (!force && !Boolean.getBoolean("pathtracer.capabilities.only") && !RendererSettingsStore.automaticReportsEnabled()) return;
        String header = "# UI Device 运行时能力证据\n\n日期：" + OffsetDateTime.now(ZoneId.of("Asia/Shanghai"))
                + "  \nrunId：`" + RUN_ID + "`  \nMC 26.3 / Java " + Runtime.version() + "。\n\n"
                + "本报告由 `present/UiDeviceCapabilityProbe` 生成；当前只验证 UI device 的创建期能力与原版呈现排队边界。"
                + "尚未验证 Native 同 GPU 匹配、共享分配导入、ready/released 双设备同步、全场景阻断、跨设备资源重建/关闭。"
                + "本次会话是显式专项探查，不能作为正式新模式验收。\n\n"
                + "Vulkan 1.2 已包含 external memory/semaphore、external capability、get_physical_device_properties2、"
                + "get_memory_requirements2 与 dedicated allocation；两个 Win32 扩展仍需显式启用，无附加 binary semaphore feature。"
                + "timeline 跨设备方案不属于本次能力结论。\n\n";
        StringBuilder report = new StringBuilder(header).append(evidence);
        report.append("## 运行类文件指纹\n\n");
        for (String name : List.of("present/UiDeviceCapabilityProbe", "mixin/VulkanFeatureSetsMixin", "hook/mixin/VulkanDeviceCreationProbeMixin",
                "hook/mixin/VulkanDeviceLifetimeProbeMixin", "hook/mixin/VulkanEncoderProbeMixin", "hook/mixin/VulkanSurfaceProbeMixin", "hook/mixin/UiDeviceFrameProbeMixin")) {
            String resource = "/com/minecraftpathtracer/client/" + name + ".class";
            try (var stream = UiDeviceCapabilityProbe.class.getResourceAsStream(resource)) {
                if (stream == null) throw new IllegalStateException("缺少运行类文件证据 " + resource);
                report.append("- `").append(name).append(".class` SHA-256: `")
                        .append(HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(stream.readAllBytes()))).append("`\n");
            } catch (IOException error) { throw new UncheckedIOException("读取运行类文件失败", error); }
            catch (NoSuchAlgorithmException error) { throw new IllegalStateException("SHA-256 不可用", error); }
        }
        report.append('\n');
        report.append("## 首三个 present 的真实编码器顺序\n\n```text\n");
        for (String event : trace) report.append(event).append('\n');
        report.append("```\n\n操作成功返回计数（报告写出时快照，非 GPU 完成证明）：").append(counts).append("。\n\n")
                .append("静态提交关系与所有权设计见 [全场景矩阵](p0-ownership-matrix.md)。规范依据见 [探针说明](ui-device-probe.md)。\n");
        Path archive = Path.of("pathtracer", RUN_ID, "ui-device-capabilities.md").toAbsolutePath();
        Path configured = reportPath();
        try {
            Files.createDirectories(archive.getParent());
            Files.writeString(archive, report, StandardCharsets.UTF_8);
            if (!archive.equals(configured)) {
                Files.createDirectories(configured.getParent());
                Files.writeString(configured, report, StandardCharsets.UTF_8);
            }
        } catch (IOException error) { throw new UncheckedIOException("UI 设备能力证据落盘失败", error); }
    }

    private static void list(StringBuilder out, Set<String> values) { for (String value : values) out.append("- `").append(value).append("`\n"); }
    private static void row(StringBuilder out, String key, Object value) { out.append('|').append(key).append('|').append(String.valueOf(value).replace("|", "\\|").replace('\n', ' ')).append("|\n"); }
    private static String bytes(ByteBuffer source) { byte[] copy = new byte[source.remaining()]; source.duplicate().get(copy); return HexFormat.of().formatHex(copy); }
    private static String hex(long value) { return "0x" + Long.toHexString(value); }
    private static String version(int value) { return VK_VERSION_MAJOR(value) + "." + VK_VERSION_MINOR(value) + "." + VK_VERSION_PATCH(value); }
}
