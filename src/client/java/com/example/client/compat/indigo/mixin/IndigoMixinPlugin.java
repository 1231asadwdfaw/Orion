// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.compat.indigo.mixin;

import java.util.List;
import java.util.Set;
import org.objectweb.asm.tree.ClassNode;
import org.spongepowered.asm.mixin.extensibility.IMixinConfigPlugin;
import org.spongepowered.asm.mixin.extensibility.IMixinInfo;

/**
 * 2026-12-23 (§133): Fabric Indigo 可选软依赖门控。
 *
 * <p>仅当运行期存在 {@code ExtendedBlockModelFeatureRenderer} 时才启用对应 Mixin，
 * 未安装 Fabric API / Indigo 时整套跳过，避免类不存在报错。</p>
 */
public final class IndigoMixinPlugin implements IMixinConfigPlugin {
    private static final String TARGET_RESOURCE =
            "net/fabricmc/fabric/impl/client/indigo/renderer/render/ExtendedBlockModelFeatureRenderer.class";

    private static boolean present() {
        final ClassLoader cl = IndigoMixinPlugin.class.getClassLoader();
        return cl != null && cl.getResource(TARGET_RESOURCE) != null;
    }

    @Override
    public void onLoad(String mixinPackage) {
        System.err.println("[INDIGO-MIXIN] 配置加载 " + mixinPackage
                + "；Fabric Indigo ExtendedBlockModelFeatureRenderer "
                + (present() ? "在场 ⇒ 零拷贝静态缓存混入生效" : "缺席 ⇒ 整套跳过"));
    }

    @Override
    public String getRefMapperConfig() {
        return null;
    }

    @Override
    public boolean shouldApplyMixin(String targetClassName, String mixinClassName) {
        return present();
    }

    @Override
    public void acceptTargets(Set<String> myTargets, Set<String> otherTargets) {
    }

    @Override
    public List<String> getMixins() {
        return null;
    }

    @Override
    public void preApply(String targetClassName, ClassNode targetClass, String mixinClassName, IMixinInfo mixinInfo) {
    }

    @Override
    public void postApply(String targetClassName, ClassNode targetClass, String mixinClassName, IMixinInfo mixinInfo) {
    }
}
