package com.example.vulkan;

import com.example.client.config.NrdSettings;
import static com.example.client.config.NrdSettings.Param.*;
import com.google.gson.JsonParser;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.nio.file.Path;

public final class NrdSettingsTest {
    static void check(boolean valid, String label) {
        if (!valid) throw new AssertionError(label);
    }

    public static void main(String[] args) throws Exception {
        NrdSettings defaults = new NrdSettings();
        check(defaults.equals(NrdSettings.fromJson(null)), "legacy config");
        var partial = NrdSettings.fromJson(JsonParser.parseString("""
                {"strength":0.5,"maxAccumulatedFrameNum":3,"diffusePrepassBlurRadius":-20,
                 "specularPrepassBlurRadius":"oops","antiFirefly":false,"minBlurRadius":12,
                 "maxBlurRadius":3,"convergenceScale":1e999,"denoisingRange":90000}
                """));
        check(partial.get(STRENGTH) == .5f && partial.get(RANGE) == 60000, "strength/range");
        check(partial.get(FAST_HISTORY) == 3 && partial.get(HISTORY_FIX) == 2, "linked history");
        check(partial.get(MAX_BLUR) == 12 && partial.get(DIFFUSE) == 0, "radii");
        check(partial.get(SPECULAR) == 32 && partial.get(SCALE) == 1 && partial.get(ANTI_FIREFLY) == 0,
                "per-field fallback");
        check(partial.equals(NrdSettings.fromJson(JsonParser.parseString(partial.toJson().toString()))),
                "JSON round trip");
        check(defaults.with(HISTORY,1).get(HISTORY_FIX) == 0, "single frame");
        byte[] packet = defaults.reblurPacket();
        var words = ByteBuffer.wrap(packet).order(ByteOrder.nativeOrder());
        check(packet.length == 84 && words.getInt(0) == 0 && words.getFloat(4) == 24 &&
                words.getFloat(8) == 32 && words.getInt(48) == 48 && words.getInt(52) == 12 &&
                words.getInt(56) == 4 && words.getInt(60) == 1 && words.getInt(68) == 12 &&
                words.getFloat(80) == .8f, "ABI layout");
        System.load(Path.of("build/linux/librtx_backend.so").toAbsolutePath().toString());
        check(!NrdBridge.setNrdTuningNative(7, packet, 1, 1024), "reject ABI mismatch");
        check(!NrdBridge.setNrdTuningNative(8, new byte[80], 1, 1024), "reject short packet");
        check(!NrdBridge.setNrdTuningNative(8, packet, Float.NaN, 1024), "reject nonfinite");
        check(NrdBridge.publish(defaults) && NrdBridge.publish(partial) && NrdBridge.publish(defaults),
                "publish via JNI");
        Files.write(Path.of("build/linux/nrd-tuning.bin"), packet);
        System.out.println("NRD settings JSON, constraints, bridge ABI and JNI passed");
    }
}
