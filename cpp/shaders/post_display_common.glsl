// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// post_display_common.glsl —— 显示变换库（2026-11-29 重写）
//
// 唯一消费者：rr_display_post.comp。SDR（gamma 编码）与 HDR10（PQ / Rec.2020）
// 走**同一条**链路，只在末端"输出编码"处分叉：
//
//   1. 净化      NaN/Inf → 0，负值 → 0
//   2. 曝光      scene × 2^(exposureEV + manualEV)
//                exposureEV = AeState.exposureEV，即 AE **实际施加**的 EV
//                （已含「自动曝光强度」，AE 关闭时恒 0）。
//   3. 白平衡    线性域、tonemap 之前（Bradford CAT，6500 K / tint 0 为严格单位阵）
//   4. 通道增益  线性域、tonemap 之前的创作增益
//   5. 色调映射  7 档曲线（含 mode 0/2/3 的宽肩变体）→ 显示线性 [0,1]
//   6. 分级空间  pow(x, 1/gamma) 进入感知均匀的分级空间
//   7. 分级      显示域 S 曲线 → 饱和度 → CDL / 分离色调 / 氛围（全部在分级空间）
//   8. 色域压缩  只动越出 [0,1] 立方体的像素
//   9. 输出编码  SDR：直接输出分级空间值；
//                HDR：逆 gamma 回显示线性 → 亮度标量高光延伸 → 709→2020 → PQ
//  10. 抖动      三角分布（SDR ±0.5/255，HDR ±0.5/1023）
//
// HDR 高光延伸为什么按亮度标量而不是逐通道：
//   逐通道 extra = f(channel) 会让 R/G/B 各自获得不同的余量 ⇒ 色相随亮度漂移
//   （11-28 交接 §15 列为结构性问题）。现在只算 Y(exposed) 的余量 extra，
//   再按 (Y_tm + extra) / Y_tm 等比缩放整条 RGB —— 色相与饱和度不变，只有亮度抬高。
//
// 参数通道：
//   · push constant 16 B —— 只放"每帧都可能变且与资源无关"的开关：
//       tonemapMode / outputEncoding / sharpness / flags
//   · UBO binding 5（std140，13 × vec4 = 208 B）—— 全部数值旋钮，按阶段分组。
//     与 C++ PostDisplayUbo 逐字节对应。
//   本文件不含 #version / local_size / main()。

layout(push_constant) uniform DisplayPush
{
    int tonemapMode;       // 0 Uchimura / 1 AgX / 2 Khronos / 3 ACES / 4 U2 / 5 Reinhard / 6 ACES2
    int outputEncoding;    // 0 = gamma（SDR）  1 = PQ Rec.2020（HDR10）
    float sharpness;       // RCAS 强度，0 = 关
    int flags;             // bit0 预留
} display;

layout(binding = 0, set = 0, rgba16f)
uniform image2D rrSceneImage;

layout(binding = 1, set = 0)
buffer AeState
{
    float exposureEV;      // AE 实际施加的 EV（见 rr_ae_adapt.comp）
    float targetEV;
    float avgLogLuma;
    uint sampleCount;
    float cloudWhite;
};

// 2026-12-11 Perf Round 3 #3: 复用预留的 binding 2 在 display post 中融合 Bloom 合成，
// 当 CameraFx 未激活时跳过独立全屏 bloom_composite.comp 的读写与屏障。
layout(binding = 2, set = 0)
uniform sampler2D fusedBloomImage;

layout(binding = 3, set = 0)
uniform sampler3D aces2Lut3D;

// 参数 UBO 的唯一定义见 post_display_ubo.glsl（rr_camera_fx.comp 共用同一份）。
#include "post_display_ubo.glsl"

// 2026-12-06 原版视觉效果：渲染分辨率场景深度（reversed-Z，g_dlssDepthView）。
layout(binding = 7, set = 0)
uniform sampler2D postSceneDepth;

// 2026-12-09 低分辨率神经局部色调映射（32x18 双边网格：localEv, shadowLift, hlCompress, localLogMean）
layout(binding = 8, set = 0)
uniform sampler2D localToneMapTex;

const float POST_HDR_KNEE = 1.0;        // 高光延伸起点（曝光后线性单位，1 = SDR 白点）
const float POST_PQ_PEAK_NITS = 10000.0;
const vec3 GRADE_LUMA = vec3(0.2126, 0.7152, 0.0722);

// 前置声明（定义在文件末尾）
vec3 postHdrExtend(vec3 displayLinear, vec3 exposed);
vec3 postHdrEncode(vec3 displayLinear);

bool postIsHdr()
{
    return display.outputEncoding == 1;
}

// ---------------------------------------------------------------------------
// 色调映射曲线（输入：曝光后线性；输出：显示线性 [0,1]）
// ---------------------------------------------------------------------------

// mode 0: Uchimura 2017（a 固定 1.0；对比度由末尾统一的显示域 S 曲线负责）
vec3 uchimura(vec3 x)
{
    const float P = 1.0;
    const float a = 1.0;
    const float m = 0.22;
    const float l = 0.4;
    const float c = 1.33;
    const float b = 0.0;

    float l0 = ((P - m) * l) / a;
    float S0 = m + l0;
    float S1 = m + a * l0;
    float C2 = (a * P) / (P - S1);
    float CP = -1.44269502 * C2 / P;

    vec3 w0 = vec3(1.0 - smoothstep(0.0, m, x));
    vec3 w2 = vec3(step(S0, x));
    vec3 w1 = vec3(1.0 - w0 - w2);

    vec3 T = pow(x, vec3(c)) / pow(m, c - 1.0) + vec3(b);
    vec3 S = vec3(P - (P - S1) / exp2(CP * S0) * exp2(CP * x));
    vec3 L = vec3(m + a * (x - m));

    return T * w0 + L * w1 + S * w2;
}

// 宽肩变体（用户选定，mode 0/2/3）：膝点以下原曲线逐位不变；以上换有理硬肩
// （软化系数 1.5）。削顶点 0: 1.61→7.8、2: 1.79→9.0、3: 4.06→8.1（gamma 2.2）。
vec3 wideShoulderRGB(vec3 orig, vec3 x, float kneeScene, float kneeDisp, float kneeSlope)
{
    float dLen = 1.5 * (1.0 - kneeDisp) / max(kneeSlope, 1.0e-4);
    vec3 d = max(x - vec3(kneeScene), vec3(0.0));
    vec3 shoulder =
        vec3(kneeDisp) + (vec3(1.0) - vec3(kneeDisp)) * d / (d + vec3(dLen));
    return mix(orig, shoulder, step(vec3(kneeScene), x));
}

