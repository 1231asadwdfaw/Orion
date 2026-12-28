// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef SURFACE_SWELL_GLSL
#define SURFACE_SWELL_GLSL
#include "directional_swell.glsl"

vec2 swellHash(vec2 v)
{
    vec3 h = fract(v.xyx*vec3(0.1031,0.1030,0.0973));
    h += dot(h,h.yzx+33.33);
    return fract((h.xx+h.yz)*h.zy);
}

// Porous rims and holes in two sizes. Integrate to a constant coverage
// when individual bubbles no longer resolve.
float foamNoise(vec2 p)
{
    vec2 i=floor(p), f=fract(p);
    f=f*f*(3.0-2.0*f);
    return mix(mix(swellHash(i).x,swellHash(i+vec2(1,0)).x,f.x),
               mix(swellHash(i+vec2(0,1)).x,swellHash(i+1.0).x,f.x),f.y);
}
// A thin remnant at the waterline persists as the surge retreats.
float swellWash(vec4 w,float d,vec2 inward,float depthFactor,float pixel,vec2 p,float t)
{
    float front=foamNoise(p*1.85+0.13*t);
    float fine=foamNoise(p*8.0-0.25*t);
    float incoming=smoothstep(-0.12,0.17,dot(w.yz,inward));
    float surge=smoothstep(-0.09,0.28,w.x)*(0.44+0.56*incoming);
    float width=min(0.47,depthFactor*(0.09+0.14*front+0.065*fine+0.20*surge));
    float aa=min(0.12,0.5*pixel);
    float rim=1.0-smoothstep(0.1*width-aa,width+aa,d);
    float fringe=1.0-smoothstep(0.0,0.35*width+aa,abs(d-0.70*width));
    return (0.57+0.43*surge)*(0.72+0.28*front)*
           (rim+0.43*fringe)*width/max(width,pixel);
}

// A breaking front occupies the leading slope only. Modulate its length
// along the wave, including when individual foam flecks are subpixel.
float breakingFront(vec2 p,vec4 w,vec2 wind,float t)
{
    vec2 side=vec2(-wind.y,wind.x);
    vec2 q=vec2(dot(p,wind)-0.42*t,dot(p,side));
    float lean=dot(w.yz,wind);
    float facing=smoothstep(-0.13,0.19,-lean);
    float group=foamNoise(q*vec2(0.56,0.33));
    float streak=foamNoise(q*vec2(2.4,0.94)+group);
    return facing*smoothstep(0.25,0.57,0.62*group+0.38*streak);
}

float swellLaceLayer(vec2 p, vec2 drift, float t, float pixel, vec4 w, vec2 wind, float amount)
{
    if(amount < 0.0005) return 0.0;
    vec2 uv=p-drift*t+0.07*w.yz;
    vec2 q=vec2(dot(uv,wind),dot(uv,vec2(-wind.y,wind.x)));
    q+=0.046*sin(q.yx*6.0+sin(q*3.0+t*0.83));
    float patches=foamNoise(q*vec2(6.0,2.8));
#ifndef SURFACE_SWELL_S171_OPT
#define SURFACE_SWELL_S171_OPT 1
#endif
#if SURFACE_SWELL_S171_OPT
    float detail=pixel<0.065 ? mix(foamNoise(q*vec2(22,11)+patches),0.5,smoothstep(0.012,0.065,pixel)) : 0.5;
#else
    float detail=mix(foamNoise(q*vec2(22,11)+patches),0.5,smoothstep(0.012,0.065,pixel));
#endif
    float grain=pixel<0.035 ? mix(foamNoise(q*72.),0.5,smoothstep(0.006,0.035,pixel)) : 0.5;
    float density=0.38*patches+0.32*detail+0.30*grain;
    float cover=smoothstep(0.47,0.76,density+0.075*(amount-0.5));
    return amount*mix(0.29,cover,1.0-smoothstep(0.06,0.28,pixel));
}
float swellLace(vec2 crest, vec2 shore, vec2 wind, float t, float pixel, vec4 w, float cap, float wash)
{
    // Break up long white ribbons along the crest, leaving shore wash intact.
    if(cap>0.0)
    {
        vec2 q=crest-wind*(0.42*t);
        float patchWeight=foamNoise(q*1.91)+0.38*foamNoise(q*5.3);
        cap*=0.14+0.86*smoothstep(0.39,0.93,patchWeight);
    }
    float white = swellLaceLayer(crest,wind*0.42,t,pixel,w,wind,cap);
    float lace = swellLaceLayer(shore,wind*0.054,t,pixel,w,wind,wash);
    // Keep the continuous wet edge visible under temporal filtering.
    return max(white,0.34*wash+0.86*lace);
}
#endif
