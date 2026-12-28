// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Shared SSS for K2-SunB (sun/sky) and K2-Loc-NEE (local lights & translucent handoff).
// Distances in blocks. All coefficients are artistic, not measured materials.
#ifndef ORION_LOCAL_SSS_GLSL
#define ORION_LOCAL_SSS_GLSL
#ifndef ORION_SSS_S163_OPT
#define ORION_SSS_S163_OPT 1
#endif
float sssPhase(float c)
{
    // Two HG lobes, normalized to a unit spherical mean before limiting.
    c=clamp(c,-1.0,1.0);
    vec2 q=inversesqrt(vec2(1.1444-0.76*c,1.0625+0.50*c));
    return min(2.4,dot(q*q*q,vec2(0.74*0.8556,0.26*0.9375)));
}
float sssDensity(vec3 p)
{
    return 1.0+0.10*sin(dot(p,vec3(3.7,1.1,2.3)))*sin(dot(p,vec3(-2.1,4.1,1.6)));
}
float sssSkinWeight(float glassAlpha,float parallaxTravel)
{
    if(parallaxTravel>0.0 || glassAlpha<=0.60 || glassAlpha>=0.92) return 0.0;
    return smoothstep(160.0/255.0,224.0/255.0,glassAlpha);
}

uint sssClass(uint word)
{
    uint code=(word>>6u)&31u;
    if((word&60u)!=0u) return code==23u?2u:code==22u?4u:0u;
    return code<=8u?code:0u;
}
vec3 sssLength(uint id)
{
    if(id==1u) return vec3(0.68,0.82,0.96); // snow: cool diffusion
    if(id==2u) return vec3(0.95,0.52,0.22); // wax / candle / honeycomb
    if(id==3u) return vec3(0.62,0.34,0.20); // mushroom / fungus
    if(id==4u) return vec3(0.64,0.28,0.96); // amethyst
    if(id==5u) return vec3(0.58,0.90,1.20); // ice / packed_ice / blue_ice
    if(id==6u) return vec3(0.45,0.98,0.36); // slime
    if(id==7u) return vec3(1.10,0.56,0.16); // honey
    if(id==8u) return vec3(0.022,0.048,0.015); // leaves / plants
    if(id==9u) return vec3(0.095,0.038,0.020); // entity skin
    return vec3(0.62,0.44,0.30); // generic LabPBR
}
float sssDefaultStrength(uint id)
{
    if(id==1u) return 0.52; // snow
    if(id==2u) return 0.66; // wax
    if(id==3u) return 0.46; // mushroom
    if(id==4u) return 0.49; // amethyst
    if(id==5u) return 0.55; // ice
    if(id==6u) return 0.61; // slime
    if(id==7u) return 0.67; // honey
    if(id==8u) return 0.49; // foliage
    if(id==9u) return 0.52; // skin
    return 0.0;
}

float sssStrength(uint id,float skinW,float lab)
{
    float base=sssDefaultStrength(id)*(id==9u?skinW:1.0);
    return max(base,0.82*smoothstep(0.02,0.75,lab));
}

float sssDistanceWeight(float d) { return 1.0-smoothstep(16.0,40.0,d); }
float sssLampFade(float d) { return 1.0-smoothstep(10.0,16.0,d); }

vec3 sssChromaTint(uint id,vec3 albedo)
{
    vec3 a=clamp(albedo,vec3(0.02),vec3(1.0));
    if(id==1u) return mix(a,vec3(0.84,0.93,1.0),0.14); // snow: subtle cool scatter
    if(id==5u) return mix(a,vec3(0.68,0.88,1.0),0.18); // ice: cool cyan-blue
    if(id==2u) return mix(a,vec3(1.0,0.74,0.38),0.17); // wax: warm amber
    if(id==3u) return mix(a,vec3(1.0,0.68,0.46),0.13); // mushroom: warm brown-red
    if(id==4u) return mix(a,vec3(0.78,0.46,1.0),0.19); // amethyst: violet
    if(id==6u) return mix(a,vec3(0.56,1.0,0.44),0.17); // slime: gel green
    if(id==7u) return mix(a,vec3(1.0,0.74,0.20),0.19); // honey: golden amber
    if(id==9u) return mix(a,vec3(1.0,0.44,0.28),0.23); // skin: warm hemoglobin red
    if(id==8u) return mix(a,vec3(0.72,1.0,0.42),0.12); // foliage: bright leaf green
    return pow(max(a,vec3(1.0e-3)),vec3(0.66,0.75,0.84));
}

