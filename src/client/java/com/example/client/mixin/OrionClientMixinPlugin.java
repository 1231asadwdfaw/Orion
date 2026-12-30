// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client.mixin;

import com.example.platform.OrionPlatform;
import org.objectweb.asm.tree.ClassNode;
import org.spongepowered.asm.mixin.extensibility.IMixinConfigPlugin;
import org.spongepowered.asm.mixin.extensibility.IMixinInfo;

import java.util.List;
import java.util.Set;

/**
 * Loader-aware Mixin config plugin for {@code orion.client.mixins.json} and
 * {@code orion.neoforge.mixins.json}.
 *
 * <p>Prevents loader-specific Mixins whose target method signatures differ between
 * vanilla/Fabric and NeoForge 26.3 from being applied on the wrong loader.
 * Must NOT reference any Minecraft classes.</p>
 */
public final class OrionClientMixinPlugin implements IMixinConfigPlugin {

    private static final Set<String> FABRIC_ONLY_MIXINS = Set.of(
            "com.example.client.mixin.SectionCompilerMixin",
            "com.example.client.mixin.SectionUpdateRenderStateProbeMixin"
    );

    @Override
    public void onLoad(String mixinPackage) {
    }

    @Override
    public String getRefMapperConfig() {
        return null;
    }

    @Override
    public boolean shouldApplyMixin(String targetClassName, String mixinClassName) {
        final boolean isNeoForge = OrionPlatform.isNeoForge();
        if (FABRIC_ONLY_MIXINS.contains(mixinClassName)) {
            return !isNeoForge;
        }
        final String simpleName = mixinClassName.substring(mixinClassName.lastIndexOf('.') + 1);
        if (mixinClassName.contains(".neoforge.")
                || mixinClassName.endsWith("NeoForgeMixin")
                || simpleName.startsWith("NeoForge")) {
            return isNeoForge;
        }
        return true;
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
