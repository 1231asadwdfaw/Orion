#version 460
#extension GL_EXT_ray_tracing : require
#extension GL_GOOGLE_include_directive : require

// 2026-10-20: 结构体单源化，见 hit_payload.glsl（六个 shader 共用同一份布局）。
#include "hit_payload.glsl"

layout(location = 0) rayPayloadInEXT HitPayload payload;

layout(binding = 2, set = 0) uniform CameraProperties {
    #include "camera_ubo.glsl"
} cam;

// 360-degree Octahedral Neural Cloud Reflection Sky-Dome for secondary rays (reflection / glass refraction).
// Baked by cloud_refl_dome.comp into binding 104 (zero 20-step march in .rmiss).
layout(binding = 104, set = 0) uniform sampler2D cloudReflDome;

// Physical sky scattering and sun transmittance are precomputed by
// sky_atmosphere.comp in an equirectangular projection before the RT pass.
layout(binding = 42, set = 0) uniform sampler2D skyScatteringTex;
layout(binding = 43, set = 0) uniform sampler2D skyTransmittanceTex;
#include "sky_hillaire_lut.glsl"

// Authored 2:1 equirectangular night sky (rt_star_map.png), replacing the
// procedural star field once the sun is down.  Miss-only, like the two sky
// textures above: stars must never leak into shadow, AO, GI or reflection rays.
layout(binding = 44, set = 0) uniform sampler2D starMap;

// 2026-10-05 末地天空图集（rt_end_atlas.png，4096x3072）：
//   上 2/3 = 银河全景（等距圆柱 2:1）
//   左下   = 地球昼面，右下 = 地球夜面（城市灯）
// 与上面两张天空纹理同为 miss-only：末地天空绝不能泄漏进阴影/AO/GI/反射射线。
layout(binding = 60, set = 0) uniform sampler2D endSkyAtlas;


// Primary camera misses are tagged with this purpose by the raygen; the
// volumetric-cloud compute composite already covers those pixels.
const uint RT_PURPOSE_PRIMARY_SKY = 7u;

#ifndef RMISS_VISIBILITY_EARLYOUT
#define RMISS_VISIBILITY_EARLYOUT 1
#endif

// 2026-12-13 R8-7: rt_test_nocloud.rmiss.spv 仅服务于漫反射 GI (K2-I / SHaRC-Update)
// 与 K2-SunB，剔除星图/极光/日盘/月面/彩虹/冰晕/110 步末地光球 SDF，直读预烘焙天空 LUT
// + 1-tap DYNAMIC 云穹顶（131.9 KB -> <15 KB）。回退：-DRMISS_NOCLOUD_SLIM_R8=0。
#ifndef RMISS_NOCLOUD_SLIM_R8
#define RMISS_NOCLOUD_SLIM_R8 1
#endif

#ifndef ORION_CLOUD_GI_DOME_LOD
#define ORION_CLOUD_GI_DOME_LOD 3.0
#endif

// =====================================================
// 2026-10-22 MIS-A：GI 射线标记（bit 14）—— 与 rt_test.rgen 的
// RT_STATE_NO_SUN_DISK_BIT **必须同值**（rmiss 是独立 TU，宏/常量不跨文件）。
// 置位者是 rt_test.rgen 的 GI 回路 trace 点；置位时本 shader 不回传日盘，
// 因为太阳直射已由该顶点的 NEE 以 delta 近似估计，两份并存 = 重复计入 + 萤火虫。
// 只压日盘，日冕瓣（pow64，±8°）保留：它不是 delta，NEE 覆盖不到。
// =====================================================
#ifndef GI_SKIP_SUN_DISK
#define GI_SKIP_SUN_DISK 1
#endif
const uint RT_STATE_NO_SUN_DISK_BIT = 1u << 14u;

// =====================================================
// 2026-10-22 水面镜面反射的太阳遮挡（bit 15）—— 与 rt_test.rgen 的
// WATER_SKY_SUN_OCCLUSION / RT_STATE_NO_SUN_GLOW_BIT **必须同值**。
// 水面点在阴影里时，rgen 给反射射线同时置 bit 14（无日盘）与 bit 15（无日冕）。
// 日冕瓣 pow64 的半角约 ±8°，反射线可以从遮挡物边缘上方擦过去；它不带昼夜
// 开关之外的遮挡判定，所以必须在合成前压掉，否则阴影水面会出现太阳色白斑。
// 直射阳光下的反射不置位 ⇒ 镜面里的太阳逐位保留。
// A/B 回退：WATER_SKY_SUN_OCCLUSION=0（两处必须同值）。
// =====================================================
#ifndef WATER_SKY_SUN_OCCLUSION
#define WATER_SKY_SUN_OCCLUSION 1
#endif
const uint RT_STATE_NO_SUN_GLOW_BIT    = 1u << 15u;
const uint RT_STATE_GI_SKIP_CLOUDS_BIT = 1u << 19u;

#if defined(RMISS_SKIP_CLOUDS) && RMISS_NOCLOUD_SLIM_R8

#ifndef SKY_LUT_HORIZON_MAPPING
#define SKY_LUT_HORIZON_MAPPING 1
#endif

vec2 skyLutDirectionToUv(vec3 dir)
{
    const float TWO_PI = 6.28318530718;
    const float HALF_PI = 1.57079632679;
    float u = fract(atan(dir.z, dir.x) / TWO_PI);
    float elevation = asin(clamp(dir.y, -1.0, 1.0));
#if SKY_LUT_HORIZON_MAPPING
    float v = 0.5 + 0.5 * sign(elevation) *
        sqrt(clamp(abs(elevation) / HALF_PI, 0.0, 1.0));
#else
    float v = elevation / 3.14159265359 + 0.5;
#endif
    return vec2(u, v);
}

vec2 rmissDirToOctUv(vec3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    if(n.z < 0.0)
    {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return clamp(n.xy * 0.5 + 0.5, vec2(0.0), vec2(1.0));
}

void main()
{
    payload.hitDistance = -1.0;
    payload.normal = vec3(0.0);

#if RMISS_VISIBILITY_EARLYOUT
    {
        const uint missPurpose = payload.state & 0x7u;
        if(missPurpose == 5u || missPurpose == 3u || missPurpose == 2u)
        {
            payload.roughness = 1.0;
            payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
            payload.emission = vec3(0.0);
#endif
            payload.parallaxRayTravel = 0.0;
            payload.pomSelfShadow = 1.0;
            return;
        }
    }
#endif

    const vec3 rayDir = gl_WorldRayDirectionEXT;
    const bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;
    const vec4 scattering = textureLod(skyScatteringTex, skyLutDirectionToUv(rayDir), 0.0);
    vec3 finalColor = max(scattering.rgb, vec3(0.0));

#if WATER_SKY_SUN_OCCLUSION
    if((payload.state & RT_STATE_NO_SUN_GLOW_BIT) != 0u && !isEnd)
    {
        finalColor *= 1.0 - clamp(scattering.a, 0.0, 1.0);
    }
#endif

    // rt_test_nocloud.rmiss (GI / SHaRC): in Dynamic mode, capture clouds into SkyLight GI via 1-tap dome
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       cam.skyModelParams.x > 0.5 &&
       abs(cam.weatherParams.z - 1.0) < 0.25 &&
       cam.cloudParams1.w >= 0.5 &&
       rayDir.y > -0.02)
    {
        vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
        dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
        dome.a = clamp(dome.a, 0.0, 1.0);
        finalColor = finalColor * dome.a + dome.rgb;
    }

    if((payload.state & 0x7u) != 5u)
    {
        payload.albedoPacked = packSkyRadianceUnorm(finalColor);
    }
    payload.roughness = 1.0;
    payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
    payload.emission = vec3(0.0);
#endif
    payload.parallaxRayTravel = 0.0;
    payload.pomSelfShadow = 1.0;
}

#else // !(defined(RMISS_SKIP_CLOUDS) && RMISS_NOCLOUD_SLIM_R8)

// 3D 分形噪声（orbWisps / orbPlasma 使用）
float hash3D(vec3 p) {
    p = fract(p * vec3(123.34, 456.21, 789.12));
    p += dot(p, p + 34.45);
    return fract(p.x * p.y * p.z);
}

float noise3D(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float n = dot(i, vec3(1.0, 57.0, 113.0));
    return mix(
        mix(mix(hash3D(i + vec3(0,0,0)), hash3D(i + vec3(1,0,0)), f.x),
            mix(hash3D(i + vec3(0,1,0)), hash3D(i + vec3(1,1,0)), f.x), f.y),
        mix(mix(hash3D(i + vec3(0,0,1)), hash3D(i + vec3(1,0,1)), f.x),
            mix(hash3D(i + vec3(0,1,1)), hash3D(i + vec3(1,1,1)), f.x), f.y), f.z);
}

// Fixed northern-latitude equinox path, identical to the primary raygen.
// 0.0 = due-east sunrise, 0.25 = due-south noon, 0.5 = due-west sunset.
const float SOLAR_LATITUDE_35_SIN = 0.57357643635;
const float SOLAR_LATITUDE_35_COS = 0.81915204429;

// 星图采样（directionToEquirect / starSphereSampleDirectionRate / evaluateStarMap*）。
// 2026-10-06 抽成共享头：sky_atmosphere.comp 也要把星图算进天空 LUT，
// 两处必须逐位一致。自定义 sampler `starMap` 已在上面 declared（binding 44）。
#include "star_map_common.glsl"

// 2026-10-07 末地光源球开关（定义见下方 include 的 sky_model_common.glsl，
// 本函数在其之前，提前兜底；重复定义同值合法）。
#ifndef END_ORB_ENABLE
#define END_ORB_ENABLE 1
#endif

vec3 getTimeDrivenSunDirection()
{
    const float TWO_PI = 6.28318530718;
    float dayAngle =
        fract(cam.historyParams.w) * TWO_PI;

#if END_ORB_ENABLE
    // 2026-10-18 末地光源球：固定天顶（只自转、不公转）（endOrbDirection，
    // 见 sky_model_common.glsl；字面量内联原因同 rgen）。
    // ⚠ 六个方向副本必须同一向量，否则可见球与直射光方向分家。
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        // 2026-10-18：光源球固定在末地天顶（只自转、不公转）。
        return vec3(0.0, 1.0, 0.0);
    }
#endif

    return vec3(
        cos(dayAngle),
        SOLAR_LATITUDE_35_COS * sin(dayAngle),
        SOLAR_LATITUDE_35_SIN * sin(dayAngle)
    );
}

float getTimeDrivenSunElevation()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    // 末地恒"白天"（光源球固定天顶），昼夜翻转不再参与末地。
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        return 1.0;
    }
#endif
    return SOLAR_LATITUDE_35_COS *
        sin(fract(cam.historyParams.w) * TWO_PI);
}

// =============================================================================
// 2026-11-16 月亮方向（与 rgen 的 getTimeDrivenMoonDirection 逐字同式，
// 也与 sky_model_common.glsl 的 moonEclipticDirectionAt / moonDecalPhase01 同式；
// 本文件在那个头 include 之前就要用，只能内联 —— **改一处必须改三处**）。
//
// 旧实现把太阳方向取反当月亮（月亮永远在太阳正对面、永远满月）。现实里月亮
// 按**月相**沿同一条日轨移动：
//   月相 0   ⇒ 偏移 +0.5 圈 ⇒ 与太阳正对（满月）—— 与旧 -sunDirection 等价
//   月相 0.5 ⇒ 偏移 +0.0 圈 ⇒ 与太阳重合（新月）
// 于是月亮会出现在白天的天上（上弦/下弦），太阳与月亮不再互斥。
// =============================================================================
float getTimeDrivenMoonElevation()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        return 1.0;
    }
#endif
    float moonAngle = fract(
        fract(cam.historyParams.w) + cam.sssParams.z + 0.5) * TWO_PI;
    return SOLAR_LATITUDE_35_COS * sin(moonAngle);
}

