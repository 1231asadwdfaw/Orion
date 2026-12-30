// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin.neoforge;

import com.example.client.latency.InteractionLatencyProbe;
import net.minecraft.client.renderer.chunk.RenderSectionRegion;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

import java.util.List;

/**
 * NeoForge 26.3 widens {@code SectionUpdateRenderState}'s canonical constructor with an
 * {@code additionalRenderers} list parameter.
 */
@Mixin(net.minecraft.client.renderer.state.level.SectionUpdateRenderState.class)
public class NeoForgeSectionUpdateRenderStateProbeMixin {

    @Inject(
            method = "<init>(JZLnet/minecraft/client/renderer/chunk/RenderSectionRegion;Ljava/util/List;)V",
            at = @At("TAIL")
    )
    private void probe$extracted(
            long sectionNode,
            boolean playerChanged,
            RenderSectionRegion region,
            List<?> additionalRenderers,
            CallbackInfo ci
    ) {
        InteractionLatencyProbe.noteExtracted(sectionNode);
    }
}
