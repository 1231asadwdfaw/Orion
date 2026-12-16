// 2026-11-05 B①：从 rt_test.rchit 225-451 行原样切出的水/天空 helper 段。
// rchit 在原位置 include 回来；K2 的 rgen（ORION_K2_TRANSPORT）也 include 它。
// 段内原直接读的命中内建改为读下面三个全局量（resolveHitMaterial 开头写入
// 真值，与内建同值）。全局量声明也在这里（原先在 rchit 的 include 点之前）。
float materialHitT = 0.0;
vec3 materialRayOrigin = vec3(0.0);
vec3 materialRayDirection = vec3(0.0, 0.0, -1.0);
struct WaterWaveSurface {
    vec3 normal;
};

// Integer-free value hash.  Unlike sin-based shader hashes this is cheap on
// the closest-hit path and remains deterministic for DLSS/RR reprojection.
#include "rain_impacts.glsl"
vec2 rainImpactRippleGradient(vec2 worldXZ, float cameraDistance)
{
    if(getRayPurpose(payload.state) != RT_PURPOSE_PRIMARY_SKY ||
       abs(cam.weatherParams.z-1.0) >= 0.25 || cam.weatherParams.x <= 0.01 ||
       cameraDistance >= 52.0) return vec2(0.0);
    return rainWavePacket(worldXZ,clamp(cam.weatherParams.x,0.0,1.0),
        cam.godRayParams2.w,uintBitsToFloat(cam.padding))
        * (0.21 * (1.0-smoothstep(15.0,52.0,cameraDistance)));
}

WaterWaveSurface evaluateWaterWaveSurface(vec2 worldXZ, float waterY)
// 2026-11-16 副本收敛说明：本文件是 evaluateWaterWaveSurface /
// evaluateWaterWaveSurfaceClassify / rainImpactRippleGradient 的**唯一活跃
// 副本**（消费者：rt_test.rchit 与 rgen_k2_material_inline）。第三份
// rt_test_translucent.rchit:267 的同名函数是 2026-09-30 时代的 legacy 解析
// 波实现（5 平面波 + 域扭曲 + 自带交互场，不走 FFT）——它是半透明命中组
//（group3）的活跃代码，与这里的 FFT 波面**有意不同**，不是漂移副本；
// 收敛它 = 改半透明水面观感，需要 A/B，不要当清理项做。
// 原 material_common.glsl 里还有一份逐字副本，但全仓无 TU include 它
//（死文件），2026-11-16 归档至 .tmp/dead_code_20261116/。
{
    float cameraDistance;
    vec3 surfacePos = vec3(worldXZ.x, waterY, worldXZ.y);
    float noV = abs(normalize(surfacePos - cam.viewInverse[3].xyz).y);
    float horizonFade = 1.0 - exp(-4.0 * noV);
    // 2026-10-18 方案 A：斜率图 mip 级由屏幕足迹定（仿 voxyLodMip），显式传给采样。
    float projScale = float(gl_LaunchSizeEXT.y)
        / (2.0 * max(tan(cam.cameraParams.z * 0.5), 0.05));
    float waveLod = waterFftSlopeLodFromProj(surfacePos, materialHitT, projScale);
    vec2 waveXZ = worldXZ;
#ifndef WATER_NEAR_HEIGHT_PARALLAX
#define WATER_NEAR_HEIGHT_PARALLAX 1
#endif
#if WATER_NEAR_HEIGHT_PARALLAX
    // Optical relief only. Leave the planar boundary, ray origins and
    // anchored interaction/rain UVs intact. Sample full-resolution height for the two near-field steps.
    float down = -materialRayDirection.y;
    if(cam.waterFftParams.y > 0.0 && cam.waterFftParams2.z > 0.0 &&
       down > 0.10 && materialHitT < 18.0 && waveLod < 0.75 &&
       getRayPurpose(payload.state) == RT_PURPOSE_PRIMARY_SKY)
    {
        float visibility = smoothstep(0.10, 0.28, down)
            * (1.0 - smoothstep(9.0, 18.0, materialHitT))
            * (1.0 - smoothstep(-0.5, 0.75, waveLod))
            * smoothstep(0.08, 0.38, materialHitT * down);
        float invTile = 1.0 / max(cam.waterFftParams.x, 1e-3);
        float timeSec = uintBitsToFloat(cam.padding) * clamp(cam.waterFftParams.w, 0.0, 4.0);
        vec2 uv = fract(worldXZ / max(cam.waterFftParams.x, 1e-3)
                      - windDirXZ() * 0.0629 * timeSec);
        vec2 alongRay = -materialRayDirection.xz *
            (visibility * WATER_FFT_TOTAL_GAIN * cam.waterFftParams2.z * horizonFade / down);
        // Predict from the plane, then damp the correction to avoid folds
        // on steep crests. Smoothly bound each step to 0.16 blocks.
        vec2 first = alongRay * textureLod(waterFftSlope, vec3(uv, 1.0), 0.0).r;
        first *= inversesqrt(1.0 + dot(first, first) * 39.0625);
        vec2 second = alongRay * textureLod(waterFftSlope,
            vec3(uv + first * invTile, 1.0), 0.0).r;
        second *= inversesqrt(1.0 + dot(second, second) * 39.0625);
        waveXZ += mix(first, second, 0.5);
    }
#endif
    vec2 naturalSlope = waterNaturalWaveGradient(waveXZ, cameraDistance, horizonFade, waveLod);

    // Persistent Eclipse-style interaction field.  The physical water plane
    // is unchanged; only its optical normal receives the stored height slope.
    // This is gated to the actual water elevation reported for the player so
    // vertically separated ponds cannot share one disturbance.
    float stateAndBorderMask;
    vec2 interactionSlope =
        waterInteractionSlope(worldXZ, stateAndBorderMask);
    float elevationMatch = 1.0 - smoothstep(
        0.65, 1.50, abs(waterY - cam.waterSimSurfaceAndOrigin.x)
    );
    // 2026-10-02 参考重构（HPWater）：自然波与交互场改用参考的"XZ 相加 / Y 相乘"
    // 混合（water_wave_field.glsl 的 waterBlendWaveSlopes，斜率空间的精确等价式）。
    // 混合模式为 0 时逐位回旧档（直接相加）。
    vec2 gradient = waterBlendWaveSlopes(
        naturalSlope,
        interactionSlope * (stateAndBorderMask * elevationMatch),
        waterWaveBlendMode()
    );

    // Rain uses the analytic field above instead of injecting the local
    // player-water simulation.  That makes visible water at any elevation
    // respond while the player is on land, and leaves the 512x512 simulation
    // reserved for actual player entry/exit and movement wakes.
    // （雨滴是高频细节，保持加性、不参与波面混合 —— 参考里没有对应项。）
    gradient += rainImpactRippleGradient(worldXZ, cameraDistance);

    WaterWaveSurface result;
    result.normal = normalize(vec3(-gradient.x, 1.0, -gradient.y));
    return result;
}