// Smooth seam falloff where an SSS block touches an adjacent non-SSS opaque block.
// Continuous (1.0) across air and neighboring SSS blocks; fades gently near solid non-SSS seams.
float sssEdgeSeamBlend(vec3 p,vec3 faceN,uint id)
{
    // LabPBR-only materials share class zero with ordinary walls. Do not
    // paint a dark grid on them when the voxel map lacks a material ID.
    if(id>=8u) return 1.0;
    vec3 an=abs(faceN);
    vec3 t1=an.x>0.5?vec3(0,1,0):vec3(1,0,0);
    vec3 t2=an.z>0.5?vec3(0,1,0):vec3(0,0,1);
    vec3 cellF=floor(p-faceN*0.004);
    ivec3 cell=ivec3(cellF);
    float u1=clamp(dot(p-cellF,t1),0.0,1.0);
    float u2=clamp(dot(p-cellF,t2),0.0,1.0);
    // Use the closest seam, so two perpendicular seams cannot multiply to black.
    vec2 edge=min(vec2(u1,u2),1.0-vec2(u1,u2));
    float w=0.32;
    float nearest=w;
    if(edge.x<w)
    {
        uint a=vliReadSourceVoxel(cell+ivec3(t1)*(u1<0.5?-1:1));
        if((a&3u)==1u && sssClass(a)==0u) nearest=edge.x;
    }
    if(edge.y<nearest)
    {
        uint a=vliReadSourceVoxel(cell+ivec3(t2)*(u2<0.5?-1:1));
        if((a&3u)==1u && sssClass(a)==0u) nearest=edge.y;
    }
    return smoothstep(0.0,w,nearest);
}

// Lateral samples can cross a coplanar join, but never borrow radiance
// from air or an unrelated material. Only the centre casts a visibility ray.
vec3 sssSideResponse(vec3 q,vec3 n,vec3 l,ivec3 cell,uint id,vec3 invMfp,
                     ivec3 lampCell,bool hasLampCell,vec3 fallback)
{
    ivec3 start=ivec3(floor(q-n*0.004));
    if(any(notEqual(start,cell)) && !sssMatchingCell(vliReadSourceVoxel(start),id,0u))
        return fallback;
    bool blocked;
    float d=sssMediumDepth(q,l,start,id,0u,lampCell,hasLampCell,7.5,blocked);
    return blocked ? vec3(0) : exp(-d*invMfp);
}

vec3 sssResponse(float depth,vec3 invMfp,vec3 p,vec3 n,vec3 l,bool solid,float dist,
                 uint id,ivec3 lampCell,bool hasLampCell)
{
    vec3 t=exp(-depth*invMfp);
    float nearWeight=1.0-smoothstep(10.0,24.0,dist);
    if(solid && nearWeight>0.0)
    {
        ivec3 cell=ivec3(floor(p-n*0.004));
        vec3 offset=0.19*(l-n*dot(n,l));
        if(dot(offset,offset)>1e-5)
        {
            vec3 a=sssSideResponse(p+offset,n,l,cell,id,invMfp,lampCell,hasLampCell,t);
            vec3 b=sssSideResponse(p-offset,n,l,cell,id,invMfp,lampCell,hasLampCell,t);
            t=mix(t,0.5*(a+b),0.42*nearWeight);
        }
    }
    return mix(t,sqrt(t),0.23);
}

