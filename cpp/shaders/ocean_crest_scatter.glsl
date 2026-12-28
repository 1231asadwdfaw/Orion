// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef OCEAN_CREST_SCATTER_GLSL
#define OCEAN_CREST_SCATTER_GLSL

// The signed swell, before view-facing normal correction, describes the
// water above the mean plane. A tall crest can be thin over a deep seabed.
// Return a scattering coefficient. The caller applies incident radiance,
// visibility and exit Fresnel exactly once.
vec3 oceanCrestScatter(vec4 wave, vec3 toEye, vec3 toSun, float elevation,
                       vec3 absorption, vec3 scattering, vec4 controls,
                       float crestStrength)
{
    float raised = smoothstep(0.015,0.64,wave.x);
    float gain = max(controls.w,0.0)*max(controls.y,0.0)*max(crestStrength,0.0);
    float daylight = smoothstep(0.0,0.14,elevation);
    if(raised*gain*daylight <= 0.0) return vec3(0);

    // Positive climb means that the sunlight must cross the crest to
    // reach the visible face. Use a broad shoulder around the terminator.
    float climb = dot(wave.yz,toSun.xz);
    float facing = smoothstep(-0.24,0.28,climb-0.35*toSun.y);
    float compression = smoothstep(0.0,0.55,wave.w);
    float ridge = 0.32+0.68*facing;
    float depth = mix(2.60,0.56,raised*(0.65+0.35*facing));
    depth *= mix(1.0,0.70,compression);
    depth *= mix(0.72,1.0,clamp(controls.x,0.0,1.0));

    // Integrated single scatter along a short chord, plus an attenuated
    // broad component for light scattered more than once inside the lip.
    vec3 sigma = max(absorption+scattering,vec3(1e-5));
    vec3 through = exp(-sigma*depth);
    vec3 scatter = (scattering/sigma)*(1.0-through);
    vec3 multiple = scatter*scatter*through;
    float mu = clamp(dot(-toEye,toSun),-1.0,1.0);
    float g = clamp(controls.z,0.0,0.95)*0.77;
    float den = 1.0+g*g-2.0*g*mu;
    float phase = (1.0-g*g)/(den*sqrt(den));
    float forward = phase/(1.0+0.28*phase);
    float entry = smoothstep(0.0,0.38,toSun.y+0.45*max(climb,0.0));
    vec3 body = scatter*(0.20+forward)*exp(-absorption*depth*1.8)
              + multiple*(1.2+0.5*forward);
    float back=smoothstep(.32,.92,mu)*smoothstep(.20,.65,wave.x);
    float thin=back*(.28+.72*facing)*(.75+.25*compression);
    body+=thin*vec3(.08,1.98,1.02)*through*(scatter+vec3(.0,.018,.009)*raised);
    return body*(0.32*gain*raised*ridge*entry*daylight*(1.0+0.38*compression));
}
#endif