vec3 getTimeDrivenMoonDirection()
{
    const float TWO_PI = 6.28318530718;
#if END_ORB_ENABLE
    if(abs(cam.weatherParams.z - 3.0) < 0.25)
    {
        return vec3(0.0, 1.0, 0.0);
    }
#endif
    float moonAngle = fract(
        fract(cam.historyParams.w) + cam.sssParams.z + 0.5) * TWO_PI;
    return vec3(cos(moonAngle), SOLAR_LATITUDE_35_COS * sin(moonAngle),
        SOLAR_LATITUDE_35_SIN * sin(moonAngle));
}


#include "sky_model_common.glsl"
// 2026-10-09 末地天空（图集银河 UV + 程序化银河）的单一真源。必须在
// sky_model_common.glsl 之后（要 END_SPACE_STRENGTH / END_SKY_SPIN_RATE）；
// 自定义 sampler `endSkyAtlas` 已在上面声明（binding 60）。
#include "end_sky_common.glsl"

// 拂晓时星场保留的比例（1.0 = 不减弱）。拂晓天幕已在发光，星要压下去。
const float PREDAWN_STAR_FADE = 0.65;

#include "sky_sun_common.glsl"
// 2026-10-06 极光（雪地 / 云杉群系）。必须在相机块之后 —— 它读 cam.auroraParams
// （CameraUBO 尾部新增字段），而其它消费者没有声明那一格，所以是独立头文件。
#include "aurora_common.glsl"


vec2 rmissDirToOctUv(vec3 n)
{
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1.0e-6);
    if(n.z < 0.0)
    {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return clamp(n.xy * 0.5 + 0.5, vec2(0.0), vec2(1.0));
}

#ifndef RMISS_SKIP_CLOUDS

float rmissIntersectShell(float originR, float rayDirY, float sphereR)
{
    float b = originR * rayDirY;
    float c0 = originR * originR - sphereR * sphereR;
    float d = b * b - c0;
    if(d < 0.0) return -1.0;
    float s = sqrt(d);
    float q = -(b + (b >= 0.0 ? s : -s));
    if(abs(q) < 1.0e-9) return 0.0;
    return c0 / q;
}

vec4 sampleVolumetricClouds(vec3 rayOrigin, vec3 rayDir, vec3 activeLightDir) {
    if(abs(cam.weatherParams.z - 1.0) >= 0.25 || cam.cloudParams1.w < 0.5)
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }

    const float PLANET_R = 6360000.0;
    const float botH = max(cam.cloudParams0.x, 96.0);
    const float thk = max(cam.cloudParams0.y, 256.0);
    const float midR = PLANET_R + botH + 0.35 * thk;
    const vec3 camPosWorld = cam.viewInverse[3].xyz;
    const vec3 originP = rayOrigin + vec3(0.0, PLANET_R, 0.0);
    const float tMid = rmissIntersectShell(length(originP), rayDir.y, midR);

    vec3 sampleDir = rayDir;
    if(tMid > 50.0)
    {
        float tClamped = clamp(tMid, 350.0, 32000.0);
        vec3 hitWorld = rayOrigin + rayDir * tClamped;
        vec3 rel = hitWorld - camPosWorld;
        if(dot(rel, rel) > 1.0)
        {
            sampleDir = normalize(rel);
        }
    }

    vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(sampleDir), 0.0);
    dome.rgb = mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z)));
    dome.rgb = min(max(dome.rgb, vec3(0.0)), vec3(64.0));
    dome.a = clamp(dome.a, 0.0, 1.0);
    return dome;
}
#endif

// directionToEquirect 见 star_map_common.glsl（与 sky_atmosphere.comp 的
// directionForPixel 严格互逆，是天空 LUT / 星图的共享映射）。

// 程序化哈希星空：
// 按世界方向划分网格单元，每个单元至多一颗星，亮度/位置/闪烁由哈希决定。
float hash13(vec3 p)
{
    p = fract(p * 0.1031);
    p += dot(p, p.zyx + 31.32);
    return fract((p.x + p.y) * p.z);
}

#if END_ORB_ENABLE
// 2026-10-09 黑球修复旋钮（刻意只住在本文件：不动共享头，免得把别的 shader 的
// 常量表一起改掉、逼着它们全部重编）：
//   END_ORB_SKY_FLOOR   球内"透过的天空"的**保底下限**。健康档透射率 = absorb
//                       ≈ 0.82~0.92（弦长 0~2、σ=(0.10,0.04,0.05)），再乘 (1-F)
//                       ≥ 0.04（正入射 0.96）⇒ 恒 ≥ 0.79×天空；0.5 这条下限
//                       永不触发 ⇒ 对健康档逐位无影响。只有透射项塌掉（吸收吃满 /
//                       透射率归零）或算出非有限值时，才由它把天空救回来。
//   END_ORB_NAN_MAGENTA 1 = 回到 2026-10-08 的品红 NaN 探针（诊断用，默认关）。
#ifndef END_ORB_SKY_FLOOR
#define END_ORB_SKY_FLOOR 0.5
#endif
#ifndef END_ORB_NAN_MAGENTA
#define END_ORB_NAN_MAGENTA 0
#endif
//   END_ORB_ENV_REFLECTION 1 = 补回 v15 移植时省掉的**环境反射**（见下面 hitS 里
//                       那一段）。0 = 回到"只有透射"的旧档。
#ifndef END_ORB_ENV_REFLECTION
#define END_ORB_ENV_REFLECTION 1
#endif

// ---- 2026-10-07 末地光源球 v3：Shadertoy "AI Slop v15" Buffer A 的 miss 适配。
// 球是单位球（本地坐标），rot 用 mat2(c,-s,s,c) 与原版逐位同构；noise 统一用
// 本文件已有的 noise3D（同为 value noise，哈希函数不同但统计性质一致）。
float orbSdSeg(vec2 p, vec2 a, vec2 b)
{
    vec2 pa = p - a, ba = b - a;
    return length(pa - ba * clamp(dot(pa, ba) / dot(ba, ba), 0.0, 1.0));
}

float orbRingDist(vec2 p, vec2 c, float r)
{
    return abs(length(p - c) - r);
}

// 八个手绘符号之一（v15 runeDist 逐字移植），定义在单位格 (x右,y上)。
float orbRuneDist(vec2 p, float id)
{
    float k = mod(id * 3.0 + 1.0, 8.0);
    float d;
    if(k < 0.5)
    {
        d = min(min(orbSdSeg(p, vec2(0.10, 0.10), vec2(0.90, 0.10)),
                    orbSdSeg(p, vec2(0.90, 0.10), vec2(0.50, 0.90))),
                orbSdSeg(p, vec2(0.50, 0.90), vec2(0.10, 0.10)));
    }
    else if(k < 1.5)
    {
        d = min(min(orbSdSeg(p, vec2(0.12, 0.00), vec2(0.50, 1.00)),
                    orbSdSeg(p, vec2(0.50, 1.00), vec2(0.88, 0.00))),
                orbSdSeg(p, vec2(0.27, 0.40), vec2(0.73, 0.40)));
    }
    else if(k < 2.5)
    {
        d = min(orbSdSeg(p, vec2(0.50, 0.00), vec2(0.50, 1.00)),
            min(orbSdSeg(p, vec2(0.50, 1.00), vec2(0.15, 0.62)),
                orbSdSeg(p, vec2(0.50, 1.00), vec2(0.85, 0.62))));
        d = min(d, orbSdSeg(p, vec2(0.25, 0.22), vec2(0.75, 0.22)));
    }
    else if(k < 3.5)
    {
        d = min(orbRingDist(p, vec2(0.50, 0.50), 0.30),
            orbSdSeg(p, vec2(0.50, 0.00), vec2(0.50, 1.00)));
    }
    else if(k < 4.5)
    {
        d = orbSdSeg(p, vec2(0.22, 0.00), vec2(0.22, 1.00));
        d = min(d, min(orbSdSeg(p, vec2(0.22, 1.00), vec2(0.80, 0.75)),
                       orbSdSeg(p, vec2(0.80, 0.75), vec2(0.22, 0.50))));
        d = min(d, min(orbSdSeg(p, vec2(0.22, 0.50), vec2(0.80, 0.25)),
                       orbSdSeg(p, vec2(0.80, 0.25), vec2(0.22, 0.00))));
    }
    else if(k < 5.5)
    {
        d = min(min(orbSdSeg(p, vec2(0.50, 1.00), vec2(0.85, 0.65)),
                    orbSdSeg(p, vec2(0.85, 0.65), vec2(0.50, 0.30))),
                min(orbSdSeg(p, vec2(0.50, 0.30), vec2(0.15, 0.65)),
                    orbSdSeg(p, vec2(0.15, 0.65), vec2(0.50, 1.00))));
        d = min(d, orbSdSeg(p, vec2(0.50, 0.30), vec2(0.50, 0.00)));
    }
    else if(k < 6.5)
    {
        d = min(orbSdSeg(p, vec2(0.15, 0.00), vec2(0.85, 0.85)),
                orbSdSeg(p, vec2(0.85, 0.00), vec2(0.15, 0.85)));
        d = min(d, orbSdSeg(p, vec2(0.20, 1.00), vec2(0.80, 1.00)));
    }
    else
    {
        d = min(orbRingDist(p, vec2(0.50, 0.68), 0.27),
            orbSdSeg(p, vec2(0.50, 0.41), vec2(0.50, 0.00)));
        d = min(d, orbSdSeg(p, vec2(0.28, 0.18), vec2(0.72, 0.18)));
    }
    return d;
}

// 球内星壳上的一层星（v15 starLayer 逐字移植；iTime → tFrame）。
float orbStarLayer(vec3 p, float scale, float seed, float tFrame)
{
    float ca = cos(tFrame * 0.03 + seed), sa = sin(tFrame * 0.03 + seed);
    p.xz = mat2(ca, -sa, sa, ca) * p.xz;
    vec3 g = p * scale + seed * 7.3;
    vec3 i = floor(g);
    float h = hash13(i);
    if(h < 0.55)
    {
        return 0.0;
    }
    vec3 o = (vec3(hash13(i + 1.3), hash13(i + 2.7), hash13(i + 4.1)) - 0.5) * 0.5;
    float d = length(fract(g) - 0.5 - o);
    float mag = pow((h - 0.55) / 0.45, 3.0);
    float tw = 0.75 + 0.25 * sin(tFrame * (1.5 + h * 4.0) + h * 50.0);
    return (0.15 + mag) * tw * pow(max(1.0 - d * 4.0, 0.0), 6.0);
}

// 发丝金线：两个噪声场同时过中位面的曲线（v15 wisps 逐字移植）。
vec3 orbWisps(vec3 p, float tDay)
{
    float r = length(p);
    vec3 q = p;
    float c1 = cos(tDay * 0.2 + q.y * 1.2), s1 = sin(tDay * 0.2 + q.y * 1.2);
    q.xz = mat2(c1, -s1, s1, c1) * q.xz;
    float c2 = cos(tDay * 0.07), s2 = sin(tDay * 0.07);
    q.xy = mat2(c2, -s2, s2, c2) * q.xy;
    float a = noise3D(q * 2.3) + 0.5 * noise3D(q * 4.9 + 3.1) - 0.75;
    float b = noise3D(q.zxy * 2.1 + 17.0) + 0.5 * noise3D(q.yzx * 4.3 + 5.0) - 0.75;
    float line = 1.0 / (1.0 + (a * a + b * b) * 700.0);
    float w = smoothstep(0.35, 0.9, r) * smoothstep(1.0, 0.94, r)
        * (0.35 + 0.65 * smoothstep(0.5, -0.7, p.y)) + 0.15;
    return vec3(1.0, 0.68, 0.25) * line * w;
}