#if !defined(ORION_K2I_COMPOSE_COMPUTE) && !defined(ORION_K2_INDIRECT_COMPOSE_ONLY)
vec3 sssSunEval(vec3 hitPos,vec3 shadingN,vec3 geomN,vec3 eyeDir,vec3 sunDir,
                vec3 albedo,float metallic,float lab,float glassAlpha,float parallaxTravel,
                float wet,float dist,vec3 sunTransmission,vec3 sunRadiance,vec3 ambientRadiance,bool trueSss)
{
    if(metallic>=0.5 || dot(geomN,geomN)<0.5) return vec3(0);
#if ORION_SSS_S163_OPT
    const bool sssCanSun = (sunDir.y>0.02) && (any(greaterThan(sunTransmission,vec3(0))) || dist<40.0);
    const bool sssCanAmb = trueSss && (dist<40.0);
    if(!sssCanSun && !sssCanAmb) return vec3(0);
#endif
    vec3 gn=normalize(geomN);
    float skinW=sssSkinWeight(glassAlpha,parallaxTravel);
    uint word=(skinW>0.01)?0u:vliReadSourceVoxel(ivec3(floor(hitPos-gn*0.004)));
    uint id=(skinW>0.01)?9u:sssClass(word);
    // LabPBR B describes scattering strength, not the shape or thickness of
    // the medium. A slab and a full block can share exactly the same texel.
    const bool surfaceOnly = id == 0u;
    if(surfaceOnly && lab<=0.02) return vec3(0);
    if(surfaceOnly) id=10u;
    float strength=sssStrength(id,skinW,lab);
    if(strength<=1e-4) return vec3(0);
    vec3 faceN=((word&3u)==1u && id!=8u && id!=9u)?vptDominantBlockFaceNormal(gn):gn;
    float seam=((word&3u)==1u && id!=8u && id!=9u)?sssEdgeSeamBlend(hitPos,faceN,id):1.0;
    vec3 tint=sssChromaTint(id,albedo);
    vec3 result=vec3(0);
    if(sunDir.y>0.02)
    {
        vec3 sssL=normalize(sunDir);
        float rawNoL=dot(shadingN,sssL);
#if ORION_SSS_S163_OPT
        bool sunRadValid = false;
        vec3 effSunRad = vec3(0.0);
#endif
        // 1) Smooth wrapped diffusion bridging lit face -> shadow terminator
        if(any(greaterThan(sunTransmission,vec3(0))))
        {
            float wrap=0.52*strength;
            float wrapNoL=clamp((rawNoL+wrap)/((1.0+wrap)*(1.0+wrap)),0.0,1.0);
            float wrapGain=max(wrapNoL-max(rawNoL,0.0),0.0);
            float sssViewFwd=pow(clamp(dot(eyeDir,sssL),0.0,1.0),3.0);
            float backLift=(1.0-smoothstep(-0.55,0.35,rawNoL))*sssViewFwd*strength*0.24;
#if ORION_SSS_S163_OPT
            effSunRad = getTimeDrivenSkyLightColor() *
                3.2 *
                getTimeDrivenSkyLightRadianceScale() *
                c3CloudSunTransmittance(hitPos + sssL * 0.001, sssL);
            sunRadValid = true;
            result+=effSunRad*sunTransmission*tint*((wrapGain*0.72+backLift)*(1.0-metallic)*seam);
#else
            result+=sunRadiance*sunTransmission*tint*((wrapGain*0.72+backLift)*(1.0-metallic)*seam);
#endif
        }
        // 2) True backlit thickness transmission (works even on self-shadowed back faces)
        float distFade=sssDistanceWeight(dist);
        bool solid=(word&3u)==1u && id!=8u && id!=9u;
        float backAng=1.0-smoothstep(-0.42,0.28,rawNoL);
        if(solid) backAng*=smoothstep(0.0,0.14,-dot(faceN,sssL));
        if(!surfaceOnly && distFade>0.0 && backAng>0.0)
        {
            float thickness=0.0;
            bool blocked=false;
            if(solid)
            {
                thickness=sssMediumDepth(hitPos,sssL,ivec3(floor(hitPos-faceN*0.004)),id,0u,
                                         ivec3(0),false,7.5,blocked);
            }
            else
            {
                float nominal=id==8u?0.015:id==9u?0.045:id==2u?0.095:0.070;
                thickness=nominal/max(-dot(faceN,sssL),0.28);
            }
            if(!blocked)
            {
                vec3 mfp=sssLength(id)*mix(1.0,1.18,wet);
                vec3 invMfp=sssDensity(hitPos)/mfp;
                vec3 trans=exp(-thickness*invMfp);
                if(max(trans.r,max(trans.g,trans.b))>=0.02)
                {
                    rayQueryEXT sq;
                    rayQueryInitializeEXT(sq,topLevelAS,gl_RayFlagsOpaqueEXT|gl_RayFlagsTerminateOnFirstHitEXT,
                                          0xcfu,hitPos+sssL*(thickness+0.004),0.003,sssL,48.0);
                    while(rayQueryProceedEXT(sq)) {}
                    if(rayQueryGetIntersectionTypeEXT(sq,true)==gl_RayQueryCommittedIntersectionNoneEXT)
                    {
                        vec3 response=sssResponse(thickness,invMfp,hitPos,faceN,sssL,solid,dist,id,ivec3(0),false)
                            *smoothstep(0.02,0.06,max(trans.r,max(trans.g,trans.b)));
                        float phase=min(1.35,0.45+0.55*sssPhase(dot(eyeDir,sssL)));
                        vec3 filterColor=mix(vec3(1),sunTransmission,
                            smoothstep(0.0,0.10,max(sunTransmission.r,max(sunTransmission.g,sunTransmission.b))));
#if ORION_SSS_S163_OPT
                        if(!sunRadValid)
                        {
                            effSunRad = getTimeDrivenSkyLightColor() *
                                3.2 *
                                getTimeDrivenSkyLightRadianceScale() *
                                c3CloudSunTransmittance(hitPos + sssL * 0.001, sssL);
                            sunRadValid = true;
                        }
                        result+=effSunRad*filterColor*tint*response*(0.48*strength*distFade*backAng*phase*seam*(1.0-metallic));
#else
                        result+=sunRadiance*filterColor*tint*response*(0.48*strength*distFade*backAng*phase*seam*(1.0-metallic));
#endif
                    }
                }
            }
        }
    }
    // 3) Soft ambient subsurface fill in shadows when True SSS mode is active
    if(trueSss && dist<40.0)
    {
        float ambFade=sssDistanceWeight(dist);
#if ORION_SSS_S163_OPT
        result+=getSurfaceAmbientRadiance()*tint*(0.15*strength*seam*ambFade*(1.0-metallic));
#else
        result+=ambientRadiance*tint*(0.15*strength*seam*ambFade*(1.0-metallic));
#endif
    }
    return result;
}
#endif

