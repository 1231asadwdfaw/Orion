// SPDX-License-Identifier: Apache-2.0
import com.example.client.config.NrdSettings;
import com.example.client.config.NrdSettings.Param;
import com.google.gson.JsonObject;
import com.google.gson.JsonParser;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.EnumSet;
import static com.example.client.config.NrdSettings.Param.*;

/** Offline adapter. Use the installed Orion build's own validation and defaults. */
class NrdProfile {
    private static final EnumSet<Param> SHARED = EnumSet.of(
            STRENGTH, DIFFUSE, SPECULAR, MOTION_ONLY, MIN_BLUR, MAX_BLUR,
            ANTI_FIREFLY, FIREFLY_SCALE, HISTORY, FAST_HISTORY, HISTORY_FIX,
            STRIDE, SIGMA, SCALE, BASE, PERCENT, DISOCCLUSION, LOBE,
            ROUGHNESS, PLANE, HIT_WEIGHT);

    public static void main(String[] args) {
        var input = JsonParser.parseReader(new InputStreamReader(System.in, StandardCharsets.UTF_8))
                .getAsJsonObject();
        var source = input.getAsJsonObject("source");
        var current = NrdSettings.fromJson(input.get("current")).toJson();
        var merged = current.deepCopy();
        var accepted = new JsonObject();
        for (Param p : SHARED) {
            String key = "nrd" + Character.toUpperCase(p.key.charAt(0)) + p.key.substring(1);
            if (!source.has(key)) continue;
            var v = source.getAsJsonPrimitive(key);
            if (p.toggle() ? !v.isBoolean() : !v.isNumber()) continue;
            accepted.addProperty(key, p.key);
            merged.add(p.key, v);
        }
        // Normalize once after all keys have been applied, regardless of TOML order.
        var result = new JsonObject();
        result.add("accepted", accepted);
        result.add("before", current);
        result.add("after", NrdSettings.fromJson(merged).toJson());
        System.out.println(result);
    }
}
