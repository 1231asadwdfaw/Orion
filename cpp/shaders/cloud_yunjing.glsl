// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Orion Yunjing V16 + V10 Cumulus Tower Geometry (thermal advection + tangent eddy folding).
// World positions in metres, advected formation coordinates in kilometres.
// The view, froxel light, reflection and shadow passes share this density.
#ifndef CLOUD_V10_TOWER_OPT
#define CLOUD_V10_TOWER_OPT 1
#endif
// 2026-12-29 Batch 2: Mip-mapped thermal 3D fetch + skip shadow/far (>22 km) sub-pixel eddy folding.
// Rollback: set CLOUD_YJ_PERF_OPT 0.
#ifndef CLOUD_YJ_PERF_OPT
#define CLOUD_YJ_PERF_OPT 1
#endif
float yjTower(vec2 xz, vec2 uv, float tileKm, float range, inout float h,
              float support, bool shadow, NcCloudParams p, sampler2D field, sampler3D cells) {
 float kind11=cam.ueCloudA.x, width=cam.ueCloudA.y;
 float depth=p.thickness*.001, clock9=p.timeSec*p.convectionSpeed/1.6;
 float convection8=kind11==5.?1.25:1.39;
 float profileCurve=p.profileCurve, cohesion9=cam.ueCloudB.y;
 float coverage=p.coverage, erosion=p.erosionStrength, detailContrast=p.detailContrast;
 bool storm=kind11==5.;

 float scale=clamp(width/5.,.64,1.45);

 // Mip selection follows projected voxel size. Keep broad lobes sharp
 // beyond the range where individual wisps become subpixel.
 // The two macro bands resolve about 50 and 20 metres per texel.
 // Preserve their separate footprints and use the cheaper simple shadow LOD.
 float lod=shadow?0.:clamp(log2(max(1.,range/(16.*scale))),0.,2.);
 float mip=shadow?1.:max(0.,lod-.93);
#ifdef NC_MARCH_DENSITY_PRECOMPUTE
 // Bound fine erosion by the projected ray footprint, preserving large lobes.
 if(!shadow)lod=max(lod,clamp(log2(max(1.,range*1000.*p.rayFootprint/(22.*scale))),0.,2.));
#endif
 float life=0.;
 if(clock9>0.){
   float phase=dot(xz,vec2(.81,-.52))+depth*1.8;
   life=smoothstep(0.,12.,clock9)*(.5+.5*cos(phase+clock9*(.055+.014/depth)));
 }
 float z=h*(1.+.22*life);
 // Regional variations follow the advected weather map.
 float region=sin(dot(xz,vec2(.26,.14))+.81)*cos(dot(xz,vec2(-.094,.233)));
 z*=1.04+.145*region;
#if ORION_CLOUD_V31
 if(storm&&support<.08&&z<.28)return 0.;
#else
 if(storm&&support<.27&&z<.43)return 0.;
#endif
 if(z>=1.||support<.02)return 0.;
 vec3 q=vec3(xz.x,h*depth-clock9*.004,xz.y)/scale;
 vec2 wind=windDirXZ();
 float crown=smoothstep(.06,.66,z);
 q.xz-=wind*(.26*crown+.44*smoothstep(.53,.94,h));
#if ORION_CLOUD_V31
 vec2 across30=vec2(-wind.y,wind.x);
 float bend30=z*(1.-z);
 q.xz+=across30*(.95*region*bend30+.15*crown);
 q.y+=.21*region*(.4+crown);
#endif
 // Turn the coarse field off the vertical axis so lobes cannot stack
 // directly above one another. Advect the base and the crown together.
 vec3 axis=vec3(.8*q.x+.6*q.z,q.y,-.6*q.x+.8*q.z);
 axis.yz=mat2(.8,-.6,.6,.8)*axis.yz;
 vec4 coarse=textureLod(cells,axis*.157+.219,mip);
 vec4 billow=textureLod(cells,q.zxy*.39+.12*(coarse.rgb-.5),shadow?1.:lod);
 float lobes=(coarse.a-.25)*.34+(billow.a-.29)*.17;
 float disturb=(.52-coarse.r)*.32+(.52-billow.r)*.20;
 float lift=(.66+.34*crown)*min(1.12,convection8)*lobes+disturb;
 // The original weather footprint remains an upper bound for skipping.
 // Offset the inner column with height, with broad shoulders at the base.
 vec2 bend=(wind*(.12-.64*crown)+.98*(coarse.gb-.5)+.31*(billow.gb-.5))*scale;
 // Keep exact parallax for primary rays, approximate the much wider
 // light cone from the centre sample without another weather lookup.
#if CLOUD_V10_TOWER_OPT
#if ORION_CLOUD_V31
 float warped=support;
 if(storm){
    vec2 shear30=wind*(.18-.91*crown)+across30*(coarse.a-.36)*(.55+1.3*crown);
    warped=textureLod(field,uv+(.82*bend+scale*shear30)/tileKm,0.).r;
 }
#else
 float warped=(shadow||!storm)?support:textureLod(field,uv+bend/tileKm,0.).r;
#endif
#else
 float warped=shadow?support:textureLod(field,uv+bend/tileKm,0.).r;
#endif
#if ORION_CLOUD_V31
 float core=mix(support,warped,.62);
 float roll30=.48*(coarse.a-.32)+.33*(.50-billow.g)+.19*(.5-coarse.b);
 if(storm)core+=.14*roll30;
#else
 float core=mix(support,warped,.81);
#endif
 // Feather the central tower before the weaker shelf mask begins.
#if ORION_CLOUD_V31
 float towerMask=smoothstep(storm?.21:.055,storm?.64:.42,mix(support,core,.62));
#else
 float towerMask=smoothstep(storm?.32:.055,storm?.65:.42,mix(support,core,.34));
#endif
 float baseSpread=mix(1.02,.90,smoothstep(.04,.55,z));
 // Rounded condensation surface. Adapt the lower-cloud mammatus term
 // from cloud_neural_core.glsl, using the Cells blue and plume channels.
 float floorZ=.014+.05*(.5-billow.g);
 if(storm){
   float low=1.-smoothstep(.08,.43,z);
   float skirt=smoothstep(.36,.76,core);
   float mam=(.55-coarse.b*(.68+.32*coarse.b))*.16*skirt;
   floorZ+=.045+mam+.095*(1.-skirt)-.071*billow.a;
   baseSpread+=low*(.08+.10*coarse.a);
   baseSpread-=.18*(1.-smoothstep(.0,.16,z));
 }
 float body=core*baseSpread-(storm?.72:.49)-(.15+.07*profileCurve)*z*z;
 body+=lift+.096*cohesion9+.30*(coverage-.68)-.10*life;
 float top=(storm?.77:.67)+lift*.61+.32*(core-.74);
 body=min(body,(top-z)*1.35);
 body=min(body,mix(-.19,.48,towerMask));
 if(storm){
   // Thin the perimeter continuously. The underside rises into the wall.
   body-=.13*(1.-smoothstep(.0,.24,z))*(1.-towerMask);
   body+=.057*(coarse.a+billow.a-.42)*(1.-crown);
   // A stable altitude per weather cell gently bends the downwind shelf.
   float capZ=z+.055*(coarse.g-.5)+.043*(billow.r-.5);
   float shelf=smoothstep(.49,.71,capZ)*(1.-smoothstep(.79,.97,capZ));
   float wing=min(.52,mix(support,warped,.32))-.235+.23*lift-(1.-shelf)*1.03;
   wing-=.058*region;
#if ORION_CLOUD_V31
   float edge30=1.-smoothstep(.39,.88,core);
   float height30=z+.14*roll30+.09*(coarse.g-.5);
   float bulge30=1.-smoothstep(.04,.36,abs(height30-.34));
   body+=edge30*(.14*bulge30-.074-.17*smoothstep(.31,.72,height30))+.105*roll30;
   wing+=.11*roll30-.075*(1.-smoothstep(.3,.69,core));
   float top30=1.-smoothstep(.70,.94,height30);
   wing-=.14*(1.-top30);
   float joint30=max(0.,.14-abs(body-wing));
   body=max(body,wing)+1.78*joint30*joint30;
   floorZ+=.055*edge30+.054*(billow.b-.5);
#else
   body=max(body,wing);
#endif
 }
#if CLOUD_V10_TOWER_OPT
 if(!storm){
    // V10 Cumulus Congestus: cross-wind advected thermals + tangent boundary eddy folding.
#if CLOUD_YJ_PERF_OPT
    vec3 thermal=textureLod(cells,axis.zxy*.245+.19*coarse.gbr,shadow?1.:max(0.,lod-.5)).rgb;
#else
    vec3 thermal=textureLod(cells,axis.zxy*.245+.19*coarse.gbr,0.).rgb;
#endif
    vec3 curl=2.*(thermal-.5);

    float neck=smoothstep(.08,.62,z);
    float crown16=smoothstep(.24,.82,z);
    vec2 cross16=vec2(-wind.y,wind.x);
    float shear16=dot(curl.xz,vec2(.46,-.34))+.58*region;

    vec2 shift=(wind*(.24-.81*neck-.49*crown16)+1.8*(coarse.gb-.5)+.76*curl.xz+cross16*(.17-neck)*shear16)*scale;
    float advected=textureLod(field,uv+shift/tileKm,0.).r;
    core=mix(support,advected,.75);
    float edge=1.-smoothstep(.26,.78,core);
    float rolls=.54*(.5-coarse.r)+.36*(.5-billow.r)+.28*(.5-thermal.y);
    float plume=.58*lift+.70*rolls;
    floorZ=clamp(.08+.074*edge+.064*region+.17*(billow.g-.5)+.095*curl.x-.13*plume,.005,.32);
#if ORION_CLOUD_V24
    float shoulder24=smoothstep(.08,.41,z)*(1.-smoothstep(.62,.86,z));
    float cap24=clamp((thermal.g-billow.r)*.55+(coarse.b-coarse.r)*.45,-.42,.42);
    floorZ+=.047*cap24;
    float height=.35+.105*cap24*shoulder24+.48*smoothstep(.24,.86,core)+.54*plume-.08*life+.052*curl.x;
#else
    float height=.35+.48*smoothstep(.24,.86,core)+.54*plume-.08*life+.052*curl.x;
#endif
    float rel=(z-floorZ)/max(.18,height-floorZ);
    float roundEdge=pow(abs(clamp(2.*rel-1.,-1.,1.)),2.);
    float shoulder=.13*exp(-16.*(rel-.27)*(rel-.27));
    body=core-.51+.092*cohesion9+.30*(coverage-.68)+plume+shoulder;
    body-=(.14+.18*neck)*roundEdge+.20*neck+.11*life;
    body=min(body,1.4*(height-z));
    body=min(body,(z-floorZ)*2.);

    float apron16=smoothstep(.04,.27,rel)*(1.-smoothstep(.29,.62,rel));
    float recess16=crown16*(.086+.089*edge+.080*curl.z);
#if ORION_CLOUD_V31
    float edge16=.64*(mix(support,core,.48)-.145)+.31*rolls+.057*apron16-recess16;
    float rim30=(1.-smoothstep(.36,.8,core))*smoothstep(.09,.34,rel);
    body+=rim30*(.17*roll30-.11*smoothstep(.44,.96,rel));
#else
    float edge16=.65*(support-.135)+.27*rolls+.052*apron16-recess16;
#endif
    body+=.036*apron16-.045*crown16*(.78+curl.x);
    float join16=max(0.,.105-abs(body-edge16));
    body=min(body,edge16)-join16*join16*2.381;

    // Fold the plume boundary along a local tangent. Keep its core unchanged.
#if CLOUD_YJ_PERF_OPT
    if(!shadow && range < 22.0 && body>-.12 && body<.32){
#else
    if(body>-.12 && body<.32){
#endif
#if ORION_CLOUD_V24
        float shell=(1.-smoothstep(16.,22.,range))*(1.-smoothstep(.07,.32,body))*smoothstep(-.12,-.035,body);
#else
        float shell=(1.-smoothstep(.07,.32,body))*smoothstep(-.12,-.035,body);
#endif
        vec3 eddy=axis.zxy*.64+.19*curl.yzx+.12*billow.bgr;
        float spin=clock9*.54+3.2*thermal.g+1.6*coarse.r;
        vec2 orbit=vec2(cos(spin),sin(spin));
        eddy.yz+=.066*orbit;
        vec4 pocket=textureLod(cells,eddy,shadow?1.:lod);
        float fold=.57*(.5-pocket.r)+.26*(pocket.a-.34)+.17*(.5-pocket.b);
#ifdef YJ_RIM_CAPTURE
        if(!shadow) {
            float ridge20=dot(pocket.gb-.5,orbit);
            yjFold20=shell*(.76*fold+.26*ridge20+.12*dot(curl.xz,orbit));
        }
#endif
        float rim15=smoothstep(.16,.68,rel);
        float curl15=dot(curl.xz,vec2(.6,-.4));
        body+=shell*(.30*fold+.042*curl15*(rim15-.42)
             +.034*(1.-rim15)*smoothstep(.18,.61,support)
             +.047*rim15*(thermal.y-billow.b));
#if ORION_CLOUD_V24
        body-=.027*roundEdge*neck*shell;
#else
        body-=.027*roundEdge*neck;
#endif
        floorZ+=.043*shell*(pocket.g-.5);
        q.xz+=shell*(.17*(pocket.gb-.5)+.045*orbit);
    }
    h=clamp(rel,0.,1.);
 }
#endif
 if(body<-.11)return 0.;
#if ORION_CLOUD_V31
#ifdef YJ_RIM_CAPTURE
 if(!shadow){
    float face31=.45*(billow.g-billow.r)+.36*(coarse.a-coarse.b)+.19*(billow.b-coarse.r);
    float skin31=smoothstep(.045,.25,body);
    yjFold20+=skin31*clamp(face31*.81+.38*roll30,-.24,.24);
 }
#endif
#endif
 // As in Dynamic simpleMode, omit sub-voxel erosion on light rays.
 if(!shadow && body<.42){
 vec3 f=textureLod(cells,q*.94+coarse.rgb*.14,min(2.25,.45+lod)).rgb;
 float ridge=.52-dot(f,vec3(.55,.29,.16));
#if ORION_CLOUD_V31
 float far30=smoothstep(5.5,15.,range);
 ridge=mix(ridge,.72*ridge+.28*roll30,far30);
#endif
 // Transfer unresolved fine erosion to the remaining middle band.
#if ORION_CLOUD_V31
 ridge+=smoothstep(8.,24.,range)*(.51*(billow.g-billow.r)+.26*(coarse.b-coarse.r)+.32*roll30);
#else
 ridge+=smoothstep(8.,24.,range)*(.62*(billow.g-billow.r)+.32*(coarse.b-coarse.r));
#endif
#if ORION_CLOUD_V24
 body+=.062*(billow.a-.29)*smoothstep(6.,14.,range)*(1.-smoothstep(.18,.42,body));
#endif
 body+=ridge*(.27+.29*erosion)*detailContrast*(1.-.48*cohesion9);
 }
#if ORION_CLOUD_V31
 float floorFade=smoothstep(floorZ,floorZ+(storm?.175:.105),z);
 if(storm){
    float skirt30=smoothstep(.08,.42,support);
    floorFade*=mix(skirt30,1.,smoothstep(.28,.52,z));
 }
#else
 float floorFade=smoothstep(floorZ,floorZ+(storm?.14:.096),z);
#endif
 return 3.7*smoothstep(0.,.255,body)*floorFade*(1.-smoothstep(.88,1.,z))
        *smoothstep(.02,.29,support);
}

// The two footprints are independent. In overlaps, give the taller profile
// priority and let satellites fill the base without tracing a second tower.
float yjDensity(vec3 pos,vec3 eye,float mip,bool shadow,NcCloudParams p,
                sampler2D field,sampler3D formation,sampler3D cells,out float h,out float skip) {
    skip=0.;
    h=ncHeight01(pos,eye,p);
    if(h<=0.||h>=1.)return 0.;
    vec2 column=pos.xz-ncWindOffsetXZ(p.timeSec);
    float tile=NC_WEATHER_TILE*p.weatherScale;
    vec2 uv=column/tile+.5;
#if ORION_CLOUD_V31
    if(cam.ueCloudA.x==5.){
        float rise30=smoothstep(.055,.79,h);
        vec2 wind30=windDirXZ();
        uv+=(wind30*(170.-680.*rise30)+vec2(-wind30.y,wind30.x)*290.*rise30)/tile;
    }else if(cam.ueCloudA.x==4.){
#else
    if(cam.ueCloudA.x==4.){
#endif
        float cap=smoothstep(.30,.82,h);
        float shoulder=smoothstep(.03,.33,h)*(1.-cap);
        uv+=(vec2(440.,350.)*cap-vec2(71.,160.)*shoulder)/tile;
    }
    vec4 mask=textureLod(field,uv,0.);
    skip=mask.a;
    float smallDepth=min(p.thickness,1000.*cam.ueCloudB.z);
    float smallH=h*p.thickness/smallDepth;
    float small=smallH<1.?mask.g:0.;
    float large=mask.r;
    if(max(large,small)<=.001)return 0.;
    // Reuse the wispy reach / top-height controls. Shrink only within the
    // original footprints so the weather map's empty-space skips stay valid.
    // Each layer tapers at its own altitude, including satellites under towers.
    vec2 trim=1.-clamp(cam.cloudDetailParams.zw,0.,1.);
    if(any(greaterThan(trim,vec2(0.)))){
        vec2 supportPair=vec2(large,small);
        vec2 rim=1.-smoothstep(vec2(.14),vec2(.85),supportPair);
        vec2 crown=smoothstep(vec2(.26),vec2(.94),vec2(h,smallH));
        supportPair=max(vec2(0.),supportPair-.26*trim.x*rim
                        -.62*trim.y*crown*(.65+.35*rim));
        large=supportPair.x;
        small=supportPair.y;
        if(max(large,small)<=.001)return 0.;
    }
    float kind=cam.ueCloudA.x;
    float distanceM=length(pos-eye);
    float big=0.;
    bool tower=kind==4.||kind==5.;
    if(tower && large>.001){
        float towerH=h;
        float shape=yjTower(column*.001,uv,tile*.001,distanceM*.001,towerH,large,shadow,p,field,cells);
        float fade=1.-smoothstep(.72,1.,distanceM/ncEffectiveViewDistance(p));
        big=shape*.001*(ncResolveSigmaT(p,column)/.026)*fade*(shadow?1.:smoothstep(45.,260.,distanceM));
        if(big>0.)h=towerH;
        if(small<=.001||big>.0036)return big;
    }
    bool satellite=tower||small>large;
    float support=satellite?small:large;
    if(support<=.001)return big;
    float thickness=satellite?smallDepth:p.thickness;
    float localH=satellite?smallH:h;
    float clock=p.timeSec*p.convectionSpeed/1.6;
    float phase=dot(column*.001,vec2(.81,-.52))+1.45*sin(dot(column*.001,vec2(.36,.89)))+thickness*.0018;
    float dry=smoothstep(0.,12.,clock)*(.5+.5*cos(phase+clock*(.055+14./max(700.,thickness))));
    p.thickness=thickness*(1.-.46*dry);
    if(localH*thickness>=p.thickness)return big;
    p.coverage=clamp(p.coverage+.14+.36*(support-.55)-.25*dry,.05,.96);
    p.noiseScale*=4.8/(satellite?cam.ueCloudA.z:cam.ueCloudA.y);
#ifdef YJ_RIM_CAPTURE
    float towerFold20=yjFold20;
    yjFold20=0.;
#endif
    float localHeight,unusedSkip;
    float rho=dynamicSampleDensity(pos,eye,mip,shadow,p,field,formation,cells,localHeight
#ifdef NC_MARCH_WEATHER_REUSE
        ,unusedSkip
#endif
    );
    float margin=mix(.37,.19,cam.ueCloudB.y);
    rho*=smoothstep(.015,margin,support-.31*localHeight*localHeight);
#ifdef YJ_RIM_CAPTURE
    // Preserve the dominant tower in overlaps. Satellites use the same
    // density as before, without inheriting the large cloud's folds.
    if(tower) yjFold20=towerFold20*big/max(.000001,big+rho);
    else if(satellite) yjFold20=0.;
#endif
    if(rho>big)h=localHeight;
    return max(rho,big);
}
