// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef END_SKY_COMMON_GLSL
#define END_SKY_COMMON_GLSL

// Coordinates in units of the ice giant radius, observer at the origin.
// EndBelt::update supplies a tracking frame shared by primary and LUT rays.
const float ICE_PI = 3.14159265359;
const float ICE_TAU = 6.28318530718;

vec3 endStars(vec3 ray)
{
    vec3 v = vec3(dot(ray,cam.endPhoto[0].yzw),dot(ray,cam.endPhoto[1].yzw),
                  dot(ray,cam.endPhoto[2].yzw));
    vec3 eq = vec3(v.x,0.91748206*v.y-0.39777716*v.z,
                       0.39777716*v.y+0.91748206*v.z);
    // BakeEndNebula: original dust and gas, bright stars from NASA SVS / Ernie Wright.
    vec2 uv = vec2(0.5-atan(eq.y,eq.x)/ICE_TAU,
                   0.5-asin(clamp(eq.z,-1.0,1.0))/ICE_PI);
    vec3 t = textureLod(endSkyAtlas,clamp(uv,vec2(.000245),vec2(.999755))*.5,0.0).rgb;
    vec3 star = t*t;
    return star*(0.085+0.86*star);
}

vec3 icePoint(vec3 ray, float px, vec4 body, float flux, vec3 tint)
{
    vec3 delta=ray-body.xyz;
    float d2=dot(delta,delta)/(px*px);
    if(d2>18.0) return vec3(0);
    return tint*(1.12*pow(max(flux,0.0),.38)*exp(-.74*d2));
}

vec3 iceSpace(vec3 ray,float px,bool direct)
{
    vec3 sky=endStars(ray);
    sky+=icePoint(ray,px,cam.endBody[0],cam.endPhoto[0].x,vec3(.86,.81,.75));
    sky+=icePoint(ray,px,cam.endBody[1],cam.endPhoto[1].x,vec3(1,.93,.77));
    sky+=icePoint(ray,px,cam.endBody[2],cam.endPhoto[2].x,vec3(.58,.77,1));
    sky+=icePoint(ray,px,cam.endBody[3],cam.endPhoto[3].x,vec3(1,.43,.22));
    sky+=icePoint(ray,px,cam.endBody[4],cam.endPhoto[4].x,vec3(1,.84,.65));
    sky+=icePoint(ray,px,cam.endBody[5],cam.endPhoto[5].x,vec3(1,.89,.67));
    sky+=icePoint(ray,px,cam.endBody[7],cam.endPhoto[7].x,vec3(.38,.58,1));
    float r=.00465047/cam.endPhoto[6].w;
    float d=length(ray-cam.endSun.xyz);
    if(direct && d<r+px*4.0)
    {
        float disk=1.0-smoothstep(r-.5*px,r+.5*px,d);
        float psf=exp(-.86*d*d/(px*px));
        float core=mix(psf,disk,smoothstep(.4,1.4,r/px));
        sky+=vec3(1,.966,.915)*mix(22.,620.,min(1.,r*r/(px*px)))*core;
    }
    return sky;
}

// Alpha is a full 8192x4096 advected tracer. RGB below the star map
// contains hand-packed 4K, 2K and 1K mip levels for the foreshortened limb.
float iceTracer(vec2 uv,float lod)
{
    uv=vec2(fract(uv.x),clamp(uv.y,.001,.999));
    vec2 halfTexel=vec2(.5/8192.,.5/4096.);
    vec2 base=vec2(0,.5);
    vec2 a=clamp(uv,halfTexel,1.-halfTexel);
    vec2 b=base+clamp(.5*uv,halfTexel,.5-halfTexel);
    vec2 c=base+clamp(.25*uv,halfTexel,.25-halfTexel);
    vec2 d=base+clamp(.125*uv,halfTexel,.125-halfTexel);
    if(lod<1.) return mix(textureLod(endSkyAtlas,a,0.).a,textureLod(endSkyAtlas,b,0.).r,lod);
    if(lod<2.) return mix(textureLod(endSkyAtlas,b,0.).r,textureLod(endSkyAtlas,c,0.).g,lod-1.);
    return mix(textureLod(endSkyAtlas,c,0.).g,textureLod(endSkyAtlas,d,0.).b,lod-2.);
}

vec3 iceWind(vec2 uv)
{
    return textureLod(endSkyAtlas,vec2(.5,0.)+.5*clamp(vec2(fract(uv.x),uv.y),
                      vec2(.00025),vec2(.99975)),0.).rgb;
}

// Periodic density and cloud-top slopes from BakeIceGiant.relief.
// Wrap in tile space. The baker duplicates one texel across each edge.
vec3 iceParcelLevel(vec2 st,float level)
{
    vec2 origin=vec2(4097.,2065.);
    if(level>.5) origin.x+=2050.;
    if(level>1.5) origin.y+=level>2.5 ? 772. : 514.;
    vec2 size=vec2(2048.,1024.)*exp2(-level);
    return textureLod(endSkyAtlas,(origin+fract(st)*size)/vec2(8192.,4096.),0.).rgb-.5;
}

vec3 iceParcel(vec2 st,float span)
{
    if(span>=9.) return vec3(0);
    float l=clamp(log2(max(1.,span)),0.,3.);
    vec3 layer=iceParcelLevel(st,floor(l));
    if(fract(l)>.001) layer=mix(layer,iceParcelLevel(st,floor(l)+1.),fract(l));
    return layer*(1.-smoothstep(4.,9.,span));
}

// The atlas is twice as wide as it is tall. In physical texture space
// these integer pairs rotate and scale, preserving longitude wrap.
vec2 iceLayerCoords(vec2 p,vec2 axis)
{
    return vec2(axis.x*p.x-.5*axis.y*p.y,2.*axis.y*p.x+axis.x*p.y);
}

// Smooth transverse shears vary the orientation without folding the
// pattern. Return the two derivatives in isotropic atlas coordinates.
vec2 iceShear(vec2 uv,out vec2 gradient)
{
    float a=ICE_TAU*(7.*uv.y+.19);
    uv.x+=.0023*sin(a);
    float b=ICE_TAU*(17.*uv.x+.37);
    uv.y+=.0034*sin(b);
    gradient=vec2(.0046*7.*ICE_TAU*cos(a),.0017*17.*ICE_TAU*cos(b));
    return uv;
}

vec2 iceSlope(vec2 slope,vec2 axis)
{
    return vec2(dot(slope,axis),dot(slope,vec2(-axis.y,axis.x)))*inversesqrt(dot(axis,axis));
}

vec3 iceRelief(vec2 uv,vec2 flow,float footprint)
{
    vec2 gradient;
    vec2 p=iceShear(uv,gradient)+flow*vec2(.0014,.0028);
    const vec2 largeAxis=vec2(19.,6.);
    const vec2 midAxis=vec2(65.,-21.);
    const vec2 fineAxis=vec2(173.,74.);
    vec3 bank=iceParcel(iceLayerCoords(p,largeAxis),5.*footprint);
    bank.gb=iceSlope(bank.gb,largeAxis);
    vec2 q=iceLayerCoords(p,midAxis)+vec2(.72,.39)+bank.gb*vec2(.0017,.0034);
    vec3 roll=iceParcel(q,17.*footprint);
    roll.gb=iceSlope(roll.gb,midAxis);
    vec2 fine=iceLayerCoords(p,fineAxis)+vec2(.31,.63)+roll.gb*vec2(.0012,.0024);
    vec3 curl=iceParcel(fine,47.*footprint);
    curl.gb=iceSlope(curl.gb,fineAxis);
    vec3 result=bank*vec3(.53,.48,.48)+roll*vec3(.35,.42,.42)+curl*vec3(.19,.27,.27);
    // Apply the transpose of the shear Jacobian to the lighting slopes.
    result.g+=gradient.y*result.b;
    result.b+=gradient.x*result.g;
    return result;
}

// Phase offsets are continuous in planet coordinates, also across u=0.
float iceWeatherPhase(vec2 uv)
{
    return .28*sin(ICE_TAU*(7.*uv.x+4.*uv.y))+.17*sin(ICE_TAU*(13.*uv.x-9.*uv.y));
}

