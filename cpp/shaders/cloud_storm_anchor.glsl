// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// One workgroup per event. Evaluate the same full density as the eye rays,
// including small satellites, erosion, weather, wind and curved altitude.
layout(std430,set=0,binding=7) writeonly buffer StormAnchors {
    vec4 a,b;
} picked;
shared uint bestStormA;
shared uint bestStormB;

vec3 stormProbe14(uint i,vec3 center,vec3 eye,NcCloudParams p){
    float ring=float(i>>2u);
    float angle=ring*2.3999632+cam.stormB.w*.0127;
    float radius=cam.stormShape.y*(ring/63.)*2.5;
    vec2 xz=center.xz-p.anchorXZ+radius*vec2(cos(angle),sin(angle));
    float h=vec4(.095,.205,.36,.52)[i&3u];
    vec2 d=xz-eye.xz;
    return vec3(xz.x,p.bottomHeight+p.thickness*h-dot(d,d)/(2.*p.cloudCurvatureRadius),xz.y);
}
uint stormScore14(uint i,vec3 center,vec3 eye,NcCloudParams p){
    vec3 q=stormProbe14(i,center,eye,p);
    if(cam.stormA.w>=3. && q.y<cam.stormB.y+150.)return 0u;
    float h;
    float density=ncSampleDensity(q,eye,0.,false,p,cloudMapTex,baseTex,detailTex,h);
    if(!(density>.0005))return 0u;
    float merit=min(density/.004,1.)/(1.+float(i>>2u)*.024);
    return (uint(merit*65535.)<<8u)|(255u-i);
}
vec3 stormWinner14(uint score,vec3 center,vec3 eye,NcCloudParams p){
    vec3 q=stormProbe14(255u-(score&255u),center,eye,p);
    return q+vec3(p.anchorXZ.x,0.,p.anchorXZ.y);
}
void pickStorm14(vec3 eye,NcCloudParams p){
    uint lane=gl_LocalInvocationIndex;
    if(lane==0u){bestStormA=0u;bestStormB=0u;}
    barrier();
    bool bridge=cam.stormA.w==2.;
    for(uint j=0u;j<4u;j++){
        uint i=lane*4u+j;
        atomicMax(bestStormA,stormScore14(i,cam.stormA.xyz,eye,p));
        if(bridge)atomicMax(bestStormB,stormScore14(i,cam.stormB.xyz,eye,p));
    }
    barrier();
    if(lane!=0u)return;
    vec4 a=cam.stormA,b=cam.stormB;
    if(bestStormA!=0u)a.xyz=stormWinner14(bestStormA,a.xyz,eye,p);
    if(bridge && bestStormB!=0u)b.xyz=stormWinner14(bestStormB,b.xyz,eye,p);
    // Preserve a real ground strike even if the storm is overhead in a clear
    // patch. Never invent an exposed extension from an empty cloud column.
    if(bestStormA==0u && (!bridge || bestStormB==0u))a.w=0.;
    else if(a.w==1. || (bridge && (bestStormA==0u || bestStormB==0u ||
                                    distance(a.xyz,b.xyz)<cam.stormShape.y*.7))){
        if(bestStormA==0u)a.xyz=b.xyz;
        a.w=1.;
        b.xyz=a.xyz+vec3(cam.stormShape.w,.14,-cam.stormShape.z)*(.43*cam.stormShape.y);
    }
    picked.a=a;
    picked.b=b;
}