// mode 1: AgX（Troy Sobotka，Benjamin Wrensch 压缩实现）
vec3 agxDefaultContrastApprox(vec3 x)
{
    vec3 x2 = x * x;
    vec3 x4 = x2 * x2;
    return + 15.5     * x4 * x2
           - 40.14    * x4 * x
           + 31.96    * x4
           - 6.868    * x2 * x
           + 0.4298   * x2
           + 0.1191   * x
           - 0.00232;
}

vec3 agx(vec3 val)
{
    const mat3 agx_mat = mat3(
        0.842479062253094, 0.0423282422610123, 0.0423756549057051,
        0.0783847559183253, 0.878468636469772, 0.0788490074572186,
        0.0791421364302589, 0.0791661274615315, 0.879129973650547);
    const float min_ev = -12.47393;
    const float max_ev = 4.026069;

    val = agx_mat * max(val, vec3(0.0));
    val = clamp(log2(max(val, vec3(1.0e-10))), vec3(min_ev), vec3(max_ev));
    val = (val - min_ev) / (max_ev - min_ev);
    return agxDefaultContrastApprox(val);
}

vec3 agxEotf(vec3 val)
{
    const mat3 agx_mat_inv = mat3(
        1.19687900512017, -0.0528968517574562, -0.0529716355144438,
        -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
        -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    val = agx_mat_inv * val;
    return pow(max(val, vec3(0.0)), vec3(2.2));
}

// mode 2: Khronos PBR Neutral（MIT）
vec3 khronosPbrNeutral(vec3 color)
{
    const float startCompression = 0.8 - 0.04;
    const float desaturation = 0.15;

    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08 ? x - 6.25 * x * x : 0.04;
    color -= offset;

    float peak = max(color.r, max(color.g, color.b));
    if(peak < startCompression)
    {
        return color;
    }

    const float d = 1.0 - startCompression;
    const float newPeak = 1.0 - d * d / (peak + d - startCompression);
    color *= newPeak / peak;

    const float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
    return mix(color, vec3(newPeak), g);
}

// mode 3: ACES RRT+ODT 拟合（Stephen Hill）
vec3 rrtAndOdtFit(vec3 v)
{
    vec3 a = v * (v + 0.0245786) - 0.000090537;
    vec3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
    return a / b;
}

vec3 acesFilmic(vec3 color)
{
    const mat3 acesInputMat = mat3(
        vec3(0.59719, 0.07600, 0.02840),
        vec3(0.35458, 0.90834, 0.13383),
        vec3(0.04823, 0.01566, 0.83777));
    const mat3 acesOutputMat = mat3(
        vec3( 1.60475, -0.10208, -0.00327),
        vec3(-0.53108,  1.10813, -0.07276),
        vec3(-0.07367, -0.00605,  1.07602));

    color *= 1.0 / 0.6;
    color = acesInputMat * color;
    color = rrtAndOdtFit(color);
    color = acesOutputMat * color;
    return clamp(color, vec3(0.0), vec3(1.0));
}

// mode 4: Uncharted 2 / Hable
vec3 uncharted2Fit(vec3 v)
{
    const float A = 0.15;
    const float B = 0.50;
    const float C = 0.10;
    const float D = 0.20;
    const float E = 0.02;
    const float F = 0.30;
    return ((v * (A * v + C * B) + D * E) / (v * (A * v + B) + D * F)) - E / F;
}

vec3 uncharted2(vec3 x)
{
    const float exposureBias = 2.0;
    vec3 current = uncharted2Fit(x * exposureBias);
    vec3 whiteScale = vec3(1.0) / uncharted2Fit(vec3(11.2));
    return current * whiteScale;
}

// mode 5: Reinhard-Jodie
vec3 reinhardJodie(vec3 v)
{
    const float luma = dot(v, GRADE_LUMA);
    const vec3 tc = v / (1.0 + v);
    return mix(v / (1.0 + luma), tc, tc);
}

// mode 6: ACES2 —— 65³ 3D Shaper LUT（启动首帧 aces2_bake_lut.comp 一次性烘焙）。
// 输入 shaper：u = log2(1 + clamp(x, 0, 1024) * 256) / log2(1 + 1024 * 256)
// 存储 sqrt(displayLinear)，采样后平方还原（8-bit sRGB 平均误差 0.065/255）。
vec3 aces2DisplayLinear(vec3 linearSrgb)
{
    const float LUT_SIZE = 65.0;
    const float SHAPER_K = 256.0;
    const float SHAPER_MAX = 1024.0;
    const float INV_LOG2_DENOM = 1.0 / 18.000005503399316;
    vec3 c = clamp(linearSrgb, vec3(0.0), vec3(SHAPER_MAX));
    vec3 u = log2(vec3(1.0) + c * SHAPER_K) * INV_LOG2_DENOM;
    vec3 uvw = (u * (LUT_SIZE - 1.0) + vec3(0.5)) * (1.0 / LUT_SIZE);
    vec3 s = max(textureLod(aces2Lut3D, uvw, 0.0).rgb, vec3(0.0));
    return s * s;
}

vec3 postTonemap(vec3 exposed)
{
    const int mode = display.tonemapMode;
    if(mode == 1)
    {
        // AgX 是「编码曲线 agx() + EOTF」两段式；这里原先漏掉了 agx()，
        // 等价于对线性场景直接 pow(x,2.2)，AgX 档会黑成一片。
        return agxEotf(agx(exposed));
    }
    if(mode == 2)
    {
        return wideShoulderRGB(khronosPbrNeutral(exposed), exposed, 0.50, 0.46, 1.0);
    }
    if(mode == 3)
    {
        return wideShoulderRGB(acesFilmic(exposed), exposed, 0.60, 0.619, 0.542);
    }
    if(mode == 4)
    {
        return uncharted2(exposed);
    }
    if(mode == 5)
    {
        return reinhardJodie(exposed);
    }
    if(mode == 6)
    {
        return aces2DisplayLinear(exposed);
    }
    return wideShoulderRGB(uchimura(exposed), exposed, 0.50, 0.50, 1.0);
}

// ---------------------------------------------------------------------------
// 分级（在分级空间 = pow(displayLinear, 1/gamma)）
// ---------------------------------------------------------------------------

vec3 gradeHueColor(float deg)
{
    return clamp(abs(mod(deg / 60.0 + vec3(0.0, 4.0, 2.0), 6.0) - 3.0) - 1.0, 0.0, 1.0);
}

// 绕灰轴 (1,1,1)/√3 旋转色相（Rodrigues）。中性灰旋转后不变。
vec3 gradeHueRotate(vec3 c, float deg)
{
    const vec3 axis = vec3(0.57735026919);
    float a = radians(deg);
    float cs = cos(a);
    float sn = sin(a);
    return c * cs + cross(axis, c) * sn + axis * dot(axis, c) * (1.0 - cs);
}

// 分离色调：加色度、不加亮度（strength 只推色相）。
vec3 gradeSplitTone(vec3 c, float hue, float strength, float mask)
{
    vec3 tint = gradeHueColor(hue);
    vec3 chroma = tint - vec3(dot(tint, GRADE_LUMA));
    return c + chroma * (strength * mask * 0.35);
}

// 出域软压缩：只处理越出 [0,1] 立方体的像素，按越界量向自身亮度去饱和。
vec3 rrGamutCompress(vec3 c, float amount)
{
    if(amount <= 1.0e-4)
    {
        return c;
    }
    const float luma = dot(max(c, vec3(0.0)), GRADE_LUMA);
    const float mx = max(c.r, max(c.g, c.b));
    const float mn = min(c.r, min(c.g, c.b));
    const float over = max(mx - 1.0, 0.0);
    const float under = max(-mn, 0.0);
    const float weight = clamp((over + under) * 2.0, 0.0, 1.0) * amount;
    return mix(c, vec3(luma), weight);
}

// Batch 1a: replace only affine contrast, not saturation/WB/tonemap/lighting.
// On [0,1]: f(0)=0, f(p)=p, f(1)=1; both pivot derivatives are k.
// Preserve already out-of-range values: fixing contrast must not hide clipping
// introduced independently by saturation or other creative grading controls.
float postBoundedContrastChannel(float c, float k, float p)
{
    if(c <= 0.0 || c >= 1.0) return c;
    if(c <= p) return p * pow(c / p, k);
    return 1.0 - (1.0 - p) * pow((1.0 - c) / (1.0 - p), k);
}

vec3 postApplyContrast(vec3 c, float k, float p)
{
    if(post.tonemapParams.w < 0.5)
        return max((c - vec3(p)) * k + vec3(p), vec3(0.0));
    if(abs(k - 1.0) <= 1.0e-4) return c;
    p = clamp(p, 1.0e-3, 1.0 - 1.0e-3);
    return vec3(postBoundedContrastChannel(c.r, k, p),
                postBoundedContrastChannel(c.g, k, p),
                postBoundedContrastChannel(c.b, k, p));
}

vec3 postTimeOfDayGrade(vec3 c)
{
    if(post.gradeAtmosB.z < 0.5)
    {
        return c;
    }

    float sunEl = post.gradeLift.w;
    float eveningW = clamp(post.gradeGamma.w, 0.0, 1.0);
    float clearW = 1.0 - clamp(post.gradeGain.w, 0.0, 1.0) * 0.65;

    float wBlue = smoothstep(-0.16, -0.05, sunEl) * (1.0 - smoothstep(-0.04, 0.04, sunEl)) * clearW;
    float wDawn = (1.0 - eveningW) * smoothstep(-0.04, 0.02, sunEl) * (1.0 - smoothstep(0.08, 0.22, sunEl)) * clearW;
    float wDusk = eveningW * smoothstep(-0.04, 0.03, sunEl) * (1.0 - smoothstep(0.10, 0.28, sunEl)) * clearW;
    float wAft = smoothstep(0.20, 0.30, sunEl) * (1.0 - smoothstep(0.42, 0.56, sunEl)) * clearW;
    float wMid = smoothstep(0.28, 0.56, sunEl) * clearW;
    float wNight = smoothstep(-0.08, -0.20, sunEl) * clearW;

    float luma = dot(max(c, vec3(0.0)), GRADE_LUMA);
    float shadowM = (1.0 - smoothstep(0.0, 0.50, luma)) * smoothstep(0.003, 0.04, luma);
    float highM = smoothstep(0.45, 0.96, luma);

    vec3 shTint = wBlue * vec3(-0.042, -0.010, 0.062)
                + wDawn * vec3(-0.022, 0.004, 0.034)
                + wDusk * vec3(-0.030, -0.018, 0.048)
                + wAft * vec3(-0.010, 0.0, 0.016)
                + wNight * vec3(-0.024, -0.008, 0.038);
    vec3 hiTint = wBlue * vec3(0.024, -0.008, 0.036)
                + wDawn * vec3(0.048, 0.018, -0.028)
                + wDusk * vec3(0.068, 0.014, -0.052)
                + wAft * vec3(0.024, 0.010, -0.016)
                + wMid * vec3(0.006, 0.008, 0.012)
                + wNight * vec3(-0.008, 0.006, 0.024);
    c = max(c + shTint * shadowM + hiTint * highM, vec3(0.0));

    float vib = 0.10 * wBlue + 0.12 * wDawn + 0.16 * wDusk + 0.05 * wAft + 0.04 * wMid;
    if(vib > 1.0e-4)
    {
        float vl = dot(c, GRADE_LUMA);
        float mx = max(c.r, max(c.g, c.b));
        float mn = min(c.r, min(c.g, c.b));
        float chroma = max(mx - mn, 0.0);
        float amount = vib * (1.0 - smoothstep(0.0, 0.7, chroma));
        c = mix(vec3(vl), c, clamp(1.0 + amount, 0.0, 2.0));
    }

    float todContrast = 1.0 + 0.09 * wBlue + 0.05 * wDawn + 0.10 * wDusk + 0.04 * wMid;
    if(abs(todContrast - 1.0) > 1.0e-4)
    {
        c = vec3(postBoundedContrastChannel(c.r, todContrast, 0.45),
                 postBoundedContrastChannel(c.g, todContrast, 0.45),
                 postBoundedContrastChannel(c.b, todContrast, 0.45));
    }
    return c;
}

// 输入输出都是分级空间值。默认参数下 contrast = 1 / saturation = 1 且 cgActive = false
// ⇒ 除两次 pow 外逐位恒等。
vec3 postGrade(vec3 displayColor, ivec2 p, ivec2 size)
{
    // One selectable curve is shared by quick contrast and fine-grade contrast.
#if POST_FRAME_CACHE_OPT
    if((s_postFlags & 2u) != 0u)
    {
        displayColor = postApplyContrast(displayColor, post.tonemapParams.x, 0.45);
    }
    if((s_postFlags & 4u) != 0u)
    {
        const float luma = dot(displayColor, GRADE_LUMA);
        displayColor = mix(vec3(luma), displayColor, post.tonemapParams.y);
    }
    const bool cgActive = (s_postFlags & 1u) != 0u;
    const vec4 bw = post.gradeBlackWhite;
    const vec4 lift = post.gradeLift;
    const vec4 gg = post.gradeGamma;
    const vec4 gain = post.gradeGain;
    const vec4 st = post.gradeSplitTone;
    const vec4 aa = post.gradeAtmosA;
    const vec4 ab = post.gradeAtmosB;
#else
    float displayContrast = post.tonemapParams.x;
    if(abs(displayContrast - 1.0) > 1.0e-4)
    {
        displayColor = postApplyContrast(displayColor, displayContrast, 0.45);
    }

    const float luma = dot(displayColor, GRADE_LUMA);
    displayColor = mix(vec3(luma), displayColor, post.tonemapParams.y);

    const vec4 bw = post.gradeBlackWhite;
    const vec4 lift = post.gradeLift;
    const vec4 gg = post.gradeGamma;
    const vec4 gain = post.gradeGain;
    const vec4 st = post.gradeSplitTone;
    const vec4 aa = post.gradeAtmosA;
    const vec4 ab = post.gradeAtmosB;

    bool cgActive =
        bw.x != 0.0 || bw.y != 1.0 || bw.z != 1.0 ||
        lift.x != 0.0 || lift.y != 0.0 || lift.z != 0.0 ||
        gg.x != 1.0 || gg.y != 1.0 || gg.z != 1.0 ||
        gain.x != 1.0 || gain.y != 1.0 || gain.z != 1.0 ||
        st.y != 0.0 || st.w != 0.0 ||
        aa.x != 0.0 || aa.y != 0.0 || aa.z != 0.0 ||
        ab.x != 0.0 || ab.y != 0.0;
#endif

    if(cgActive)
    {
        const float cgSpan = max(bw.y - bw.x, 1.0e-3);
        displayColor = max((displayColor - vec3(bw.x)) / cgSpan, vec3(0.0));
        displayColor = postApplyContrast(displayColor, bw.z, bw.w);

        const vec3 cdGain = gain.xyz;
        const vec3 cdLift = lift.xyz;
        const vec3 cdGamma = gg.xyz;

        if(cdGain != vec3(1.0) || cdLift != vec3(0.0) || cdGamma != vec3(1.0))
        {
            displayColor =
                pow(max(displayColor * cdGain + cdLift, vec3(0.0)), 1.0 / cdGamma);
        }

        if(ab.x != 0.0)
        {
            displayColor = gradeHueRotate(displayColor, ab.x);
        }

        if(st.y != 0.0 || st.w != 0.0)
        {
            const float tl = dot(displayColor, GRADE_LUMA);
            const float shadowMask = 1.0 - smoothstep(0.0, 0.55, tl);
            const float highMask = smoothstep(0.45, 1.0, tl);

            if(st.y != 0.0)
            {
                displayColor = gradeSplitTone(displayColor, st.x, st.y, shadowMask);
            }
            if(st.w != 0.0)
            {
                displayColor = gradeSplitTone(displayColor, st.z, st.w, highMask);
            }
        }

        if(aa.x != 0.0)
        {
            const float vl = dot(displayColor, GRADE_LUMA);
            const float mx = max(displayColor.r, max(displayColor.g, displayColor.b));
            const float mn = min(displayColor.r, min(displayColor.g, displayColor.b));
            const float chroma = max(mx - mn, 0.0);
            const float amount = aa.x * (1.0 - smoothstep(0.0, 0.7, chroma));
            displayColor =
                mix(vec3(vl), displayColor, clamp(1.0 + amount, 0.0, 2.0));
        }

        if(aa.y != 0.0)
        {
            displayColor = displayColor * (1.0 - 0.30 * aa.y) + vec3(0.11 * aa.y);
        }

        if(ab.y != 0.0)
        {
            displayColor *=
                vec3(1.0 - 0.05 * ab.y, 1.0 + 0.07 * ab.y, 1.0 - 0.05 * ab.y);
        }

        if(aa.z != 0.0)
        {
            const vec2 halfSize = vec2(size) * 0.5;
            const vec2 q = (vec2(p) + vec2(0.5) - halfSize) / max(halfSize.x, 1.0);
            const float radial = length(q) / max(length(vec2(1.0, halfSize.y / max(halfSize.x, 1.0))), 1.0e-3);
            const float falloff = smoothstep(aa.w, 1.0, radial);
            displayColor *= (1.0 - aa.z * falloff);
        }
    }

#if POST_FRAME_CACHE_OPT
    displayColor = postTimeOfDayGradeCached(displayColor);
    if((s_postFlags & 8u) != 0u)
#else
    displayColor = postTimeOfDayGrade(displayColor);
    // Dry overcast, shared by cached and uncached display transforms.
    if (post.gradeAtmosB.z < 0.0)
#endif
    {
        vec3 c = displayColor;
        float y = dot(max(c, vec3(0.0)), GRADE_LUMA);
        float green = smoothstep(0.015, 0.15, c.g - max(c.r, c.b));
        float warm = smoothstep(0.48, 0.95, y) * smoothstep(0.03, 0.32, c.r - c.b);
        vec3 cool = c * vec3(0.983, 1.0, 1.026);
        cool = mix(cool, vec3(y), 0.09 * warm);
        cool *= 1.0 - green * vec3(0.060, 0.018, 0.055);
        cool *= 1.0 + 0.038 * (1.0 - 2.0 * smoothstep(0.06, 0.84, y));
        displayColor = mix(c, cool, -post.gradeAtmosB.z);
    }
#if POST_FRAME_CACHE_OPT
    return ((s_postFlags & 16u) != 0u) ? rrGamutCompress(displayColor, post.outputParams.z) : displayColor;
#else
    return rrGamutCompress(displayColor, post.outputParams.z);
#endif
}

// ---------------------------------------------------------------------------
// 输出编码
// ---------------------------------------------------------------------------

const mat3 REC709_TO_REC2020 = mat3(
    0.6274040, 0.0690970, 0.0163916,
    0.3292820, 0.9195400, 0.0880132,
    0.0433136, 0.0113612, 0.8955950);

const float PQ_M1 = 0.1593017578125;
const float PQ_M2 = 78.84375;
const float PQ_C1 = 0.8359375;
const float PQ_C2 = 18.8515625;
const float PQ_C3 = 18.6875;

vec3 encodePQ(vec3 linearNits)
{
    vec3 y = clamp(linearNits / POST_PQ_PEAK_NITS, vec3(0.0), vec3(1.0));
    vec3 n = pow(y, vec3(PQ_M1));
    return pow((vec3(PQ_C1) + PQ_C2 * n) / (vec3(1.0) + PQ_C3 * n), vec3(PQ_M2));
}

vec3 postTriangularDither(uvec2 pixel)
{
    const vec2 pf = vec2(pixel);
    const float r0 = fract(52.9829189 * fract(dot(pf, vec2(0.06711056, 0.00583715))));
    const float r1 = fract(52.9829189 * fract(dot(pf + vec2(17.0, 31.0), vec2(0.06711056, 0.00583715))));
    const float g0 = fract(52.9829189 * fract(dot(pf + vec2(5.0, 11.0), vec2(0.06711056, 0.00583715))));
    const float g1 = fract(52.9829189 * fract(dot(pf + vec2(23.0, 41.0), vec2(0.06711056, 0.00583715))));
    const float b0 = fract(52.9829189 * fract(dot(pf + vec2(13.0, 7.0), vec2(0.06711056, 0.00583715))));
    const float b1 = fract(52.9829189 * fract(dot(pf + vec2(37.0, 19.0), vec2(0.06711056, 0.00583715))));
    return vec3(r0 - r1, g0 - g1, b0 - b1);
}

// 完整显示变换：场景线性 → 最终输出编码值（未抖动、未 RCAS）。
//   SDR：返回分级空间值（pow(displayLinear, 1/gamma) 后再分级）。
//   HDR：分级空间值逆回显示线性 → 亮度标量高光延伸 → 709→2020 → PQ。
// exposed 回传曝光后线性，供 RCAS 关闭时的快速路径与调试使用。
// 调用方负责 imageLoad / imageStore。
// ---------------------------------------------------------------------------
// 2026-12-06 原版视觉效果
//
// RT 不走原版 lightmap 与 fog ⇒ 失明 / 黑暗 / 岩浆 / 细雪的环境雾，以及光照图里的
// 黑暗脉动与 Boss 压暗此前全部失效。原版这些量都作用在显示码值上（LDR，无曝光），
// 所以放在分级之后、HDR 延伸之前做，并且晚于自动曝光测光 ⇒ AE 不会把压暗"补"回来。
// 夜视不在这里：它走 RT 的环境底光（Frame.cpp，cameraParams.w）。
// ---------------------------------------------------------------------------
#ifndef POST_VANILLA_VIEW_FOG
#define POST_VANILLA_VIEW_FOG 1
#endif
#ifndef POST_VANILLA_LIGHT_FX
#define POST_VANILLA_LIGHT_FX 1
#endif
// 黑暗脉动：原版是光照图减项 light' = light − d（暗处先归零）。显示端没有 light，
// 用显示亮度 / 该值 近似（满光照的中灰石头约 0.45 ⇒ light ≈ 0.9）。
#ifndef POST_DARKNESS_WHITE_PROXY
#define POST_DARKNESS_WHITE_PROXY 0.5
#endif

float postViewFxDistance(vec2 ndc, float depthValue)
{
    if(depthValue <= 1.0e-5)
    {
        return 1.0e30;
    }
    const vec4 q = post.viewFxProjInverse * vec4(ndc, depthValue, 1.0);
    if(abs(q.w) <= 1.0e-6)
    {
        return 1.0e30;
    }
    return length(q.xyz / q.w);
}

// 原版 fog.glsl::linear_fog_value（环境项，球面距离）。
float postViewFxLinearFog(float d)
{
    const float start = post.viewFxFog.y;
    const float end = post.viewFxFog.z;
    if(d <= start)
    {
        return 0.0;
    }
    if(d >= end || end <= start)
    {
        return 1.0;
    }
    return (d - start) / (end - start);
}

// 与 volumetric_cloud_composite::farBandVisibility 同一套：先把 2×2 个渲染像素各自
// 换成距离、求雾值，再按抖动补偿后的位置双线性插值（不插深度 ⇒ 前景剪影不出光环）。
float postViewFxFogValue(ivec2 p, ivec2 size)
{
    const ivec2 depthSize = textureSize(postSceneDepth, 0);
    if(depthSize.x <= 0 || depthSize.y <= 0)
    {
        return 0.0;
    }

    const vec2 uv = (vec2(p) + 0.5) / vec2(size);
    vec2 ndc = uv * 2.0 - 1.0;
    ndc.y = -ndc.y;

    const vec2 basePos = uv * vec2(depthSize) - post.viewFxLight.zw - 0.5;
    const ivec2 maxTexel = depthSize - ivec2(1);
    const ivec2 p00 = clamp(ivec2(floor(basePos)), ivec2(0), maxTexel);
    const ivec2 p10 = clamp(p00 + ivec2(1, 0), ivec2(0), maxTexel);
    const ivec2 p01 = clamp(p00 + ivec2(0, 1), ivec2(0), maxTexel);
    const ivec2 p11 = clamp(p00 + ivec2(1, 1), ivec2(0), maxTexel);
    const vec2 f = clamp(basePos - floor(basePos), 0.0, 1.0);

    const float f00 = postViewFxLinearFog(postViewFxDistance(ndc, texelFetch(postSceneDepth, p00, 0).r));
    const float f10 = postViewFxLinearFog(postViewFxDistance(ndc, texelFetch(postSceneDepth, p10, 0).r));
    const float f01 = postViewFxLinearFog(postViewFxDistance(ndc, texelFetch(postSceneDepth, p01, 0).r));
    const float f11 = postViewFxLinearFog(postViewFxDistance(ndc, texelFetch(postSceneDepth, p11, 0).r));
    return mix(mix(f00, f10, f.x), mix(f01, f11, f.x), f.y);
}

// 输入/输出：分级空间值（≈ 显示码值）。hdrKeep = 亮度保留比例，HDR 高光延伸按它缩放。
vec3 postApplyVanillaViewEffects(vec3 graded, ivec2 p, ivec2 size, out float hdrKeep)
{
    hdrKeep = 1.0;

#if POST_VANILLA_LIGHT_FX
    // 原版 lightmap.fsh：color = mix(color, color * (0.7, 0.6, 0.6), boss)
    const float boss = clamp(post.viewFxLight.y, 0.0, 1.0);
    if(boss > 0.0)
    {
        const vec3 k = mix(vec3(1.0), vec3(0.7, 0.6, 0.6), boss);
        graded *= k;
        hdrKeep *= dot(k, GRADE_LUMA);
    }

    // 原版 lightmap.fsh：color = color − darknessScale
    const float darkness = clamp(post.viewFxLight.x, 0.0, 1.0);
    if(darkness > 0.0)
    {
        const float lightProxy = clamp(
            dot(graded, GRADE_LUMA) / POST_DARKNESS_WHITE_PROXY, 0.0, 1.0);
        const float k = clamp(
            (lightProxy - darkness) / max(lightProxy, 1.0e-4), 0.0, 1.0);
        graded *= k;
        hdrKeep *= k;
    }
#endif

#if POST_VANILLA_VIEW_FOG
    // 原版 fog.glsl::apply_fog：mix(color, fogColor.rgb, fogValue * fogColor.a)
    if(post.viewFxFog.x >= 0.5)
    {
        const float fogAmount =
            postViewFxFogValue(p, size) * clamp(post.viewFxFog.w, 0.0, 1.0);
        graded = mix(graded, clamp(post.viewFxFogColor.rgb, vec3(0.0), vec3(1.0)), fogAmount);
        hdrKeep *= 1.0 - fogAmount;
    }
#endif

    return graded;
}

vec3 postAddFusedBloom(vec3 sceneRgb, ivec2 p, ivec2 size)
{
    const float fusedBloomScale = post.gradeAtmosB.w;
    if(fusedBloomScale > 1.0e-5)
    {
        const vec2 uv = (vec2(p) + vec2(0.5)) / vec2(max(size, ivec2(1)));
        vec3 bloom = textureLod(fusedBloomImage, uv, 0.0).rgb;
        bloom = mix(bloom, vec3(0.0), isnan(bloom));
        bloom = mix(bloom, vec3(0.0), isinf(bloom));
        sceneRgb += max(bloom, vec3(0.0)) * fusedBloomScale;
    }
    return sceneRgb;
}

#ifndef POST_FUSED_LENS_FLARE
#define POST_FUSED_LENS_FLARE 1
#endif
#include "post_lens_flare_common.glsl"

vec3 postAddFusedLensFlareCached(vec3 sceneRgb, ivec2 p, ivec2 size, vec4 sunTintEnergy)
{
#if POST_FUSED_LENS_FLARE
    const float flareEnergy = sunTintEnergy.a;
    if(flareEnergy <= 1.0e-5)
    {
        return sceneRgb;
    }
    const vec3 rawSunTint = sunTintEnergy.rgb;
    const vec2 sunUv = vec2(post.wbColumn0.w, post.wbColumn1.w);
    const vec2 fSize = vec2(max(size, ivec2(1)));
    const vec2 uv = (vec2(p) + vec2(0.5)) / fSize;
    const vec2 aspectScale = vec2(fSize.x / max(fSize.y, 1.0), 1.0);
    const float camAltKm = max(post.viewFxViewInverse[3].y, 0.0) * 0.001;
#if POST_HEX_LENS_FLARE
    sceneRgb += postEvalCinemaHexLensFlare(uv, sunUv, aspectScale, rawSunTint, flareEnergy, camAltKm);
#else
    const vec2 dSun = (uv - sunUv) * aspectScale;
    const float sunDist = length(dSun);
    // Above the troposphere, suppress wide screen-filling amber veiling glare over black space.
    const float highAltFlareKeep = 1.0 - smoothstep(6.0, 24.0, camAltKm);
    const vec3 sunTint = mix(vec3(1.0, 0.985, 0.96), rawSunTint, mix(0.35, 1.0, highAltFlareKeep));
    const float haloFalloff = mix(16.0, 3.8, highAltFlareKeep);
    const float haloGain = mix(0.055, 0.28, highAltFlareKeep);
    const float halo = exp(-sunDist * haloFalloff) * haloGain;
    const float streak = exp(-abs(dSun.y) * 42.0) * exp(-abs(dSun.x) * 3.2) * (0.14 * mix(0.22, 1.0, highAltFlareKeep));
    const float ghostScale = mix(0.25, 1.0, highAltFlareKeep);
    vec3 ghosts = vec3(0.0);
    for(int k = 0; k < 5; ++k)
    {
        float tk = 0.65;
        vec3 gTint = vec3(1.0, 0.90, 0.75);
        if(k == 1)      { tk = 1.25; gTint = vec3(0.85, 0.96, 1.05); }
        else if(k == 2) { tk = 1.85; gTint = vec3(1.05, 0.88, 0.95); }
        else if(k == 3) { tk = 2.50; gTint = vec3(0.82, 1.02, 0.92); }
        else if(k == 4) { tk = 3.20; gTint = vec3(1.08, 0.92, 0.78); }

        const vec2 gPos = sunUv + (vec2(0.5) - sunUv) * tk;
        const vec2 gd = (uv - gPos) * aspectScale;
        const float radius = 0.018 + float(k) * 0.012;
        const float ring = exp(-length(gd) / radius) * (0.11 - float(k) * 0.015);
        ghosts += gTint * ring;
    }
    sceneRgb += sunTint * (flareEnergy * (halo + streak)) +
                sunTint * ghosts * (flareEnergy * ghostScale);
#endif
#endif
    return sceneRgb;
}

// 2026-12-20 Lossless Perf Opt (v2): Lean workgroup-shared frame constants
// (only 84 bytes in shared, read directly without by-value struct copy into
// per-thread registers, preserving 16x16 2D locality & 48 warps/SM occupancy).
// Hoists exp2(exposure)*wbMat, invGamma, invSize, and ToD 10x smoothstep.
// Rollback: -DPOST_FRAME_CACHE_OPT=0.
#ifndef POST_FRAME_CACHE_OPT
#define POST_FRAME_CACHE_OPT 1
#endif

#if POST_FRAME_CACHE_OPT
shared mat3 s_postExpWbMat;
shared vec4 s_postScalars; // x=gamma, y=invGamma, z=invSize.x, w=invSize.y
shared vec4 s_postTodSh;   // rgb=todShTint, w=todVib
shared vec4 s_postTodHi;   // rgb=todHiTint, w=todContrast
// 2026-12-25 (§148): Bitmask of frame-uniform grading/fx branches (eliminates ~30 comparisons/pixel).
shared uint s_postFlags;

void postInitSharedFrameCache(ivec2 size)
{
    const float expScale = exp2(exposureEV + post.exposureParams.x);
    s_postExpWbMat = mat3(post.wbColumn0.xyz, post.wbColumn1.xyz, post.wbColumn2.xyz) * expScale;
    const float gamma = max(post.tonemapParams.z, 1.0e-3);
    const vec2 invSize = 1.0 / vec2(max(size, ivec2(1)));
    s_postScalars = vec4(gamma, 1.0 / gamma, invSize.x, invSize.y);

    const vec4 bw = post.gradeBlackWhite;
    const vec4 lift = post.gradeLift;
    const vec4 gg = post.gradeGamma;
    const vec4 gain = post.gradeGain;
    const vec4 st = post.gradeSplitTone;
    const vec4 aa = post.gradeAtmosA;
    const vec4 ab = post.gradeAtmosB;
    uint flags = 0u;
    if(bw.x != 0.0 || bw.y != 1.0 || bw.z != 1.0 ||
       lift.x != 0.0 || lift.y != 0.0 || lift.z != 0.0 ||
       gg.x != 1.0 || gg.y != 1.0 || gg.z != 1.0 ||
       gain.x != 1.0 || gain.y != 1.0 || gain.z != 1.0 ||
       st.y != 0.0 || st.w != 0.0 ||
       aa.x != 0.0 || aa.y != 0.0 || aa.z != 0.0 ||
       ab.x != 0.0 || ab.y != 0.0)
        flags |= 1u;
    if(abs(post.tonemapParams.x - 1.0) > 1.0e-4) flags |= 2u;
    if(abs(post.tonemapParams.y - 1.0) > 1.0e-4) flags |= 4u;
    if(ab.z < 0.0) flags |= 8u;
    if(post.outputParams.z > 1.0e-4) flags |= 16u;
    if(post.viewFxLight.y > 0.0 || post.viewFxLight.x > 0.0 || post.viewFxFog.x >= 0.5) flags |= 32u;
    s_postFlags = flags;

    if(post.gradeAtmosB.z >= 0.5)
    {
        float sunEl = post.gradeLift.w;
        float eveningW = clamp(post.gradeGamma.w, 0.0, 1.0);
        float clearW = 1.0 - clamp(post.gradeGain.w, 0.0, 1.0) * 0.65;
        float wBlue  = smoothstep(-0.16, -0.05, sunEl) * (1.0 - smoothstep(-0.04, 0.04, sunEl)) * clearW;
        float wDawn  = (1.0 - eveningW) * smoothstep(-0.04, 0.02, sunEl) * (1.0 - smoothstep(0.08, 0.22, sunEl)) * clearW;
        float wDusk  = eveningW * smoothstep(-0.04, 0.03, sunEl) * (1.0 - smoothstep(0.10, 0.28, sunEl)) * clearW;
        float wAft   = smoothstep(0.20, 0.30, sunEl) * (1.0 - smoothstep(0.42, 0.56, sunEl)) * clearW;
        float wMid   = smoothstep(0.28, 0.56, sunEl) * clearW;
        float wNight = smoothstep(-0.08, -0.20, sunEl) * clearW;

        vec3 shTint = wBlue  * vec3(-0.042, -0.010, 0.062)
                    + wDawn  * vec3(-0.022,  0.004, 0.034)
                    + wDusk  * vec3(-0.030, -0.018, 0.048)
                    + wAft   * vec3(-0.010,  0.000, 0.016)
                    + wNight * vec3(-0.024, -0.008, 0.038);
        vec3 hiTint = wBlue  * vec3( 0.024, -0.008,  0.036)
                    + wDawn  * vec3( 0.048,  0.018, -0.028)
                    + wDusk  * vec3( 0.068,  0.014, -0.052)
                    + wAft   * vec3( 0.024,  0.010, -0.016)
                    + wMid   * vec3( 0.006,  0.008,  0.012)
                    + wNight * vec3(-0.008,  0.006,  0.024);
        float vib = 0.10 * wBlue + 0.12 * wDawn + 0.16 * wDusk + 0.05 * wAft + 0.04 * wMid;
        float todContrast = 1.0 + 0.09 * wBlue + 0.05 * wDawn + 0.10 * wDusk + 0.04 * wMid;
        s_postTodSh = vec4(shTint, vib);
        s_postTodHi = vec4(hiTint, todContrast);
    }
    else
    {
        s_postTodSh = vec4(0.0);
        s_postTodHi = vec4(0.0, 0.0, 0.0, 1.0);
    }
}

vec3 postTimeOfDayGradeCached(vec3 c)
{
    if(post.gradeAtmosB.z < 0.5)
    {
        return c;
    }
    const float luma = dot(max(c, vec3(0.0)), GRADE_LUMA);
    const float shadowM = (1.0 - smoothstep(0.0, 0.50, luma)) * smoothstep(0.003, 0.04, luma);
    const float highM = smoothstep(0.45, 0.96, luma);
    c = max(c + s_postTodSh.rgb * shadowM + s_postTodHi.rgb * highM, vec3(0.0));

    const float vib = s_postTodSh.w;
    if(vib > 1.0e-4)
    {
        const float vl = dot(c, GRADE_LUMA);
        const float mx = max(c.r, max(c.g, c.b));
        const float mn = min(c.r, min(c.g, c.b));
        const float chroma = max(mx - mn, 0.0);
        const float amount = vib * (1.0 - smoothstep(0.0, 0.7, chroma));
        c = mix(vec3(vl), c, clamp(1.0 + amount, 0.0, 2.0));
    }

    const float todContrast = s_postTodHi.w;
    if(abs(todContrast - 1.0) > 1.0e-4)
    {
        c = vec3(postBoundedContrastChannel(c.r, todContrast, 0.45),
                 postBoundedContrastChannel(c.g, todContrast, 0.45),
                 postBoundedContrastChannel(c.b, todContrast, 0.45));
    }
    return c;
}
#endif

vec3 postDisplayTransform(vec3 sceneRgb, ivec2 p, ivec2 size)
{
    // 1. 净化
    vec3 scene = mix(sceneRgb, vec3(0.0), isnan(sceneRgb));
    scene = mix(scene, vec3(0.0), isinf(scene));
    scene = max(scene, vec3(0.0));

#if POST_FRAME_CACHE_OPT
    // 2-4. 合并曝光×白平衡（直接读 shared，零寄存器结构拷贝）+ 通道增益
    vec3 exposed = max(s_postExpWbMat * scene, vec3(0.0)) * post.exposureParams.yzw;
    const vec2 ltmUv = (vec2(p) + vec2(0.5)) * s_postScalars.zw;
#else
    // 2. 曝光
    vec3 exposed = scene * exp2(exposureEV + post.exposureParams.x);

    // 3. 白平衡（单位阵时就是 9 次乘加）
    exposed = mat3(post.wbColumn0.xyz, post.wbColumn1.xyz, post.wbColumn2.xyz) * exposed;
    exposed = max(exposed, vec3(0.0));

    // 4. 通道增益
    exposed *= post.exposureParams.yzw;
    const vec2 ltmUv = (vec2(p) + vec2(0.5)) / vec2(max(size, ivec2(1)));
#endif

    // 4b. 低分辨率神经局部色调映射（32x18 双边网格，纯亮度标量缩放保持色相/饱和度）
    {
        const vec4 ltm = textureLod(localToneMapTex, ltmUv, 0.0);
        if(all(equal(ltm, ltm)) && (abs(ltm.r) + abs(ltm.g) + abs(ltm.b)) > 1.0e-5)
        {
            const float yEx = dot(exposed, GRADE_LUMA);
            const float logY = log2(max(yEx, 1.0e-4));
            const float dLog = logY - ltm.a;
            const float bilatW = exp(-(dLog * dLog) * 0.18);
            const float localEv = clamp(ltm.r, -0.45, 0.55) * bilatW;
            const float shadowGain = 1.0 + clamp(ltm.g, 0.0, 0.35)
                * (1.0 - smoothstep(0.01, 0.22, yEx)) * bilatW;
            const float hlGain = mix(
                1.0,
                1.0 / (1.0 + clamp(ltm.b, 0.0, 0.45) * log2(1.0 + max(yEx - 1.0, 0.0))),
                smoothstep(0.85, 2.5, yEx) * bilatW);
            const float totalGain = clamp(exp2(localEv) * shadowGain * hlGain, 0.55, 1.85);
            exposed *= totalGain;
        }
    }

    // 5. 色调映射
    vec3 displayLinear = max(postTonemap(exposed), vec3(0.0));

    // 6. 分级空间
#if POST_FRAME_CACHE_OPT
    const float gamma = s_postScalars.x;
    vec3 graded = pow(displayLinear, vec3(s_postScalars.y));
#else
    const float gamma = max(post.tonemapParams.z, 1.0e-3);
    vec3 graded = pow(displayLinear, vec3(1.0 / gamma));
#endif

    // 7-8. 分级 + 色域压缩
    graded = max(postGrade(graded, p, size), vec3(0.0));

    // 8b. 原版视觉效果（环境雾 / 黑暗 / Boss 压暗），显示码值空间
    float viewFxKeep = 1.0;
#if POST_FRAME_CACHE_OPT
    if((s_postFlags & 32u) != 0u)
    {
        graded = postApplyVanillaViewEffects(graded, p, size, viewFxKeep);
    }
#else
    graded = postApplyVanillaViewEffects(graded, p, size, viewFxKeep);
#endif

    if(!postIsHdr())
    {
        return graded;
    }

    // 9. HDR：逆回显示线性（分级只作用于 SDR 参考域 [0,1]）→ 延伸 → 编码
    vec3 hdrLinear = pow(clamp(graded, vec3(0.0), vec3(1.0)), vec3(gamma));
    hdrLinear = postHdrExtend(hdrLinear, exposed * viewFxKeep);
    return postHdrEncode(hdrLinear);
}

// 三角分布抖动：SDR 按 8-bit 输出（±0.5/255），HDR 按 10-bit PQ 码值（±0.5/1023）。
// postTriangularDither 返回 [-1,1]，乘 0.5/步长后正好落在 ±0.5 LSB。
// 2026-12-09 胶片颗粒（开关制：post.camFxLens.w > 0.5）：双样本近似高斯颗粒 + 亮度加权。
float postFilmGrainNoise(uvec2 pixel, uint seedSalt)
{
    uint h = (pixel.x * 1973u) ^ (pixel.y * 9277u) ^
             (uint(post.camFxAux.y) * 26699u) ^ seedSalt;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    h *= 0x846ca68bu;
    h ^= h >> 16u;
    return float(h & 0xFFFFFFu) / float(0xFFFFFF) * 2.0 - 1.0;
}

vec3 postOutputDither(uvec2 pixel, vec3 outRgb)
{
    const float halfLsb = postIsHdr() ? (0.5 / 1023.0) : (0.5 / 255.0);
    vec3 d = postTriangularDither(pixel) * (halfLsb * post.outputParams.w);
    if(post.camFxLens.w > 0.5)
    {
        const float grainSample =
            0.5 * (postFilmGrainNoise(pixel, 1u) + postFilmGrainNoise(pixel, 7919u));
        const float luma = dot(max(outRgb, vec3(0.0)), GRADE_LUMA);
        const float lumaW =
            smoothstep(0.0, 0.06, luma) * (1.0 - 0.60 * smoothstep(0.55, 1.0, luma));
        const float amp = postIsHdr() ? 0.022 : 0.034;
        d += vec3(grainSample * lumaW * amp);
    }
    return d;
}

// HDR 高光延伸：输入 = 分级空间值（已逆回显示线性）与曝光后线性；输出显示线性，范围 [0, peakRel]。
vec3 postHdrExtend(vec3 displayLinear, vec3 exposed)
{
    const float refWhiteNits = max(post.outputParams.x, 1.0);
    const float peakRel = max(post.outputParams.y, refWhiteNits) / refWhiteNits;
    const float span = max(peakRel - POST_HDR_KNEE, 1.0e-3);

    const float yTm = dot(displayLinear, GRADE_LUMA);
    const float yEx = dot(exposed, GRADE_LUMA);
    const float over = max(yEx - POST_HDR_KNEE, 0.0);
    const float extra = span * over / (over + span);

    if(extra <= 0.0)
    {
        return min(displayLinear, vec3(peakRel));
    }

    // 等比缩放整条 RGB：色相/饱和度不变，只有亮度抬到 Y_tm + extra。
    const float yTarget = min(yTm + extra, peakRel);
    vec3 scaled = displayLinear * (yTarget / max(yTm, 1.0e-5));
    const float mx = max(scaled.r, max(scaled.g, scaled.b));
    if(mx > peakRel)
    {
        // 逐通道 min() 会把饱和高光的单通道先截断，导致色相漂移。
        // 沿 neutral(yTarget) → scaled 的射线回拉到 peakRel：保色相、保亮度。
        const float t = clamp((peakRel - yTarget) / max(mx - yTarget, 1.0e-5), 0.0, 1.0);
        scaled = vec3(yTarget) + t * (scaled - vec3(yTarget));
    }
    return max(scaled, vec3(0.0));
}

// HDR 末端：显示线性（含延伸）→ Rec.2020 → PQ。
vec3 postHdrEncode(vec3 displayLinear)
{
    vec3 rec2020 = REC709_TO_REC2020 * max(displayLinear, vec3(0.0));
    const float refWhiteNits = max(post.outputParams.x, 1.0);
    return encodePQ(min(rec2020, vec3(POST_PQ_PEAK_NITS / refWhiteNits)) * refWhiteNits);
}