// 金色等离子体（v15 plasma 逐字移植；SMOKE=0 ⇒ 透明度恒 0，trans 恒 1）。
// 返回 (自发光, 烟密度)。
vec4 orbPlasma(vec3 p, float pulse, float tDay)
{
    float r = length(p);
    vec3 q = p;
    float c0 = cos(0.6 * q.y + tDay * 0.15), s0 = sin(0.6 * q.y + tDay * 0.15);
    q.xz = mat2(c0, -s0, s0, c0) * q.xz;
    q.y -= tDay * 0.18;
    q += (vec3(noise3D(q * 1.3 + 3.0), noise3D(q * 1.3 + 17.0),
        noise3D(q * 1.3 + 31.0)) - 0.5) * 0.9;

    float f = noise3D(q * 1.6) + 0.5 * noise3D(q * 3.3 + 5.0);
    float ridge = 1.0 - abs(sin(f * 3.14159265 * 3.0));
    float sheet = pow(ridge, 7.0);
    float body = pow(ridge, 2.5);
    float mask = 0.25 + smoothstep(0.35, 0.7, noise3D(q * 0.9 + 40.0));
    float low = smoothstep(1.0, -1.0, p.y);
    float heat = 0.5 + 1.8 * low * low;
    float edge = smoothstep(1.0, 0.9, r);

    vec3 c = mix(vec3(1.0, 0.45, 0.05), vec3(1.0, 0.85, 0.40), sheet);
    vec3 e = c * sheet * mask * heat * edge * END_ORB_PLASMA;
    e += vec3(1.0, 0.40, 0.06) * body * mask * heat * edge *
        END_ORB_PLASMA * 0.12 * min(END_ORB_SMOKE, 1.0);

    vec3 s = p - vec3(0.0, -0.95, 0.0);
    e += vec3(1.0, 0.80, 0.40) * exp(-dot(s, s) * 14.0) * 1.2 * END_ORB_PLASMA;

    return vec4(e * pulse, body * mask * edge * END_ORB_SMOKE);
}

// 箍带姿态（v15 bandSpace 逐字；GLSL v*=m 与 mat2 共轭写法等价：CCW）。
vec3 orbBandSpace(vec3 p, float spin)
{
    float c0 = cos(0.85), s0 = sin(0.85);
    p.xy = mat2(c0, s0, -s0, c0) * p.xy;
    float c1 = cos(0.25), s1 = sin(0.25);
    p.yz = mat2(c1, s1, -s1, c1) * p.yz;
    float c2 = cos(spin), s2 = sin(spin);
    p.xz = mat2(c2, s2, -s2, c2) * p.xz;
    return p;
}

float orbBandWave(float ang)
{
    return 0.13 * sin(2.0 * ang);
}

vec2 orbRuneCell(float ang, float y, out float cid)
{
    float u = (ang / 6.28318531 + 0.5) * END_ORB_RUNES;
    cid = floor(u);
    return vec2((fract(u) - 0.25) / 0.5, (y / END_ORB_BAND_H + 0.6) / 1.2);
}

// 箍带 SDF（v15 sdBand 逐字）：芯带 + 符文/边线刻槽 + 边缘圆唇。
float orbSdBand(vec3 p, float spin)
{
    vec3 q = orbBandSpace(p, spin);
    float r = length(q);
    float ang = atan(q.z, q.x);
    float y = q.y - orbBandWave(ang);
    float core = max(abs(r - END_ORB_BAND_R) - 0.016, abs(y) - END_ORB_BAND_H);
    if(core < 0.02)
    {
        float cid;
        vec2 c = orbRuneCell(ang, y, cid);
        float glyph = max((orbRuneDist(c, cid) - 0.055) * 0.17,
            (END_ORB_BAND_R + 0.004) - r);
        float line = max(abs(abs(y) - 0.128) - 0.004,
            (END_ORB_BAND_R + 0.009) - r);
        core = max(core, -min(glyph, line));
    }
    float lip = length(vec2(r - END_ORB_BAND_R - 0.004,
        abs(y) - END_ORB_BAND_H)) - 0.028;
    return min(core, lip);
}

vec3 orbBandNormal(vec3 p, float spin)
{
    vec2 e = vec2(1.0, -1.0) * 0.0012;
    return normalize(e.xyy * orbSdBand(p + e.xyy, spin) +
        e.yyx * orbSdBand(p + e.yyx, spin) +
        e.yxy * orbSdBand(p + e.yxy, spin) +
        e.xxx * orbSdBand(p + e.xxx, spin));
}

// Cook-Torrance GGX（v15 ggx 逐字）。
vec3 orbGgx(vec3 n, vec3 v, vec3 l, float rough, vec3 F0)
{
    vec3 h = normalize(v + l);
    float nl = max(dot(n, l), 0.0);
    float nv = max(dot(n, v), 1e-3);
    float nh = max(dot(n, h), 0.0);
    float vh = max(dot(v, h), 0.0);
    float a = rough * rough, a2 = a * a;
    float dd = nh * nh * (a2 - 1.0) + 1.0;
    float D = a2 / (3.14159265 * dd * dd);
    float k = (rough + 1.0); k = k * k / 8.0;
    float G = nl / (nl * (1.0 - k) + k) * nv / (nv * (1.0 - k) + k);
    vec3 F = F0 + (1.0 - F0) * pow(1.0 - vh, 5.0);
    return D * G * F / (4.0 * nl * nv + 1e-3) * nl;
}

// PBR 金（v15 pbrGold；唯一的改写：env 立方体贴图换代用品 —— 末地无
// cubemap，用"球自身辉光场 + 朝球心的镜面瓣"近似金的 IBL）。
vec3 orbPbrGold(vec3 p, vec3 n, vec3 v, float rough, vec3 extra)
{
    vec3 F0 = vec3(1.0, 0.766, 0.336);
    vec3 col = vec3(0.0);
    vec3 lo = -normalize(p);
    vec3 orbLight = vec3(1.0, 0.70, 0.30);
    col += min(orbGgx(n, v, lo, max(rough, 0.6), F0), vec3(2.0)) * orbLight * 1.2;
    // ⚠ 必须带各向同性底光：我们看到的总是带的外皮，而球心在这层的**背面**
    //   （dot(n,lo) < 0），只按球心方向打光会把整条金带渲成纯黑 —— 离线自检
    //   cpp/.tmp/orb/preview.js 抓到的正是这个。0.10 那一项就是球自身辉光场。
    float ndl = max(dot(n, lo), 0.0);
    col += F0 * orbLight * (ndl * 0.25 + 0.10);
    float fres = pow(clamp(1.0 - dot(n, v), 0.0, 1.0), 5.0);
    vec3 reflDir = reflect(-v, n);
    float towardOrb = pow(max(dot(reflDir, lo), 0.0), 3.0);
    vec3 envSurrogate = vec3(0.02) + END_ORB_GLOW_COLOR * (0.30 + 1.7 * towardOrb);
    col += (F0 + (1.0 - F0) * fres) * envSurrogate;
    return col + F0 * extra;
}

// 箍带着色（v15 shadeBand 逐字；iTime → tFrame）。
vec3 orbShadeBand(vec3 p, vec3 n, vec3 rd, float spin, float tFrame)
{
    vec3 v = -rd;
    vec3 q = orbBandSpace(p, spin);
    float r = length(q);
    float ang = atan(q.z, q.x);
    float y = q.y - orbBandWave(ang);
    float cid;
    vec2 c = orbRuneCell(ang, y, cid);
    float runeD = orbRuneDist(c, cid);
    vec3 runeCol = vec3(1.0, 0.60, 0.16);
    float flick = 0.85 + 0.15 * sin(tFrame * 2.0 + cid * 1.9);
    float outer = step(END_ORB_BAND_R, r);
    float spill = exp(-max(runeD - 0.055, 0.0) * 9.0) * outer *
        step(abs(y), END_ORB_BAND_H * 0.8);
    float rough = 0.26 + 0.08 * noise3D(q * 40.0);
    vec3 col = orbPbrGold(p, n, v, rough, runeCol * spill * flick * 1.5);
    float lit = smoothstep(0.06, 0.035, runeD) *
        step(r, END_ORB_BAND_R + 0.0075) * outer;
    return mix(col, (runeCol + vec3(1.0, 0.9, 0.6) * 0.3) *
        END_ORB_GLYPH_GLOW * flick, lit);
}
#endif // END_ORB_ENABLE

// 星空日周自转 / 星图采样已抽到 star_map_common.glsl（与 sky_atmosphere.comp
// 的天空 LUT 共用同一份实现，见该文件头部说明）。

float starFieldLayer(vec3 dir, float cellScale, float densityThreshold, float sizeBase, float sizeRange)
{
    // ⚠ 这条程序化星场只在 STAR_MAP_ENABLED=false 时启用（默认 true ⇒ 死代码），
    //   所以固定 rate 1.0，不跟随末地的 END_SKY_SPIN_RATE。
    dir = starSphereSampleDirection(dir);

    vec3 p = dir * cellScale;
    vec3 cell = floor(p);
    vec3 f = fract(p) - 0.5;

    float h = hash13(cell);
    if(h < densityThreshold)
    {
        return 0.0;
    }

    vec3 starPosition = vec3(
        hash13(cell + vec3(19.19, 13.13, 7.77)),
        hash13(cell + vec3(31.27, 27.27, 23.23)),
        hash13(cell + vec3(3.5, 5.5, 9.9))
    ) - 0.5;

    float distanceToStar = length(f - starPosition);
    float size = sizeBase + sizeRange * fract(h * 91.7);
    float brightness = smoothstep(size, size * 0.3, distanceToStar);
    brightness *= brightness;

    // 轻微闪烁，相位与单元哈希绑定，保证帧间稳定
    float twinkle = 0.75 + 0.25 * sin(float(cam.frameCount) * 0.03 + h * 41.0);
    return brightness * twinkle;
}

float evaluateStarField(vec3 dir)
{
    // 亮星层：稀疏、较大；暗星层：密集、较小
    float bright = starFieldLayer(dir, 90.0, 0.97, 0.040, 0.030);
    float dim = starFieldLayer(dir, 45.0, 0.88, 0.016, 0.020);
    // 星空强度滑杆由调用方统一施加，两条星场分支才等价。
    return bright * 1.4 + dim * 0.35;
}

// 星图解码（STAR_MAP_* 常量与 evaluateStarMap*）同样在 star_map_common.glsl。

// 分析式太阳透射染色（物理天空关闭时的兜底）：
// 空气质量的 Rayleigh 逐通道消光，日落时红化。
vec3 analyticSunTint(float elevationSin)
{
    float airmass = 1.0 / max(elevationSin, 0.03);
    return exp(-vec3(0.020, 0.065, 0.185) * airmass);
}

// Visible solar disk. DYNAMIC Sun_Disk uses a radial power (SunSoftness=3
// in the BP defaults). Keep a photosphere under that gradient so the
// angular diameter UI still describes the limb. The cloud composite
// already attenuates direct sunlight, including its ballistic component.
float solarCubic(float x)
{
    float t = max(1.0-x,0.0);
    return t*t*t;
}

vec3 evaluateSolarDisk(vec3 ray, vec3 sun, float rCamKm, float pixel,
                       float mieRatio, bool cameraRay)
{
    float radius = radians(0.5*clamp(cam.skyParams0.z,0.10,2.0));
    float horizon = skyHilHorizonMu(rCamKm);
    float low = 1.0-smoothstep(0.0,0.22,sun.y);
    float verticalScale = 1.0-0.14*low;
    // Chord distance retains precision at the 0.10 degree minimum.
    vec3 delta = ray-sun;
    float d2 = dot(delta,delta);
    float vertical = delta.y/verticalScale;
    float r = sqrt(max(0.0,d2 + vertical*vertical - delta.y*delta.y))/radius;
    float footprint = cameraRay ? pixel : 0.0;
    float edge = clamp(0.55*footprint/radius,0.095,1.0);
    float coverage = 1.0-smoothstep(1.0-edge,1.0+edge,r);
    float mu = sqrt(max(0.0,1.0-r*r));
    float q = 1.0-mu;
    vec3 limb = vec3(1.0)-q*(vec3(0.35,0.40,0.50)+q*vec3(0.48,0.50,0.53));
    vec3 profile = mix(max(limb,vec3(0.0)),vec3(solarCubic(r)),0.38);
    vec3 radiance = coverage*profile;

    // DYNAMIC Sun_Centered_Gradient flattens near the horizon. Only fill
    // the narrow gap between limb and atmospheric Mie scattering.
    // Keep additional glare out of GI, water and glass reflection rays.
    if(cameraRay)
    {
        float shine = solarCubic(r/3.0);
        float stretch = 1.0 + 2.0*(1.0-clamp(sun.y,0.0,1.0));
        float wide2 = d2 + (stretch*stretch-1.0)*delta.y*delta.y;
        float wide = solarCubic(wide2/(0.075*0.075));
        float above = smoothstep(horizon-radius,horizon+radius,sun.y);
        float weight = (1.0-0.75*mieRatio)*above;
        radiance += vec3(1.0,0.965,0.90)*weight*(0.045*shine+0.0035*wide);
    }

    // Sample the optical path of each visible part of the disk. The
    // planet clips the lower edge first, even when the center has set.
    float aa = max(0.55*footprint,0.015*radius);
    float visible = smoothstep(horizon-aa,horizon+aa,ray.y);
    vec3 trans = skyHilTransmittanceToTop(skyTransmittanceTex,rCamKm,max(horizon,ray.y));
    vec3 tint = vec3(1.0,0.98,0.94);
    if(cam.skyModelParams.x > 0.5)
        tint *= mix(vec3(1.18,0.62,0.30),vec3(1.04,0.96,0.84),smoothstep(0.0,0.25,ray.y));
    return radiance*tint*trans*visible;
}

