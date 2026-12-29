package com.example.vulkan;

import static org.lwjgl.vulkan.EXTSwapchainColorspace.*;
import static org.lwjgl.vulkan.VK10.*;

import com.example.client.config.RTXSettingsConfig;
import java.nio.IntBuffer;
import java.nio.LongBuffer;
import java.util.Set;
import org.lwjgl.sdl.SDLProperties;
import org.lwjgl.sdl.SDLVideo;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.vulkan.*;

/**
 * RTest's surface/attachment negotiation adapted to Orion's HDR10 transport.
 * A main target lives for a whole client session. Never change its color
 * contract on a settings click or before a swapchain creation succeeds.
 */
public final class LinuxHdr10 {
    private LinuxHdr10() {}
    private static final int FORMAT = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    private static final int SPACE = VK_COLOR_SPACE_HDR10_ST2084_EXT;
    private static volatile boolean requested, floating, active;
    private static volatile String status = "SDR";
    private static long window, nextDisplayPoll;
    private static boolean lastDisplayAllowsHdr;
    private static final String OVERRIDE = System.getenv("ORION_HDR");

    public static boolean requested() { return requested; }
    public static boolean floating() { return floating; }
    public static boolean active() { return active; }
    public static String status() {
        if ("0".equals(OVERRIDE) || "1".equals(OVERRIDE))
            return status + "（启动参数）";
        return requested == RTXSettingsConfig.isHDREnabled() ? status : status + "（重启后切换）";
    }

    public static void extensions(Set<String> extensions) {
        requested = "1".equals(OVERRIDE) || (!"0".equals(OVERRIDE) && RTXSettingsConfig.isHDREnabled());
        if (!requested)
            return;
        status = "SDR（缺少交换链色彩空间扩展）";
        if (hasInstanceExtension(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME))
            extensions.add(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    }

    public static boolean offered(VkSurfaceFormatKHR.Buffer formats) {
        for (int i = formats.position(); i < formats.limit(); i++) {
            var f = formats.get(i);
            if (f.format() == FORMAT && f.colorSpace() == SPACE)
                return true;
        }
        return false;
    }

    public static void surface(long handle, VkDevice device, boolean supported) {
        window = handle;
        floating = requested && NativeVulkan.rtActive && NativeVulkan.isLoaded() && supported
                && device.getCapabilitiesInstance().VK_EXT_swapchain_colorspace
                && "wayland".equals(SDLVideo.SDL_GetCurrentVideoDriver())
                && supportsMainTarget(device.getPhysicalDevice());
        if (NativeVulkan.isLoaded()) {
            NativeVulkan.setHDREnabledNative(requested);
            NativeVulkan.setHDRSurfaceSupportedNative(supported);
        }
        if (requested)
            status = floating ? "HDR10 协商中" : "SDR（Wayland 或 HDR10 格式不可用）";
        System.out.println(
                "[ORION-HDR] requested=" + requested + " pqOffered=" + supported + " fp16Main=" + floating);
    }

    // Verify the full set of main attachment uses before changing the format.
    private static boolean supportsMainTarget(VkPhysicalDevice physical) {
        try (var stack = MemoryStack.stackPush()) {
            var p = VkFormatProperties.calloc(stack);
            vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R16G16B16A16_SFLOAT, p);
            int required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT
                    | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT
                    | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
            return (p.optimalTilingFeatures() & required) == required;
        }
    }

    // KWin can change HDR state without resizing the window. Ask RenderPearl
    // to rebuild once per change, keeping PQ and the old swapchain in sync.
    public static boolean displayChanged() {
        if (!floating)
            return false;
        long now = System.nanoTime();
        if (nextDisplayPoll != 0 && now - nextDisplayPoll < 0)
            return false;
        nextDisplayPoll = now + 1_000_000_000L;
        boolean previous = lastDisplayAllowsHdr;
        lastDisplayAllowsHdr = displayAllowsHdr();
        return previous != lastDisplayAllowsHdr;
    }

    private static boolean displayAllowsHdr() {
        int id = SDLVideo.SDL_GetDisplayForWindow(window);
        int props = id == 0 ? 0 : SDLVideo.SDL_GetDisplayProperties(id);
        // SDL can lack this property. In that case use the explicit user
        // request and the negotiated Wayland surface, as in RTest.
        return props == 0
                || SDLProperties.SDL_GetBooleanProperty(
                        props, SDLVideo.SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, true);
    }

    private static boolean stillOffered(VkDevice device, long surface) {
        try (var stack = MemoryStack.stackPush()) {
            var p = device.getPhysicalDevice();
            var count = stack.callocInt(1);
            if (KHRSurface.vkGetPhysicalDeviceSurfaceFormatsKHR(p, surface, count, null) != VK_SUCCESS
                    || count.get(0) <= 0)
                return false;
            var formats = VkSurfaceFormatKHR.calloc(count.get(0), stack);
            return KHRSurface.vkGetPhysicalDeviceSurfaceFormatsKHR(p, surface, count, formats) == VK_SUCCESS
                    && offered(formats);
        }
    }