float iceCloud(vec2 uv,float time,float footprint,out float veil,out vec2 slope)
{
    float lod=clamp(log2(max(.7,footprint))-.55,0.,3.);
    vec3 field=iceWind(uv);
    vec2 velocity=(field.rg-.5)*vec2(12./4096.,12./2048.);
    float a=fract(time/16.), b=fract(a+.5);
    vec2 uvA=uv-velocity*((a-.5)*8.);
    vec2 uvB=uv-velocity*((b-.5)*8.);
    float w=smoothstep(0.,1.,abs(2.*a-1.));
    veil=field.b;
    float gas=mix(iceTracer(uvA,lod),iceTracer(uvB,lod),w);
    slope=vec2(0);
    if(footprint<1.8)
    {
        // The large structures rotate at the velocity used by sky history.
        // Keep small-scale shear bounded, with shorter reset intervals.
        float j=fract(time/4.+iceWeatherPhase(uv)), k=fract(j+.5);
        float blend=smoothstep(0.,1.,abs(2.*j-1.));
        vec2 shear=velocity*1.40;
        vec3 detail=mix(iceRelief(uv-shear*(j-.5),field.rg-.5,footprint),
                        iceRelief(uv-shear*(k-.5),field.rg-.5,footprint),blend);
        float plume=smoothstep(.19,.72,gas+.16*(veil-.48));
        // Correlated samples in calm areas need no contrast boost. In
        // strong flow the two windows are half a cycle apart in space.
        float separation=length(shear*vec2(4096.,2048.));
        float independent=smoothstep(.15,2.1,separation);
        float strength=(.22+.64*plume)*inversesqrt(1.-2.*independent*blend*(1.-blend));
        slope=detail.gb*strength;
        gas+=detail.r*strength;
    }
    return clamp(gas,0.,1.);
}

// Each row doubles the radial filter footprint, keeping narrow gaps stable.
float iceRings(float r,float footprint)
{
    if(r<1.1 || r>2.65) return 0.;
    float level=clamp(log2(max(footprint*(4096./1.55),1.)),0.,8.);
    vec2 uv=vec2(.5+.5*(r-1.1)/1.55,.5+(level+.5)/4096.);
    return textureLod(endSkyAtlas,uv,0.).r;
}

// Coarse lanes are visible on both the ring and its projected shadow.
// Two non-uniform radial scales fade continuously below pixel coverage.
float iceLaneDepth(float r,float width)
{
    // Unresolved narrow ice lanes merge into a faint dusty skirt.
    float tau=.76*iceRings(r,width)+.24*iceRings(r,max(width,.011));
    if(tau<=0.) return 0.;
    float coarse=1.-smoothstep(.0022,.008,width);
    float fine=1.-smoothstep(.0008,.0032,width);
    float belt=sin(ICE_TAU*47.*r+.82*sin(119.*r));
    float notch=smoothstep(.57,.98,sin(ICE_TAU*113.*r+.92*belt));
    float w=max(.001,width);
    float gap=1.-smoothstep(.004,.004+w,abs(r-1.715));
    float split=1.-smoothstep(.009,.009+w,abs(r-1.84));
    float lanes=1.-(.88*gap+.75*split)*(1.-smoothstep(.002,.022,width));
    return 1.14*tau*lanes*(1.+.11*coarse*belt)*(1.-.26*fine*notch);
}

float iceRingShadow(vec3 n,vec3 pole,vec3 light,float dx)
{
    float den=dot(pole,light);
    if(abs(den)<1e-5) return 1.;
    float t=-dot(pole,n)/den;
    if(t<=0.) return 1.;
    // Smooth only the shadow, allowing for the finite solar disk.
    float penumbra=t*.00465047/max(cam.endPhoto[6].w,1.);
    float tau=iceLaneDepth(length(n+t*light),max(dx,penumbra)/max(.08,abs(den)));
    return exp(-tau/max(.08,abs(den)));
}

#include "end_storm_timing.glsl"

// Backtrace the cloud material around the tilted elliptical eye. Blend
// densities, never coordinates: ongoing shear must not stretch the atlas.
const float ICE_INNER_PERIOD=80.;
const float ICE_OUTER_PERIOD=160.;
struct IceTurn {
    mat2 a;
    mat2 b;
    float blend;
};
mat2 iceBacktrace(float angle,float aspect)
{
    mat2 metric=mat2(1.,.12,0.,aspect);
    mat2 unmetric=mat2(1.,-.12/aspect,0.,1./aspect);
    float c=cos(angle),s=sin(angle);
    return unmetric*mat2(c,-s,s,c)*metric;
}
IceTurn iceTurn(float r,vec4 cell,float t)
{
    if(r>=1.55) return IceTurn(mat2(1.),mat2(1.),0.);
    float spin=iceSpin(cell.x)*ICE_TAU;
    mat2 outer=iceBacktrace(spin*fract(t/ICE_OUTER_PERIOD),cell.w);
    if(r>=.90) return IceTurn(outer,mat2(1.),smoothstep(1.13,1.55,r));
    mat2 inner=iceBacktrace(spin*fract(t/ICE_INNER_PERIOD),cell.w);
    return IceTurn(inner,outer,smoothstep(.56,.90,r));
}
vec2 iceMaterial(vec2 uv,vec4 cell,mat2 back)
{
    const vec2 size=vec2(4096,2048);
    vec2 d=uv*size-cell.xy;
    return uv+(back*d-d)/size;
}

// x = evacuated core, y = rising wall, z = spiral lift, w = radial lighting slope.
vec4 iceCyclone(vec2 q,vec4 cell,float t,float gas)
{
    float r=length(q);
    if(r>=1.62) return vec4(0);
    if(r<.09) return vec4(1,0,0,0);
    float signSpin=iceSpin(cell.x);
    float winding=signSpin*atan(q.y,q.x)+4.65*log(1.+2.9*r)+cell.x*.031;
    float primary=sin(2.*winding-ICE_TAU*(t/60.));
    float secondary=sin(3.*winding+3.2*r-ICE_TAU*(t/50.));
    float envelope=1.-smoothstep(1.03,1.62,r);
    float radius=r+.024*secondary+.016*primary+.062*(gas-.50);
    float core=1.-smoothstep(.19,.405,radius);
    float wall=smoothstep(.255,.45,radius)*(1.-smoothstep(.465,.67,radius));
    float bands=.63*primary+.37*secondary;
    float lift=(smoothstep(-.32,.83,bands)-.40)*envelope*smoothstep(.36,.62,radius);
    float slope=smoothstep(.18,.37,radius)*(1.-smoothstep(.37,.47,radius))
               -.50*smoothstep(.46,.54,radius)*(1.-smoothstep(.54,.70,radius));
    return vec4(core,wall,lift,slope);
}

// Decode line endpoints, not a rendered streak. A unit of Z spans
// the full storm column. XY is in the local frame of each discharge.
vec4 iceEndpoint(ivec2 pos)
{
    vec3 high=texelFetch(endSkyAtlas,pos,0).rgb;
    vec3 low=texelFetch(endSkyAtlas,pos+ivec2(1,0),0).rgb;
    return vec4((high.xy*256.+low.xy)/257.,high.z,low.z);
}

// In local space the viewing ray is p(z)=origin+slope*z. Project the
// branches along that ray and retain depth for the extinction integral.
void iceTree(int tree,vec2 origin,vec2 slope,float aa,float reach,float power,
             inout vec3 stroke)
{
    int node=0,stop=2048;
    float pad=.026+aa*1.7;
    while(node<stop){
        ivec2 pos=ivec2(4096+8*(node%512),3120+tree*4+node/512);
        vec3 header=round(texelFetch(endSkyAtlas,pos,0).rgb*255.);
        int jump=int(header.r)*256+int(header.g);
        if(jump<=node || jump>stop) break;
        if(node==0) stop=jump;
        vec3 lo=texelFetch(endSkyAtlas,pos+ivec2(1,0),0).rgb;
        vec3 hi=texelFetch(endSkyAtlas,pos+ivec2(2,0),0).rgb;
        vec2 a=origin+slope*lo.z, b=origin+slope*hi.z;
        if(any(lessThan(max(a,b),lo.xy-pad)) || any(greaterThan(min(a,b),hi.xy+pad))){
            node=jump;
            continue;
        }
        node++;
        if(header.b<.5) continue;
        vec4 v=iceEndpoint(pos+ivec2(3,0)), w=iceEndpoint(pos+ivec2(5,0));
        vec2 start=v.xy-slope*v.z, edge=w.xy-slope*w.z-start;
        float u=clamp(dot(origin-start,edge)/max(dot(edge,edge),1.e-10),0.,1.);
        float dist=length(origin-start-edge*u);
        float travel=mix(v.w,w.w,u);
        float e=power*(header.b/255.)*smoothstep(travel-.06,travel+.035,reach);
        float radius=.00085+.00185*header.b/255.;
        float width=sqrt(radius*radius+aa*aa);
        float core=exp2(-dist*dist/(width*width))*radius/width;
        float aura=exp2(-dist*dist/(.000098+aa*aa))*.010/(.010+aa);
        float signal=e*(core+.09*aura);
        if(signal>stroke.x) stroke=vec3(signal,e*aura,mix(v.z,w.z,u));
    }
}

