// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// V14 in-game approximation. Sample the existing rolling shadow cache
// instead of allocating another 3D field or running the solar net on lightning.
vec3 stormCloud14(vec3 pos,vec3 eye,float rho,float height,NcCloudParams p){
    if(!stormActive14())return vec3(0.);
    vec3 world=pos+vec3(p.anchorXZ.x,0.,p.anchorXZ.y);
    vec3 offset=stormOffset14(world);
    float span=cam.stormShape.y;
    float r=length(offset);
    if(r>3.3*span)return vec3(0.);
    float k=rho;
#if CLOUD_V10_SHADOW_CACHE_OPT
    if(v10Shadow.flags.x>.5){
        vec3 q=pos-.48*offset;
        float h=ncHeight01(q,eye,p);
        float cached=(h>0. && h<1.)?cloudStreamDensity(q.xz,h):0.;
        if(cached>=0.)k=mix(k,cached,.65);
    }
#endif
    float tau=min(60.,k*r);
    float d=r/span;
    float direct=exp(-.79*tau)/(1.+27.*d*d);
    float scattered=(.57-.36*exp(-tau))*exp(-.18*tau)/(1.+2.4*d*d);
    vec3 fork=mix(cam.stormA.xyz,cam.stormB.xyz,.5)+span*vec3(cam.stormShape.w*.51,-.22,-cam.stormShape.z*.51);
    vec3 delta=(world-fork)/span;
    float side=exp(-.09*tau)/(.95+5.*dot(delta,delta));
    float light=dot(cam.stormPulse.xy,vec2(direct+scattered,.56*side));
    return stormTint14(direct+scattered)*light*(.77+.23*smoothstep(0.,.42,height))*
        (1.-smoothstep(2.1,3.3,d));
}