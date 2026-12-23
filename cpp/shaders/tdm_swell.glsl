/*
 * "Seascape" by Alexander Alekseev aka TDM - 2014
 * License Creative Commons Attribution-NonCommercial-ShareAlike 3.0 Unported License.
 * Contact: tdmaav@gmail.com
 */

// Adaptation for signed water elevation, filtered normals and bounded intersections.
// CC BY-NC-SA 3.0 https://creativecommons.org/licenses/by-nc-sa/3.0/
// Original https://www.shadertoy.com/view/Ms2SD1
#ifndef TDM_SWELL_PORT
#define TDM_SWELL_PORT
// Integer lattice keys are identical on both sides of a cell edge, even
// when the compiler contracts floating-point operations differently.
float tdmHash(ivec2 cell)
{
    uint h=uint(cell.x)*0x8da6b343u ^ uint(cell.y)*0xd8163841u;
    h=(h^(h>>16u))*0x7feb352du;
    h=(h^(h>>15u))*0x846ca68bu;
    return float((h^(h>>16u))>>8u)*(1.0/16777216.0);
}

// Return height and its derivatives together. Never difference two
// independently evaluated, domain-warped heights at subpixel spacing.
vec3 tdmOctave(vec2 uv,float chop,bool gradient)
{
    // Wider phase jitter with a matching reduction in noise frequency.
    const float noiseRate=0.72;
    const float span=2.84;
    vec2 grid=uv*noiseRate;
    ivec2 i=ivec2(floor(grid));
    vec2 f=fract(grid), u=f*f*(3.0-2.0*f);
    float a=tdmHash(i), b=tdmHash(i+ivec2(1,0));
    float c=tdmHash(i+ivec2(0,1)), d=tdmHash(i+ivec2(1,1));
    float warp=span*(mix(mix(a,b,u.x),mix(c,d,u.x),u.y)-0.5);
    // Search probes need only |cos|. Keep signed cosine for the final slope.
    vec2 sn=sin(uv+warp), cs=gradient ? cos(uv+warp) : vec2(0);
    // Round the abs cusps without changing mean water level appreciably.
    vec2 sa=sqrt(sn*sn+0.0001);
    vec2 ca=sqrt((gradient ? cs*cs : (1.0-sn*sn))+0.0001);
    vec2 v=max(1.0-sa,vec2(0.0));
    vec2 w=v*(1.0-v+ca);
    float product=clamp(w.x*w.y,0.000001,0.999999);
    float power=pow(product,0.65), h=pow(1.0-power,chop);
    if(!gradient) return vec3(h,0,0);
    vec2 dw=-sn*cs*((1.0-2.0*v+ca)/sa+v/ca)*step(vec2(0.000001),v);
    vec2 grad=(-0.65*chop*h*power/(product*(1.0-power)))*w.yx*dw;
    vec2 noiseGrad=(6.0*span*noiseRate)*f*(1.0-f)*vec2(mix(b-a,d-c,u.y),mix(c-a,d-b,u.x));
    return vec3(h,grad+noiseGrad*(grad.x+grad.y));
}

// The crossing train has its own bearing, wavelength and propagation rate.
// Both height probes and analytical normals must use the same transform.
const mat2 swellCross=mat2(0.81,0.37,-0.37,0.81);
vec2 crossingUV(vec2 uv,float phase,float freq)
{
    return (uv*swellCross-vec2(0.91,1.13)*phase)*freq;
}
vec3 tdmField(vec2 p,float t,float footprint,int count,bool gradient)
{
    mat2 basis=mat2(0.75,0.0,0.0,1.0);
    const mat2 rotate=mat2(1.6,1.2,-1.2,1.6);
    float freq=0.16,amp=0.6,chop=4.0;
    const float dc[5]=float[5](0.897,0.959,1.016,1.067,1.116);
    float phase=1.0+0.8*t;
    float rate=freq;
    vec3 result=vec3(0);
    for(int i=0;i<count;i++)
    {
        float weight=1.0-smoothstep(0.24,1.2,rate*footprint);
        if(weight<=0.0) break;
        vec2 uv=p*basis;
        vec3 second=tdmOctave(crossingUV(uv,phase,freq),chop,gradient);
        vec3 v=tdmOctave((uv+phase)*freq,chop,gradient)+vec3(second.x,swellCross*second.yz);
        result+=amp*weight*vec3(v.x-dc[i],basis*v.yz*freq);
        basis*=rotate;
        freq*=1.9;
        rate*=3.8;
        amp*=0.22;
        chop=mix(chop,1.0,0.2);
    }
    return result;
}