vec3 iceEyewall(vec2 uv,vec2 offset,float t,float footprint,float gas,float veil,
              float day,out vec3 stroke,out vec2 emitter)
{
    stroke=vec3(0);
    emitter=uv;
    vec2 moment=vec2(0);
    vec2 texel=uv*vec2(4096,2048);
    vec4 cell=iceSystem(texel);
    vec2 q=(texel-cell.xy)/cell.z;
    vec2 dz=offset*vec2(4096,2048)/cell.z;
    q.y=q.y*cell.w+.12*q.x;
    dz.y=dz.y*cell.w+.12*dz.x;
    float r2=dot(q,q);
    if(r2>=3.24) return vec3(0);

    // Seven distinct cells ignite in succession around a dark eye.
    // No frame-dependent reseeding. 3000 slots tile the weather clock.
    vec3 timing=iceBurstTiming(cell.x,t);
    if(timing.z==0.) return vec3(0);
    float key=timing.x,time=timing.y,burst=timing.z;
    float az=iceSparkHash(key+3.)*ICE_TAU
             +iceSpin(cell.x)*ICE_TAU*fract(t/ICE_INNER_PERIOD);
    float fade=(1.-smoothstep(2.12,3.24,r2))*(1.-.39*day);
    float aa=clamp(.28*footprint*cell.w/cell.z,.00055,.035);
    vec3 light=vec3(0);
    for(int i=0;i<7;i++){
        float id=key+float(i)*37.;
        float age=time-(.105*float(i)+.095*iceSparkHash(id+1.));
        if(age<=0. || age>=.85) continue;
        float theta=az+iceSpin(cell.x)*(float(i)+.38*iceSparkHash(id+2.))*ICE_TAU/7.;
        vec2 radial=vec2(cos(theta),sin(theta));
        float radius=i==5 ? .86 : .46+.21*iceSparkHash(id+4.);
        vec2 local=q-radial*radius;
        vec2 delta=local+dz*.54;
        float d2=dot(delta,delta);
        if(d2>1.0) continue;
        float pulse=smoothstep(0.,.085,age)*exp2(-6.8*max(0.,age-.16));
        float echo=smoothstep(.27,.35,age)*exp2(-9.*max(0.,age-.395));
        float power=burst*(.48+.64*iceSparkHash(id+9.))*(pulse+.61*echo)
                    *(1.-smoothstep(.58,.85,age))*fade;
        if(i==5) power*=.44;
        // The cloud flashes first. Spread preferentially along the eyewall
        // and retain a weighted source position for in-cloud shadow rays.
        float across=dot(delta,radial);
        float band=.65*d2+.87*across*across;
        float body=smoothstep(.14,.78,.60*gas+.40*veil);
        vec3 flux=power*(1.-smoothstep(.68,1.,d2))*(
             vec3(3.1,2.97,4.05)*exp2(-132.*d2)
            +vec3(1.21,.99,2.34)*exp2(-22.*band)
            +vec3(.29,.24,.83)*exp2(-6.6*band));
        flux*=.50+.50*body;
        light+=flux;
        moment-=flux.b*vec2(local.x,(local.y-.12*local.x)/cell.w);
        power*=smoothstep(.075,.155,age)*.76;
        if(d2>.78 || power<.003) continue;
        float angle=theta+2.35*(iceSparkHash(id+5.)-.5);
        vec2 axis=vec2(cos(angle),sin(angle));
        mat2 frame=mat2(axis.x,-axis.y,axis.y,axis.x);
        float size=.94+.52*iceSparkHash(id+6.);
        if(i==5) size*=.68;
        int tree=min(11,int(12.*iceSparkHash(id+7.)));
        iceTree(tree,.5+(frame*local)/size,(frame*dz)/size,aa/size,
                smoothstep(.08,.32,age),power,stroke);
    }
    emitter+=moment*(cell.z/max(light.b,1.e-6))/vec2(4096,2048);
    return light;
}

vec3 iceFlash(vec2 uv,vec2 offset,float t,float footprint,float gas,float veil,
              float day,out vec3 stroke,out vec2 emitter)
{
    vec3 light=iceEyewall(uv,offset,t,footprint,gas,veil,day,stroke,emitter);
    // Two staggered schedules. Shift the entire lattice at each expiry,
    // then jitter each candidate independently. All times wrap at 4800 s.
    const vec2 grid=vec2(16,8);
    const vec2 dims=vec2(4096,2048);
    if(abs(uv.y-.5)>.43) return light;
    for(int k=0;k<2;k++){
        float tick=t/1.6+.5*float(k);
        float slot=2.*mod(floor(tick),3000.)+float(k);
        vec2 shift=vec2(iceSparkHash(slot+21.),iceSparkHash(slot+68.));
        vec2 tile=floor(uv*grid+shift);
        float index=mod(tile.x,grid.x)+grid.x*tile.y;
        float id=slot+137.*index+71.*iceSparkHash(slot+index);
        float age=fract(tick)*1.6-.72*iceSparkHash(id+1.);
        if(age<=0. || age>=.85 || iceSparkHash(id+2.)>.52) continue;
        vec2 jitter=vec2(iceSparkHash(id+3.),iceSparkHash(id+4.))-.5;
        vec2 center=(tile+.5+.42*jitter-shift)/grid;
        // Keep the unwrapped center for shadow rays crossing the meridian.
        // 69 texels of support fit inside the minimum 74-texel margin.
        float radius=46.+23.*iceSparkHash(id+5.);
        vec2 local=(uv-center)*dims/radius;
        float r2=dot(local,local);
        if(r2>=1.) continue;
        float cloud=.68*iceTracer(center,1.)+.32*iceWind(center).b;
        float strength=smoothstep(.32,.60,cloud)*(1.-smoothstep(.32,.40,abs(center.y-.5)));
        if(strength<.01) continue;
        float pulse=smoothstep(0.,.085,age)*exp2(-6.8*max(0.,age-.16));
        float echo=smoothstep(.27,.35,age)*exp2(-9.*max(0.,age-.395));
        float power=strength*(.60+.52*iceSparkHash(id+6.))*(pulse+.61*echo)
                   *(1.-smoothstep(.58,.85,age))*(1.-smoothstep(.60,1.,r2))*(1.-.39*day);
        vec2 dz=offset*dims/radius;
        vec2 delta=local+dz*.54;
        float d2=dot(delta,delta);
        vec3 flux=power*(.50+.50*smoothstep(.14,.78,.60*gas+.40*veil))
                 *(vec3(3.1,2.97,4.05)*exp2(-132.*d2)
                  +vec3(1.21,.99,2.34)*exp2(-22.*d2)
                  +vec3(.29,.24,.83)*exp2(-6.6*d2));
        light+=flux;
        emitter=mix(emitter,center,flux.b/max(light.b,1.e-6));
        power*=smoothstep(.075,.155,age)*.76;
        if(power<.003) continue;
        float angle=ICE_TAU*iceSparkHash(id+7.);
        vec2 axis=vec2(cos(angle),sin(angle));
        mat2 frame=mat2(axis.x,-axis.y,axis.y,axis.x);
        int tree=min(11,int(12.*iceSparkHash(id+8.)));
        iceTree(tree,.5+frame*local,frame*dz,clamp(.28*footprint/radius,.00055,.035),
                smoothstep(.08,.32,age),power,stroke);
    }
    return light*vec3(.69,.74,1.34);
}

vec3 iceChannel(vec3 stroke)
{
    return vec3(4.5,4.35,7.4)*stroke.x+vec3(.30,.15,1.04)*stroke.y;
}

// Deep deck at R=1. High clouds float 71 km above it. Trace both
// the line of sight and the light ray onto this shell for parallax
// and displaced shadows without a divergent tangent-plane offset.
vec2 iceCoordinates(vec3 n,vec3 pole,vec3 prime)
{
    return vec2(.5+atan(dot(n,cross(pole,prime)),dot(n,prime))/ICE_TAU,
                .5+asin(clamp(dot(n,pole),-1.,1.))/ICE_PI);
}

