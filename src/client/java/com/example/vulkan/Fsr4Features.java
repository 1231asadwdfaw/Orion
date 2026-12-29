package com.example.vulkan;

import com.mojang.renderpearl.backend.vulkan.VulkanPhysicalDevice;
import com.mojang.renderpearl.backend.vulkan.init.VulkanFeature;
import com.mojang.renderpearl.backend.vulkan.init.VulkanPNextStruct;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.vulkan.*;
import java.util.Set;

/** RTest's portable INT8 requirements, expressed with RenderPearl 26.3 feature structs. */
public final class Fsr4Features {
    private Fsr4Features() {}
    private static final String DERIVATIVES = "VK_KHR_compute_shader_derivatives";
    private static final String PUSH = "VK_KHR_push_descriptor";

    public static boolean supported(VulkanPhysicalDevice physical) {
        if (!"Linux".equals(System.getProperty("os.name")) || "0".equals(System.getenv("ORION_FSR4"))
                || !physical.hasDeviceExtension(DERIVATIVES) || !physical.hasDeviceExtension(PUSH)) return false;
        try (MemoryStack stack = MemoryStack.stackPush()) {
            var device = physical.vkPhysicalDevice();
            var p = VkPhysicalDeviceProperties2.calloc(stack).sType$Default();
            var controls = VkPhysicalDeviceFloatControlsProperties.calloc(stack).sType$Default();
            p.pNext(controls.address());
            VK12.vkGetPhysicalDeviceProperties2(device, p);
            if (p.properties().apiVersion() < VK13.VK_API_VERSION_1_3
                    || !controls.shaderDenormPreserveFloat16()) return false;
            var f = VkPhysicalDeviceFeatures2.calloc(stack).sType$Default();
            var v12 = VkPhysicalDeviceVulkan12Features.calloc(stack).sType$Default();
            var v13 = VkPhysicalDeviceVulkan13Features.calloc(stack).sType$Default();
            var linear = VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR.calloc(stack).sType$Default();
            f.pNext(v12.address());
            v12.pNext(v13.address());
            v13.pNext(linear.address());
            VK12.vkGetPhysicalDeviceFeatures2(device, f);
            return f.features().shaderInt16() && f.features().shaderStorageImageWriteWithoutFormat()
                    && v12.shaderFloat16() && v12.shaderInt8() && v13.shaderIntegerDotProduct()
                    && linear.computeDerivativeGroupLinear();
        }
    }

    public static void addExtensions(Set<String> extensions) {
        extensions.add(DERIVATIVES);
        extensions.add(PUSH);
    }

    public static void addFeatures(Set<VulkanFeature> features) {
        // Orion already requests shaderFloat16 and formatless writes.
        features.add(new VulkanFeature(new VulkanPNextStruct(VkPhysicalDeviceFeatures2.class), "shaderInt16"));
        features.add(new VulkanFeature(new VulkanPNextStruct(VkPhysicalDeviceVulkan12Features.class), "shaderInt8"));
        features.add(new VulkanFeature(new VulkanPNextStruct(VkPhysicalDeviceVulkan13Features.class), "shaderIntegerDotProduct"));
        features.add(new VulkanFeature(new VulkanPNextStruct(VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR.class),
                "computeDerivativeGroupLinear"));
    }
}
