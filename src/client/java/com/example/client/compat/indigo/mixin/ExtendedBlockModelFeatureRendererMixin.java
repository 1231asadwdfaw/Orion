// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.compat.indigo.mixin;

import com.example.client.EntityRtCapture;
import java.util.Iterator;
import java.util.List;
import net.minecraft.client.renderer.feature.FeatureFrameContext;
import org.spongepowered.asm.mixin.Mixin;
import org.spongepowered.asm.mixin.injection.At;
import org.spongepowered.asm.mixin.injection.Inject;
import org.spongepowered.asm.mixin.injection.Redirect;
import org.spongepowered.asm.mixin.injection.callback.CallbackInfo;

/**
 * 2026-12-23 (§133): Fabric Indigo {@code ExtendedBlockModelFeatureRenderer} 逐 Submit 零拷贝静态缓存拦截。
 *
 * <p>Indigo 接管方块模型实体提交后会绕过原版 {@code BlockModelFeatureRenderer}。
 * 通过重定向 {@code buildGroup} 的第 0 个 {@code List.iterator()}（{@code submits.iterator()}，
 * 避开第 1 个 {@code modelParts().iterator()}），命中静态缓存时跳过整件提交的顶点细分与 JNI 拷贝；
 * 未命中时按 Indigo 原路径渲染并在连续 2 帧静止后晋升入 C++ 静态实体桶。</p>
 */
@Mixin(
        targets = "net.fabricmc.fabric.impl.client.indigo.renderer.render.ExtendedBlockModelFeatureRenderer",
        remap = false
)
public class ExtendedBlockModelFeatureRendererMixin {

    @Redirect(
            method = "buildGroup",
            at = @At(
                    value = "INVOKE",
                    target = "Ljava/util/List;iterator()Ljava/util/Iterator;",
                    ordinal = 0
            ),
            remap = false
    )
    private Iterator<?> rtx$filterStaticExtendedBlockModels(List<?> submits) {
        return EntityRtCapture.wrapExtendedBlockModelSubmits(submits);
    }

    @Inject(method = "buildGroup", at = @At("RETURN"), remap = false)
    private void rtx$finishExtendedBlockModelGroup(
            FeatureFrameContext context,
            List<?> submits,
            CallbackInfo ci) {
        EntityRtCapture.endStaticItemSubmit();
    }
}