// ---------------------------------------------------------------- moon ----
// NASA SVS CGI Moon Kit, baked into starMap alpha by tools/BakeLunarAtlas.java.
// 2026-11-16：白天月亮（上弦/下弦常有）的对比度压缩。真实白天月面亮度相对
// 天空只高一点点，直接按 MOON_DISK_LUMINANCE 画会硬成一块贴纸。
// 1.0 = 不压（回到"只有夜里才看得见月亮"的观感）。
// 这个宏只是**编译期默认值**；实际值由 UI 车道 cam.moonParams.y 下发。
#ifndef MOON_DAYLIGHT_DIM
#define MOON_DAYLIGHT_DIM 0.85
#endif

// 2026-11-16 白天月亮亮度的 UI 车道。z 是有效性标记：旧 DLL 不写这块（全 0）
// ⇒ 回落到编译期默认值，避免"只换 shader 不换 DLL"时白天月亮整片消失。
// ⚠ 必须在文件作用域定义（main() 内只能放 #define，不能放函数）。
float moonDaylightDimUi()
{
    return cam.moonParams.z > 0.5
        ? clamp(cam.moonParams.y, 0.0, 1.0)
        : MOON_DAYLIGHT_DIM;
}

vec2 lunarTile(vec2 uv, float level)
{
    float n = 512.0 * exp2(-level);
    vec2 p = vec2(0.0, 1024.0 - 2.0*n) + clamp(uv*n, vec2(0.5), vec2(n-0.5));
    vec2 scale = 1.0 / vec2(4096.0, 2048.0);
    return vec2(textureLod(starMap, p*scale, 0.0).a,
                textureLod(starMap, (p+vec2(512,0))*scale, 0.0).a);
}

// Orbit pole fixes lunar north, including at moonrise and moonset.
// Local +Z points OUT of the visible hemisphere, back toward the camera.
vec3 evaluateMoonSurface(vec3 ray, vec3 moon, vec3 sun, float radius, float pixel)
{
    vec3 north = vec3(0, SOLAR_LATITUDE_35_SIN, -SOLAR_LATITUDE_35_COS);
    vec3 east = cross(moon, north);
    vec2 xy = vec2(dot(ray,east),dot(ray,north))/radius;
    float r = length(xy);
    float aa = clamp(0.60*pixel/radius, 0.001, 0.25);
    float coverage = 1.0-smoothstep(1.0-aa,1.0+aa,r);
    if(coverage <= 0.0) return vec3(0);
    xy /= max(r,1.0);
    float z = sqrt(max(0.0,1.0-dot(xy,xy)));
    vec2 uv = 0.5 + xy*vec2(0.5,-0.5);
    float lod = clamp(log2(192.0*pixel/radius),0.0,5.0);
    vec2 terrain = mix(lunarTile(uv,floor(lod)),lunarTile(uv,ceil(lod)),fract(lod));
    float albedo = pow(terrain.x,2.2)*1.65;
    float slope = (terrain.y*255.0-128.0)/508.0;
    vec2 light = vec2(dot(sun,east),-dot(sun,moon));
    float mu = dot(vec2(xy.x,z),light);
    float relief = dot(vec2(z,-xy.x),light)/max(length(vec2(xy.x,z)),0.1);
    float incidence = mu + slope*relief*(1.0-abs(light.y));
    // Lommel-Seeliger with a small diffuse term. Fade the lunar night side
    // into twilight through earthshine, independent of the terrain light floor.
    float lit = max(incidence,0.0);
    float scatter = mix(2.0*lit/max(lit+z,0.001),lit,0.18);
    scatter *= smoothstep(-aa,aa,incidence) * (0.60+0.40*max(light.y,0.0));
    float earth = 0.014*(1.0-light.y)*0.5*(1.0-smoothstep(-0.15,0.02,sun.y));
    return coverage*albedo*(vec3(scatter)+earth*vec3(0.64,0.78,1.0));

}

// =============================================================================
// 2026-11-16 22° 冰晕 / 幻日 / 月晕 / 月华
//
// 真实成因：高空卷层云的六角冰晶把阳光折射 22°（月晕同理折射月光），
// 形成 22° 的色散环；太阳两侧同仰角、方位差 ±22° 处是幻日。
// 这是雪原/高原最有辨识度的天空现象，也最容易做成"UI 描边"——
// 关键在于：环必须足够宽（真实 0.7~1.2°，这里 0.75°）、必须有色散
//（红内蓝外）、必须有强门控（只在特定高度与天气出现）。
//
// 门控（用户指定"固定高度触发"）：
//   玩家 y > ICE_HALO_MIN_ALTITUDE。取 180 格 —— 主世界海平面 63，
//   这是"雪线/高原"的高度，平原、海边、洞穴永不触发。
//   再叠太阳高度 0°..32°（更高时冰晶折射角关系变了，环会淡到看不见）
//   与降雨抑制（云厚时没有卷层云）。
//
// ⚠ 只在 miss 里画：天空 LUT（sky_atmosphere.comp）分辨率不够，
//   水面/玻璃的反射天空里不会有晕 —— 晕本来就是稀有现象，可接受。
// =============================================================================
#ifndef ICE_HALO_STRENGTH
// 2026-11-30 用户："照着太阳的一圈巨型轮廓还留着，看着很糊" ⇒ 默认**关闭**。
// 那个环就是这里的 22° 冰晕：环峰值 + 环内压暗（ICE_HALO_INSIDE_DIM）会
// 在太阳周围形成"一圈大边界 + 里面一片发糊"，在调小日冕之后特别显眼。
// 代码全部保留，只是强度默认 0（编译期常量 ⇒ 整段被消除，零成本）。
// 想恢复：-DICE_HALO_STRENGTH=0.65（或改回这个数），幻日不受影响。
#define ICE_HALO_STRENGTH 0.0
#endif
#ifndef ICE_HALO_INSIDE_DIM
// 环内压暗幅度。日晕同样满足"环内比环外暗"，但白天天空本身很亮，
// 压过头会显得脏，所以幅度比月晕（0.22）小。
#define ICE_HALO_INSIDE_DIM 0.16
#endif
#ifndef ICE_SUN_DOG_STRENGTH
#define ICE_SUN_DOG_STRENGTH 0.70
#endif
// 2026-11-27 用户：「去掉月亮旁边两个环」——22° 月晕（含环内压暗）与 3°~6° 月华
// 整段默认关闭（编译期常量 0 ⇒ 整块被消除，零成本）。日晕/幻日不受影响。
// 下面三个强度常量保留，仅在 A/B 时 -DMOON_HALO_ENABLE=1 才会用到。
#ifndef MOON_HALO_ENABLE
#define MOON_HALO_ENABLE 0
#endif
#ifndef MOON_HALO_STRENGTH
// 2026-11-17：0.30 -> 0.12。真实月晕的环亮度只有天空背景的 1.5~2 倍，
// 不是"一圈亮带"；配合下面的环内压暗与部分弧淡出，这个量级才像自然现象。
#define MOON_HALO_STRENGTH 0.12
#endif
#ifndef MOON_CORONA_STRENGTH
#define MOON_CORONA_STRENGTH 0.22
#endif
#ifndef MOON_HALO_INSIDE_DIM
// 环内压暗幅度（香港天文台："环内的亮度比环外的弱"）。0 = 关掉这一半。
#define MOON_HALO_INSIDE_DIM 0.22
#endif
#ifndef ICE_HALO_MIN_ALTITUDE
#define ICE_HALO_MIN_ALTITUDE 180.0
#endif

// =============================================================================
// 2026-11-17 22° 晕的剖面（**日晕 / 月晕共用**，观测口径）
//
//   · 光强峰值 22.5°，分布从 20° 延伸到 28°；
//   · 内缘窄（红边相对锐利）、外缘弥散 —— 不是一条等宽的线；
//   · 红 21.54° / 绿 21.84° / 蓝 22.37°，色散仅 0.83°；
//   · **环内的亮度比环外的弱**（冰晶把 22° 以内的光折到环上）。
//
// 旧实现是 1.25° 宽的对称高斯 + 沿环亮度均匀 ⇒ 无论怎么调强度都像描边。
// =============================================================================
vec3 haloRingProfile(float angle, vec3 radiusOffset)
{
    const float peak = 0.39270;         // 22.5°
    vec3 delta = vec3(angle) - (peak + radiusOffset);
    // 非对称：内侧 0.95°、外侧 2.2°（step(delta,0) 在 delta<=0 时取 1）
    vec3 sigma = mix(vec3(0.0384), vec3(0.0166), step(delta, vec3(0.0)));
    vec3 x = delta / sigma;
    return exp(-x * x);
}

// 沿环不均匀：卷层云不匀 ⇒ 常常只有部分弧可见。
// 三条不同频率的正弦在视线方向叠加（低频、平滑、无需纹理），用与云同一个
// 时间轴以 0.02 倍速缓慢漂移，避免逐帧闪烁。
float haloPatchiness(vec3 rayDir, float drift)
{
    const float noise =
        sin(rayDir.x * 5.1 + rayDir.z * 3.7 + 1.3 + drift) * 0.40 +
        sin(rayDir.y * 4.3 - rayDir.x * 2.9 + 2.1 + drift * 0.7) * 0.35 +
        sin(rayDir.z * 6.7 + rayDir.y * 3.1 + 0.7 + drift * 1.3) * 0.25;
    return 0.25 + 0.75 * smoothstep(-0.70, 0.30, noise);
}

// =============================================================================
// 2026-11-30：彩虹从天空 LUT 搬到**逐像素**（用户："很糊，一圈巨型的轮廓还在"）。
//
// 根因是可算的：主虹是 42° 半径、**σ=0.57°（0.010 rad）**的窄带，而
// skyScatteringTex 是 256×128 的地平线密集 equirect —— 天顶附近 1 texel ≈ 2.3°，
// 水平 1.4°。实测（_run_tmp\_bow_lut_test.py）上半球 16384 个 texel 里只有
// 110 个（0.67%）落在环峰上，双线性插值出来的就是"一串点亮/没点亮的 texel
// 连成的环" ⇒ 远看是一圈又糊又带棱的巨型轮廓，近看没有色散。
// 窄带（<1 texel）本来就不该进 LUT —— 同一文件里 22° 冰晕的注释早就写明
// "只在 miss 里画：天空 LUT 分辨率不够"，彩虹漏了这一条。
//
// Only a sunlit shower supports a bow. Use physical rain, independent of
// the artistic sky dimmer, and reject overcast skies via dome transmittance.
#ifndef SKY_RAINBOW_IN_MISS
#define SKY_RAINBOW_IN_MISS 1
#endif
#ifndef SKY_RAINBOW_STRENGTH
#define SKY_RAINBOW_STRENGTH 0.15
#endif