#if defined(ORION_K2_DIRECT_LOCAL_STAGE) && !defined(ORION_K2_LOC_GLOSSY_ONLY)
struct SssLamp { vec3 p; vec3 power; float score; bool moving; };
#if ORION_SSS_S163_OPT
SssLamp sssPickLampPreloaded(vec3 p,vec3 n,uint base,uint count,uint dyn,out SssLamp second)
{
    SssLamp best=SssLamp(vec3(0),vec3(0),0.0,false);
    second=best;
    for(uint k=0u;k<count+dyn;++k)
    {
        vec3 pos,tint;
        float level;
        uint kind;
        bool moving=k>=count;
        if(moving)
        {
            DynamicLightRecord rec=dynamicLights.lights[k-count];
            pos=rec.worldPosEmission.xyz;
            level=rec.worldPosEmission.w;
            kind=rec.meta.x;
            tint=dynamicLightColor(kind,rec.meta.y)*dynamicLightIntensity();
        }
        else
        {
            uvec4 item=vptLightGridBuffer.slots[base+k];
            kind=(item.y>>16u)&31u;
            level=float((item.y>>21u)&15u);
            pos=vec3(ivec3(int(item.x),int(item.y&65535u)-32768,int(item.z)))+0.5;
            tint=vliDecodeEmitterColor(kind);
        }
        vec3 delta=pos-p;
        float dist2=dot(delta,delta);
        if(dist2>=256.0 || dist2<0.0004) continue;
        float d=sqrt(dist2);
        float ndl=dot(n,delta/d);
        if(ndl>=0.35 || level<=0.0 || d>=vptLocalLightRange(kind,level)) continue;
        vec3 power=tint*(3.2*LOCAL_LIGHT_ENERGY_SCALE*localLightIntensity()*
            localLightProfileBrightness(kind,level)*vptLocalLightDistanceAttenuation(d)*
            vptLocalLightRangeFade(d,kind,level)*sssLampFade(d));
        float score=dot(power,vec3(0.25,0.6,0.15))*(1.0-smoothstep(-0.35,0.35,ndl));
        if(score>best.score)
        {
            second=best;
            best=SssLamp(pos,power,score,moving);
        }
        else if(score>second.score) second=SssLamp(pos,power,score,moving);
    }
    return best;
}
#endif