#ifndef WATER_NORMAL_GRAZING_CLAMP
#define WATER_NORMAL_GRAZING_CLAMP 1
#endif

// 2026-12-06：防止掠射背坡水面法线被通用的 `fixedNormal = -fixedNormal` 倒翻指向地底。
// 几何面朝向由 geoNormal 与 rayDir 唯一确定；波浪法线保持在几何正面同半球，
// 若相对视线背倾（dot(n, -rayDir) < kMinNoV），平滑扶向几何正面而非取反。
vec3 clampWaterWaveNormalForRay(vec3 waveNormal, vec3 geoNormal, vec3 rayDir)
{
    const vec3 geoFaceN = (dot(geoNormal, rayDir) > 0.0) ? -geoNormal : geoNormal;
    vec3 n = (dot(waveNormal, geoFaceN) < 0.0) ? -waveNormal : waveNormal;
#if WATER_NORMAL_GRAZING_CLAMP
    const float ndotv = dot(n, -rayDir);
    const float kMinNoV = 0.025;
    if(ndotv < kMinNoV)
    {
        const float gdotv = max(dot(geoFaceN, -rayDir), kMinNoV);
        const float tBend = clamp((kMinNoV - ndotv) / max(gdotv - ndotv, 1.0e-4), 0.0, 1.0);
        n = normalize(mix(n, geoFaceN, tBend));
    }
#endif
    return n;
}

// 2026-10-06 近水掉帧降本：CLASSIFY 射线专用的降本波面。classify 只消费界面
// 法线做能量 march（太阳透射 / 水面反射太阳），第 3/4 八度（≈4.4/2.3 格波长）
// 在 Beer-Lambert 积分里不可见 ⇒ Seascape 封顶（只保留基波，折射方向对透射
// 能量的影响是角度级的、远低于噪声底）。交互场保留（玩家尾流对透射/反射太阳
// 仍有贡献，按水面高程门控，与完整路径同一口径）；雨纹本来就被
// rainImpactRippleGradient 的 purpose 检查跳过，这里不再调用。可见水面着色仍走
// evaluateWaterWaveSurface，观感不变。
// 回退：把这个常量改回 4（= 完整波面）。
const int WATER_CLASSIFY_WAVE_OCTAVES = 1;

