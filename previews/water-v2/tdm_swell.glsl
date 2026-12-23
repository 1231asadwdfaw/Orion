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
float tdmHash( vec2 p ) {
	float h = dot(p,vec2(127.1,311.7));	
    return fract(sin(h)*43758.5453123);
}
float tdmNoise( in vec2 p ) {
    vec2 i = floor( p );
    vec2 f = fract( p );	
	vec2 u = f*f*(3.0-2.0*f);
    return -1.0+2.0*mix( mix( tdmHash( i + vec2(0.0,0.0) ), 
                     tdmHash( i + vec2(1.0,0.0) ), u.x),
                mix( tdmHash( i + vec2(0.0,1.0) ), 
                     tdmHash( i + vec2(1.0,1.0) ), u.x), u.y);
}

float tdmOctave(vec2 uv, float choppy) {
    uv += tdmNoise(uv);        
    vec2 wv = 1.0-abs(sin(uv));
    vec2 swv = abs(cos(uv));    
    wv = mix(wv,swv,wv);
    return pow(1.0-pow(wv.x * wv.y,0.65),choppy);
}

// Centre every octave independently so LOD never changes mean elevation.
float tdmHeight(vec2 p,float t,float footprint,int count)
{
    vec2 uv=p*vec2(0.75,1.0);
    float freq=0.16, amp=0.6, chop=4.0, h=0.0;
    const float dc[5]=float[5](0.897,0.959,1.016,1.067,1.116);
    float phase=1.0+0.8*t;
    float rate=freq;
    for(int i=0;i<count;i++)
    {
        float weight=1.0-smoothstep(0.24,1.2,rate*footprint);
        if(weight<=0.0) break;
        float v=tdmOctave((uv+phase)*freq,chop)+tdmOctave((uv-phase)*freq,chop);
        h+=(v-dc[i])*amp*weight;
        uv*=mat2(1.6,1.2,-1.2,1.6);
        freq*=1.9;
        rate*=3.8;
        amp*=0.22;
        chop=mix(chop,1.0,0.2);
    }
    return h;
}

vec4 swellHit(inout vec2 p, vec3 eye, vec2 wind, float t, float scale, float dist, float pixel)
{
    if(scale<0.001 || pixel>7.5) return vec4(0);
    mat2 axes=mat2(wind,vec2(-wind.y,wind.x));
    vec2 start=p*axes;
    vec2 ray=(eye.xz*axes)/max(eye.y,0.025);
    // Search the slab in descending order, so a nearer crest can hide a trough.
    float gain=scale*1.17;
    float bound=0.85*gain;
    float trace=smoothstep(0.06,0.45,scale)*(1.0-smoothstep(55.0,145.0,dist));
    trace*=smoothstep(0.0,0.85,dist*eye.y/max(bound,0.01));
    ray*=trace;
    vec2 q=start;
    if(trace>0.001)
    {
        float top=bound, bottom=-bound;
        float hi=top-gain*tdmHeight(start+ray*top,t,pixel,3);
        float lo=bottom-gain*tdmHeight(start+ray*bottom,t,pixel,3);
        // Coarse front-to-back steps for grazing views with multiple roots.
        if(length(ray)*gain>1.6)
        {
            for(int i=1;i<7;++i)
            {
                float z=bound*(1.0-2.0*float(i)/7.0);
                float f=z-gain*tdmHeight(start+ray*z,t,pixel,3);
                if(f<=0.0){bottom=z;lo=f;break;}
                top=z;hi=f;
            }
        }
        for(int i=0;i<9;++i)
        {
            float z=mix(top,bottom,clamp(hi/max(hi-lo,1e-6),0.10,0.90));
            q=start+ray*z;
            float f=z-gain*tdmHeight(q,t,pixel,3);
            if(abs(f)<0.0015) break;
            if(f>0.0){top=z;hi=f;}else{bottom=z;lo=f;}
        }
        p=axes*q;
    }
    float e=clamp(0.095*pixel,0.001,0.45);
    float finePixel=0.23*pixel;
    float h=tdmHeight(q,t,finePixel,5);
    vec2 ds=vec2(tdmHeight(q+vec2(e,0),t,finePixel,5),tdmHeight(q+vec2(0,e),t,finePixel,5))-h;
    vec2 slope=axes*(min(gain,1.16)*ds/e);
    float fold=gain*max(h,0.0)*smoothstep(0.21,0.73,length(slope));
    return vec4(gain*h,slope,fold);
}

vec2 swellBreak(vec4 w,vec2 history,float chop)
{
    float energy=smoothstep(0.84,1.26,w.x)*smoothstep(0.36,0.92,w.w*chop);
    return energy*vec2(0.12+0.32*history.x,0.36+0.64*history.y);
}
#endif
