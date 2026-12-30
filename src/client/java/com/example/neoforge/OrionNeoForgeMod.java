// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.neoforge;

import com.example.client.OrionClientInit;
import com.example.client.gui.RTXSettingsScreen;
import net.minecraft.client.Minecraft;
import net.minecraft.client.gui.screens.Screen;
import net.neoforged.api.distmarker.Dist;
import net.neoforged.bus.api.IEventBus;
import net.neoforged.fml.IExtensionPoint;
import net.neoforged.fml.ModContainer;
import net.neoforged.fml.common.Mod;
import net.neoforged.fml.event.lifecycle.FMLClientSetupEvent;

import java.lang.reflect.Proxy;

/**
 * NeoForge client entrypoint for Orion.
 *
 * <p>Registered only when NeoForge discovers {@code META-INF/neoforge.mods.toml}.
 * Uses dynamic proxy registration for {@code IConfigScreenFactory} so the root
 * Fabric build does not require {@code net.neoforged:neoforge} on its classpath.</p>
 */
@Mod(value = "orion", dist = Dist.CLIENT)
public final class OrionNeoForgeMod {

    public OrionNeoForgeMod(IEventBus modEventBus, ModContainer modContainer) {
        modEventBus.addListener(FMLClientSetupEvent.class, event -> event.enqueueWork(OrionClientInit::init));
        registerConfigScreen(modContainer);
    }

    @SuppressWarnings({ "unchecked", "rawtypes" })
    private static void registerConfigScreen(ModContainer modContainer) {
        try {
            final Class<?> factoryClass = Class.forName(
                    "net.neoforged.neoforge.client.gui.IConfigScreenFactory",
                    false,
                    OrionNeoForgeMod.class.getClassLoader());
            final Object factory = Proxy.newProxyInstance(
                    factoryClass.getClassLoader(),
                    new Class<?>[] { factoryClass },
                    (proxy, method, args) -> {
                        final String name = method.getName();
                        if ("createScreen".equals(name) && args != null && args.length == 2) {
                            final Screen parent = (Screen) args[1];
                            final Minecraft mc = Minecraft.getInstance();
                            return new RTXSettingsScreen(parent, mc.options);
                        }
                        if ("toString".equals(name)) {
                            return "OrionConfigScreenFactory";
                        }
                        if ("hashCode".equals(name)) {
                            return System.identityHashCode(proxy);
                        }
                        if ("equals".equals(name)) {
                            return proxy == (args != null && args.length == 1 ? args[0] : null);
                        }
                        return null;
                    });
            modContainer.registerExtensionPoint((Class) factoryClass, (IExtensionPoint) factory);
        } catch (Throwable failure) {
            System.err.println("[ORION-NEOFORGE] IConfigScreenFactory registration skipped: " + failure);
        }
    }
}
