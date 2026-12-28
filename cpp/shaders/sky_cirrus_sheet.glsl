// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef SKY_CIRRUS_SHEET_GLSL
#define SKY_CIRRUS_SHEET_GLSL
#include "wind_common.glsl"

// Four lattice corners in parallel. Integer hashing avoids trigonometric
// precision loss in distant cells and requires no new sampler or descriptor.
float cirrusNoise(vec2 p)
{
    uvec2 i = uvec2(ivec2(floor(p)));
    uvec4 h = (i.x + uvec4(0,1,0,1)) * 0x9e3779b9u
            + (i.y + uvec4(0,0,1,1)) * 0x85ebca6bu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    vec2 f = fract(p);
    f = f*f*(3.0-2.0*f);
    vec4 v = vec4(h) * (1.0 / 4294967296.0);
    return mix(mix(v.x,v.y,f.x), mix(v.z,v.w,f.x), f.y);
}

float cirrusColumn(vec2 xz, float distanceM, float coverage)
{
    vec2 w = windDirXZ();
    float drift = 19.0 * cam.highCloudParams1.z * windStrength() * clamp(cam.cloudShape2Params.w,0.0,3.0);
    vec2 q = vec2(dot(xz,w),dot(xz,vec2(-w.y,w.x)));
    q.x -= drift * max(uintBitsToFloat(cam.padding),0.0);

    q /= cam.highCloudParams1.x;
    q.x /= cam.highCloudParams1.y;

    // Independent synoptic patches, curved fallstreaks and fine filaments.
    float patchiness = cirrusNoise(q / vec2(16500.0,9200.0) + 32.7);
    float field = smoothstep(0.39,0.79,patchiness + 0.26*(coverage-0.5) + 0.50*cam.highCloudParams0.z);
    if(field < 0.002) return 0.0;
    float bend = cirrusNoise(q / vec2(7800.0,4700.0) + 9.1) - 0.5;
    q.y += 2300.0*bend;
    float band = cirrusNoise(q / vec2(6300.0,1150.0));
    q.y += 390.0*(band-0.5);
    float strands = cirrusNoise(q / vec2(3400.0,295.0) + 17.4);
    float fine = cirrusNoise(q / vec2(1650.0,92.0) + 71.2);
    // Fade unresolved cross-wind frequencies on grazing rays.
    fine = mix(fine,0.5,smoothstep(22000.0,58000.0,distanceM));
    strands = mix(strands,0.5,smoothstep(49000.0,105000.0,distanceM));
    float detail = dot(vec3(band,strands,fine),vec3(0.44,0.36,0.20));
    return field * smoothstep(0.34,0.83,detail);
}

// A 2D sheet draped over the planet. Solve the positive shell root in
// factored form so a near-vertical ray never subtracts two planet radii.
vec3 compositeCirrus(vec3 background, vec3 origin, vec3 ray, vec3 sun, vec3 moon,
                     float solarIrradiance, vec3 skyRay)
{
    if(ray.y <= 0.0 || cam.highCloudParams0.x < 0.5 || cam.highCloudParams0.w <= 0.0 || abs(cam.weatherParams.z-1.0) >= 0.25)
        return background;
    float height = max(cam.highCloudParams0.y,cam.cloudParams0.x+cam.cloudParams0.y+3200.0);
    float gap = height-origin.y;
    if(gap <= 0.0) return background;
    float radius = SKY_HIL_BOTTOM_KM*1000.0;
    float b = (radius+origin.y)*ray.y;
    float c = gap*(2.0*radius+height+origin.y);
    float t = c/(sqrt(b*b+c)+b);
    float fade = smoothstep(0.012,0.105,ray.y)*(1.0-smoothstep(90000.0,165000.0,t));
    if(fade <= 0.0) return background;
    vec2 xz = (origin.xz-cam.cloudParams3.xy)+t*ray.xz;
    float column = cirrusColumn(xz,t,clamp(cam.cloudParams0.z,0.0,1.0));
    float opacity = fade*(1.0-exp(-0.43*cam.highCloudParams0.w*column/max(ray.y,0.30)));
    if(opacity < 0.0001) return background;

    vec3 n = normalize(vec3(0.0,radius+origin.y,0.0)+t*ray);
    float r = SKY_HIL_BOTTOM_KM+height*0.001;
    vec3 sunT = skyHilTransmittanceToSun(skyTransmittanceTex,r,dot(n,sun));
    vec3 viewT = skyHilTransmittanceToTop(skyTransmittanceTex,
        SKY_HIL_BOTTOM_KM+max(origin.y,0.0)*0.001,ray.y)
        / max(skyHilTransmittanceToTop(skyTransmittanceTex,r,dot(n,ray)),vec3(0.0001));
    float mu = clamp(dot(ray,sun),-1.0,1.0);
    float g = 0.62;
    float phase = (1.0-g*g)/(12.56637*pow(1.0+g*g-2.0*g*mu,1.5));
    vec3 direct = sunT * solarIrradiance * (0.058+0.68*phase);
    vec3 ambient = textureLod(skyScatteringTex,skyLutDirectionToUv(vec3(0,1,0)),0.0).rgb;
    vec3 lunar = skyModelMoonColor(-moon.y)*skyModelMoonPhaseDim(cam.sssParams.z,0.35)
               * (0.012*smoothstep(0.0,0.25,moon.y));
    vec3 source = (direct+lunar+0.65*ambient)*mix(1.0,0.30,clamp(cam.weatherParams.x,0.0,1.0));
    vec3 radiance = mix(skyRay,source*cam.highCloudParams1.w,clamp(viewT,0.0,1.0));
    return mix(background,radiance,opacity);
}
#endif
