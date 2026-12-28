// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.EntityRtCapture;
import com.mojang.blaze3d.vertex.PoseStack;
import com.mojang.blaze3d.vertex.QuadInstance;
import com.mojang.blaze3d.vertex.SheetedDecalTextureGenerator;
import com.mojang.blaze3d.vertex.VertexConsumer;
import java.util.List;
import net.minecraft.client.renderer.block.dispatch.BlockStateModelPart;
import net.minecraft.client.renderer.feature.BlockModelFeatureRenderer;
import net.minecraft.client.renderer.feature.FeatureFrameContext;
import org.spongepowered.asm.mixin.Final;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.Shadow;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 2026-12-23 (§130): 静态方块模型实体（BlockDisplay / 展示框框体 / Yuushya 方块家具模型等）
 * 逐 Submit 零拷贝静态缓存拦截。
 *
 * <p>命中 C++ 原生静态缓存时跳过 getVertexBuilder 与 putPartQuads（0 顶点细分、0 JNI 拷贝）；
 * 未命中时按原版流程执行并在 finally 中提交静态缓存（连续 2 帧静止才晋升，移动方块永不污染）。</p>
 */
@Mixin(BlockModelFeatureRenderer.class)
public abstract class BlockModelFeatureRendererMixin {

    @Shadow
    @Final
    private QuadInstance quadInstance;

    @Shadow
    private static void putPartQuads(
            BlockStateModelPart part,
            PoseStack.Pose pose,
            QuadInstance quadInstance,
            int tintColor,
            int[] tintLayers,
            VertexConsumer consumer) {
        throw new AssertionError();
    }

    @Inject(method = "buildGroup", at = @At("HEAD"), cancellable = true)
    private void rtx$buildGroupWithStaticCache(
            FeatureFrameContext context,
            List<BlockModelFeatureRenderer.Submit> submits,
            CallbackInfo ci) {
        if (!EntityRtCapture.isStaticItemCacheActive() || submits == null || submits.isEmpty()) {
            return;
        }
        final RenderTypeFeatureRendererAccessor accessor = (RenderTypeFeatureRendererAccessor) this;
        for (BlockModelFeatureRenderer.Submit submit : submits) {
            if (EntityRtCapture.beginStaticBlockModelSubmit(submit)) {
                continue;
            }
            try {
                final VertexConsumer baseConsumer = accessor.orion$getVertexBuilder(submit.renderType());
                final VertexConsumer consumer = submit.sheetedDecalPose() != null
                        ? new SheetedDecalTextureGenerator(baseConsumer, submit.sheetedDecalPose(), 1.0F)
                        : baseConsumer;
                this.quadInstance.setLightCoords(submit.lightCoords());
                this.quadInstance.setOverlayCoords(submit.overlayCoords());
                for (BlockStateModelPart part : submit.modelParts()) {
                    putPartQuads(
                            part,
                            submit.pose(),
                            this.quadInstance,
                            submit.tintColor(),
                            submit.tintLayers(),
                            consumer);
                }
            } finally {
                EntityRtCapture.endStaticItemSubmit();
            }
        }
        ci.cancel();
    }
}