SssLamp sssPickLamp(vec3 p,vec3 n,out SssLamp second)
{
    SssLamp best=SssLamp(vec3(0),vec3(0),0.0,false);
    second=best;
    uint base=0u, count=0u;
#if VPT_LOCAL_LIGHT_GRID
    ivec3 cell=ivec3(floor(p*0.25))-ivec3(vptLightGridBuffer.header.xyz);
    if(vptLightGridBuffer.header.w!=0u && all(greaterThanEqual(cell,ivec3(0))) &&
       all(lessThan(cell,ivec3(40,20,40))))
    {
        uint idx=uint(cell.y*1600+cell.z*40+cell.x);
        base=idx*32u;
        count=min(4u,vptLightGridBuffer.cellMeta[idx].x);
    }
#endif
    uint dyn=min(dynamicLights.header.x,2u);
    for(uint k=0u;k<count+dyn;++k)
    {
        vec3 pos,tint;
        float level;
        uint kind;
        bool moving=k>=count;
        if(moving)
        {
            DynamicLightRecord rec=dynamicLights.lights[k-count];
            pos=rec.worldPosEmission.xyz;
            level=rec.worldPosEmission.w;
            kind=rec.meta.x;
            tint=dynamicLightColor(kind,rec.meta.y)*dynamicLightIntensity();
        }
        else
        {
            uvec4 item=vptLightGridBuffer.slots[base+k];
            kind=(item.y>>16u)&31u;
            level=float((item.y>>21u)&15u);
            pos=vec3(ivec3(int(item.x),int(item.y&65535u)-32768,int(item.z)))+0.5;
            tint=vliDecodeEmitterColor(kind);
        }
        vec3 delta=pos-p;
        float dist2=dot(delta,delta);
        if(dist2>=256.0 || dist2<0.0004) continue;
        float d=sqrt(dist2);
        float ndl=dot(n,delta/d);
        if(ndl>=0.35 || level<=0.0 || d>=vptLocalLightRange(kind,level)) continue;
        vec3 power=tint*(3.2*LOCAL_LIGHT_ENERGY_SCALE*localLightIntensity()*
            localLightProfileBrightness(kind,level)*vptLocalLightDistanceAttenuation(d)*
            vptLocalLightRangeFade(d,kind,level)*sssLampFade(d));
        float score=dot(power,vec3(0.25,0.6,0.15))*(1.0-smoothstep(-0.35,0.35,ndl));
        if(score>best.score)
        {
            second=best;
            best=SssLamp(pos,power,score,moving);
        }
        else if(score>second.score) second=SssLamp(pos,power,score,moving);
    }
    return best;
}