vec3 skyRainbowRadiance(vec3 rayDir, vec3 sunDirArg, float sunElevationArg)
{
#if SKY_RAINBOW_IN_MISS
    float rain = cam.weatherParams.x;
    if(rain <= 0.06 || rain >= 0.46 || cam.weatherParams.y > 0.01 ||
       rayDir.y <= 0.0 || sunElevationArg <= 0.06 || sunElevationArg >= 0.65 ||
       abs(cam.weatherParams.z - 1.0) >= 0.25 || cam.skyParams0.x <= 0.0)
        return vec3(0.0);

    float antiCos = dot(rayDir, -sunDirArg);
    if(antiCos < 0.55 || antiCos > 0.80) return vec3(0.0);
    float sunThrough = cam.cloudParams1.w >= 0.5
        ? textureLod(cloudReflDome, rmissDirToOctUv(sunDirArg), 0.0).a : 1.0;
    if(!(sunThrough > 0.72)) return vec3(0.0);
    float rainSky = smoothstep(0.06, 0.20, rain) * (1.0 - smoothstep(0.22, 0.46, rain)) *
        smoothstep(0.72, 0.96, sunThrough) * (1.0 - smoothstep(0.0, 0.01, cam.weatherParams.y));
    float antiSunAngle = acos(antiCos);

    const vec3 primaryCenter = vec3(0.740, 0.723, 0.707);   // 42.4 / 41.4 / 40.5°
    const vec3 secondaryCenter = vec3(0.888, 0.902, 0.916); // 50.9 / 51.7 / 52.5°

    const vec3 primaryBand = exp(-pow(
        abs(antiSunAngle - primaryCenter) / vec3(0.010), vec3(2.0)));
    const vec3 secondaryBand = exp(-pow(
        abs(antiSunAngle - secondaryCenter) / vec3(0.014), vec3(2.0)));

    const float alexanderDip =
        1.0 - 0.55 * exp(-pow(abs(antiSunAngle - 0.815) / 0.022, 2.0));
    const float lowSunVisibility =
        smoothstep(0.06, 0.16, sunElevationArg) * (1.0 - smoothstep(0.36, 0.65, sunElevationArg));

    const vec3 bow =
        (primaryBand + secondaryBand * 0.28) * alexanderDip *
        lowSunVisibility * rainSky;

    return bow * SKY_RAINBOW_STRENGTH * 0.095;
#else
    return vec3(0.0);
#endif
}

// 环内压暗权重：从 2.6° 起逐步加深、到环的位置（21.5°）归零。
float haloInsideDim(float angle)
{
    return smoothstep(0.045, 0.30, angle) *
        (1.0 - smoothstep(0.30, 0.375, angle));
}

float iceSunDog(vec3 rayDir, vec3 lightDir)
{
    // 幻日：与太阳**同仰角**、水平方位差 ±22° 的两个亮斑（外侧偏红）。
    // 用水平投影算方位差；rayDir 接近天顶时退化，用 1e-5 兜底
    //（太阳 < 32° 时视线也不会真的到天顶）。
    vec3 lightAz = normalize(vec3(lightDir.x, 1.0e-5, lightDir.z));
    vec3 rayAz = normalize(vec3(rayDir.x, 1.0e-5, rayDir.z));
    float azAngle = acos(clamp(dot(rayAz, lightAz), 0.0, 1.0));

    // 2026-11-17 自查（几何）：幻日位于**角距离 22°** 且与太阳同仰角处，
    // 所以它的**水平方位差**是太阳高度的函数，不是常数：
    //   cos(22°) = cos²(el) + sin²(el)·cos(Δaz)
    //   ⇒ Δaz = acos((cos22° - sin²el) / cos²el)
    // 太阳 0° 时 22.0°、10° 时 22.3°、30° 时 25.4°。原来写死 22° 在太阳
    // 30° 附近会偏近 3.4°（约两个幻日宽度），位置就飘了。
    const float sinEl = clamp(lightDir.y, -1.0, 1.0);
    const float cos2El = max(1.0 - sinEl * sinEl, 1.0e-4);
    const float dogAzimuth = acos(clamp(
        (0.92718385 - sinEl * sinEl) / cos2El, -1.0, 1.0));

    // 2026-11-17 自查（尺寸）：方位 σ 1.2°（FWHM 2.8°）比真实幻日（约 1~2° 宽）
    // 胖了一倍多，观感像两个光球。收到 σ 0.62°（FWHM 1.45°），
    // 竖向保持拉长（真实幻日在仰角方向就是扁长的柱状亮斑）。
    float dAz = (azAngle - dogAzimuth) / 0.0108;           // ±0.62° 宽
    float dEl = (rayDir.y - lightDir.y) / 0.0300;          // ±1.7° 高
    return exp(-dAz * dAz) * exp(-dEl * dEl);
}


