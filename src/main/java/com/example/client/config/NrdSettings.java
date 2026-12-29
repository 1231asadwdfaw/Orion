// SPDX-License-Identifier: Apache-2.0
package com.example.client.config;

import com.google.gson.JsonElement;
import com.google.gson.JsonObject;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.EnumMap;

/** Orion-owned REBLUR settings. RTest need not be installed at runtime. */
public final class NrdSettings {
    public static final int BRIDGE_ABI = 8;
    public enum Group { MIX, SPATIAL, TEMPORAL, REJECTION }

    // RTest RayTracingClientConfig defaults and bounds, except for Orion's
    // near-field cut-off. The groups and their order are independent of ABI order.
    public enum Param {
        STRENGTH(Group.MIX, "strength", "降噪强度", 1, 0, 1, .01),
        RANGE(Group.SPATIAL, "denoisingRange", "降噪距离（格）", 1024, 256, 60000, 16),
        DIFFUSE(Group.SPATIAL, "diffusePrepassBlurRadius", "漫反射预滤波半径", 24, 0, 96, .5),
        SPECULAR(Group.SPATIAL, "specularPrepassBlurRadius", "镜面预滤波半径", 32, 0, 96, .5),
        MOTION_ONLY(Group.SPATIAL, "specularPrepassMotionOnly", "镜面预滤波仅用于运动估计", false),
        MIN_BLUR(Group.SPATIAL, "minBlurRadius", "最小模糊半径", 1.5, 0, 16, .1),
        MAX_BLUR(Group.SPATIAL, "maxBlurRadius", "最大模糊半径", 26, 1, 96, .5),
        ANTI_FIREFLY(Group.SPATIAL, "antiFirefly", "抑制孤立亮点", true),
        FIREFLY_SCALE(Group.SPATIAL, "fireflySuppressorMinRelativeScale", "亮点抑制阈值", 1.5, 1, 3, .05),
        HISTORY(Group.TEMPORAL, "maxAccumulatedFrameNum", "历史帧上限", 48, 1, 63, 1),
        FAST_HISTORY(Group.TEMPORAL, "maxFastAccumulatedFrameNum", "快速历史帧上限", 12, 1, 63, 1),
        HISTORY_FIX(Group.TEMPORAL, "historyFixFrameNum", "历史修复帧数", 4, 0, 16, 1),
        STRIDE(Group.TEMPORAL, "historyFixPixelStride", "历史修复采样间距", 12, 1, 64, 1),
        SIGMA(Group.TEMPORAL, "fastHistoryClampingSigmaScale", "历史限幅系数", 2.5, 1, 3, .05),
        SCALE(Group.TEMPORAL, "convergenceScale", "收敛速度", 1, .1, 4, .05),
        BASE(Group.TEMPORAL, "convergenceBase", "短历史收敛基值", .2, 0, 1, .01),
        PERCENT(Group.TEMPORAL, "convergencePercent", "短历史占比", .8, 0, 1, .01),
        DISOCCLUSION(Group.REJECTION, "disocclusionThreshold", "遮挡变化阈值", .01, .0001, .2, .0001),
        LOBE(Group.REJECTION, "lobeAngleFraction", "法线角度容差", .15, .001, 1, .001),
        ROUGHNESS(Group.REJECTION, "roughnessFraction", "粗糙度容差", .15, .001, 1, .001),
        PLANE(Group.REJECTION, "planeDistanceSensitivity", "平面距离容差", .02, .0001, .2, .0001),
        HIT_WEIGHT(Group.REJECTION, "minHitDistanceWeight", "最小命中距离权重", .1, .0001, .2, .0001);

        public final Group group;
        public final String key, label;
        public final double initial, min, max, step;
        Param(Group group, String key, String label, double initial, double min, double max, double step) {
            this.group = group;
            this.key = key;
            this.label = label;
            this.initial = initial;
            this.min = min;
            this.max = max;
            this.step = step;
        }
        Param(Group group, String key, String label, boolean initial) {
            this(group, key, label, initial ? 1 : 0, 0, 1, 1);
        }
        public boolean toggle() { return this == MOTION_ONLY || this == ANTI_FIREFLY; }
        public String format() { return step >= 1 ? "%.0f" : step < .01 ? "%.4f" : "%.2f"; }
        float sanitize(double value) {
            if (!Double.isFinite(value)) value = initial;
            value = Math.clamp(value, min, max);
            return (float)(step == 1 ? Math.round(value) : value);
        }
    }