vec3 iceUpperHit(vec3 n,vec3 dir)
{
    const float r=1.0028;
    float c=dot(n,dir);
    return (n+dir*(sqrt(c*c+(r*r-1.))-c))/r;
}

float iceUpperMaterial(vec2 uv,float t,float footprint)
{
    // Condensation is anchored to the parent storm. Transport crystals
    // along its circulation instead of sliding the whole layer past it.
    vec3 wind=iceWind(uv);
    vec2 velocity=(wind.rg-.5)*vec2(12./4096.,12./2048.);
    float a=fract(t/16.+iceWeatherPhase(uv)), b=fract(a+.5);
    float w=smoothstep(0.,1.,abs(2.*a-1.));
    float density=mix(iceWind(uv-velocity*((a-.5)*10.)).b,
                      iceWind(uv-velocity*((b-.5)*10.)).b,w);
    // Identical detail on the view and sun paths keeps high cloud
    // parallax and the displaced shadow attached to one moving layer.
    if(footprint<.9){
        vec2 drift=(wind.rg-.5)*vec2(.026,.052);
        const vec2 veilAxis=vec2(39.,-9.);
        vec2 st=iceLayerCoords(uv,veilAxis)+vec2(.42,.17)+drift;
        vec2 windStep=iceLayerCoords(velocity,veilAxis)*10.;
        density+=.40*mix(iceParcel(st-windStep*(a-.5),10.*footprint).r,
                         iceParcel(st-windStep*(b-.5),10.*footprint).r,w);
    }
    return density;
}

float iceUpperDepth(vec3 n,vec3 pole,vec3 prime,float t,float lod,float footprint)
{
    vec2 uv=iceCoordinates(n,pole,prime);
    vec4 cell=iceSystem(uv*vec2(4096,2048));
    float r=length(iceLocal(uv,cell));
    IceTurn turn=iceTurn(r,cell,t);
    float density=iceUpperMaterial(iceMaterial(uv,cell,turn.a),t,footprint);
    if(turn.blend>0.)
        density=mix(density,iceUpperMaterial(iceMaterial(uv,cell,turn.b),t,footprint),turn.blend);
    // Open the high veil above the eye on both the solar and view rays.
    float cloud=smoothstep(.48,.87,density)*smoothstep(.275,.51,r);
    return mix(.012+.72*cloud*cloud,.045,smoothstep(2.,3.,lod));
}

#ifdef END_NATIVE_SKY
// A 46 km storm layer between the lower deck and the 71 km ice veil.
// All paths evaluate the same density, including the shadow on the deck.
float iceVaporMaterial(vec2 uv,float h,vec2 flow,float span,vec2 phase,vec4 cell,float lift)
{
    vec2 p=uv+flow*vec2(.0011,.0022)*(h-.42);
    // This pass fades before span=1.05. Its original global tracer LOD
    // stays at zero throughout, so skip the second atlas fetch.
    float cap=textureLod(endSkyAtlas,vec2(clamp(fract(p.x),.5/8192.,1.-.5/8192.),
                                         clamp(p.y,.001,.999)),0.).a;
    vec3 bank=iceParcel(iceLayerCoords(p,vec2(15.,-5.))+vec2(.13,.41),span*4.);
    vec2 whorl=vec2(-bank.b,bank.g)*vec2(.0022,.0044);
    vec2 st=iceLayerCoords(p,vec2(49.,17.))+whorl+vec2(.002,-.0015)*h+phase*vec2(.0007,.0014);
    float roll=iceParcel(st,span*13.).r;
    float humid=cap+.43*bank.r+.19*roll+.045*dot(phase,bank.gb);
    // The cavity widens with altitude. Evaluate in the ray sample's own
    // position so oblique rays hit the near wall before the deep deck.
    float r=length(iceLocal(p,cell))+.052*(cap-.48)+.032*bank.r;
    // Moving scallops let the silhouette track the same parcels as the wall.
    vec2 local=iceLocal(p,cell);
    vec2 dir=local*inversesqrt(max(dot(local,local),.0001));
    float notch=.034*dir.x*dir.y*2.+.017*dir.y*(3.-4.*dir.y*dir.y);
    float inner=.145+.22*h+notch+.014*sin(17.*h+4.*dir.x);
    float opening=smoothstep(inner-.048,inner+.054,r);
    float ridge=opening*(1.-smoothstep(.43,.66,r));
    humid+=.235*ridge+.28*lift;
    // Broken low banks feed rising towers. A thinner, laterally stretched
    // cap detaches from all but the strongest updrafts.
    float updraft=smoothstep(.35,.79,humid);
    // Sheltered low banks alternate with steep convective towers.
    float tower=smoothstep(.49,.74,humid+.24*bank.r+.16*roll);
    float ceiling=.105+.52*updraft+.35*tower+.10*roll;
    ceiling+=.055*dot(phase,bank.gb)*tower;
    float column=smoothstep(.34,.56,humid)*smoothstep(.01,.16,h)
                *(1.-smoothstep(ceiling-.16,ceiling+.09,h));
    float anvil=smoothstep(.49,.75,cap+.32*bank.r+.25*roll)
               *smoothstep(.55,.78,h)*(1.-smoothstep(.79,.99,h));
    return opening*min(1.,column+(.36+.54*tower)*anvil);
}

// Use the same local transform for view rays, sunlight and in-cloud
// lightning probes. The world-space ray and the planet stay unchanged.
float iceVapor(vec2 uv,float h,vec4 flow,float span,vec2 phase,vec4 cell,float lift,IceTurn turn)
{
    float a=iceVaporMaterial(iceMaterial(uv,cell,turn.a),h,flow.xy,span,phase,cell,lift);
    if(turn.blend<=0.) return a;
    float b=iceVaporMaterial(iceMaterial(uv,cell,turn.b),h,flow.zw,span,phase,cell,lift);
    return mix(a,b,turn.blend);
}

// Distance along a ray from radius 1 to 1+altitude, rationalized to
// preserve precision at small heights. Use tangential displacement in UV.
float iceShellStep(float cosine,float altitude)
{
    float delta=altitude*(2.+altitude);
    return delta/(sqrt(cosine*cosine+delta)+cosine);
}