void main() {
    payload.hitDistance = -1.0;
    payload.normal = vec3(0.0);

#if RMISS_VISIBILITY_EARLYOUT
    // 2026-11-22 非时域性能优化 #1：可见性/距离探针（GLASS_VISIBILITY=5 /
    // VISIBILITY_ONLY=3 / DISTANCE_ONLY=2）不消费天空/云辐亮度。原路径在
    // 1888 行因 purpose != PRIMARY_SKY 跑满 24 步 Tyndall 3D 云行军 +
    // 完整大气/日月/冰晕，然后在 1902 行将 finalColor 丢弃。
    // 早退保留 hitDistance=-1、normal=0 与 rahit 累积的 albedoPacked（玻璃透射色），
    // 其余尾部字段清零与原尾部逐位一致。回退：-DRMISS_VISIBILITY_EARLYOUT=0。
    {
        const uint missPurpose = payload.state & 0x7u;
        if(missPurpose == 5u || missPurpose == 3u || missPurpose == 2u)
        {
            payload.roughness = 1.0;
            payload.f0Metal = 0.0;
#ifndef ORION_RMISS_SLIM
            payload.emission = vec3(0.0);
#endif
            payload.parallaxRayTravel = 0.0;
            payload.pomSelfShadow = 1.0;
            return;
        }
    }
#endif

    vec3 rayDir = gl_WorldRayDirectionEXT;

    // 2026-10-05 末地天空：本文件所有新分支都包在这个门里，主世界/下界逐字节不变。
    const bool isEnd = abs(cam.weatherParams.z - 3.0) < 0.25;

    // 2026-11-16：太阳与月亮**各自独立**，不再互相取反。
    // 旧实现把 sunDir 在夜间翻成月亮方向 ⇒ 日月互斥、永远满月、白天看不到月亮。
    // 现实里月亮按**月相**沿日轨移动：新月与太阳同向、满月在对日点、上下弦差 90°，
    // 所以"太阳还在、月亮也在"是常态。两者现在各用各的方向，盘面各自按几何判定。
    float sunElevation = getTimeDrivenSunElevation();
    vec3 sunDir = getTimeDrivenSunDirection();
    // realSunDir 保留（末地地球的晨昏线与遮挡要它）；sunDir 不再被改写，
    // 两者现在是同一个值，留着别名只是为了让下游语义清晰。
    vec3 realSunDir = sunDir;
    vec3 moonDir = getTimeDrivenMoonDirection();
    float moonElevation = moonDir.y;

#if END_ORB_ENABLE
    // 2026-10-07 地球退役：末地天体只剩光源球，遮挡/相位/地球盘全部下线。
#else
    // 地球方向（现在**会动**：2 圈/周期，沿黄道；见 END_SKY_SPIN_RATE）。
    // 遮挡因子、地球盘取景、地球相位三处必须用同一个值，所以在这里算一次。
    vec3 earthDir = endEarthDirection();
#endif

    SkyAtmoParams atmo = skyAtmoFromUbo(cam.atmoParams0, cam.atmoParams1, cam.atmoParams2);
    float rCamKm = SKY_HIL_BOTTOM_KM + max(cam.playerPositionAndWater.y, 0.0) * 0.001 + 0.001;

    vec3 moonT = skyHilTransmittanceToSun(skyTransmittanceTex, rCamKm, moonDir.y);

    vec3 moonDiskColor = vec3(0.97, 0.95, 0.92) * moonT;
    if(cam.skyModelParams.x > 0.5 && !isEnd)
    {
        vec3 dynamicMoonDiskTint = mix(vec3(1.18, 0.84, 0.52), vec3(0.96, 0.98, 1.04), smoothstep(0.0, 0.24, moonDir.y));
        moonDiskColor *= dynamicMoonDiskTint;
    }
    float diskScale = max(cam.skyParams0.x, 0.0) * atmo.sunIrradianceTOA * 8.5;
    float moonDiskScale = max(cam.skyParams0.x, 0.0) * 0.28;

    vec4 scattering = textureLod(skyScatteringTex,
        skyLutDirectionToUv(rayDir), 0.0);
    vec3 skyColor = max(scattering.rgb, vec3(0.0));
    float skyAureoleRatio = clamp(scattering.a, 0.0, 1.0);

    // 2026-10-05 末地：黑寂太空 + 星空背景。末地没有大气，所以这里直接覆盖掉
    // 大气散射 / legacy 蓝渐变，不叠任何雾/云/体积光。
    // 2026-10-18：背景改为 Star Nest；构成仍抽在 end_sky_common.glsl ——
    // sky_atmosphere.comp 的天空 LUT 与球体环境反射要用**同一份**代码，否则
    // "进 LUT / 进反射的星空"会与眼睛看到的错位。
    if(isEnd)
    {
        // 2026-10-18 星空重做：Star Nest 体积分形星空（end_sky_common.glsl）。
        // 原图集银河 + 程序化银河已退役。时间用 frameCount*0.03（≈秒级@60fps），
        // 与天空 LUT / 球体环境反射传同一个值，三处观感一致。
        skyColor = endSkyRadiance(rayDir, float(cam.frameCount) * 0.03);
    }

    // 2026-10-06 极光（雪地 / 云杉群系）：纯天空层叠加。夜间 / 雨雪 / 维度的门控
    // 与帘幕画法都在 aurora_common.glsl 里，这里只加一项辐射。非寒冷群系强度为 0
    // ⇒ 加 vec3(0) 在主世界之外逐位不变。
    skyColor += 0.35 * evaluateAurora(rayDir, sunElevation);

    // 夜间星空：太阳沉入地平线后渐显，随恒星时旋转
    float nightFactor = smoothstep(0.08, -0.15, sunElevation);
    // 拂晓时天已经在亮，星必须比夜里淡；否则紫玫瑰色天幕上还压着一片亮星。
    nightFactor *= mix(1.0, PREDAWN_STAR_FADE, twilightPredawnWeight(sunElevation));
    // 2026-09-30 P1 雨天：星随雨隐没（穹顶散射已在 sky_atmosphere 压暗，
    // 这里补非穹顶成分）。雨天能量 0.05 ≈ 原版"雨中看不见星"。
    float rainCelestial = mix(1.0, 0.05, clamp(cam.weatherParams.x, 0.0, 1.0));
    float dynamicTwilightStar = (cam.skyModelParams.x > 0.5 && !isEnd)
        ? smoothstep(0.05, -0.055, sunDir.y) * smoothstep(0.06, 0.36, rayDir.y) * 0.55
        : 0.0;
    float effStarFactor = max(nightFactor, dynamicTwilightStar);
    if(effStarFactor > 0.001 && cam.skyParams0.w > 0.001)
    {
        float horizonFade = smoothstep(-0.05, 0.18, rayDir.y);
        vec3 stars;
        if(STAR_MAP_ENABLED)
        {
            // 末地的星空与银河同一个 2× 速率；非末地传 1.0（常量折叠后与旧代码一致）。
            stars = evaluateStarMapRate(rayDir, isEnd ? END_SKY_SPIN_RATE : 1.0);
        }
        else
        {
            float density = evaluateStarField(rayDir);
            vec3 starColor = mix(vec3(0.55, 0.65, 0.95), vec3(1.0, 0.92, 0.78),
                hash13(floor(rayDir * 90.0)) * 0.6);
            stars = starColor * density * 1.5;
        }
        // 末地的银河子图里本来就含星点，程序化星场只作为很淡的叠加
        // （END_STAR_STRENGTH；非末地乘 1.0，逐位不变）。
        float visibleStars = isEnd ? 1.0 : 1.0-smoothstep(0.99980,0.99985,dot(rayDir,moonDir));
        skyColor += visibleStars * stars * effStarFactor * horizonFade * cam.skyParams0.w * 0.35 *
            rainCelestial * (isEnd ? END_STAR_STRENGTH : 1.0);
    }

    // Keep the moon readable without magnifying it with the solar diameter UI.
    const float moonRadius = 0.01876048; // sin(2.15 degrees / 2)
    float skyPixel = 2.0*abs(cam.projInverse[1][1])/max(float(gl_LaunchSizeEXT.y),1.0);

    // 非末地恒 1.0（乘 1.0 在 IEEE 下逐位精确），主世界/下界不受影响。
    float endIlluminanceScale = isEnd
        ? pow(clamp(cam.skyParams0.z, 0.0, 90.0) / END_SUN_DIAMETER_DEGREES, 2.0)
        : 1.0;
#if END_ORB_ENABLE
    // 2026-10-07 地球退役 ⇒ 无月食；遮挡因子恒 1（非末地本来恒 1.0）。
    float endEclipse = 1.0;
#else
    // 月食遮挡：地球完全挡住太阳时可见盘整体消失。非末地恒 1.0。
    float endEclipse = endEarthEclipseFactor(realSunDir, earthDir);
#endif
    float moonAboveHorizon = step(0.0, moonElevation);
    float moonDaylightDim = mix(1.0, moonDaylightDimUi(),
        smoothstep(-0.03, 0.10, sunDir.y));

    // Outer support <= 0.075 radians. Do no solar LUT work outside it.
    vec3 sunDisk = vec3(0.0);
    if(!isEnd && dot(rayDir,sunDir) > 0.997 && diskScale > 0.0)
    {
        bool cameraSun = (payload.state & 0x7u) == RT_PURPOSE_PRIMARY_SKY &&
                         (payload.state & RT_STATE_NO_SUN_GLOW_BIT) == 0u;
        sunDisk = diskScale * evaluateSolarDisk(rayDir,sunDir,rCamKm,skyPixel,
                                               skyAureoleRatio,cameraSun);
    }

    vec3 moonDisk = vec3(0);
    // The projected disk alone would also match the antipodal direction.
    if(!isEnd && moonAboveHorizon > 0.5 && dot(rayDir,moonDir) > 0.9996)
        moonDisk = moonDiskColor * evaluateMoonSurface(rayDir,moonDir,sunDir,moonRadius,skyPixel)
                 * moonDiskScale * moonDaylightDim;

    sunDisk *= rainCelestial;
    moonDisk *= rainCelestial;
    // 月食：可见盘整体消失（全食时 sunDot 的 softstep 值再乘 0 —— 抗锯齿边缘
    // 也一起收掉，不会留下"细线太阳"）。
    sunDisk *= endEclipse;
#if GI_SKIP_SUN_DISK || WATER_SKY_SUN_OCCLUSION
    // MIS-A：GI 射线不计日盘（置位者见 rt_test.rgen 的 GI 回路 trace 点）。
    // 2026-10-22：阴影水面的反射射线也置这一位（同一次水面太阳透射）。
    // 放在日盘全部调制之后、合成之前：只影响这一段，日冕瓣由 bit 15 单独处理。
    // 2026-11-16：月盘一并压制 —— GI 的夜间 NEE 就是对月亮方向的 delta 采样，
    // 留着月盘会把同一份光重复计一次。
    if((payload.state & RT_STATE_NO_SUN_DISK_BIT) != 0u)
    {
        sunDisk = vec3(0.0);
        moonDisk = vec3(0.0);
    }
#endif
    // 2026-12-01: Solar aureole is now computed purely by Cornette-Shanks Mie scattering in SkyView LUT.
    vec3 sunGlow = vec3(0.0);
    // A soft silver rim and broad blue aureole, composited behind clouds.
    // Keep the texture and the dark side of a crescent free of additive glow.
    float moonCos = dot(rayDir, moonDir);
    if(!isEnd && moonElevation > 0.0 && moonCos > 0.80 && sunElevation < 0.02 &&
       (payload.state & RT_STATE_NO_SUN_GLOW_BIT) == 0u)
    {
        float phase = clamp(0.5 - 0.5 * dot(sunDir, moonDir), 0.0, 1.0);
        float night = 1.0 - smoothstep(-0.16, 0.02, sunElevation);
        float visibility = night * smoothstep(0.0, 0.09, moonElevation) *
            phase * rainCelestial * moonDaylightDim * clamp(moonDiskScale / 0.28, 0.0, 1.5);
        float d2 = max(2.0 * (1.0 - moonCos), 0.0);
        float rim = smoothstep(moonRadius * moonRadius * 0.94, moonRadius * moonRadius * 1.18, d2);
        float inner = 0.052 * exp2(-d2 * 760.0) + 0.020 * exp2(-d2 * 107.0);
        float outer = 0.006 * exp2(-d2 * 21.0);
        vec3 tint = mix(vec3(1.06, 0.90, 0.75), vec3(0.78, 0.90, 1.12),
            smoothstep(0.02, 0.32, moonElevation));
        sunGlow += moonDiskColor * visibility * rim *
            (inner * tint + outer * vec3(0.56, 0.76, 1.08));
    }
#if WATER_SKY_SUN_OCCLUSION
    if((payload.state & RT_STATE_NO_SUN_GLOW_BIT) != 0u)
    {
        if(!isEnd)
        {
            skyColor *= 1.0 - skyAureoleRatio;
        }
    }
#endif

    vec3 finalColor = skyColor + sunDisk + moonDisk + sunGlow;
    // 2026-11-30：彩虹（逐像素窄带，见 skyRainbowRadiance 的注释）。
    if(!isEnd)
    {
        finalColor += skyRainbowRadiance(rayDir, sunDir, sunElevation);
    }

    // =====================================================
    // 2026-11-16 冰晕 / 幻日 / 月晕 / 月华（常量与成因见本文件上方）
    // =====================================================
    if(!isEnd)
    {
        const float haloPlayerAltitude = max(cam.playerPositionAndWater.y, 0.0);
        const float haloAltitudeGate = smoothstep(ICE_HALO_MIN_ALTITUDE,
            ICE_HALO_MIN_ALTITUDE + 50.0, haloPlayerAltitude);
        if(haloAltitudeGate > 0.0)
        {
            const float haloRainGate = 1.0 - smoothstep(0.05, 0.30,
                clamp(cam.weatherParams.x, 0.0, 1.0));
            const float haloSunGate = smoothstep(0.0, 0.05, sunElevation) *
                (1.0 - smoothstep(0.32, 0.55, sunElevation));
            const float iceGate = haloAltitudeGate * haloRainGate * haloSunGate;
            if(iceGate > 0.0)
            {
                const float sunAngle = acos(clamp(dot(rayDir, sunDir), -1.0, 1.0));

                // 2026-11-30：STRENGTH=0 时整段（环 + 环内压暗）被消除。
                // 环内压暗必须一起关 —— 只把环的加性项清零、留着压暗，太阳周围
                // 仍会是一片被抽走亮度的圆盘 + 一圈可见边界，就是用户说的"很糊"。
                if(ICE_HALO_STRENGTH > 0.0)
                {
                    // 22° 环：真实色散（相对峰值 22.5° 的逐通道偏移）。
                    // 太阳强 ⇒ 色比月晕明显得多，这就是日晕留彩色、月晕纯白的原因。
                    const vec3 sunHalo = haloRingProfile(sunAngle,
                        vec3(-0.0167, -0.0115, -0.0023));
                    const float sunPatch = haloPatchiness(rayDir,
                        max(uintBitsToFloat(cam.padding), 0.0) * 0.02);

                    finalColor += sunHalo * sunPatch * vec3(1.00, 0.955, 0.92) *
                        (ICE_HALO_STRENGTH * iceGate);
                    // 环内压暗：让环"从天空里长出来"，而不是贴上去的描边。
                    finalColor *= 1.0 - ICE_HALO_INSIDE_DIM *
                        haloInsideDim(sunAngle) * iceGate;
                }

                // 幻日：太阳越低越亮（高太阳时幻日升高并变淡）。
                const float dogGate = iceGate *
                    (1.0 - smoothstep(0.10, 0.34, sunElevation));
                finalColor += iceSunDog(rayDir, sunDir) *
                    vec3(1.00, 0.93, 0.85) * (ICE_SUN_DOG_STRENGTH * dogGate);
            }
        }

        // 月晕（22° 冰晶环）与月华（corona，几度的衍射环）。
        //
        // 2026-11-17 按实际观测口径重写（用户："生硬的环，太抢眼"）。
        // 权威描述（香港天文台 / 大气物理词条）：
        //   · 光强峰值 22.5°，分布从 20° 延伸到 28° —— 不是一条 1° 宽的线；
        //   · 内缘窄、外缘弥散（红 21.54° / 蓝 22.37°，色散只有 0.83°，
        //     混合后**基本是白色**，只有很强时才看得出内红外蓝）；
        //   · **环内的亮度比环外的弱** —— 冰晶把 22° 以内的光折到环上，
        //     内侧被"抽走"了亮度。这是让晕融进天空、而不是贴在天空上的
        //     关键，只靠加亮环永远画不出这个对比；
        //   · 卷层云不均匀 ⇒ 常常只有**部分弧**可见。
        //
        // 旧实现是 1° 宽的对称亮环 + 沿环亮度均匀 ⇒ 必然像描边。
        if(MOON_HALO_ENABLE != 0 && sunElevation < 0.0 && moonElevation > 0.10)
        {
            const float moonHaloGate =
                smoothstep(0.10, 0.24, moonElevation) *
                (1.0 - smoothstep(0.55, 0.80, moonElevation));
            if(moonHaloGate > 0.0)
            {
                const float moonAngle = acos(clamp(dot(rayDir, moonDir), -1.0, 1.0));

                // ① 环剖面（与日晕共用）：峰值 22.5°、内窄外宽。
                //    月晕传全零偏移 ⇒ 三通道同半径 ⇒ **纯白**（月光太弱，
                //    肉眼无色觉；色散本身也只有 0.83°）。
                const vec3 moonHalo = haloRingProfile(moonAngle, vec3(0.0));

                // ② 沿环不均匀 ⇒ 常常只有部分弧可见。
                const float moonPatch = haloPatchiness(rayDir,
                    max(uintBitsToFloat(cam.padding), 0.0) * 0.02);

                // ③ 极轻的冷暖（最多 ~5%）：内偏暖、外偏冷。
                const vec3 moonHue = mix(vec3(1.00, 0.975, 0.955),
                    vec3(0.955, 0.975, 1.00),
                    smoothstep(0.378, 0.396, moonAngle));

                finalColor += moonHue * (moonHalo * moonPatch *
                    MOON_HALO_STRENGTH * moonHaloGate);

                // ④ 环内压暗（真实晕最容易被漏掉的那一半）。
                finalColor *= 1.0 - MOON_HALO_INSIDE_DIM *
                    haloInsideDim(moonAngle) * moonHaloGate;

                // 月华（corona）：3.2°~5.7° 的衍射环。离月亮近、相对亮度高，
                // 是少数**肉眼能看出色彩**的月面现象 —— 但也很淡。饱和度压低，
                // 以白为主，只留很轻的冷暖倾向。
                if(moonAngle > 0.050 && moonAngle < 0.105)
                {
                    const float coronaInner = smoothstep(0.055, 0.075, moonAngle);
                    const float coronaOuter = 1.0 - smoothstep(0.075, 0.100, moonAngle);
                    const vec3 coronaHue = mix(vec3(0.88, 0.92, 1.00),
                        vec3(1.00, 0.92, 0.84),
                        smoothstep(0.060, 0.095, moonAngle));
                    finalColor += coronaHue *
                        (coronaInner * coronaOuter * MOON_CORONA_STRENGTH * moonHaloGate);
                }
            }
        }
    }

    // 2026-10-07 末地光源球 v3：按 Shadertoy "AI Slop v15" Buffer A 移植 ——
    // 玻璃球(IOR1.46) + 金色等离子体(弦上 march) + 内嵌星壳 + 刻符金箍带 +
    // B/C/D 辉光链(角空间高斯近似)。原版是屏幕空间后期 + 完整场景，miss 里
    // 单射线无邻域、无递归 ⇒ "behind"用同方向天空近似、env 反射省略、
    // 色散省略；PLASMA/GLYPH_GLOW 的 HDR 峰值会被 main 末尾 2.5 的 albedo
    // 钳制压平。旋转矩阵 rot(a)=mat2(c,-s,s,c) 与原版同构。
#if END_ORB_ENABLE
    if(isEnd)
    {
        vec3 orbDir = endOrbDirection();
        float orbCos = dot(rayDir, orbDir);
        float orbAngle = acos(clamp(orbCos, -1.0, 1.0));
        // 时钟：脉动/符文闪烁/星眨用 frameCount（≈秒级@60fps），等离子体
        // 漂移用 unwrap 后的公转相位（×29.5，与方向副本同一公式）×速率。
        float tFrame = float(cam.frameCount) * 0.03;
        float tDay = fract(cam.historyParams.w * 29.5) * END_ORB_ANIM_RATE;
        float pulse = 0.85 + 0.15 * sin(tFrame * 1.7);

        // B/C/D 辉光链：紧晕+宽晕两档解析高斯（σ/强度见 sky_model_common 注释）。
        float orbHalo = exp(-orbAngle * orbAngle *
            (1.0 / (2.0 * END_ORB_HALO_SIGMA * END_ORB_HALO_SIGMA)));
        float orbAura = exp(-orbAngle * orbAngle *
            (1.0 / (2.0 * END_ORB_AURA_SIGMA * END_ORB_AURA_SIGMA)));
        vec3 glow = END_ORB_GLOW_COLOR *
            ((END_ORB_HALO_STRENGTH * orbHalo + END_ORB_AURA_STRENGTH * orbAura) * pulse);

        // 几何：单位距离球（Dc=1，物理半径 rs=sin α）。原版球在本地空间是
        // 单位球 ⇒ 本地坐标 = (p - C)/rs，方向不变。
        const float orbRs = sin(END_ORB_ANGULAR_RADIUS);
        float disc = orbCos * orbCos - (1.0 - orbRs * orbRs);
        bool hitS = disc > 0.0;
        float t0 = orbCos - sqrt(max(disc, 0.0));
        vec3 pin = rayDir * t0;
        vec3 n = normalize(pin - orbDir);
        float ndv = max(dot(n, -rayDir), 0.0);
        // 从空气入玻璃不会全内反射，refract 恒有效。
        vec3 r1 = refract(rayDir, n, 1.0 / END_ORB_IOR);
        float chordL = -2.0 * dot(n, r1);   // 本地单位球弦长

        vec3 base = finalColor;
        // 球内"透过的天空"的兜底值：任何非有限值 / 透射塌陷都回落到它。
        vec3 orbTransmittedSky = finalColor * END_ORB_SKY_FLOOR;
        if(hitS)
        {
            vec3 pinL = (pin - orbDir) / orbRs;
            // 弦上 march 等离子体 + 金线（原版 64 步，这里 32 步；抖动去带纹）
            vec3 vol = vec3(0.0);
            float trans = 1.0;
            float dt = chordL / float(END_ORB_VOLUME_STEPS);
            float jitter = hash13(rayDir * 137.0);
            float tv = dt * jitter;
            for(int i = 0; i < END_ORB_VOLUME_STEPS; i++)
            {
                vec3 p = pinL + r1 * tv;
                vec4 pl = orbPlasma(p, pulse, tDay);
                vol += trans * (pl.rgb + orbWisps(p, tDay) * 3.0) * dt;
                trans *= exp(-pl.a * dt);
                tv += dt;
            }
            // 五层内嵌星壳（折射线上，保留放大效应）
            vec3 stars = vec3(0.0);
            float bm = dot(pinL, r1);
            for(int k = 0; k < 5; k++)
            {
                float fk = float(k);
                float shellR = 0.25 + 0.15 * fk;
                float hM = bm * bm - (1.0 - shellR * shellR);
                if(hM > 0.0)
                {
                    hM = sqrt(hM);
                    vec3 tint = mix(vec3(0.7, 0.85, 1.0), vec3(1.0, 0.85, 0.6),
                        hash13(vec3(fk, 9.0, 4.0)));
                    stars += tint * (orbStarLayer(pinL + r1 * (-bm - hM),
                                    24.0 - 3.0 * fk, fk, tFrame) +
                                     orbStarLayer(pinL + r1 * (-bm + hM),
                                    24.0 - 3.0 * fk, fk, tFrame));
                }
            }
            // 玻璃体：吸收染色 + 乳白 + 菲涅尔；"behind"用同方向天空近似。
            //
            // 2026-10-09 黑球修复：这一项（透过的天空）是真空里这颗球**唯一**能让
            // 它看起来像玻璃球的成分 —— 没有 cubemap 可做环境反射，而理想玻璃球对
            // 无穷远天空本来就不产生角向畸变（只平行位移），所以正确观感就是
            // "透过来的天空 ×(1-F) + 菲涅尔边 + 内部等离子体"。一旦这一项被吃掉
            // （吸收吃满 / 透射率塌成 0），整颗球就只剩"黑圆盘 + 外圈暖晕" —— 正是
            // 用户报的"末地有这种球形区域"。下面加一条下限 + 非有限值回退，保证
            // 球内**永远**透出至少 END_ORB_SKY_FLOOR 倍的天空。
            vec3 absorb = exp(-chordL * vec3(0.10, 0.04, 0.05));
            float F = 0.04 + 0.96 * pow(1.0 - ndv, 5.0);
            vec3 transmittedSky = finalColor * absorb * trans;
            if(any(isnan(transmittedSky)) || any(isinf(transmittedSky)))
            {
                transmittedSky = orbTransmittedSky;
            }
            transmittedSky = max(transmittedSky, orbTransmittedSky);
            orbTransmittedSky = transmittedSky;
            vec3 glass = (transmittedSky + vol +
                stars * 8.0 * (0.3 + 0.7 * trans)) * (1.0 - F);
            glass += vec3(0.9, 0.95, 1.0) * END_ORB_MILK * chordL;
            // 2026-10-09：补回 v15 移植时省掉的**环境反射**（原版有 env 反射项，
            // 当初"无 cubemap 故省略"）。miss 里没有 cubemap，但可以把反射方向直接
            // 送进同一个末地天空函数（2026-10-18 起 = Star Nest）——与可见天空
            // 同源，球缘因此会映出旁边的星云。按同一个菲涅尔 F 加权 ⇒ 与上面透射项的
            // (1-F) 严格互补（能量守恒）。这正是"玻璃球读起来像球、而不是一个黑
            // 洞"的关键：球后面的天区在末地多半是黑的，只靠透射，球心永远是黑的。
            // 代价：球只占天空立体角约 2.3%，只有这些像素多算一次银河。
#if END_ORB_ENV_REFLECTION
            {
                vec3 reflDir = reflect(rayDir, n);
                vec3 reflSky = endSkyRadiance(
                    reflDir, float(cam.frameCount) * 0.03);
                if(!any(isnan(reflSky)) && !any(isinf(reflSky)))
                {
                    glass += F * reflSky;
                }
            }
#endif
            // 前表面薄膜虹彩（原版还有 env 反射项，无立方体贴图故省略）
            vec3 film = 0.5 + 0.5 * cos(6.28318531 * (ndv * 1.6 +
                noise3D(n * 2.5 + tDay * 0.05) * 1.2 + vec3(0.0, 0.33, 0.67)));
            glass += film * vec3(0.7, 0.8, 1.2) * pow(1.0 - ndv, 1.5) * 0.18;
            float bodyMask = smoothstep(END_ORB_ANGULAR_RADIUS,
                END_ORB_ANGULAR_RADIUS - 0.0015, orbAngle);
            base = mix(base, glass, bodyMask);
        }
        else
        {
            // 球外近场逃逸光（v15: exp(-(dc-1)*3)*0.1*pulse）
            float dcU = sin(orbAngle) / orbRs;
            glow += END_ORB_GLOW_COLOR *
                exp(-max(dcU - 1.0, 0.0) * 3.0) * 0.1 * pulse;
        }

        // 金箍带 v4：真 3D SDF march（v15 主循环逐字换算）。v3 的投影椭圆
        // 没有透视收缩/圆唇/刻槽法线，是"贴纸感"的根源。包围球 1.3（球半径
        // =1 的本地单位），march 止于玻璃前表面 —— 远半带被玻璃挡住的遮挡
        // 自动成立，不再需要手写 q2 遮蔽判定。
        float spinA = tDay * 0.15;
        const float bandBoundR = 1.3 * orbRs;
        float discB = orbCos * orbCos - (1.0 - bandBoundR * bandBoundR);
        bool hitBand = false;
        float tBand = 0.0;
        if(discB > 0.0)
        {
            float hB = sqrt(discB);
            float tB = max(orbCos - hB, 0.0);
            float tEnd = orbCos + hB;
            if(hitS) tEnd = min(tEnd, t0);
            for(int i = 0; i < 110; i++)
            {
                float dLocal = orbSdBand((rayDir * tB - orbDir) / orbRs, spinA);
                if(dLocal < 0.0008) { hitBand = true; break; }
                tB += dLocal * orbRs * 0.7;
                if(tB > tEnd) break;
            }
            tBand = tB;
        }
        if(hitBand)
        {
            vec3 bpLocal = (rayDir * tBand - orbDir) / orbRs;
            base = orbShadeBand(bpLocal, orbBandNormal(bpLocal, spinA),
                rayDir, spinA, tFrame);
        }
        finalColor = base + glow;
        // 2026-10-08 的品红 NaN 探针 2026-10-09 退役：显示端把 NaN/±Inf 直接写成
        // 纯黑（看起来就是"黑球 + 外圈暖晕"），染品红只是把同一个坏值换个颜色，
        // 不是修复。现在一律回落到球内透射的天空（= 玻璃球本该有的样子），
        // 探针留在 -DEND_ORB_NAN_MAGENTA=1 备用。
#if END_ORB_NAN_MAGENTA
        if(any(isnan(finalColor))) finalColor = vec3(8.0, 0.0, 8.0);
#endif
        if(any(isnan(finalColor)) || any(isinf(finalColor)))
        {
            finalColor = orbTransmittedSky;
        }
    }
#else
    // 2026-10-05 末地地球盘。位置：星空之后、日月盘之上 —— 地球是实体，会挡住
    // 它后面的日盘（全食正是这个几何）。
    // 用 mix 而不是 return：main 末尾还要写 unpackAlbedoUnorm(payload.albedoPacked)，早退会漏掉它。
    if(isEnd)
    {
        vec3 earthVec = rayDir;   // miss 射线的方向就是视线方向
        float earthCos = dot(earthVec, earthDir);
        float earthAngle = acos(clamp(earthCos, -1.0, 1.0));
        if(earthAngle < END_EARTH_ANGULAR_RADIUS)
        {
            // 视面上那一点的球面法线。**不能用** normalize(rayVec - dir*dot)
            // 那种近似：它在盘心退化成 normalize(0)（黑点），而且整片法线都垂直于
            // 视线 —— 晨昏线会反。这里用真实球面求交的结果：
            //   n = ((cos a - sqrt(R² - sin²a)) · r - D) / R
            // 于是盘心 n = -D（正对我们），盘缘 n ⊥ D，正确的半球。
            float earthSin = sqrt(max(1.0 - earthCos * earthCos, 0.0));
            // 球面求交公式里用的是 sin R 而不是 R 本身（25° 时两者差 3%，会
            // 让晨昏线位置偏一点）。
            const float earthRadiusSin = sin(END_EARTH_ANGULAR_RADIUS);
            float earthDepth = sqrt(max(
                earthRadiusSin * earthRadiusSin - earthSin * earthSin, 0.0));
            vec3 n = normalize(
                ((earthCos - earthDepth) * earthVec - earthDir) /
                earthRadiusSin);

            // 球面 UV。自转轴与朝向见 endEarthAxis() 的注释（与地球方向始终垂直
            // ⇒ 视面中心永远在赤道附近）。自转的"快相位"从慢相位还原：
            // slow = 天数/29.5 ⇒ slow*29.5 = 天数，fract 后就是"每 MC 天一圈"。
            vec3 earthAxis = endEarthAxis();
            vec3 earthRight = normalize(
                cross(earthAxis, vec3(0.0, 0.0, 1.0)));
            vec3 earthFwd = cross(earthRight, earthAxis);
            float earthLon = atan(dot(n, earthFwd), dot(n, earthRight));
            float earthLat = asin(clamp(dot(n, earthAxis), -1.0, 1.0));
            float spinPhase = fract(cam.historyParams.w * 29.5);
            // ⚠ u 必须 fract 回绕到 [0,1)：atan 值域是 (-π,π]，转成 u 再加上自转
            //   相位后是 (-0.5, 1.5)。不回绕就会越界采到**隔壁象限**（夜面 / 银河），
            //   表现为地球上一道道"拼接错的贴图"（2026-10-05 用户报"三道不同的
            //   贴图"就是这个）。等距圆柱在 u=0/1 处本来就是同一条子午线（±180°），
            //   回绕正是它应有的行为。
            float earthU = fract(earthLon * 0.15915494 + spinPhase);
            // ⚠ 纬度要翻：等距圆柱的 v=0 是**北极**，而 lat=+90° 代入 0.5+lat/π 得到
            //   1.0（子图下边）⇒ 不翻则地球南北倒置（南极冰盖长在头顶）。
            float earthV = 0.5 - earthLat * 0.31830989;

            // 图集 2x2 象限（8192x4096，契约见 rt_end_atlas.png 与 §8.10）：
            // 左上银河 / 右上云层 / 左下昼面 / 右下夜面，每格 4096x2048（2:1）。
            // LOD 显式给 0：miss 里隐式导数是未定义的（曾经的品红幕布）。
            // 半纹素内缩（END_ATLAS_INSET）：不加的话极点那一行会混进隔壁格。
            float atlasU = endAtlasInset(earthU);
            float atlasV = endAtlasInset(earthV);
            vec3 earthDayColor = textureLod(endSkyAtlas,
                vec2(atlasU * 0.5, atlasV * 0.5 + 0.5), 0.0).rgb;
            vec3 earthNightColor = textureLod(endSkyAtlas,
                vec2(atlasU * 0.5 + 0.5, atlasV * 0.5 + 0.5), 0.0).rgb;

            // 云层：独立相位（比地面转得快一点 ⇒ 云相对大陆漂移）。同样 fract
            // 回绕、同样翻纬度（云图与地图书同一套等距圆柱约定）。
            // 源图是灰度"白云/黑底"，红通道就是密度；阈值见 sky_model_common.glsl。
            float cloudSpin = fract(
                cam.historyParams.w * 29.5 * END_CLOUD_SPIN_MULTIPLIER);
            float cloudU = fract(earthLon * 0.15915494 + cloudSpin);
            float cloudRaw = textureLod(endSkyAtlas,
                vec2(endAtlasInset(cloudU) * 0.5 + 0.5, atlasV * 0.5), 0.0).r;
            float cloudDensity = smoothstep(
                END_CLOUD_THRESHOLD_LO,
                END_CLOUD_THRESHOLD_HI,
                cloudRaw) * END_CLOUD_OPACITY;

            // 晨昏线。用**真实**太阳方向定（全食时太阳在地球背后 ⇒ 正对我们的
            // 是暗面 + 城市灯；太阳在我们背后 ⇒ 完整昼面）—— 这就是"亮暗面随太阳
            // 变化"，而且地球现在会扫过天空，相位变化 4.9 小时就能看一轮。
            float sunOnSurface = dot(n, realSunDir);
            float dayLit = smoothstep(-0.04, 0.04, sunOnSurface);

            // 图集是 sRGB 8bit，先解成**线性反射率**再上光。不解码的话暗端会被
            // 显示端的 sRGB 编码大幅抬亮（夜景字节 0.02 → 屏幕 17% 灰），整颗球
            // 发灰、明暗对比弱 —— 这正是"明暗对比明显点"要修的东西。
            vec3 albedoDay = pow(earthDayColor, vec3(END_EARTH_SRGB));
            vec3 albedoNight = pow(earthNightColor, vec3(END_EARTH_SRGB));

            // 昼面用**中性正午日光**（地球昼面是被它自己的正午照亮的，与末地此刻
            // 太阳的高度角无关；否则末地夜里看"满地"时地球会被涂成落日红），
            // 再叠朗伯衰减：越靠晨昏线越暗 ⇒ 球体转折感（原实现整片一个亮度）。
            float dayRamp = smoothstep(0.0, END_DAY_RAMP_TOP, sunOnSurface);
            // 夜面的极区冰盖要压掉：夜景图里两极是亮的（源数据），而视面中心在
            // 赤道 ⇒ 两极正好在盘缘，不压就会多出一圈亮弧（离线渲染实测）。
            float nightPolarFade = 1.0 - END_NIGHT_POLAR_FADE * smoothstep(
                0.70, 0.96, abs(earthLat) * 0.63661977);
            vec3 earthColor = mix(
                // 夜面：先减掉夜景图的灰蓝底（它不是纯黑底），再增益成城市灯。
                // 顺序反了会把整颗夜面抬成亮蓝 —— 明暗对比就在这里。
                max(albedoNight - vec3(END_NIGHT_BASE), vec3(0.0))
                    * (END_NIGHT_LIGHTS_STRENGTH * nightPolarFade),
                albedoDay * END_EARTH_DAYLIGHT * dayRamp,
                dayLit);

            // 云只被昼面照亮：正对太阳处是白的，贴近晨昏线的云染暖色，夜面看不见
            // （所以乘 dayLit）。云的强度在解码后的线性空间里给（≈0.8 白云反照率）。
            float cloudLit = smoothstep(0.0, 0.30, sunOnSurface);
            vec3 cloudWarm = vec3(END_CLOUD_ALBEDO,
                END_CLOUD_ALBEDO * 0.72, END_CLOUD_ALBEDO * 0.55);
            vec3 cloudColor = mix(cloudWarm, vec3(END_CLOUD_ALBEDO), cloudLit);
            // 云的亮度也要吃同一份朗伯衰减（dayRamp）：否则晨昏线只剩地面变暗、
            // 云还亮着，盘缘会出现一圈白云弧（离线渲染实测）。
            earthColor = mix(earthColor,
                cloudColor * dayRamp, cloudDensity * dayLit);

            // 月食的红边：地球大气把阳光折射到暗面边缘。只在遮挡窗口里出现
            //（(1 - endEclipse) 在其余时刻恒为 0，所以平时没有这圈红）。
            // 宽度按**弧度**给（0.006 rad ≈ 0.34°，约 9 像素）——按半径百分比给
            // 的话，地球放大到 40° 后 10% 就是 4°＝110 像素的大红环。
            float rimBand = smoothstep(
                END_EARTH_ANGULAR_RADIUS - 0.006,
                END_EARTH_ANGULAR_RADIUS, earthAngle);
            // 0.18 是"解码后的线性空间"里的量级（昼面约 0.1、夜面近 0），
            // 所以这圈红比暗面亮一个量级、又不会盖过昼面。
            earthColor += vec3(1.0, 0.35, 0.15) *
                (rimBand * (1.0 - endEclipse) * 0.18);

            // 边缘抗锯齿：同样按弧度给约 1.5 像素的过渡（0.0012 rad ≈ 0.069°）。
            float earthCoverage = smoothstep(
                END_EARTH_ANGULAR_RADIUS,
                END_EARTH_ANGULAR_RADIUS - 0.0012,
                earthAngle);

            finalColor = mix(finalColor, earthColor, earthCoverage);
        }
    }
#endif // END_ORB_ENABLE

#ifndef RMISS_SKIP_CLOUDS
    // 次级光线保留 Tyndall 云行军；主光线天空像素与漫反射 GI 跳过。
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       (payload.state & RT_STATE_GI_SKIP_CLOUDS_BIT) == 0u)
    {
        vec4 cloudResult = sampleVolumetricClouds(
            gl_WorldRayOriginEXT,
            rayDir,
            skyDirectIsSun(sunElevation) ? sunDir : moonDir);
        finalColor = finalColor * cloudResult.a + cloudResult.rgb;
    }
    else if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
            cam.skyModelParams.x > 0.5 &&
            abs(cam.weatherParams.z - 1.0) < 0.25 &&
            cam.cloudParams1.w >= 0.5 &&
            rayDir.y > -0.02)
    {
        // Dynamic SkyLight Cloud-GI Capture (1-tap octahedral dome, zero raymarch)
        vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
        dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
        dome.a = clamp(dome.a, 0.0, 1.0);
        finalColor = finalColor * dome.a + dome.rgb;
    }
