package com.example.client.mixin;

import com.example.vulkan.HdrPipelines;
import com.example.vulkan.LinuxHdr10;
import com.mojang.renderpearl.api.GpuFormat;
import com.mojang.renderpearl.api.commands.RenderPassDescriptor;
import com.mojang.renderpearl.api.pipeline.CompiledRenderPipeline;
import com.mojang.renderpearl.frontend.FrontendRenderPass;
import com.mojang.renderpearl.frontend.FrontendRenderPipeline;
import java.util.List;
import java.util.Optional;
import org.joml.Vector4fc;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.ModifyVariable;

@Mixin(value = FrontendRenderPass.class, remap = false)
public abstract class HdrRenderPassMixin {
    @Shadow @Final private List<RenderPassDescriptor.Attachment<Optional<Vector4fc>>> colorAttachments;

    @ModifyVariable(method = "setPipeline", at = @At("HEAD"), argsOnly = true)
    private CompiledRenderPipeline orion$matchTargets(CompiledRenderPipeline src) {
        if (!LinuxHdr10.floating() || !(src instanceof FrontendRenderPipeline pipeline)
                || !(pipeline.backendRenderPipeline() instanceof HdrPipelines.Owner owner))
            return src;
        var states = pipeline.colorTargetStates();
        int count = Math.min(states.size(), Math.min(colorAttachments.size(), Integer.SIZE));
        int mask = 0;
        for (int i = 0; i < count; i++) {
            var a = colorAttachments.get(i);
            var state = states.get(i);
            if (a != null && a.textureView() != null && state != null && state.format() == GpuFormat.RGBA8_UNORM
                    && a.textureView().texture().getFormat() == GpuFormat.RGBA16_FLOAT)
                mask |= 1 << i;
        }
        return mask == 0 || owner.orion$variants() == null ? src : owner.orion$variants().get(pipeline, mask);
    }
}
