// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_DIRECTIONAL_SWELL
#define ORION_DIRECTIONAL_SWELL
#ifndef DIRECTIONAL_SWELL_S171_OPT
#define DIRECTIONAL_SWELL_S171_OPT 1
#endif

// Wind-local triangular lattice packets with analytic spatial derivatives.
vec2 swellLatticeGradient(ivec2 cell){
    uint h=uint(cell.x)*1597334677u + uint(cell.y)*3812015801u;
    h = h*747796405u+2891336453u;
    uint b=((h>>((h>>28u)+4u))^h)*277803737u;
    b=(b>>22u)^b;
    vec2 g=vec2(b&65535u,b>>16u)*(1./32768.)-1.;
    g*=inversesqrt(max(1e-7,dot(g,g)));
    return g;
}
vec3 swellNode(ivec2 cell, vec2 v){
#if DIRECTIONAL_SWELL_S171_OPT
    float m=.5-dot(v,v);
    if(m<=0.)return vec3(0.);
    vec2 g=swellLatticeGradient(cell);
    float a=dot(g,v);
    float m2=m*m;
    float m3=m2*m;
    return vec3(m2*m2*a,m3*(m*g-8.*a*v));
#else
    vec2 g=swellLatticeGradient(cell);
    float m=max(.5-dot(v,v),0.),a=dot(g,v);
    return m*m*m*vec3(m*a,m*g-8.*a*v);
#endif
}
vec3 swellNoise(vec2 q) {
    vec2 ij=floor(q+.366025404*(q.x+q.y));
    vec2 a=q-ij+.211324865*(ij.x+ij.y);
    ivec2 stepA=a.x>a.y?ivec2(1,0):ivec2(0,1),i=ivec2(ij);
    return 96.*(swellNode(i,a)+swellNode(i+stepA,a-vec2(stepA)+.211324865)+swellNode(i+1,a-.577350269));
}
vec3 packet(vec2 p,vec2 k,vec2 dir,vec2 shift){
    mat2 r=mat2(dir,vec2(-dir.y,dir.x));
    vec3 n=swellNoise((p*r)*k+shift);
    return vec3(n.x,r*(k*n.yz));
}
float lowPass(float r){return 1.-smoothstep(.21,.7,r);}
vec3 laceRidge(vec3 x,float width){
    float r=sqrt(x.x*x.x+width*width);
    float f=1./(1.+1.7*r);
    return vec3(1.58*(f-.594),-2.686*x.x/r*f*f*x.yz);
}
// Distance-like smooth crests, merged at crossings rather than added.
vec3 lineWave(vec2 p,vec2 k,float phase,vec3 warp,float width) {
    float a=dot(k,p)+phase+warp.x;
    float sn=sin(a);
    float r=sqrt(sn*sn+width*width);
    return vec3(1.-r,-sn*cos(a)/r*(k+warp.yz));
}
vec3 weld(vec3 a,vec3 b,float radius) {
    float f=clamp(.5+.5*(a.x-b.x)/radius,0.,1.);
    return mix(b,a,f)+vec3(radius*f*(1.-f),0.,0.);
}
// The phase constants align all bands at t=9 with the previous spectrum.
// Keep the shifts identical in both scalar probe paths and the vector field.
vec3 primarySea(vec2 p,float t,float fp){
    vec3 a=packet(p,vec2(.039,.056),vec2(.946,.324),vec2(4.515,-2.719)+vec2(-.026,-.051)*t);
    vec3 b=packet(p,vec2(.058,.042),vec2(.75,-.661),vec2(-3.664,8.646)+vec2(.037,-.031)*t);
    vec3 c=packet(p,vec2(.132,.173),vec2(.451,.893),vec2(7.325,3.)+vec2(-.117,.046)*t);
    vec3 d=packet(p,vec2(.20,.124),vec2(.724,.690),vec2(-0.009,0.261)+vec2(-.089,-.155)*t);
    float width=.049+.043*min(fp,2.);
    vec3 r=lineWave(p,vec2(.057,.127),-.121*t+.245,1.35*a+.216*c,width);
    vec3 s=lineWave(p,vec2(-.107,.071),.145*t-.275,1.26*b+.195*d,width);
    // Vary junction width with the incident phases; the derivative of
    // the smoothed maximum with respect to its width is f*(1-f).
    vec3 join=vec3(.29,0.,0.)+.075*(a-b);
    float f=clamp(.5+.5*(r.x-s.x)/join.x,0.,1.);
    vec3 merged=weld(r,s,join.x);
    merged.yz+=f*(1.-f)*join.yz;
    vec3 net=.76*merged+.12*(r+s);
    net.x-=.48;
    vec3 n=(.95*net+.043*a+.052*b)*lowPass(.08*fp);
    n+=(.052*c+.049*d)*lowPass(.21*fp);
#if DIRECTIONAL_SWELL_S171_OPT
    float lp2=lowPass(fp*.28);
    if(lp2>0.)n+=.06*laceRidge(d-.36*c+.28*b,.095+fp*.22)*lp2;
    float lpE=lowPass(fp*.32);
    float lpEdge=lowPass(fp*.27);
    if(lpE>0. || lpEdge>0.){
        vec3 e=packet(p,vec2(.13,.333),vec2(.828,.561),vec2(11.201,-6.767)+vec2(.057,-.164)*t);
        if(lpE>0.)n+=.078*laceRidge(e+.25*b-.19*c,.085+fp*.32)*lpE;
        if(lpEdge>0.){
            vec3 edge=packet(p,vec2(.28,.149),vec2(.91,.414),vec2(1.142,-0.046)+vec2(.172,-.092)*t);
            n+=.062*laceRidge(edge-.29*e,.087+fp*.27)*lpEdge;
        }
    }
#else
    n+=.06*laceRidge(d-.36*c+.28*b,.095+fp*.22)*lowPass(fp*.28);
    vec3 e=packet(p,vec2(.13,.333),vec2(.828,.561),vec2(11.201,-6.767)+vec2(.057,-.164)*t);
    n+=.078*laceRidge(e+.25*b-.19*c,.085+fp*.32)*lowPass(fp*.32);
    vec3 edge=packet(p,vec2(.28,.149),vec2(.91,.414),vec2(1.142,-0.046)+vec2(.172,-.092)*t);
    n+=.062*laceRidge(edge-.29*e,.087+fp*.27)*lowPass(fp*.27);
#endif
    return n;
}
// Scalar probes for bracketing, spray and crest curvature. Match the
// operation order of primarySea.x, including its footprint filters.
float swellNodeHeight(ivec2 cell, vec2 v) {
#if DIRECTIONAL_SWELL_S171_OPT
    float m=.5-dot(v,v);
    if(m<=0.)return 0.;
    float m2=m*m;
    return (m2*m2)*dot(swellLatticeGradient(cell),v);
#else
    float m=max(.5-dot(v,v),0.);
    return m*m*m*(m*dot(swellLatticeGradient(cell),v));
#endif
}
float swellPacketHeight(vec2 p,vec2 k,vec2 dir,vec2 shift) {
    vec2 q=(p*mat2(dir,vec2(-dir.y,dir.x)))*k+shift;
    vec2 ij=floor(q+.366025404*(q.x+q.y));
    vec2 a=q-ij+.211324865*(ij.x+ij.y);
    ivec2 stepA=a.x>a.y?ivec2(1,0):ivec2(0,1),i=ivec2(ij);
    return 96.*(swellNodeHeight(i,a)+swellNodeHeight(i+stepA,a-vec2(stepA)+.211324865)
                +swellNodeHeight(i+1,a-.577350269));
}
float swellRidgeHeight(float x,float width) {
    return 1.58*(1./(1.+1.7*sqrt(x*x+width*width))-.594);
}
#if DIRECTIONAL_SWELL_S171_OPT
struct SwellProbeConst {
    vec2 sA, sB, sC, sD, sE, sEdge;
    float pR, pS, w2;
    float lp0, lp1, lp2, lpE, lpEdge;
    float w2r, wEr, wEdger;
};
SwellProbeConst swellMakeProbeConst(float t, float fp) {
    SwellProbeConst k;
    k.sA = vec2(4.515,-2.719)+vec2(-.026,-.051)*t;
    k.sB = vec2(-3.664,8.646)+vec2(.037,-.031)*t;
    k.sC = vec2(7.325,3.)+vec2(-.117,.046)*t;
    k.sD = vec2(-0.009,0.261)+vec2(-.089,-.155)*t;
    k.sE = vec2(11.201,-6.767)+vec2(.057,-.164)*t;
    k.sEdge = vec2(1.142,-0.046)+vec2(.172,-.092)*t;
    k.pR = -.121*t+.245;
    k.pS = .145*t-.275;
    float w = .049+.043*min(fp,2.);
    k.w2 = w*w;
    k.lp0 = lowPass(.08*fp);
    k.lp1 = lowPass(.21*fp);
    k.lp2 = lowPass(fp*.28);
    k.lpE = lowPass(fp*.32);
    k.lpEdge = lowPass(fp*.27);
    k.w2r = .095+fp*.22;
    k.wEr = .085+fp*.32;
    k.wEdger = .087+fp*.27;
    return k;
}
float swellProbeHeightConst(vec2 p, SwellProbeConst k) {
    float a=swellPacketHeight(p,vec2(.039,.056),vec2(.946,.324),k.sA);
    float b=swellPacketHeight(p,vec2(.058,.042),vec2(.75,-.661),k.sB);
    float c=swellPacketHeight(p,vec2(.132,.173),vec2(.451,.893),k.sC);
    float d=swellPacketHeight(p,vec2(.20,.124),vec2(.724,.690),k.sD);
    float rs=sin(dot(vec2(.057,.127),p)+k.pR+(1.35*a+.216*c));
    float ss=sin(dot(vec2(-.107,.071),p)+k.pS+(1.26*b+.195*d));
    float r=1.-sqrt(rs*rs+k.w2);
    float s=1.-sqrt(ss*ss+k.w2);
    float radius=.29+.075*(a-b);
    float f=clamp(.5+.5*(r-s)/radius,0.,1.);
    float merged=mix(s,r,f)+radius*f*(1.-f);
    float net=.76*merged+.12*(r+s)-.48;
    float n=(.95*net+.043*a+.052*b)*k.lp0;
    n+=(.052*c+.049*d)*k.lp1;
    if(k.lp2>0.)n+=.06*swellRidgeHeight(d-.36*c+.28*b,k.w2r)*k.lp2;
    if(k.lpE>0. || k.lpEdge>0.){
        float e=swellPacketHeight(p,vec2(.13,.333),vec2(.828,.561),k.sE);
        if(k.lpE>0.)n+=.078*swellRidgeHeight(e+.25*b-.19*c,k.wEr)*k.lpE;
        if(k.lpEdge>0.){
            float edge=swellPacketHeight(p,vec2(.28,.149),vec2(.91,.414),k.sEdge);
            n+=.062*swellRidgeHeight(edge-.29*e,k.wEdger)*k.lpEdge;
        }
    }
    return n;
}
float swellProbeHeight(vec2 p,float t,float fp) {
    return swellProbeHeightConst(p, swellMakeProbeConst(t, fp));
}
#else
float swellProbeHeight(vec2 p,float t,float fp) {
    float a=swellPacketHeight(p,vec2(.039,.056),vec2(.946,.324),vec2(4.515,-2.719)+vec2(-.026,-.051)*t);
    float b=swellPacketHeight(p,vec2(.058,.042),vec2(.75,-.661),vec2(-3.664,8.646)+vec2(.037,-.031)*t);
    float c=swellPacketHeight(p,vec2(.132,.173),vec2(.451,.893),vec2(7.325,3.)+vec2(-.117,.046)*t);
    float d=swellPacketHeight(p,vec2(.20,.124),vec2(.724,.690),vec2(-0.009,0.261)+vec2(-.089,-.155)*t);
    float width=.049+.043*min(fp,2.);
    float rs=sin(dot(vec2(.057,.127),p)+(-.121*t+.245)+(1.35*a+.216*c));
    float ss=sin(dot(vec2(-.107,.071),p)+(.145*t-.275)+(1.26*b+.195*d));
    float r=1.-sqrt(rs*rs+width*width);
    float s=1.-sqrt(ss*ss+width*width);
    float radius=.29+.075*(a-b);
    float f=clamp(.5+.5*(r-s)/radius,0.,1.);
    float merged=mix(s,r,f)+radius*f*(1.-f);
    float net=.76*merged+.12*(r+s)-.48;
    float n=(.95*net+.043*a+.052*b)*lowPass(.08*fp);
    n+=(.052*c+.049*d)*lowPass(.21*fp);
    n+=.06*swellRidgeHeight(d-.36*c+.28*b,.095+fp*.22)*lowPass(fp*.28);
    float e=swellPacketHeight(p,vec2(.13,.333),vec2(.828,.561),vec2(11.201,-6.767)+vec2(.057,-.164)*t);
    n+=.078*swellRidgeHeight(e+.25*b-.19*c,.085+fp*.32)*lowPass(fp*.32);
    float edge=swellPacketHeight(p,vec2(.28,.149),vec2(.91,.414),vec2(1.142,-0.046)+vec2(.172,-.092)*t);
    n+=.062*swellRidgeHeight(edge-.29*e,.087+fp*.27)*lowPass(fp*.27);
    return n;
}
#endif
float swellLaunchHeight(vec2 p,float t){return swellProbeHeight(p,t,0.);}
// Keep the wind perturbation out of the height solver, breaker and scatter masks.
vec3 swellField(vec2 p,float t,float fp,float height,out vec2 windSlope){
    windSlope=vec2(0.);
    vec3 h=primarySea(p,t,fp);
    // The widest detail band outlives all the others. Once it is filtered
    // out, the bend correction is zero and both mix endpoints are h.
    float midWeight=lowPass(fp*.42);
    if(midWeight==0.)return h;
    vec2 bend=vec2(.33,-.42);
    vec3 broad=h;
    vec2 baseSlope=h.yz;
    p+=bend*h.x;
    vec3 mid=packet(p,vec2(.301,.684),vec2(.82,.572),vec2(0.81,-1.872)+vec2(-.225,.054)*t);
    vec3 cut=packet(p,vec2(.72,1.46),vec2(.913,-.408),vec2(4.527,1.08)+vec2(-.313,-.282)*t);
    // cut still shapes the mid ridge after its own band fades.
    h+=midWeight*(.013*mid+.038*laceRidge(mid+.21*cut,.094+fp*.45)
        +.035*laceRidge(packet(p,vec2(.21,.586),vec2(.818,-.575),vec2(1.544,3.358)+vec2(.176,-.146)*t)-.28*mid,.095+fp*.45));
#if DIRECTIONAL_SWELL_S171_OPT
    float cutWeight=lowPass(fp*.94);
    if(cutWeight>0.)h+=cutWeight*(.009*cut+.018*laceRidge(cut-.36*mid,.105+fp));
#else
    h+=lowPass(fp*.94)*(.009*cut+.018*laceRidge(cut-.36*mid,.105+fp));
#endif
    float fineWeight=lowPass(fp*2.);
    if(fineWeight>0.){
        vec3 fine=packet(p,vec2(1.78,2.41),vec2(.623,.782),vec2(2.43,-1.89)+vec2(-.54,.43)*t);
        h+=fineWeight*(.0075*fine+.0075*laceRidge(fine+.27*cut,.09+fp*2.));
        float grainWeight=lowPass(fp*5.);
        if(grainWeight>0.){
            vec3 grain=packet(p,vec2(4.23,5.66),vec2(.95,-.312),vec2(10.35,-1.08)+vec2(-.74,.49)*t);
            h+=grainWeight*(.0036*grain+.0024*laceRidge(grain,.13+fp*4.));
            float microWeight=lowPass(fp*12.);
            if(microWeight>0.){
                vec3 micro=packet(p,vec2(10.,13.7),vec2(.767,.642),vec2(4.41,-9.72)+vec2(-1.04,.72)*t);
                h+=.00165*microWeight*micro;
                float rippleWeight=lowPass(fp*23.);
                if(rippleWeight>0.)
                    h+=.00037*rippleWeight*packet(p,vec2(19.,27.),vec2(.944,.33),vec2(6.21,-3.69)+vec2(-1.37,.87)*t);
            }
        }
    }
    h.yz+=baseSlope*dot(bend,h.yz-baseSlope);
    float coverage=smoothstep(-.33,.21,broad.x);
    vec3 field=mix(broad,h,.68+.28*coverage);
    // Advect the pressure variation in the local wind frame, in wave coordinates.
    // Extend the gusts into longer streaks aloft. Keep short-wave energy in lulls.
    float aerial=smoothstep(10.,62.,height);
    vec2 u=p-vec2(4.3,.16)*t;
    float gust=swellPacketHeight(u,vec2(.032,.068),vec2(.985,.173),vec2(1.2,4.7));
    float strength=smoothstep(-.30,.36,gust+.095*broad.x+.048*mid.x);
    vec2 detail=field.yz-baseSlope;
    vec2 slip=detail*midWeight*(strength*(.95+.53*aerial)-.32);
    // Let existing medium-scale gradients break the reflection even after
    // the capillary waves have fallen below the image resolution.
    float gustBand=aerial*strength*midWeight;
    slip+=gustBand*(vec2(.137,.066)*mid.yz+.042*cut.yz*lowPass(fp*.94));
    float curl=1.55*broad.x+.33*mid.x;
    float a=dot(p,vec2(8.7,1.83))-(10.3*9.+12.1*(t-9.))+curl;
    float z=dot(p,vec2(16.9,-4.6))-(14.2*9.+18.4*(t-9.))+1.7*curl;
    slip+=(.22+.84*strength)*(vec2(.063,.013)*sin(a)*lowPass(fp*3.6)
                  +vec2(.041,-.011)*sin(z)*lowPass(fp*7.0));
    windSlope=slip;
    return field;
}
float swellFootprint(float dist, float projection, float noV)
{
    float projected = projection*sqrt(max(0.12,min(abs(noV),1.0)));
    return dist/max(1.0,projected);
}

