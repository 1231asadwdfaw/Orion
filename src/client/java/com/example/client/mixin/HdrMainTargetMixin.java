package com.example.client.mixin;

import com.example.vulkan.LinuxHdr10;
import com.mojang.blaze3d.pipeline.MainTarget;
import com.mojang.renderpearl.api.GpuFormat;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.ModifyArg;

@Mixin(MainTarget.class)
public abstract class HdrMainTargetMixin {
    @ModifyArg(method = "<init>(II)V",
            at = @At(value = "INVOKE",
                    target = "Lcom/mojang/blaze3d/pipeline/RenderTarget;<init>(Ljava/lang/String;Lcom/mojang/"
                             + "renderpearl/api/GpuFormat;Lcom/mojang/renderpearl/api/GpuFormat;)V"),
            index = 1)
    private static GpuFormat
    orion$mainFormat(GpuFormat format) {
        return LinuxHdr10.floating() ? GpuFormat.RGBA16_FLOAT : format;
    }
}