bool sssVisible(vec3 origin,SssLamp lamp)
{
    vec3 v=lamp.p-origin;
    float d=length(v);
    if(d<=0.006) return true;
    float t=lamp.moving?d:vptEmitterVoxelEntryDistance(origin,lamp.p,ivec3(floor(lamp.p)));
    if(t<0.0) return all(equal(floor(origin),floor(lamp.p)));
    if(t<=0.006) return true;
    rayQueryEXT q;
    rayQueryInitializeEXT(q,topLevelAS,gl_RayFlagsOpaqueEXT|gl_RayFlagsTerminateOnFirstHitEXT,
                           0xcfu,origin,0.002,v/d,t-0.002);
    while(rayQueryProceedEXT(q)) {}
    return rayQueryGetIntersectionTypeEXT(q,true)==gl_RayQueryCommittedIntersectionNoneEXT;
}

vec3 sssLampResponse(SssLamp lamp,vec3 p,vec3 n,vec3 eyeDir,uint id,
                     bool solid,vec3 invMfp,float dist)
{
    vec3 delta=lamp.p-p;
    float lampDist=length(delta);
    vec3 l=delta/max(lampDist,1e-5);
    float ndl=dot(n,l);
    float wrapBack=1.0-smoothstep(-0.35,0.35,ndl);
    float depth;
    vec3 origin=p+n*0.006;
    if(solid)
    {
        // Keep visibility tied to the real exit. Fade through the tangent
        // instead of switching from a full chord to a bright shallow layer.
        if(ndl<0.0)
        {
            bool blocked;
            depth=sssMediumDepth(p,l,ivec3(floor(p-n*0.004)),id,0u,
                                 ivec3(floor(lamp.p)),!lamp.moving,7.5,blocked);
            if(blocked) return vec3(0);
            origin=p+l*(depth+0.003);
        }
        else depth=mix(0.28,0.10,smoothstep(0.0,0.35,ndl));
        wrapBack*=smoothstep(0.0,0.12,abs(ndl));
    }
    else
    {
        float nominal=id==8u?0.014:id==9u?0.042:id==2u?0.095:0.068;
        depth=nominal/max(-ndl,0.28);
        origin=p+l*(depth+0.003);
    }
    if(depth>=lampDist || wrapBack<=1e-4) return vec3(0);
    float opticalDepth=depth*min(invMfp.r,min(invMfp.g,invMfp.b));
    if(opticalDepth>=5.3 || !sssVisible(origin,lamp)) return vec3(0);
    vec3 response=sssResponse(depth,invMfp,p,n,l,solid && ndl<0.0,dist,id,ivec3(floor(lamp.p)),!lamp.moving);
    float phase=min(1.25,0.48+0.48*sssPhase(dot(eyeDir,l)));
    return lamp.power*response*(wrapBack*phase*(1.0-smoothstep(4.2,5.3,opticalDepth)));
}

