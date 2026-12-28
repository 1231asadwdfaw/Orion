// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.client.EntityRtCapture;
import java.util.Iterator;
import java.util.List;
import net.minecraft.client.renderer.feature.FeatureFrameContext;
import net.minecraft.client.renderer.feature.MovingBlockFeatureRenderer;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.Redirect;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 2026-12-23 (§132): MovingBlockFeatureRenderer 逐 Submit 零拷贝静态缓存拦截。
 *
 * <p>通过包装 buildGroup 的 submits.iterator()，命中静态缓存时直接跳过整件提交
 * （0 ModelBlockRenderer 细分、0 captureVertex、0 JNI 拷贝）；真正移动中的活塞/下落方块
 * 每帧 pose 变化，不满足连续 2 帧静止晋升条件，保持 100% 平滑动态。</p>
 */
@Mixin(MovingBlockFeatureRenderer.class)
public class MovingBlockFeatureRendererMixin {

    @Redirect(
            method = "buildGroup",
            at = @At(value = "INVOKE", target = "Ljava/util/List;iterator()Ljava/util/Iterator;")
    )
    private Iterator<MovingBlockFeatureRenderer.Submit> rtx$filterStaticMovingBlocks(
            List<MovingBlockFeatureRenderer.Submit> submits) {
        return EntityRtCapture.wrapMovingBlockSubmits(submits);
    }

    @Inject(method = "buildGroup", at = @At("RETURN"))
    private void rtx$finishMovingBlockGroup(
            FeatureFrameContext context,
            List<MovingBlockFeatureRenderer.Submit> submits,
            CallbackInfo ci) {
        EntityRtCapture.endStaticItemSubmit();
    }
}
