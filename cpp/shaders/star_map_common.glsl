// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef STAR_MAP_COMMON_GLSL
#define STAR_MAP_COMMON_GLSL

// 与 sky_atmosphere.comp 的 directionForPixel 严格互逆：那一边从 +x 轴朝 +z
// 方向写 azimuth = u * 2π。这里少了常数 0.5 的偏移就会把天空半转并镜像太阳辉光。
vec2 directionToEquirect(vec3 dir)
{
    const float TWO_PI = 6.28318530718;
    float u = fract(atan(dir.z, dir.x) / TWO_PI);
    float v = asin(clamp(dir.y, -1.0, 1.0)) / 3.14159265359 + 0.5;
    return vec2(u, v);
}

// =====================================================
// 星空日周自转
//
// 日月、大气、云共用所选纬度 φ 的春分日轨。
// 轨道平面由 东=(1,0,0) 与 (0, cosφ, sinφ) 张成，自转轴即天极
// P = (0, sinφ, -cosφ)。星空必须绕同一条轴转，否则一天下来星空相对日月会
// 漂移几十度（哈希噪声看不出来，真实星图的银河带会像天花板一样绕头顶转）。
//
// 做法：先把世界方向转进"天极朝上"的星图坐标系（Rx(90° - φ) 把 P 送到
// (0,1,0)），再绕新的 +Y 轴自转。自转角取 -dayAngle，使
// 太阳在星图上的采样点恒为 (1,0,0)，即星空与日月刚性绑定。
//
// rate：自转速率（圈/周期）。主世界传 1.0（`w * 1.0` 会被常量折叠成 `w`，
// 与旧代码逐位一致）；末地传 END_SKY_SPIN_RATE —— 天空与地球刚性一致，太阳
// 相对星空逆向漂移就是"公转"。
// =====================================================
vec3 starSphereSampleDirectionRate(vec3 dir, float rate)
{
    const float TWO_PI = 6.28318530718;

    float dayAngle = fract(cam.historyParams.w * rate) * TWO_PI;
    float c = cos(dayAngle);
    float s = sin(dayAngle);

    vec3 poleUp = vec3(
        dir.x,
        dir.y * SOLAR_LATITUDE_SIN - dir.z * SOLAR_LATITUDE_COS,
        dir.y * SOLAR_LATITUDE_COS + dir.z * SOLAR_LATITUDE_SIN
    );

    return vec3(
        poleUp.x * c + poleUp.z * s,
        poleUp.y,
        -poleUp.x * s + poleUp.z * c
    );
}

vec3 starSphereSampleDirection(vec3 dir)
{
    return starSphereSampleDirectionRate(dir, 1.0);
}

const float STAR_MAP_GAMMA = 2.2;
const float STAR_MAP_CONTRAST = 2.0;
const float STAR_MAP_EXPONENT = STAR_MAP_GAMMA * STAR_MAP_CONTRAST;
const float STAR_MAP_GAIN = 1.0;
const bool STAR_MAP_ENABLED = true;

float dynamicStarHash21(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}

float dynamicStarNoise2D(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    return mix(
        mix(dynamicStarHash21(i), dynamicStarHash21(i + vec2(1.0, 0.0)), u.x),
        mix(dynamicStarHash21(i + vec2(0.0, 1.0)), dynamicStarHash21(i + vec2(1.0, 1.0)), u.x),
        u.y);
}

// Dynamic star twinkling: dual counter-scrolling noise + Twinkle Floor/Strength
vec3 dynamicStarTwinkle(vec3 rotDir, vec3 worldDir, float timeSec)
{
    vec2 p = directionToEquirect(rotDir) * vec2(180.0, 90.0);
    float n1 = dynamicStarNoise2D(p + vec2(timeSec * 1.15, -timeSec * 0.72));
    float n2 = dynamicStarNoise2D(p * 1.37 + vec2(-timeSec * 0.85, timeSec * 1.05));
    float tw = mix(0.28, 1.0, clamp(n1 * n2 * 2.1, 0.0, 1.0));
    float horizScint = (1.0 - smoothstep(0.0, 0.35, worldDir.y)) * 0.35;
    vec3 chroma = mix(vec3(1.0), vec3(1.0 + 0.18 * (n1 - 0.5), 1.0, 1.0 + 0.22 * (n2 - 0.5)), horizScint);
    return chroma * tw;
}

vec3 evaluateStarMapRate(vec3 dir, float rate)
{
    vec3 worldDir = dir;
    dir = starSphereSampleDirectionRate(dir, rate);

    vec2 uv = directionToEquirect(dir);
    uv.y = 1.0 - uv.y;

    vec3 texel = textureLod(starMap, uv, 0.0).rgb;
    vec3 col = pow(max(texel, vec3(0.0)), vec3(STAR_MAP_EXPONENT)) * STAR_MAP_GAIN;
    if(cam.skyModelParams.x > 0.5)
    {
        col *= dynamicStarTwinkle(dir, worldDir, float(cam.frameCount) * 0.0167);
    }
    return col;
}

vec3 evaluateStarMap(vec3 dir)
{
    return evaluateStarMapRate(dir, 1.0);
}

#endif
