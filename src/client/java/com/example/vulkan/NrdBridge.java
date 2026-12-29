// SPDX-License-Identifier: Apache-2.0
package com.example.vulkan;

import com.example.client.config.NrdSettings;

/** Linux REBLUR settings channel. The backend must already be loaded. */
public final class NrdBridge {
    private NrdBridge() {}

    static native boolean setNrdTuningNative(int abi, byte[] packet, float strength, float range);
    private static NrdSettings publishedNrdSettings;
    private static boolean reportedNrdError;

    // Publish a snapshot only. The render thread owns the bridge and its history.
    public static synchronized boolean publish(NrdSettings settings) {
        if (settings.equals(publishedNrdSettings)) return true;
        try {
            if (setNrdTuningNative(NrdSettings.BRIDGE_ABI, settings.reblurPacket(),
                    settings.get(NrdSettings.Param.STRENGTH), settings.get(NrdSettings.Param.RANGE))) {
                publishedNrdSettings = settings;
                return true;
            }
        } catch (UnsatisfiedLinkError ignored) {
            // Older Linux backend without the tuning entry point.
        }
        if (!reportedNrdError) {
            System.err.println("[NRD-PRIME] Settings rejected, keeping previous backend values");
            reportedNrdError = true;
        }
        return false;
    }
}
