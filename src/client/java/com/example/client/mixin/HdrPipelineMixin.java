package com.example.client.mixin;

import com.example.vulkan.HdrPipelines;
import com.example.vulkan.LinuxHdr10;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.backend.api.BackendRenderPipeline.CreateInfo;
import com.mojang.renderpearl.backend.vulkan.VulkanDevice;
import com.mojang.renderpearl.backend.vulkan.VulkanRenderPipeline;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Unique;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfoReturnable;

@Mixin(value = VulkanRenderPipeline.class, remap = false)
public abstract class HdrPipelineMixin implements HdrPipelines.Owner {
    @Unique private HdrPipelines.Variants orion$hdr;

    @Override
    public HdrPipelines.Variants orion$variants() {
        return orion$hdr;
    }

    @Inject(method = "compile", at = @At("RETURN"))
    private static void orion$remember(
            VulkanDevice device, CreateInfo info, CallbackInfoReturnable<VulkanRenderPipeline> result) {
        if (!LinuxHdr10.requested() || result.getReturnValue() == null)
            return;
        for (var state : info.colorTargetStates()) {
            if (state != null && state.format() == GpuFormat.RGBA8_UNORM) {
                ((HdrPipelineMixin) (Object) result.getReturnValue()).orion$hdr =
                        new HdrPipelines.Variants(info);
                break;
            }
        }
    }

    @Inject(method = "close", at = @At("HEAD"))
    private void orion$release(CallbackInfo ci) {
        if (orion$hdr != null) {
            orion$hdr.close();
            orion$hdr = null;
        }
    }
}