    public static int create(
            VkDevice device, VkSwapchainCreateInfoKHR ci, VkAllocationCallbacks allocator, LongBuffer out) {
        if (!floating)
            return KHRSwapchain.vkCreateSwapchainKHR(device, ci, allocator, out);
        int oldFormat = ci.imageFormat(), oldSpace = ci.imageColorSpace();
        int w = ci.imageExtent().width(), h = ci.imageExtent().height();
        active = false;
        lastDisplayAllowsHdr = displayAllowsHdr();
        if (!lastDisplayAllowsHdr)
            status = "SDR（SDL 报告显示器 HDR 已关闭）";
        else if (!stillOffered(device, ci.surface()))
            status = "SDR（当前表面不支持 HDR10）";
        else if (!NativeVulkan.prepareHdr10(device.getPhysicalDevice().address(), device.address(), w, h))
            status = "SDR（HDR 合成初始化失败）";
        else {
            ci.imageFormat(FORMAT).imageColorSpace(SPACE);
            int result = KHRSwapchain.vkCreateSwapchainKHR(device, ci, allocator, out);
            if (result == VK_SUCCESS) {
                NativeVulkan.commitHdr10(device.address(), true);
                active = true;
                status = "HDR10 PQ · BT.2020 · 10 bit";
                boolean metadata = device.getCapabilities().VK_EXT_hdr_metadata;
                if (metadata) {
                    try (var stack = MemoryStack.stackPush()) {
                        var m = VkHdrMetadataEXT.calloc(1, stack);
                        m.get(0).sType$Default();
                        fillMetadata(m.get(0));
                        EXTHdrMetadata.vkSetHdrMetadataEXT(device, stack.longs(out.get(out.position())), m);
                    }
                }
                System.out.println("[ORION-HDR] committed HDR10 PQ " + w + "x" + h + " metadata=" + metadata);
                return result;
            }
            ci.imageFormat(oldFormat).imageColorSpace(oldSpace);
            status = "SDR（HDR10 交换链创建失败 " + result + "）";
            // Never retry with a retired old swapchain or after device loss.
            if (ci.oldSwapchain() != 0 || result == VK_ERROR_DEVICE_LOST
                    || result == KHRSurface.VK_ERROR_SURFACE_LOST_KHR) {
                NativeVulkan.commitHdr10(device.address(), false);
                return result;
            }
        }
        NativeVulkan.commitHdr10(device.address(), false);
        System.err.println("[ORION-HDR] " + status);
        return KHRSwapchain.vkCreateSwapchainKHR(device, ci, allocator, out);
    }

    // Match Streamline.cpp's BT.2020/D65 static mastering metadata.
    public static void fillMetadata(VkHdrMetadataEXT m) {
        m.displayPrimaryRed().set(.708f, .292f);
        m.displayPrimaryGreen().set(.170f, .797f);
        m.displayPrimaryBlue().set(.131f, .046f);
        m.whitePoint().set(.3127f, .3290f);
        m.maxLuminance(1000f).minLuminance(.05f).maxContentLightLevel(1000f).maxFrameAverageLightLevel(400f);
    }

    public static void close(long device) {
        if (floating)
            NativeVulkan.commitHdr10(device, false);
        floating = active = false;
        window = nextDisplayPoll = 0;
        status = "SDR";
    }

    public static int screenshot(java.nio.ByteBuffer pixels, int offset) {
        int abgr = 0xff000000;
        for (int i = 0; i < 3; i++) {
            float c = Float.float16ToFloat(pixels.getShort(offset + 2 * i));
            abgr |= Math.clamp(Math.round(c * 255), 0, 255) << (8 * i);
        }
        return abgr;
    }

    private static boolean hasInstanceExtension(String name) {
        try (MemoryStack stack = MemoryStack.stackPush()) {
            IntBuffer count = stack.callocInt(1);
            if (VK10.vkEnumerateInstanceExtensionProperties((String) null, count, null) != VK10.VK_SUCCESS) {
                return false;
            }
            VkExtensionProperties.Buffer properties = VkExtensionProperties.calloc(count.get(0), stack);
            if (VK10.vkEnumerateInstanceExtensionProperties((String) null, count, properties)
                    != VK10.VK_SUCCESS) {
                return false;
            }
            for (int index = 0; index < properties.limit(); index++) {
                if (name.equals(properties.get(index).extensionNameString())) {
                    return true;
                }
            }
            return false;
        }
    }
}