#else
    // rt_test_nocloud.rmiss (GI / SHaRC): in Dynamic mode, capture clouds into SkyLight GI via 1-tap dome
    if((payload.state & 0x7u) != RT_PURPOSE_PRIMARY_SKY &&
       cam.skyModelParams.x > 0.5 &&
       abs(cam.weatherParams.z - 1.0) < 0.25 &&
       cam.cloudParams1.w >= 0.5 &&
       rayDir.y > -0.02)
    {
        vec4 dome = textureLod(cloudReflDome, rmissDirToOctUv(rayDir), ORION_CLOUD_GI_DOME_LOD);
        dome.rgb = clamp(mix(dome.rgb, vec3(0.0), bvec3(isnan(dome.rgb.x), isnan(dome.rgb.y), isnan(dome.rgb.z))), vec3(0.0), vec3(64.0));
        dome.a = clamp(dome.a, 0.0, 1.0);
        finalColor = finalColor * dome.a + dome.rgb;
    }
#endif

    // Preserve RGB transmission accumulated by GLASS_VISIBILITY Any-Hit.
    // Ordinary sky/environment rays still receive the physical sky colour.
    if((payload.state & 0x7u) != 5u)
    {
        // 2026-10-31：天空是 HDR（旧档 vec3 clamp 到 2.5），必须走带缩放的车道，
        // 否则 packUnorm4x8 会把 >1 的部分削成 1.0 ⇒ 天空整体变暗变平。
        // 解码在 hit_payload.glsl 的 unpackAlbedoUnorm（alpha 车道还原缩放）。
        payload.albedoPacked = packSkyRadianceUnorm(finalColor);
    }
    // Deferred mode: these resets happen in the ray-generation dispatcher, which
    // owns the local HitPayload; the identity payload has no such fields.
    payload.roughness = 1.0;
    payload.f0Metal = 0.0;
#ifdef ORION_RMISS_SLIM
    // 2026-11-17 P4（开关 ORION_RMISS_SLIM，默认 0）：miss 分支下游只消费
    // albedoPacked（天空辐亮度）；emission 的全部读取点都在 hitDistance>=0 的命中
    // 分支内（逐字段对照见交付文档 11-优化落地-P4P2P1-2026-11-17.md），miss 产物
    // 不消费它。开关开启时跳过这次约定值写入；关闭档与基线逐位一致。
#else
    payload.emission = vec3(0.0);
#endif
    payload.parallaxRayTravel = 0.0;
    payload.pomSelfShadow = 1.0;

    // 2026-10-09 运动矢量：显式清零。
    // payload 在同一像素内被多次 traceRay 复用，miss 不清零就会把**上一次命中**的
    // 位移留在里面。rgen 侧虽然用 `primaryHitDistance >= 0` 把 miss 排除在外
    // （rmiss 会把 hitDistance 设成 -1.0），但"靠下游判据兜住未初始化值"不该是
    // 唯一防线 —— 这里补齐是零成本的确定行为。
}
#endif // !(defined(RMISS_SKIP_CLOUDS) && RMISS_NOCLOUD_SLIM_R8)