vec3 iceStormVolume(vec3 base,vec2 uv,vec2 viewSlope,vec2 sunSlope,
                    float mu,float sun,float lat,float span,float t,
                    float sunlight,vec3 discharge,vec3 stroke,vec2 emitter,float bankLight,vec4 cell,vec4 storm,IceTurn turn)
{
    float fade=(1.-smoothstep(.48,1.05,span))*smoothstep(.11,.34,mu)
              *(1.-smoothstep(1.05,1.45,abs(lat)));
    vec3 channel=iceChannel(stroke);
    vec3 fallback=base+discharge*bankLight+channel*exp(-2.3*(1.-stroke.z));
    if(fade<.001 || (sun<=0. && discharge.b<.001 && stroke.x<.0001)) return fallback;
    float lineTau=0.;
    vec4 flow=vec4(iceWind(iceMaterial(uv,cell,turn.a)).rg-.5,0.,0.);
    if(turn.blend>0.) flow.zw=iceWind(iceMaterial(uv,cell,turn.b)).rg-.5;
    vec2 scale=vec2(1./(ICE_TAU*max(.12,cos(lat))),1./ICE_PI);
    const float height=.0018;
    float angle=ICE_TAU*t/24.;
    vec2 phase=vec2(cos(angle),sin(angle));
    vec2 eye=scale*viewSlope;
    vec2 solar=scale*sunSlope;
    float sunMu=max(.035,sun);
    float sigma=2.86+.90*storm.y;
    // Cast the base shadow from the illuminated side, independently of
    // the camera. Leave a blue skylight floor in the shadowed valleys.
    float depth=0.;
    if(sun>0.){
        for(int j=0;j<3;j++){
            float z=(float(j)+.5)/3.;
            vec2 q=uv+solar*iceShellStep(sunMu,z*height);
            depth+=iceVapor(q,z,flow,span,phase,cell,storm.z,turn);
        }
    }
    float deckLight=exp(-depth*sigma/(3.*sunMu));
    vec3 floorColor=base*mix(vec3(.24,.34,.45),vec3(1.),deckLight)+discharge*(.48*bankLight);
    vec3 radiance=vec3(0);
    float tr=1.;
    float forward=pow(clamp(-dot(viewSlope,sunSlope)-mu*sun,0.,1.),6.);
    // Integrate from the top down. Weight near and distant occluders
    // separately so projecting ledges can shade their own lower walls.
    for(int i=0;i<6;i++){
        float h=1.-(float(i)+.5)/6.;
        vec2 st=uv+eye*iceShellStep(mu,h*height);
        float density=iceVapor(st,h,flow,span,phase,cell,storm.z,turn);
        // Only vapor between this branch and the viewer hides the core.
        float optical=density*sigma/(6.*max(mu,.16));
        lineTau+=optical*clamp((1.-stroke.z)*6.-float(i),0.,1.);
        if(density<.001) continue;
        float dh=1.-h;
        float nearH=.19*dh, farH=.69*dh;
        float a=iceVapor(st+solar*iceShellStep(sunMu,nearH*height),h+nearH,flow,span,phase,cell,storm.z,turn);
        float b=iceVapor(st+solar*iceShellStep(sunMu,farH*height),h+farH,flow,span,phase,cell,storm.z,turn);
        float tau=sigma*dh*(.38*a+.62*b)/sunMu;
        float direct=exp(-tau);
        float scatter=1.-exp(-optical);
        float rim=forward*(1.-density)*direct;
        vec3 ambient=mix(vec3(.014,.041,.106),vec3(.080,.150,.258),h);
        vec3 silver=mix(vec3(.48,.65,.88),vec3(.88,.91,.99),1.-smoothstep(.02,.36,sun));
        // Two samples toward the buried emitter. Keep some diffuse fill
        // behind dense ridges, but let open paths light the facing walls.
        vec3 internal=vec3(0);
        if(discharge.b>.001){
            vec2 pathUV=emitter-st;
            float rise=.38-h;
            float nearBank=iceVapor(st+.12*pathUV,h+.12*rise,flow,span,phase,cell,storm.z,turn);
            float midBank=iceVapor(st+.48*pathUV,h+.48*rise,flow,span,phase,cell,storm.z,turn);
            float distanceLayers=length(vec3(pathUV/(scale*height),rise));
            float block=(.63*nearBank+.37*midBank)*min(3.6,1.35*distanceLayers);
            float spill=.24+1.34*exp(-block);
            internal=discharge*spill*(.45+1.48*exp2(-7.*rise*rise));
        }
        vec3 source=(ambient*(.64+.36*direct)+silver*(direct+.55*rim))*sunlight
                   +vec3(.0005,.0013,.002)+internal
                   +vec3(.34,.20,1.)*stroke.y*exp2(-10.*(h-stroke.z)*(h-stroke.z));
        radiance+=tr*scatter*source;
        tr*=1.-scatter;
    }
    return mix(fallback,floorColor*tr+radiance+channel*exp(-1.45*lineTau),fade);
}
#endif

// A recessed cloud sea and three progressively wider ledges. Trace
// downward from the nominal deck, preserving parallax at the cavity rim.
vec3 iceDepth(vec3 base,vec2 uv,vec2 offset,vec4 cell,float t,float day,
              vec2 sunSlope,float span,float core,float flash)
{
    if(core<.001) return base;
    mat2 rot=iceBacktrace(iceSpin(cell.x)*ICE_TAU*fract(t/48.),cell.w);
    vec2 deep=iceMaterial(uv-1.65*offset,cell,rot);
    float floorGas=iceTracer(deep,clamp(log2(max(1.,span)),0.,3.));
    float folds=iceParcel(iceLayerCoords(deep,vec2(24.,-7.)),span*7.).r;
    // Soft skylight scattered back down from the walls. The deepest
    // clear gaps receive less than the rolling banks on the floor.
    float banks=smoothstep(.025,.45,floorGas+.39*folds);
    vec3 sea=vec3(.014,.042,.105)*(.20+.65*day+flash*2.3)*(.13+.87*banks);
    sea+=vec3(.010,.025,.054)*banks*clamp(.52+1.7*folds,.08,1.);
    for(int j=0;j<3;j++){
        float k=float(j);
        vec2 p=uv-offset*(1.38-.48*k);
        vec2 q=iceLocal(p,cell);
        vec2 dir=q*inversesqrt(max(dot(q,q),1.e-7));
        vec2 st=iceMaterial(p,cell,rot);
        vec3 bank=iceParcel(iceLayerCoords(st,vec2(17.,5.))+k*.21,span*4.);
        float r=length(q)+.049*bank.r+.017*bank.g;
        float lip=.085+.044*k;
        float wall=smoothstep(lip-.028,lip+.026,r);
        float facing=max(0.,-dot(dir,sunSlope));
        float ridge=exp2(-650.*(r-lip)*(r-lip));
        float bounce=(.09+.065*ridge)*clamp(.75+bank.r-.45*bank.g,.15,1.45);
        vec3 shelf=vec3(.048,.105,.245)*(.07+bounce+.29*day+.22*facing*day)
                  +vec3(.32,.38,1.)*flash*(.22+.72*ridge);
        sea=mix(sea,shelf*(.46+.24*k)*(.83+bank.r+.47*ridge),wall);
    }
    return mix(base,sea,core);
}

// A large channel has its own propagation front and shares its burst
// vector with the diffuse illumination of nearby terrain.
void iceSuperbolt(vec3 n,vec3 east,vec2 uv,vec2 offset,float lat,float span,
                  float t,inout vec3 light,inout vec3 stroke,inout vec2 emitter)
{
    vec3 event=cam.endPhoto[6].xyz;
    float power=length(event);
    if(power<.001) return;
    vec3 source=event/power;
    if(dot(n,source)<.968) return;
    vec2 size=vec2(ICE_TAU*max(.12,cos(lat)),ICE_PI);
    vec2 delta=vec2(dot(source,east),dot(source,cross(n,east)));
    vec2 p=-delta/.265;
    float d2=dot(p,p);
    float slot=floor(t/32.);
    float age=mod(t,32.)-10.-5.*sin(slot*13.71);
    float wave=smoothstep(.0,.16,age-.34*sqrt(d2));
    vec3 flux=power*(vec3(3.4,3.1,5.8)*exp2(-130.*d2)
             +wave*vec3(.69,.52,1.86)*exp2(-10.*d2));
    light+=flux;
    emitter=mix(emitter,uv+delta/size,flux.b/max(.0001,light.b));
    float angle=slot*2.401;
    vec2 a=vec2(cos(angle),sin(angle));
    mat2 rot=mat2(a.x,-a.y,a.y,a.x);
    iceTree(int(mod(slot,12.)),.5+rot*p,rot*(offset*size/.265),
            clamp(span*.0016,.0005,.016),smoothstep(.09,.54,age),power*1.8,stroke);
}