    private final EnumMap<Param, Float> values;

    public NrdSettings() {
        values = new EnumMap<>(Param.class);
        for (Param p : Param.values()) values.put(p, (float)p.initial);
    }

    private NrdSettings(NrdSettings other) { values = new EnumMap<>(other.values); }
    public float get(Param p) { return values.get(p); }
    public NrdSettings with(Param p, double value) {
        NrdSettings copy = new NrdSettings(this);
        copy.values.put(p, p.sanitize(value));
        copy.normalize();
        return copy;
    }
    private void normalize() {
        values.put(Param.MAX_BLUR, Math.max(get(Param.MAX_BLUR), get(Param.MIN_BLUR)));
        values.put(Param.FAST_HISTORY, Math.min(get(Param.FAST_HISTORY), get(Param.HISTORY)));
        values.put(Param.HISTORY_FIX, Math.min(get(Param.HISTORY_FIX), get(Param.FAST_HISTORY) - 1));
    }
    @Override public boolean equals(Object o) {
        return o instanceof NrdSettings settings && values.equals(settings.values);
    }
    @Override public int hashCode() { return values.hashCode(); }

    public static NrdSettings fromJson(JsonElement json) {
        NrdSettings result = new NrdSettings();
        if (json == null || !json.isJsonObject()) return result;
        for (Param p : Param.values()) {
            JsonElement v = json.getAsJsonObject().get(p.key);
            if (v == null || !v.isJsonPrimitive()) continue;
            if (p.toggle() && v.getAsJsonPrimitive().isBoolean())
                result.values.put(p, v.getAsBoolean() ? 1f : 0f);
            else if (!p.toggle() && v.getAsJsonPrimitive().isNumber())
                result.values.put(p, p.sanitize(v.getAsDouble()));
        }
        result.normalize();
        return result;
    }
    public JsonObject toJson() {
        JsonObject json = new JsonObject();
        for (Param p : Param.values()) {
            if (p.toggle()) json.addProperty(p.key, get(p) != 0);
            else if (p.step == 1) json.addProperty(p.key, (int)get(p));
            else json.addProperty(p.key, get(p));
        }
        return json;
    }

    /** Matches RTest NrdNative.setDenoiserSettings, 21 words. Strength and
     * depth range belong to the compositor and frame settings respectively. */
    public byte[] reblurPacket() {
        ByteBuffer b = ByteBuffer.allocate(84).order(ByteOrder.nativeOrder());
        // Orion writes a dense signal, without RTest's missing-lobe flags.
        // Do not infer missing samples from Orion's split-mask alpha.
        b.putInt(0);
        b.putFloat(get(Param.DIFFUSE)).putFloat(get(Param.SPECULAR));
        b.putFloat(get(Param.HIT_WEIGHT)).putFloat(get(Param.MIN_BLUR)).putFloat(get(Param.MAX_BLUR));
        b.putFloat(get(Param.LOBE)).putFloat(get(Param.ROUGHNESS)).putFloat(get(Param.PLANE));
        b.putFloat(get(Param.SIGMA)).putFloat(get(Param.FIREFLY_SCALE)).putFloat(get(Param.DISOCCLUSION));
        b.putInt((int)get(Param.HISTORY)).putInt((int)get(Param.FAST_HISTORY)).putInt((int)get(Param.HISTORY_FIX));
        b.putInt((int)get(Param.ANTI_FIREFLY)).putInt((int)get(Param.MOTION_ONLY)).putInt((int)get(Param.STRIDE));
        b.putFloat(get(Param.SCALE)).putFloat(get(Param.BASE)).putFloat(get(Param.PERCENT));
        return b.array();
    }
}