vec3 sssLocal(vec3 direct,vec3 p,vec3 n,vec3 eyeDir,vec3 color,float lab,
              bool leaf,float skinW,float wet,float dist)
{
    if(dist>=40.0 || dot(n,n)<0.5) return direct;
#if ORION_SSS_S163_OPT
    uint lgBase=0u, lgCount=0u;
#if VPT_LOCAL_LIGHT_GRID
    ivec3 lgCell=ivec3(floor(p*0.25))-ivec3(vptLightGridBuffer.header.xyz);
    if(vptLightGridBuffer.header.w!=0u && all(greaterThanEqual(lgCell,ivec3(0))) &&
       all(lessThan(lgCell,ivec3(40,20,40))))
    {
        uint lgIdx=uint(lgCell.y*1600+lgCell.z*40+lgCell.x);
        lgBase=lgIdx*32u;
        lgCount=min(4u,vptLightGridBuffer.cellMeta[lgIdx].x);
    }
#endif
    uint lgDyn=min(dynamicLights.header.x,2u);
    if(lab<=0.02 && (lgCount+lgDyn)==0u) return direct;
#endif
    n=normalize(n);
    uint word=(skinW>0.01 || leaf)?0u:vliReadSourceVoxel(ivec3(floor(p-n*0.004)));
    uint id=(skinW>0.01)?9u:(leaf?8u:sssClass(word));
    if(id==0u)
    {
        // Reuse shadowed irradiance for unclassified LabPBR surfaces.
        // A guessed exit point can land in the lamp voxel on just one side
        // of a slab, bypassing visibility and producing a hard diagonal.
        if(lab<=0.02) return direct;
        float gain=0.16*sssStrength(10u,0.0,lab)*sssDistanceWeight(dist);
        return direct + direct*sssChromaTint(10u,color)*gain;
    }
#if ORION_SSS_S163_OPT
    if((lgCount+lgDyn)==0u) return direct;
#endif
    bool solid=(word&3u)==1u && id!=8u && id!=9u;
    if(solid) n=vptDominantBlockFaceNormal(n);
    SssLamp second;
#if ORION_SSS_S163_OPT
    SssLamp first=sssPickLampPreloaded(p,n,lgBase,lgCount,lgDyn,second);
#else
    SssLamp first=sssPickLamp(p,n,second);
#endif
    if(first.score<=1e-6) return direct;
    vec3 invMfp=sssDensity(p)/(sssLength(id)*mix(1.0,1.18,wet));
    vec3 scatter=sssLampResponse(first,p,n,eyeDir,id,solid,invMfp,dist);
    // Blend comparable lights, with an independently shadowed backup nearby.
    float nearWeight=1.0-smoothstep(12.0,24.0,dist);
    if(nearWeight>0.0 && second.score>1e-6)
    {
        bool occluded=all(lessThanEqual(scatter,vec3(0)));
        float ratio=second.score/first.score;
        float weight=nearWeight*(occluded?1.0:smoothstep(0.12,0.85,ratio));
        if(weight>0.0)
        {
            vec3 other=sssLampResponse(second,p,n,eyeDir,id,solid,invMfp,dist);
            if(occluded) scatter=other*weight;
            else if(any(greaterThan(other,vec3(0))))
                scatter=mix(scatter,other,weight*ratio/(1.0+ratio));
        }
    }
    float seam=solid?sssEdgeSeamBlend(p,n,id):1.0;
    return direct+scatter*sssChromaTint(id,color)*
        (sssStrength(id,skinW,lab)*seam*sssDistanceWeight(dist));
}
#endif

