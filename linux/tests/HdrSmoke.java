package oriontest;

import static org.lwjgl.vulkan.EXTSwapchainColorspace.*;
import static org.lwjgl.vulkan.KHRSurface.*;
import static org.lwjgl.vulkan.KHRSwapchain.*;
import static org.lwjgl.vulkan.VK10.*;

import com.example.vulkan.HdrPipelines;
import com.example.vulkan.LinuxHdr10;
import com.example.vulkan.NativeVulkan;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.pipeline.ColorTargetState;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.*;
import org.lwjgl.sdl.*;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.system.MemoryUtil;
import org.lwjgl.vulkan.*;

/** Runs from a private test mod loaded by Knot. No world, game entrypoint or visible window. */
public final class HdrSmoke {
    static void check(boolean ok, String why) {
        if (!ok)
            throw new AssertionError(why);
    }
    static void vk(int result) { check(result == VK_SUCCESS, "VkResult " + result); }
    public static void test(boolean wsi) {
        try (var stack = MemoryStack.stackPush()) {
            var formats = VkSurfaceFormatKHR.calloc(2, stack);
            MemoryUtil.memPutInt(
                    formats.get(0).address() + VkSurfaceFormatKHR.FORMAT, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
            MemoryUtil.memPutInt(
                    formats.get(1).address() + VkSurfaceFormatKHR.COLORSPACE, VK_COLOR_SPACE_HDR10_ST2084_EXT);
            check(!LinuxHdr10.offered(formats), "must match the same format/space pair");
            MemoryUtil.memPutInt(
                    formats.get(0).address() + VkSurfaceFormatKHR.COLORSPACE, VK_COLOR_SPACE_HDR10_ST2084_EXT);
            check(LinuxHdr10.offered(formats), "PQ pair");
            check(!LinuxHdr10.offered(formats.position(1)), "respect buffer slice");
            var metadata = VkHdrMetadataEXT.calloc(stack).sType$Default();
            LinuxHdr10.fillMetadata(metadata);
            check(metadata.maxLuminance() == 1000 && metadata.maxFrameAverageLightLevel() == 400, "metadata");
        }
        var pixel = ByteBuffer.allocate(16).order(ByteOrder.nativeOrder());
        pixel.putShort(8, Float.floatToFloat16(2))
                .putShort(10, Float.floatToFloat16(.5f))
                .putShort(12, Float.floatToFloat16(-.001f));
        check(LinuxHdr10.screenshot(pixel, 8) == 0xff0080ff, "PNG readback");
        var t = new ColorTargetState(Optional.empty(), GpuFormat.RGBA8_UNORM, 7);
        var states = HdrPipelines.adapt(Arrays.asList(t, null, t), 4);
        check(states.get(0) == t && states.get(1) == null && states.get(2).format() == GpuFormat.RGBA16_FLOAT
                        && states.get(2).writeMask() == 7
                        && states.get(2).blendFunction().equals(t.blendFunction()),
                "attachment mask");
        check(NativeVulkan.isLoaded(), "bundled native library");
        check((NativeVulkan.queryHDRStatusNative() & 32) == 0, "premature PQ");
        System.out.println("Verified format pairs, metadata, F2, FP16 attachment mask and JNI");
        if (wsi)
            probe();
    }

    static void probe() {
        check(SDLInit.SDL_Init(SDLInit.SDL_INIT_VIDEO), "SDL video");
        long window = SDLVideo.SDL_CreateWindow(
                "Orion test", 320, 180, SDLVideo.SDL_WINDOW_HIDDEN | SDLVideo.SDL_WINDOW_VULKAN);
        check(window != 0, "hidden window");
        try (var stack = MemoryStack.stackPush()) {
            var enabled = new HashSet<String>();
            var required = SDLVulkan.SDL_Vulkan_GetInstanceExtensions();
            while (required.hasRemaining()) enabled.add(required.getStringUTF8());
            LinuxHdr10.extensions(enabled);
            check(enabled.contains(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME), "colorspace extension");
            var names = stack.mallocPointer(enabled.size());
            for (String s : enabled) names.put(stack.UTF8(s));
            var app = VkApplicationInfo.calloc(stack).sType$Default().apiVersion(VK13.VK_API_VERSION_1_3);
            var ci = VkInstanceCreateInfo.calloc(stack)
                             .sType$Default()
                             .pApplicationInfo(app)
                             .ppEnabledExtensionNames(names.flip());
            var ptr = stack.mallocPointer(1);
            vk(vkCreateInstance(ci, null, ptr));
            var instance = new VkInstance(ptr.get(0), ci);
            var handle = stack.callocLong(1);
            check(SDLVulkan.SDL_Vulkan_CreateSurface(window, instance, null, handle), "surface");
            long surface = handle.get(0);
            var count = stack.ints(0);
            vk(vkEnumeratePhysicalDevices(instance, count, null));
            var devices = stack.mallocPointer(count.get(0));
            vk(vkEnumeratePhysicalDevices(instance, count, devices));
            VkPhysicalDevice gpu = null;
            var properties = VkPhysicalDeviceProperties.malloc(stack);
            while (devices.hasRemaining()) {
                var candidate = new VkPhysicalDevice(devices.get(), instance);
                vkGetPhysicalDeviceProperties(candidate, properties);
                if (properties.deviceType() == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                    gpu = candidate;
                    break;
                }
            }
            check(gpu != null, "discrete GPU");
            vk(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, count, null));
            var list = VkSurfaceFormatKHR.calloc(count.get(0), stack);
            vk(vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, count, list));
            var q = VkDeviceQueueCreateInfo.calloc(1, stack)
                            .sType$Default()
                            .queueFamilyIndex(0)
                            .pQueuePriorities(stack.floats(1f));
            vk(vkGetPhysicalDeviceSurfaceSupportKHR(gpu, 0, surface, count));
            check(count.get(0) != 0, "present queue");
            var dci =
                    VkDeviceCreateInfo.calloc(stack)
                            .sType$Default()
                            .pQueueCreateInfos(q)
                            .ppEnabledExtensionNames(stack.pointers(stack.UTF8(VK_KHR_SWAPCHAIN_EXTENSION_NAME),
                                    stack.UTF8(EXTHdrMetadata.VK_EXT_HDR_METADATA_EXTENSION_NAME)));
            vk(vkCreateDevice(gpu, dci, null, ptr));
            var device = new VkDevice(ptr.get(0), gpu, dci);
            for (boolean hdr : new boolean[] {false, true, true, false}) {
                LinuxHdr10.surface(window, device, hdr && LinuxHdr10.offered(list));
                var sc = VkSwapchainCreateInfoKHR.calloc(stack)
                                 .sType$Default()
                                 .surface(surface)
                                 .imageFormat(VK_FORMAT_R8G8B8A8_UNORM)
                                 .imageColorSpace(VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                                 .minImageCount(3)
                                 .imageArrayLayers(1)
                                 .imageUsage(VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                                 .preTransform(VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                                 .compositeAlpha(VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                                 .presentMode(VK_PRESENT_MODE_FIFO_KHR);
                sc.imageExtent().set(320, 180);
                vk(LinuxHdr10.create(device, sc, null, handle));
                check(hdr == LinuxHdr10.active() && hdr == ((NativeVulkan.queryHDRStatusNative() & 32) != 0),
                        LinuxHdr10.status());
                check(sc.imageColorSpace()
                                == (hdr ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR),
                        "space");
                check(sc.imageFormat() == (hdr ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM),
                        "format");
                vkDestroySwapchainKHR(device, handle.get(0), null);
                LinuxHdr10.close(device.address());
            }
            vkDestroyDevice(device, null);
            SDLVulkan.SDL_Vulkan_DestroySurface(instance, surface, null);
            vkDestroyInstance(instance, null);
            System.out.println(
                    "Verified packaged Wayland swapchains, HDR activation, metadata and SDR fallback");
        } finally {
            SDLVideo.SDL_DestroyWindow(window);
            SDLInit.SDL_Quit();
        }
    }
}