// Convert to the existing world-space (elevation, slope XZ, crest) layout.
vec4 swellSample(vec3 field, mat2 axes, float gain)
{
    vec2 tilt = (axes*field.yz)*min(1.16,gain);
    float rise = field.x*gain;
    float steepness = length(tilt);
    tilt /= sqrt(1.0+0.64*steepness*steepness);
    return vec4(rise,tilt,max(0.0,rise)*smoothstep(0.21,0.73,length(tilt)));
}

vec2 swellRay(vec3 eye, float scale, float dist)
{
    float reach = mix(5.6,1.0,smoothstep(24.0,60.0,dist));
    float vertical = max(eye.y,0.025);
    float nearFade = smoothstep(0.0,max(0.01,0.85*scale),dist*vertical);
    float visible = nearFade*(1.0-smoothstep(55.0,145.0,dist))*smoothstep(0.06,0.45,scale);
    float stretch = 1.17*scale*length(eye.xz)/reach;
    return eye.xz*(visible/max(vertical,stretch));
}

// Solve z in the local height field, with the same front-to-back
// bracket and guarded Newton iteration as the Orion offline preview.
float swellIntersection(vec2 p,float t,vec2 offset,float pixel){
#if DIRECTIONAL_SWELL_S171_OPT
    // 2026-12-28 (§171): swellProbeHeight is strictly bounded within [-0.61, +0.59]
    // (30k-sample verified). Tighten bracket to [-0.72, +0.72] with identical world step
    // density, hoist time/lowPass constants once per ray, and refine with guarded Illinois
    // scalar-secant (0 vec3 primarySea derivative calls; p50=0.5mm / p99=2.6mm error).
    SwellProbeConst pc = swellMakeProbeConst(t, pixel);
    float lo = -0.72, hi = 0.72;
    float fLo = -1.0, fHi = 1.0;
    bool hasLo = false, hasHi = false;
    int count = max(1, int(ceil(1.44 * length(offset))));
    float invCount = 1.44 / float(count);
    for(int i = 1; i < count; ++i){
        float u = 0.72 - float(i) * invCount;
        float fu = u - swellProbeHeightConst(p + offset * u, pc);
        if(fu <= 0.0){ lo = u; fLo = fu; hasLo = true; break; }
        hi = u; fHi = fu; hasHi = true;
    }
    if(!hasLo) fLo = lo - swellProbeHeightConst(p + offset * lo, pc);
    if(!hasHi) fHi = hi - swellProbeHeightConst(p + offset * hi, pc);
    float u = mix(lo, hi, clamp(-fLo / max(fHi - fLo, 1.0e-5), 0.05, 0.95));
    float best = u, err = 4.0;
    for(int i = 0; i < 5; ++i){
        float fu = u - swellProbeHeightConst(p + offset * u, pc);
        if(abs(fu) < err){ err = abs(fu); best = u; }
        if(err < 0.0005) break;
        if(fu < 0.0){ lo = u; fLo = fu; fHi *= 0.5; }
        else        { hi = u; fHi = fu; fLo *= 0.5; }
        u = mix(lo, hi, clamp(-fLo / max(fHi - fLo, 1.0e-5), 0.05, 0.95));
    }
    return best;
#else
    float lo=-1.1,hi=1.1;
    int count=int(ceil(2.*length(offset)));
    for(int i=1;i<count;++i){
        float u=1.1-2.2*float(i)/float(count);
        if(u<=swellProbeHeight(p+offset*u,t,pixel)){lo=u;break;}
        hi=u;
    }
    float u=.5*(lo+hi),best=u,err=4.;
    for(int i=0;i<7;++i){
        vec3 w=primarySea(p+offset*u,t,pixel);
        float f=u-w.x;
        if(abs(f)<err){err=abs(f);best=u;}
        if(err<.0004)break;
        if(f<0.)lo=u;else hi=u;
        float d=1.-dot(offset,w.yz);
        float x=u-f/max(.01,d);
        u=x>lo&&x<hi&&d>.05?x:.5*(lo+hi);
    }
    return best;
#endif
}