#if defined(ORION_K2I_COMPOSE_COMPUTE) || defined(ORION_K2_INDIRECT_COMPOSE_ONLY)
// Full-rate, deterministic local-light volumetric SSS for translucent ice / slime / honey.
// Runs in K2-I-Compose AFTER sparseRadianceScale and AFTER ptLandingRecords.d snapshot,
// avoiding 30% sparse flicker, 1/rate amplification, and glass_optics frost-blur blowup.
vec3 sssGlassVolumeLocal(vec3 exitPos,vec3 exitDir,vec3 eyeDir,vec3 gDye,uint gProf,float gLen,float camDist)
{
    if(gProf<2u || gProf>4u || camDist>=40.0) return vec3(0);
    float fade=sssDistanceWeight(camDist);
    if(fade<=0.0) return vec3(0);
    float exitLenSq=dot(exitDir,exitDir);
    vec3 eDir=(exitLenSq>1e-8)?(exitDir*inversesqrt(exitLenSq)):eyeDir;
    // Step back inside the translucent slab from the exact exit point (jitter-stable).
    vec3 p=exitPos-eDir*min(0.32,min(gLen*0.45,max(camDist*0.5,0.05)));
    fade*=sssVolumeFade(p,-eDir,gProf);
    if(fade<=0.0) return vec3(0);
    float detail=1.0-smoothstep(16.0,28.0,camDist);
    uint id=gProf+3u; // 2->5 ice, 3->6 slime, 4->7 honey
    vec3 mfp=sssLength(id);
    float dens=sssDensity(p);
    vec3 tint=sssChromaTint(id,mix(gDye,vec3(1.0),0.22));
    float subW=getTransparentProfileSubsurfaceWeight(int(gProf));
    vec3 removed=clamp(vec3(1.0)-gDye,vec3(0.10),vec3(0.90));

    uint base=0u, count=0u;
#if VPT_LOCAL_LIGHT_GRID
    ivec3 cell=ivec3(floor(p*0.25))-ivec3(vptLightGridBuffer.header.xyz);
    if(vptLightGridBuffer.header.w!=0u && all(greaterThanEqual(cell,ivec3(0))) &&
       all(lessThan(cell,ivec3(40,20,40))))
    {
        uint idx=uint(cell.y*1600+cell.z*40+cell.x);
        base=idx*32u;
        count=min(4u,vptLightGridBuffer.cellMeta[idx].x);
    }
#endif
    uint dyn=min(dynamicLights.header.x,2u);
    if(count+dyn==0u) return vec3(0);

    vec3 sum=vec3(0);
    for(uint k=0u;k<count+dyn;++k)
    {
        vec3 pos,ltint;
        float level;
        uint kind;
        if(k>=count)
        {
            DynamicLightRecord rec=dynamicLights.lights[k-count];
            pos=rec.worldPosEmission.xyz;
            level=rec.worldPosEmission.w;
            kind=rec.meta.x;
            ltint=dynamicLightColor(kind,rec.meta.y)*dynamicLightIntensity();
        }
        else
        {
            uvec4 item=vptLightGridBuffer.slots[base+k];
            kind=(item.y>>16u)&31u;
            level=float((item.y>>21u)&15u);
            pos=vec3(ivec3(int(item.x),int(item.y&65535u)-32768,int(item.z)))+0.5;
            ltint=vliDecodeEmitterColor(kind);
        }
        if(level<=0.0) continue;
        vec3 delta=pos-p;
        float dist2=dot(delta,delta);
        if(dist2>=256.0 || dist2<0.0004) continue;
        float d=sqrt(dist2);
        if(d>=vptLocalLightRange(kind,level)) continue;
        float lod=(k<count ? k>=2u : k-count>=1u) ? detail : 1.0;
        if(lod<=0.0) continue;
        vec3 l=delta/d;
        bool blocked;
        float exitD=sssMediumDepth(p,l,ivec3(floor(p)),0u,gProf+1u,
                                   ivec3(floor(pos)),k<count,min(d,5.5),blocked);
        if(blocked || exitD>=5.5) continue;
        if(vptVoxelPathBlocked(p,pos,ivec3(floor(pos)),max(d-0.05,0.0))) continue;
        float thickness=max(exitD,0.14);
        vec3 trans=exp(-thickness*dens/mfp);
        vec3 response=mix(trans,sqrt(trans),0.32)*(1.0-smoothstep(4.0,5.5,exitD));
        float phase=mix(0.58,1.22,clamp(0.45*sssPhase(dot(eyeDir,l)),0.0,1.0));
        vec3 power=ltint*(1.35*LOCAL_LIGHT_ENERGY_SCALE*localLightIntensity()*
            localLightProfileBrightness(kind,level)*vptLocalLightDistanceAttenuation(d)*
            vptLocalLightRangeFade(d,kind,level)*sssLampFade(d));
        sum+=power*response*(phase*lod);
    }
    vec3 scatter=sum*tint*removed*(subW*fade);
    // Soft highlight knee so multiple adjacent torches glow richly without clipping to flat white.
    float luma=dot(scatter,vec3(0.2126,0.7152,0.0722));
    if(luma>1.2)
    {
        float comp=1.2+2.4*((luma-1.2)/(luma+1.2));
        scatter*=comp/luma;
    }
    return scatter;
}
#endif
#endif