vec3 iceSurface(vec3 n,vec3 ray,vec3 pole,vec3 light,float dx)
{
    // Set only the starting cloud longitude. The orbital basis and its
    // angular velocity remain unchanged, as do the moons and ring plane.
    vec3 reference=cam.endPhoto[4].yzw;
    const float phaseOffset=ICE_TAU*(866./4096.);
    vec3 prime=reference*cos(phaseOffset)+cross(pole,reference)*sin(phaseOffset);
    vec2 uv=iceCoordinates(n,pole,prime);
    float lat=(uv.y-.5)*ICE_PI;
    // Match the old cloud and discharge cadence across the 4800 s wrap.
    float t=mod(11.*cam.galaxyParams.y,4800.);
    float mu=clamp(dot(n,-ray),0.,1.);
    float incidence=dot(n,light);
    float footprint=dx*1304./max(.1,sqrt(mu)*cos(lat));
    float lod=clamp(log2(max(.7,footprint))-.55,0.,3.);
    float veil;
    vec2 slope;
    vec4 cell=iceSystem(uv*vec2(4096,2048));
    vec2 q=iceLocal(uv,cell);
    IceTurn turn=iceTurn(length(q),cell,t);
    float gas=iceCloud(iceMaterial(uv,cell,turn.a),t,footprint,veil,slope);
    slope=transpose(turn.a)*slope;
    if(turn.blend>0.){
        float otherVeil;
        vec2 otherSlope;
        float otherGas=iceCloud(iceMaterial(uv,cell,turn.b),t,footprint,otherVeil,otherSlope);
        gas=mix(gas,otherGas,turn.blend);
        veil=mix(veil,otherVeil,turn.blend);
        slope=mix(slope,transpose(turn.b)*otherSlope,turn.blend);
    }
    // Counter-flowing latitude jets, weaker inside the rotating walls.
    float bend=.012*sin(ICE_TAU*uv.x*5.+3.*lat)+.006*sin(ICE_TAU*uv.x*13.-6.*lat);
    float band=lat+bend+.018*(veil-.5);
    float shear=sin(34.*band);
    float turnTime=ICE_TAU*t/4800.;
    float curl=sin(ICE_TAU*uv.x*24.+92.*band+3.*shear+48.*turnTime);
    float wave=sin(ICE_TAU*uv.x*17.-65.*band+2.*curl-36.*turnTime);
    float jets=smoothstep(.48,1.1,length(q))*(1.-smoothstep(.65,1.25,abs(lat)));
    gas+=jets*(.075*shear+.034*curl+.023*wave+.036*sin(85.*band+wave));
    gas=mix(gas,.58,smoothstep(1.04,1.55,abs(lat)));
    vec4 storm=iceCyclone(q,cell,t,gas);
    gas=clamp(gas+.21*storm.y+.31*storm.z-.39*storm.x,0.,1.);
    vec2 outward=vec2(q.x+.12*q.y,q.y*cell.w);
    outward*=inversesqrt(max(dot(outward,outward),1.e-7));
    slope+=.34*storm.w*outward;

    // Linear-light deck. Strong red extinction in deep gas, neutral crests.
    float crest=smoothstep(.55,.87,gas+.10*(veil-.5));
    vec3 deep=mix(vec3(.003,.009,.036),vec3(.042,.118,.242),smoothstep(.14,.66,gas));
    vec3 cloud=mix(deep,vec3(.56,.72,.91),crest);
    float path=(.18+.82*(1.-gas))*(1.-.65*crest);
    vec3 absorption=exp(-vec3(.66,.24,.13)*path);
    vec3 top=iceUpperHit(n,-ray);
    float viewTau=iceUpperDepth(top,pole,prime,t,lod,footprint);
    float tr=exp(-viewTau/max(.095,dot(top,-ray)));
    float shade=1.;
    if(incidence>0.)
    {
        vec3 caster=iceUpperHit(n,light);
        float tau=iceUpperDepth(caster,pole,prime,t,lod,footprint);
        shade=exp(-tau/max(.075,dot(caster,light)));
    }
    float ring=iceRingShadow(n,pole,light,dx);
    float sun=max(incidence,0.);
    float day=sun/(.48+.52*sun);
    float diffuse=day*(.12+.88*ring)*(.15+.85*shade);
    vec3 east=cross(pole,n);
    east*=inversesqrt(max(dot(east,east),1.e-6));
    vec2 sunSlope=vec2(dot(light,east),dot(light,cross(n,east)));
    float relief=clamp(1.-1.65*dot(slope,sunSlope),.50,1.48);
    diffuse*=mix(relief,1.,smoothstep(1.04,1.55,abs(lat)));
    vec3 base=cloud*absorption*(1.16*diffuse+.005+.025*sun);
    base*=mix(vec3(1),vec3(.20,.31,.56),storm.x);
    vec2 viewSlope=vec2(dot(-ray,east),dot(-ray,cross(n,east)));
    const float shell=.0018*2.0018;
    vec2 offset=viewSlope*vec2(1./(ICE_TAU*max(.12,cos(lat))),1./ICE_PI)
               *(shell/(sqrt(mu*mu+shell)+mu));
    vec3 stroke;
    vec2 emitter;
    vec3 discharge=iceFlash(uv,offset,t,footprint,gas,veil,day,stroke,emitter);
    iceSuperbolt(n,east,uv,offset,lat,footprint,t,discharge,stroke,emitter);
    vec2 toward=(emitter-uv)*vec2(2.*cos(lat),1.);
    toward*=inversesqrt(max(dot(toward,toward),1.e-9));
    float age=mod(t+cell.x*.17,12.);
    float buried=smoothstep(.0,.13,age)*exp2(-7.*max(0.,age-.16))
                +.62*smoothstep(.34,.42,age)*exp2(-9.*max(0.,age-.46));
    float deepFlash=buried+.36*min(2.,discharge.b);
    base=iceDepth(base,uv,offset,cell,t,day,sunSlope,footprint,storm.x,deepFlash);
    discharge*=1.-.90*storm.x;
    discharge+=vec3(.28,.24,.94)*buried*exp2(-11.*dot(q,q));
    stroke.xy*=1.-.82*storm.x;
    float bankLight=(.085+.60*smoothstep(.24,.77,gas+.15*(veil-.5)))
                    *clamp(1.-2.4*dot(slope,toward),.38,1.65);
#ifdef END_NATIVE_SKY
    // Raised towers see the sun just before the lower deck.
    float crown=max(0.,incidence+.046)*smoothstep(-.046,.018,incidence);
    float sunlight=sqrt(max(sun,.55*crown))*(.12+.88*ring)*(.18+.82*shade);
    sunlight*=mix(1.,clamp(1.-.63*storm.w*dot(outward,sunSlope),.44,1.42),smoothstep(.04,.32,sun));
    base=iceStormVolume(base,uv,viewSlope,sunSlope,mu,max(sun,.55*crown),lat,footprint,t,sunlight,
                        discharge,stroke,emitter,bankLight,cell,storm,turn);
#else
    base+=discharge*bankLight+iceChannel(stroke)*exp(-2.3*(1.-stroke.z));
#endif
    // High clouds catch light just past the deep deck's terminator.
    float topSun=smoothstep(-.074,.03,dot(top,light))*max(0.,dot(top,light)+.074);
    float topRing=iceRingShadow(top*1.0028,pole,light,dx);
    float forward=pow(max(dot(ray,light),0.),8.);
    // Sunlight skims the high veil after the deep deck goes dark.
    // The thin sunward edge catches more light than the dense interior.
    float lowSun=1.-smoothstep(.035,.38,topSun);
    float edge=4.*tr*(1.-tr);
    vec3 tint=mix(vec3(.51,.68,.91),vec3(.83,.87,.97),lowSun);
    float silver=forward*(.37+.73*edge)+.24*lowSun*edge;
    vec3 high=tint*(.004+(.88+silver)*sqrt(topSun)*(.13+.87*topRing));
    base*=mix(vec3(1.),vec3(.83,.94,1.04),lowSun*(1.-crest)*day);
    high+=discharge*vec3(.35,.34,.56)*(.36+.91*bankLight);
    vec3 lit=mix(high,base,tr);
    lit+=vec3(.004,.012,.040)*(1.-smoothstep(-.19,.055,incidence))
          *(.16+.84*gas)*(1.-.94*storm.x);
    // Lift only the shaded annulus, with a smooth shoulder at flash peaks.
    float collar=smoothstep(.16,.42,length(q))*(1.-smoothstep(.83,1.40,length(q)));
    float shadow=1.-smoothstep(.015,.13,dot(lit,vec3(.213,.715,.072)));
    float cloudFill=smoothstep(.12,.82,gas+.16*veil-.31*dot(slope,sunSlope));
    lit+=vec3(.014,.033,.069)*collar*shadow*(.12+.88*cloudFill);
    float grazing=exp(-.052/max(.055,mu));
    vec3 haze=vec3(.048,.112,.245)*(.012+smoothstep(-.07,.44,incidence)*(.21+.79*ring));
    lit=mix(haze,lit,grazing);
    return lit;
}

// Low-discrepancy jitter within a polar cell. Orbital coordinates keep
// sparse aggregate highlights attached to lanes, never to screen pixels.
vec3 iceDustCell(vec2 id)
{
    vec3 h=fract(id.xyx*vec3(.1031,.11369,.13787));
    h+=dot(h,h.yzx+19.19);
    return fract((h.xxy+h.yzz)*h.zyx);
}

float iceDust(float az,float r,float width,float travel)
{
    vec2 grid=vec2(fract(az+travel)*1024.,r*160.);
    vec3 grain=iceDustCell(floor(grid));
    vec2 q=fract(grid)-(.25+.5*grain.xy);
    float size=.045+.095*grain.z;
    float blur=clamp(width*170.,.02,.28);
    return smoothstep(.87,1.,grain.z)*(1.-smoothstep(size*.3,size+blur,length(q)))
           *size/(size+blur);
}

