package com.example.vulkan;

import com.mojang.renderpearl.backend.vulkan.init.VulkanFeature;
import java.util.HashSet;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.vulkan.*;

public final class Fsr4FeaturesTest {
    public static void main(String[] args) {
        var features = new HashSet<VulkanFeature>();
        Fsr4Features.addFeatures(features);
        Fsr4Features.addFeatures(features);
        if (features.size() != 4) throw new AssertionError(features);
        try (var stack = MemoryStack.stackPush()) {
            var f = VkPhysicalDeviceFeatures2.calloc(stack).sType$Default();
            var v12 = VkPhysicalDeviceVulkan12Features.calloc(stack).sType$Default();
            var v13 = VkPhysicalDeviceVulkan13Features.calloc(stack).sType$Default();
            var linear = VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR.calloc(stack).sType$Default();
            f.pNext(v12.address());
            v12.pNext(v13.address());
            v13.pNext(linear.address());
            for (var feature : features) {
                feature.set(f, true, stack);
                if (!feature.get(f)) throw new AssertionError(feature);
            }
            if (!f.features().shaderInt16() || !v12.shaderInt8() ||
                !v13.shaderIntegerDotProduct() || !linear.computeDerivativeGroupLinear())
                throw new AssertionError("wrong pNext fields");
            System.out.println("RenderPearl FSR4 feature chain verified");
        }
    }
}
