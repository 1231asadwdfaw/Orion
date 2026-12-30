// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
package com.example.client;

import com.example.client.compat.dh.DhBridge;
import com.example.client.config.RTXSettingsConfig;
import net.minecraft.client.Minecraft;

/**
 * Shared client initialization invoked by both Fabric ({@code ExampleModClient})
 * and NeoForge ({@code OrionNeoForgeMod}).
 */
public final class OrionClientInit {
    private static boolean initialized;

    private OrionClientInit() {
    }

    public static synchronized void init() {
        if (initialized) {
            return;
        }
        initialized = true;

        DhBridge.install();

        com.example.client.bench.CameraPathDriver.install();

        com.example.client.cull.EntityVisibilityCuller.install();

        forceVanillaSmoothLightingOff();
        installConfigFlushOnExit();
    }

    /**
     * 退出兜底落盘：此前只有设置界面 onClose / 界面内去抖 flush，导致未开关设置界面的脏标记
     * 或 1.2s 去抖窗口内直接退游戏时丢失改动。JVM shutdown hook 负责正常退出（System.exit /
     * 关窗口）最后兜底，日常帧循环另有 2s 周期脏检查（见 ClientWeather.advance）把丢失窗口压到 2s 内。
     * flush 内部有 synchronized 且仅在 settingsDirty=true 时写盘，重复调用无副作用。
     */
    private static void installConfigFlushOnExit() {
        Runtime.getRuntime().addShutdownHook(
                new Thread(() -> RTXSettingsConfig.flush(), "orion-settings-shutdown-flush"));
    }

    /**
     * 关闭原版「平滑光照」（options.smoothLighting）。找不到该选项时静默跳过。
     */
    private static void forceVanillaSmoothLightingOff() {
        try {
            Minecraft minecraft = Minecraft.getInstance();
            if (minecraft == null) {
                return;
            }
            Object options = minecraft.getClass().getMethod("options").invoke(minecraft);
            if (options == null) {
                return;
            }
            for (String candidate : new String[] { "smoothLighting", "ambientOcclusion" }) {
                try {
                    Object option = options.getClass().getMethod(candidate).invoke(options);
                    if (option == null) {
                        continue;
                    }
                    // OptionInstance<T>.set(T) 擦除后是 set(Object)。
                    option.getClass().getMethod("set", Object.class).invoke(option, Boolean.FALSE);
                    System.out.println("[ORION] vanilla " + candidate + " forced off");
                    return;
                } catch (NoSuchMethodException notFound) {
                }
            }
            System.out.println("[ORION] vanilla smooth lighting option not found; skipped");
        } catch (Throwable failure) {
            System.out.println("[ORION] smooth lighting force-off skipped: " + failure);
        }
    }
}