// Intersection and spray only need three height bands. Keep the basis and
// weights constant here so the repeated ray search has no inner octave loop.
float swellBand(vec2 uv,float phase,float freq,float chop)
{
    return tdmOctave((uv+phase)*freq,chop,false).x+
           tdmOctave(crossingUV(uv,phase,freq),chop,false).x;
}
float tdmHeight(vec2 p,float t,float footprint)
{
    const mat2 b0=mat2(0.75,0.0,0.0,1.0);
    const mat2 turn=mat2(1.6,1.2,-1.2,1.6);
    const mat2 b1=b0*turn;
    const mat2 b2=b1*turn;
    const float f1=0.16*1.9;
    const float c1=mix(4.0,1.0,0.2);
    float phase=1.0+0.8*t;
    vec3 rate=vec3(0.16,0.16*3.8,0.16*3.8*3.8);
    vec3 amp=vec3(0.6,0.6*0.22,0.6*0.22*0.22)*(1.0-smoothstep(0.24,1.2,rate*footprint));
    float result=amp.x*(swellBand(p*b0,phase,0.16,4.0)-0.897);
    if(amp.y>0.0) result+=amp.y*(swellBand(p*b1,phase,f1,c1)-0.959);
    if(amp.z>0.0) result+=amp.z*(swellBand(p*b2,phase,f1*1.9,mix(c1,1.0,0.2))-1.016);
    return result;
}

float swellFootprint(float dist, float projection, float noV)
{
    return dist/max(projection*sqrt(clamp(noV,0.12,1.0)),1.0);
}

vec4 swellSample(vec3 field, mat2 axes, float gain)
{
    float h=field.x;
    vec2 slope=axes*(min(gain,1.16)*field.yz);
    // Limit extreme normals continuously while retaining large-wave relief.
    slope*=inversesqrt(1.0+dot(slope,slope)*0.64);
    float fold=gain*max(h,0.0)*smoothstep(0.21,0.73,length(slope));
    return vec4(gain*h,slope,fold);
}

// Bound the inverse projection before it folds the front of a crest
// into a vertical strip. Use the same projection for spray launch sites.
vec2 swellRay(vec3 eye,float scale,float dist)
{
    float gain=scale*1.17;
    vec2 ray=eye.xz/max(eye.y,0.025);
    float trace=smoothstep(0.06,0.45,scale)*(1.0-smoothstep(55.0,145.0,dist));
    trace*=smoothstep(0.0,0.85,dist*eye.y/max(0.85*gain,0.01));
    float limit=mix(5.6,1.0,smoothstep(24.0,60.0,dist));
    float k=gain/limit;
    float stretch2=dot(ray,ray)*k*k;
    return ray*(trace*inversesqrt(sqrt(1.0+stretch2*stretch2)));
}

vec4 swellHit(inout vec2 p, vec3 eye, vec2 wind, float t, float scale, float dist, float pixel)
{
    if(scale<0.001 || pixel>=7.5) return vec4(0);
    // The geometry and detail passes have different filter widths.
    // Fade the last remaining normal before skipping the field.
    scale*=1.0-smoothstep(3.5,7.5,pixel);
    mat2 axes=mat2(wind,vec2(-wind.y,wind.x));
    vec2 start=p*axes;
    vec2 ray=swellRay(eye,scale,dist)*axes;
    float gain=scale*1.17;
    float bound=0.85*gain;
    vec2 q=start;
    if(dot(ray,ray)>1e-8)
    {
        float top=bound, bottom=-bound;
        float hi=top-gain*tdmHeight(start+ray*top,t,pixel);
        float lo=0.0;
        // Coarse front-to-back steps for grazing views with multiple roots.
        float search=smoothstep(1.0,1.6,length(ray)*gain);
        if(search>0.0)
        {
            for(int i=1;i<7;++i)
            {
                float z=bound*(1.0-search*(2.0*float(i)/7.0));
                float f=z-gain*tdmHeight(start+ray*z,t,pixel);
                if(f<=0.0){bottom=z;lo=f;break;}
                top=z;hi=f;
            }
        }
        // The front search normally supplies both endpoints at grazing angles.
        if(bottom == -bound)
            lo=bottom-gain*tdmHeight(start+ray*bottom,t,pixel);
        for(int i=0;i<9;++i)
        {
            float z=mix(top,bottom,clamp(hi/max(hi-lo,1e-6),0.10,0.90));
            q=start+ray*z;
            float f=z-gain*tdmHeight(q,t,pixel);
            if(abs(f)<0.0015) break;
            if(f>0.0){top=z;hi=f;}else{bottom=z;lo=f;}
        }
        p=axes*q;
    }
    vec3 field=tdmField(q,t,0.40*pixel,5,true);
    return swellSample(field,axes,gain);
}

vec2 swellBreak(vec4 w,vec2 history,float chop)
{
    // The fold channel already includes height. Use slope independently so
    // ordinary ocean crests can break without requiring a storm.
    float steep=length(w.yz);
    float energy=smoothstep(0.24,0.64,w.x)*smoothstep(0.12,0.48,steep)*chop;
    float jet=smoothstep(0.34,0.72,w.x)*smoothstep(0.16,0.52,steep)*chop;
    return vec2(energy*(0.74+0.24*history.x),jet*(0.94+0.06*history.y));
}
#endif
