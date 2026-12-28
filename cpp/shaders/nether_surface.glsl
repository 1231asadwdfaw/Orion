// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_NETHER_SURFACES
#define ORION_NETHER_SURFACES

// Warp the existing portal sprite without sampling another atlas tile.
// World-space phase is shared by the two triangles and neighbouring blocks.
vec2 netherPortalUV(vec2 uv, vec2 lo, vec2 hi, vec3 pos, float dist)
{
    float t = uintBitsToFloat(cam.padding);
    vec2 q = vec2(pos.x+pos.z,pos.y);
    vec2 wave = sin(q.yx * vec2(3.4,2.1) + vec2(-1.5,1.2)*t +
                    0.8*sin(q*2.3-t));
    return clamp(uv + (hi-lo)*wave*(0.057*(1.0-smoothstep(12.0,32.0,dist))),lo,hi);
}

// Geometry.cpp solid markers 28..31. Never replace stronger pack emission.
void netherSurface(inout HitPayload h, float id, vec3 pos, vec3 geom, vec3 ray, bool mapped)
{
    int kind = int(round(id*32.0));
    vec3 color = unpackAlbedoUnorm(h.albedoPacked);
    if(kind == 1) // obsidian
    {
        if(!mapped && h.f0Metal < 0.89)
        {
            h.roughness = min(h.roughness,0.29+0.14*clamp(color.b*5.0,0.0,1.0));
            h.f0Metal = max(h.f0Metal,0.052);
            h.albedoPacked = packAlbedoUnorm(color*vec3(1.03,0.91,1.16));
        }
        return;
    }
    if(kind == 4) // shroomlight
    {
        h.emission = max(h.emission, color * vec3(1.5,1.2,0.85) * smoothstep(0.15,0.84,color.r));
        return;
    }
    if(h.hitDistance >= 18.0 || abs(cam.weatherParams.z-2.0)>0.25) return;
    float weight = 1.0-smoothstep(7.0,18.0,h.hitDistance);
    vec2 p = abs(geom.y)>0.5 ? pos.xz : vec2(pos.x+pos.z,pos.y);
    vec2 grain = lavaHash(floor(p*16.0));
    if(!mapped)
    {
        vec3 bump = abs(geom.y)>0.5 ? vec3(grain.x-0.5,0,grain.y-0.5)
                                   : vec3(grain.x-0.5,grain.y-0.5,grain.x-0.5);
        bump -= geom * dot(geom,bump);
        h.normal = normalize(h.normal + bump * (weight*min(0.17,abs(dot(ray,geom))*0.6)));
        h.roughness = max(h.roughness,weight*(0.74+grain.y*0.15));
    }
    // Sparse incandescent fissures follow the darker pores of the rock.
    float hot = kind==3 ? 0.68 : 0.43;
    float pore = 1.0-smoothstep(0.02,0.14,dot(color,vec3(0.4,0.4,0.2)));
    float vein = abs(fract(dot(p,vec2(1.72,0.63))+0.22*lavaNoise(p*3.0).x)-0.5);
    float crack = (1.0-smoothstep(0.005,0.036,vein))*pore*smoothstep(0.34,0.75,grain.x);
    h.emission += vec3(1.0,0.083,0.007)*(hot*weight*crack);
}
#endif