WaterWaveSurface evaluateWaterWaveSurfaceClassify(vec2 worldXZ, float waterY)
{
    float cameraDistance;
    vec3 surfacePos = vec3(worldXZ.x, waterY, worldXZ.y);
    float noV = abs(normalize(surfacePos - cam.viewInverse[3].xyz).y);
    float horizonFade = 1.0 - exp(-4.0 * noV);
    float projScale = float(gl_LaunchSizeEXT.y)
        / (2.0 * max(tan(cam.cameraParams.z * 0.5), 0.05));
    float waveLod = waterFftSlopeLodFromProj(surfacePos, materialHitT, projScale);
    vec2 naturalSlope =
        waterNaturalWaveGradientCapped(
            worldXZ,
            cameraDistance,
            WATER_CLASSIFY_WAVE_OCTAVES,
            horizonFade,
            waveLod
        );

    float stateAndBorderMask;
    vec2 interactionSlope =
        waterInteractionSlope(worldXZ, stateAndBorderMask);
    float elevationMatch = 1.0 - smoothstep(
        0.65, 1.50, abs(waterY - cam.waterSimSurfaceAndOrigin.x)
    );
    vec2 gradient = waterBlendWaveSlopes(
        naturalSlope,
        interactionSlope * (stateAndBorderMask * elevationMatch),
        waterWaveBlendMode()
    );

    WaterWaveSurface result;
    result.normal = normalize(vec3(-gradient.x, 1.0, -gradient.y));
    return result;
}

// Must remain bit-for-bit equivalent to rgen's continuous celestial-light
// functions so POM self-shadowing and direct lighting cannot diverge.
// 2026-10-07 末地光源球开关（定义见 sky_model_common.glsl，本文件不 include
// 它，提前兜底；重复定义同值合法）。
#ifndef END_ORB_ENABLE
#define END_ORB_ENABLE 1
#endif

vec3 getTimeDrivenSunDirection()
{
    const float TWO_PI = 6.28318530718;
    vec3 horizontalAzimuth =
        normalize(
            vec3(0.5, 0.0, 0.3)
        );
    float dayAngle =
        fract(cam.historyParams.w) * TWO_PI;

#if END_ORB_ENABLE
    // 末地光源球：固定天顶（只自转、不公转）（endOrbDirection，见
    // sky_model_common.glsl；本文件不 include 那个头，字面量内联）。
    // ⚠ 六个方向副本必须同一向量，否则可见球与直射光方向分家。
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        // 2026-10-18：光源球固定在末地天顶（只自转、不公转）。
        return vec3(0.0, 1.0, 0.0);
    }
#endif

    return normalize(
        horizontalAzimuth * cos(dayAngle) +
        vec3(0.0, sin(dayAngle), 0.0)
    );
}

const float TIME_DRIVEN_SUN_NOON_SCALE = 1.0;
const float TIME_DRIVEN_MOON_NOON_SCALE = 0.05;

float getTimeDrivenSunElevation()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    // 末地恒"白天"（光源球固定天顶），与 rgen/rmiss 同一份判据。
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        return 1.0;
    }
#endif
    return sin(fract(cam.historyParams.w) * TWO_PI);
}

float getTimeDrivenSkyLightRadianceScale()
{
    float elevation = getTimeDrivenSunElevation();
    if(elevation >= 0.0)
    {
        return elevation * TIME_DRIVEN_SUN_NOON_SCALE;
    }
    // 2026-11-16 自查修正：夜间项必须用**月亮真实高度**。
    // 旧式 -elevation（太阳下沉深度）成立的前提是"月亮恒在太阳正对面"；
    // 月亮按月相移动后该前提没了 —— 月亮已经落山，水面反射 / 焦散仍会按
    // "月亮在天顶"给月光。这里与 rt_test.rgen 的
    // getClearTimeDrivenSkyLightRadianceScale 同口径（本文件是方位锥公式，
    // 高度就是 sin(moonAngle)，与 getTimeDrivenSunElevation 同一量纲）。
    const float TWO_PI = 6.28318530718;
    float moonAngle = fract(
        fract(cam.historyParams.w) + cam.sssParams.z + 0.5) * TWO_PI;
    float moonHeight = clamp(sin(moonAngle), 0.0, 1.0);
    float moonIllumination = 0.5 + 0.5 * cos(
        TWO_PI * clamp(cam.sssParams.z, 0.0, 1.0));
    return moonHeight * moonIllumination * TIME_DRIVEN_MOON_NOON_SCALE;
}

vec3 getTimeDrivenSkyLightDirection()
{
    if(getTimeDrivenSunElevation() >= 0.0)
    {
        return getTimeDrivenSunDirection();
    }
    // 2026-11-16：夜间光源 = 真实月亮位置（按月相沿日轨移动）。
    // 满月（月相 0）时与本文件旧的 -sunDirection 逐位等价。
    // 本文件不 include sky_model_common.glsl，故按**本文件自己的**方位锥公式
    // 内联（必须与上面 getTimeDrivenSunDirection 同族，否则日月不同轨）。
    const float TWO_PI = 6.28318530718;
    vec3 horizontalAzimuth = normalize(vec3(0.5, 0.0, 0.3));
    float moonAngle = fract(
        fract(cam.historyParams.w) + cam.sssParams.z + 0.5) * TWO_PI;
    return normalize(
        horizontalAzimuth * cos(moonAngle) + vec3(0.0, sin(moonAngle), 0.0));
}