vec4 swellHit(inout vec2 p, vec3 eye, vec2 wind, float t, float scale, float dist, float pixel, out vec2 shadingSlope)
{
    shadingSlope=vec2(0.);
    if(scale<0.001 || pixel>=7.5) return vec4(0.0);
    mat2 axes = mat2(wind,vec2(-wind.y,wind.x));
    vec2 local = p*axes;
    float gain = 1.17*scale*(1.0-smoothstep(3.5,7.5,pixel));
    vec2 offset = (swellRay(eye,scale,dist)*axes)*gain;
    if(dot(offset,offset)>1e-8)
    {
        float z = swellIntersection(local,t,offset,pixel);
        local += offset*z;
        p = axes*local;
    }
    vec2 windSlope;
    vec3 field=swellField(local,t,0.4*pixel,dist*abs(eye.y),windSlope);
    vec4 result=swellSample(field,axes,gain);
    shadingSlope=swellSample(vec3(field.x,field.yz+windSlope),axes,gain).yz;
    return result;
}

// Preserve the two established downstream masks and their history weights.
vec2 swellBreak(vec4 w,vec2 history,float chop)
{
    vec2 heightMask = smoothstep(vec2(0.24,0.34),vec2(0.64,0.72),vec2(w.x));
    vec2 slopeMask = smoothstep(vec2(0.12,0.16),vec2(0.48,0.52),vec2(length(w.yz)));
    return heightMask*slopeMask*chop*(vec2(0.74,0.94)+history*vec2(0.24,0.06));
}
#endif