vec3 iceRingLight(vec3 p,float r,vec3 ray,vec3 pole,vec3 light,
                  float width,float tr,float tau,vec3 background)
{
    // Inertial azimuth. Differential Kepler rotation in cycles per 4800s
    // loop, interpolated between two integer rates for seamless playback.
    vec3 ex=normalize(cross(pole,cam.endPhoto[2].yzw));
    float az=atan(dot(p,cross(pole,ex)),dot(p,ex))/ICE_TAU;
    float cycles=32.78/(r*sqrt(r));
    float t=cam.galaxyParams.y/4800.;
    float a=floor(cycles)*t;
    float blend=smoothstep(0.,1.,fract(cycles));
    vec2 coords=vec2(az*8.,(r-1.1)/1.55);
    float structure=mix(iceWind(coords+vec2(8.*a,0)).b,
                        iceWind(coords+vec2(8.*(a+t),0)).b,blend);
    float fine=1.-smoothstep(.00025,.003,width);
    float fluting=sin(ICE_TAU*(731.*r+.12*sin(671.*r)))*(1.-smoothstep(.00022,.00083,width));
    float hair=sin(ICE_TAU*1837.*r)*(1.-smoothstep(.00008,.00036,width));
    tau*=max(.25,1.+fine*(structure-.48)*.78+.07*fluting+.035*hair);
    // Break the uniform radial stripes into moving, filtered dust lanes.
    vec2 drift=vec2(az*6.,r*3.4);
    float dust=mix(iceParcel(drift+vec2(a*6.,0.),width*3482.).r,
                   iceParcel(drift+vec2((a+t)*6.,0.),width*3482.).r,blend);
    float gaps=.5+.5*sin(ICE_TAU*(128.*r+1.4*dust));
    tau*=clamp(.89+1.25*dust+.27*gaps*(1.-smoothstep(.001,.004,width)),.32,1.65);
    // Coarser, elongated aggregates remain resolved beyond the ice grains.
    // Longitude repeats exactly across the seam and the orbit clock wrap.
    vec2 lane=vec2(az*2.,r*.65);
    float clump=mix(iceParcel(lane+vec2(2.*a,0.),width*670.).r,
                    iceParcel(lane+vec2(2.*(a+t),0.),width*670.).r,blend);
    // Sparse, co-orbiting swarms break up continuous bright ribbons.
    // Blend optical depths across the two integer rates, not azimuths.
    vec2 swarm=vec2(az*3.,(r-1.1)*.37);
    float driftCloud=mix(iceWind(swarm+vec2(3.*a,0.)).b,
                         iceWind(swarm+vec2(3.*(a+t),0.)).b,blend);
    float packing=smoothstep(.20,.68,driftCloud+.61*clump+.20*dust);
    tau*=mix(.24,1.40,packing)*clamp(.98+1.6*clump+.62*dust,.37,1.58);
    float grains=0.;
    if(tr<.90 && width<.002)
        grains=mix(iceDust(az,r,width,a),iceDust(az,r,width,a+t),blend)
               *(1.-smoothstep(.40,.90,tr))*(1.-smoothstep(.0005,.002,width));
    float sunSide=dot(light,pole);
    float eyeSide=dot(-ray,pole);
    float mu=max(abs(eyeSide),.025);
    float muS=max(abs(sunSide),.012);
    float path=tau/mu;
    float transmit=exp(-path);
    // Single scattering in a slab, accounting for self-shadowing on
    // both faces. Use the removable limit for equal path lengths.
    float stellar=tau/muS;
    float reflectance=(1.-exp(-path-stellar))*muS/(mu+muS);
    float through=abs(path-stellar)<.001 ? path*exp(-.5*(path+stellar))
        : path*(exp(-stellar)-transmit)/(path-stellar);
    float scatter=sunSide*eyeSide>0.?reflectance:through;
    float proj=max(0.,dot(-p,light));
    float clear=smoothstep(.995,1.005,length(p+light*proj));
    float fwd=pow(max(0.,dot(ray,light)),14.);
    vec3 frost=mix(vec3(.18,.215,.29),vec3(.64,.75,.85),
                   smoothstep(.02,.55,tau)*(.70+.30*packing));
    // Reflected light from the planet reaches the inner rim, including
    // parts in eclipse. Thin dust lanes scatter more light toward the sun.
    float planetPhase=smoothstep(-.45,.95,dot(p/r,light));
    vec3 bounce=vec3(.042,.110,.19)*planetPhase/(r*r);
    float dustForward=fwd*(.76+1.18*exp(-tau*6.));
    vec3 source=frost*(clear*(scatter*(.68+dustForward)+grains*.29)
                       +(.009+bounce)*(1.-transmit));
    source+=vec3(.43,.68,1.)*clear*(grains*.35+scatter*.27*fwd);
    return background*transmit+source;
}

// Fictional satellite at 5.33 R, 0.087 R radius, on a tilted orbit.
// Its angular phase is measured against the tracking frame, not screen UV.
vec3 iceMoon(vec3 sky,vec3 ray,vec3 center,vec3 pole,vec3 light,float px)
{
    float a=cam.historyParams.w*ICE_TAU;
    float bearing=atan(sin(a),cos(.27)*cos(a));
    vec3 eq=normalize(-center+pole*dot(center,pole));
    vec3 east=cross(pole,eq);
    vec3 x=eq*cos(bearing)-east*sin(bearing);
    vec3 y=cross(pole,x);
    float angle=1.64-ICE_TAU*cam.galaxyParams.y/2400.;
    vec3 orbit=5.33*(x*cos(angle)+(y*cos(.23)+pole*sin(.23))*sin(angle));
    vec3 moon=center+orbit;
    float z=dot(ray,moon);
    vec3 nearVec=ray*z-moon;
    const float radius=.087;
    float d=length(nearVec);
    float aa=max(.00001,px*z*.60);
    if(z<=0. || d>radius+aa) return sky;
    vec3 m=normalize(nearVec-ray*sqrt(max(0.,radius*radius-d*d)));
    float shadow=smoothstep(.99,1.01,length(orbit+light*max(0.,dot(-orbit,light))));
    vec2 uv=iceCoordinates(m,pole,x);
    float rock=iceTracer(uv,3.);
    float relief=.67+.52*rock+.15*iceWind(uv).b;
    float shine=.045*max(0.,dot(m,-normalize(orbit)));
    vec3 color=relief*(vec3(.38,.36,.33)*max(dot(m,light),0.)*shadow
                      +vec3(.36,.65,.8)*shine+.0006);
    return mix(sky,color,1.-smoothstep(radius-aa,radius+aa,d));
}

// A thin foreground population on either side of the main ring.
vec3 iceFragments(vec3 col,vec3 ray,vec3 center,vec3 pole,vec3 light,
                  float den,float surface,float px)
{
    vec3 ex=normalize(cross(pole,cam.endPhoto[2].yzw));
    for(int i=0;i<2;i++){
        float h=i==0 ? -.009 : .014;
        float travel=(dot(center,pole)+h)/den;
        if(travel<=0. || travel>min(surface,1.15)) continue;
        vec3 p=travel*ray-center-pole*h;
        float r=length(p);
        if(r<1.19 || r>2.15) continue;
        float count=i==0 ? 640. : 1280.;
        float az=atan(dot(p,cross(pole,ex)),dot(p,ex))/ICE_TAU;
        float warped=r*96.+.62*sin(ICE_TAU*az*9.+r*9.)+.21*sin(ICE_TAU*az*31.);
        float row=floor(warped);
        float speed=round(32.78/pow((row+.5)/96.,1.5));
        vec2 grid=vec2(fract(az+speed*cam.galaxyParams.y/4800.)*count+iceDustCell(vec2(row,4.)).x,warped);
        vec3 id=iceDustCell(floor(grid));
        if(id.z<.91-.075*sin(az*ICE_TAU*7.+row*.29)) continue;
        vec2 d=(fract(grid)-(.26+.48*id.xy))*vec2(ICE_TAU*r/count,1./96.);
        float size=(.00026+.00135*id.y*id.y)*(i==0 ? 1. : .57);
        float blur=px*travel/max(.12,abs(den));
        vec2 q=d/size;
        float shape=max(length(q*vec2(.84,1.13)),abs(.94*q.x+.68*q.y));
        float mask=(1.-smoothstep(.75,1.+blur/size,shape))*size/(size+blur);
        if(mask<=.001) continue;
        float depth=iceLaneDepth(r,blur);
        float clear=smoothstep(.99,1.01,length(p+light*max(0.,dot(-p,light))));
        vec3 normal=normalize(-ray+(p/r)*floor(q.y*3.+.5)/3.+cross(pole,p/r)*floor(q.x*3.+.5)/3.);
        float face=max(0.,dot(normal,light));
        vec3 rock=mix(vec3(.026,.042,.078),vec3(.48,.62,.76),clear*face)*(.54+.46*id.x);
        col=mix(col,rock,mask*smoothstep(.018,.17,depth));
    }
    return col;
}

