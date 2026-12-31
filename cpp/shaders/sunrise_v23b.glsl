// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Linear HDR sunrise transfer. Positive X is the rising half of the orbit.
// Never apply this to the solar core, volumetric opacity or SR history.
float morningClear23(vec3 sun, vec3 weather, float mode)
{
    if (sun.x <= 0.0 || mode <= .5 || abs(weather.z-1.) >= .25) return 0.;
    return 1.-smoothstep(0.,1.,max(weather.x,weather.y));
}

float morning23(vec3 sun, vec3 weather, float mode)
{
    return morningClear23(sun,weather,mode)*smoothstep(-.16,-.065,sun.y)
        *(1.-smoothstep(.11,.24,sun.y));
}

vec3 sunrise23(vec3 rgb, vec3 ray, vec3 sun, vec3 weather, float mode, bool cloud)
{
    float dawn=morning23(sun,weather,mode);
    if (dawn<=0.) return rgb;
    const vec3 Y=vec3(.2126,.7152,.0722);
    float a=sun.y, mu=clamp(dot(sun,ray),-1.,1.);
    float face=smoothstep(.38,1.,mu), low=1.-smoothstep(.025,.42,abs(ray.y));
    float strength=dawn*(1.-smoothstep(.068,.18,a))*smoothstep(.26,.95,mu);
    float gold=smoothstep(-.034,.065,a);
    float pre=1.-smoothstep(-.045,.009,a);
    float y=dot(rgb,Y);
    if (cloud) {
        // Regularize the chroma ratio at dark, subpixel edges.
        float sunlit=smoothstep(.03,.46,(rgb.r-rgb.b)/max(.0002,y));
        float rim=strength*(.53+.47*low)*max(sunlit,.61*pre);
        rgb*=mix(vec3(1),mix(vec3(1.57,.74,.56),vec3(1.34,.91,.37),gold),rim);
    } else {
        float rose=(1.-smoothstep(-.034,.029,a))*smoothstep(-.14,-.066,a);
        vec3 tint=mix(vec3(1.47,.79,1.09),vec3(1.26,.99,.59),smoothstep(-.052,.03,a));
        rgb=mix(rgb,y*vec3(.59,1.02,1.81),dawn*(.28+.42*(1.-low))*(1.-.86*face*low));
        rgb=mix(rgb,y*tint,dawn*low*face*(.25+.35*rose));
        rgb/=1.+.54*dawn*face*max(0.,y-.4);
        vec3 warm=mix(vec3(2.14,.64,.51),vec3(1.78,.87,.28),gold);
        float horizon=1.-smoothstep(.035,.355,ray.y);
        rgb=mix(rgb,dot(rgb,Y)*warm,strength*horizon*(.52+.24*pre));
        rgb*=mix(vec3(1),vec3(.84,1.,1.23),strength*(1.-horizon)*.85);
    }
    // Split the preview's diffuse shoulder across the sky and cloud passes.
    return rgb/(1.+.48*dawn*pow(max(mu,0.),14.)*max(dot(rgb,Y)-.44,0.));
}
