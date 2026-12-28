// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.EntityRtCapture;
import java.util.Iterator;
import java.util.List;
import net.minecraft.client.renderer.feature.FeatureFrameContext;
import net.minecraft.client.renderer.feature.TextFeatureRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.Redirect;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 2026-12-25 (§139): TextFeatureRenderer 逐 Submit 零拷贝静态缓存拦截。
 *
 * <p>通过包装 buildGroup 的 submits.iterator()，对静止告示牌/悬挂牌/固定文字展示命中
 * C++ 静态缓存时直接跳过原版 Font.prepareText 排版、GlyphRenderer 发射与 RT 顶点捕获；
 * 含 §k 混淆字符或姿态/内容每帧变化的动态名牌自动跳过，保持 100% 实时动态。</p>
 */
@Mixin(TextFeatureRenderer.class)
public class TextFeatureRendererMixin {

    @Redirect(
            method = "buildGroup",
            at = @At(value = "INVOKE", target = "Ljava/util/List;iterator()Ljava/util/Iterator;")
    )
    private Iterator<TextFeatureRenderer.Submit> rtx$filterStaticTextSubmits(
            List<TextFeatureRenderer.Submit> submits) {
        return EntityRtCapture.wrapTextSubmits(submits);
    }

    @Inject(method = "buildGroup", at = @At("RETURN"))
    private void rtx$finishTextGroup(
            FeatureFrameContext context,
            List<TextFeatureRenderer.Submit> submits,
            CallbackInfo ci) {
        EntityRtCapture.endStaticItemSubmit();
    }
}