// Integrate the near arc in distance along the ray. Fixed altitude
// samples split into separate outlines at grazing angles.
vec3 iceAurora(vec3 ray,vec3 center,vec3 pole,vec3 light,float z,float impact,float px)
{
    const float bottom=1.004, top=1.022;
    if(z<=0. || impact>=top) return vec3(0);
    float enter=z-sqrt(max(0.,top*top-impact*impact));
    float leave=z-sqrt(max(0.,bottom*bottom-impact*impact));
    vec3 p=enter*ray-center;
    float path=leave-enter;
    vec3 axis=normalize(.58*pole+.815*cam.endPhoto[4].yzw);
    // Conservative rejection before the more expensive filament samples.
    float a=dot(axis,p), b=a+path*dot(axis,ray);
    if(max(abs(a),abs(b))<.84 || min(a,b)>.996*top || max(a,b)<-.996*top) return vec3(0);
    if(dot(p,light)+min(0.,path*dot(ray,light))>.025*top) return vec3(0);
    vec3 side=normalize(cross(axis,pole));
    vec3 north=cross(axis,side);
    float t=ICE_TAU*cam.galaxyParams.y/4800.;
    vec3 glow=vec3(0);
    float stepLen=path/14.;
    for(int j=0;j<14;j++){
        vec3 pos=p+ray*((float(j)+.5)*stepLen);
        float r=length(pos);
        float h=clamp((r-bottom)/(top-bottom),0.,1.);
        vec3 n=pos/r;
        float lat=abs(dot(axis,n));
        float night=1.-smoothstep(-.115,.025,dot(n,light));
        if(lat<.84 || lat>.996 || night<.001) continue;
        float lon=atan(dot(n,side),dot(n,north));
        float fold=sin(7.*lon+48.*t+1.23*sin(11.*lon-37.*t));
        float oval=.929+.014*fold+.009*sin(3.*lon+23.*t)+.005*h;
        float band=(lat-oval)/.011;
        float curtain=exp2(-band*band);
        float coherence=1.-smoothstep(.002,.012,stepLen+px*enter);
        float threads=.63+coherence*(.24*sin(83.*lon+4.*fold+76.*t)
                                      +.11*sin(151.*lon-97.*t));
        float envelope=smoothstep(.0,.20,h)*(1.-smoothstep(.26,1.,h));
        float patches=.58+.42*sin(9.*lon+2.4*fold-29.*t);
        glow+=mix(vec3(.026,.81,.72),vec3(.37,.18,.82),smoothstep(.26,.94,h))
             *curtain*night*threads*envelope*patches;
    }
    return glow*(.53/14.)*(1.-exp(-path*54.));
}

// Sparse near-orbit fragments. Ray/sphere intersections with faceted
// surfaces and distinct orbit radii. Occlude the disk only on the near arc.
vec3 iceDebris(vec3 col,vec3 ray,vec3 center,vec3 pole,vec3 light,float surface,float px)
{
    vec3 ex=normalize(cross(pole,cam.endPhoto[2].yzw));
    vec3 ey=cross(pole,ex);
    float nearest=surface;
    for(int i=0;i<9;i++){
        vec3 seed=iceDustCell(vec2(float(i)+3.,71.));
        float radius=1.084+.145*seed.x;
        float phase=ICE_TAU*(seed.y-round(32.78/pow(radius,1.5))*cam.galaxyParams.y/4800.);
        vec3 orbit=radius*(ex*cos(phase)+ey*sin(phase));
        orbit+=pole*((seed.z-.5)*.32*sin(phase+seed.x*9.));
        vec3 pos=center+orbit;
        float d=dot(pos,ray);
        if(d<=0. || d>=nearest) continue;
        vec3 delta=d*ray-pos;
        float size=.0012+.0048*seed.z*seed.z;
        float impact=length(delta);
        float aa=max(.000001,px*d*.65);
        if(impact>size+aa) continue;
        vec3 n=(delta-ray*sqrt(max(0.,size*size-impact*impact)))/size;
        float noise=iceDustCell(floor(vec2(dot(n,ex),dot(n,ey))*5.)+seed.xy*13.).x;
        vec3 facet=normalize(floor(n*4.+.5)+.38*(noise-.5));
        float clear=smoothstep(.99,1.01,length(orbit+light*max(0.,-dot(orbit,light))));
        float sun=clear*max(0.,dot(facet,light));
        vec3 rock=(vec3(.018,.039,.085)+vec3(.5,.59,.70)*sun)*(.46+.64*noise);
        float mask=1.-smoothstep(size-aa,size+aa,impact+size*.13*(noise-.5));
        col=mix(col,rock,mask*min(1.,size/aa));
        nearest=d;
    }
    return col;
}

vec3 endSkyRadiance(vec3 ray,float pixelAngle,bool direct)
{
    float px=max(pixelAngle,1.e-7);
    vec3 center=cam.endBody[6].xyz/cam.endBody[6].w;
    vec3 pole=cam.endPhoto[3].yzw;
    vec3 light=cam.endSun.xyz;
    float z=dot(ray,center);
    vec3 nearPoint=z*ray-center;
    float impact=length(nearPoint);
    // Limb coverage depends on projected impact, not the distance to the
    // nearest clouds. At low altitude those distances differ by over 10x.
    float dx=max(.00001,px*max(z,0.));
    float coverage=z>0. ? 1.-smoothstep(1.-.55*dx,1.+.55*dx,impact) : 0.;
    vec3 col=vec3(0);
    if(coverage<1.)
    {
        col=iceSpace(ray,px,direct);
        // Eye adaptation close to the sunlit crescent. Leave solar radiance intact.
        float dusk=smoothstep(-.13,.5,dot(nearPoint,light));
        float glare=smoothstep(.38,.98,dot(ray,light));
        float limbGlare=z>0. ? dusk*exp(-max(0.,impact-1.)*17.) : 0.;
        if(length(ray-light)>max(.004,4.*px))
            col*=1.-.89*max(glare,limbGlare);
        col=iceMoon(col,ray,center,pole,light,px);
    }
    float tSurface=z-sqrt(max(0.,1.-impact*impact));
    if(coverage>0.)
    {
        vec3 n=normalize(tSurface*ray-center);
        float cloudFootprint=max(.000001,px*tSurface);
        col=mix(col,iceSurface(n,ray,pole,light,cloudFootprint),coverage);
    }
    // Optical path in a thin spherical atmosphere, with the far half
    // hidden by the opaque deck. No glow added to the observer's air.
    if(z>0. && impact<1.008)
    {
        float h=max(0.,impact-1.);
        float path=sqrt(max(0.,1.016064-impact*impact))-sqrt(max(0.,1.-impact*impact));
        path*=mix(2.,1.,coverage)*exp(-h*370.);
        float sunlit=smoothstep(-.12,.5,dot(nearPoint,light));
        vec3 transmission=exp(-path*vec3(2.2,3.7,5.1));
        vec3 scatter=vec3(.21,.39,.71)*(.004+sunlit*(.54+.46*max(0.,dot(ray,light))));
        col=col*transmission+scatter*(1.-transmission);
    }
    col+=iceAurora(ray,center,pole,light,z,impact,px);
    // Draw near rings over the disk, far rings only beyond its silhouette.
    float den=dot(ray,pole);
    if(abs(den)>1e-6)
    {
        float tr=dot(center,pole)/den;
        if(tr>0.)
        {
            vec3 p=tr*ray-center;
            float r=length(p);
            // Project the pixel onto the radial axis rather than using
            // the maximum stretch of the entire ring plane in both axes.
            float tilt=dot(p,ray)/(max(r,.001)*den);
            float width=px*tr*sqrt(1.+tilt*tilt);
            float tau=iceLaneDepth(r,width);
            if(tau>0.)
            {
                float visibility=tr<tSurface ? 1. : 1.-coverage;
                col=mix(col,iceRingLight(p,r,ray,pole,light,width,tr,tau,col),visibility);
            }
        }
        col=iceFragments(col,ray,center,pole,light,den,coverage>.5?tSurface:10.,px);
    }
    if(direct) col=iceDebris(col,ray,center,pole,light,coverage>.5?tSurface:10.,px);
    return col;
}
#endif
