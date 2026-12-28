// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#include "lod_cloud_projection.glsl"
shared vec2 s_lodSunSlope;
shared vec2 s_lodPlaneOrigin;
shared vec3 s_lodCloudGap; // weight, threshold, exponent
float lodCloudBlock(vec2 projected)
{
    float edge=max(abs(projected.x),abs(projected.y));
    float fade=1.0-smoothstep(0.44,0.495,edge);
    if(fade<=0.0) return 0.0;
    vec2 uv=(projected+0.5)*(float(LOD_CLOUD_SIZE)/256.0);
    float T=textureLod(lodCloudShadow,uv,0.0).a;
    if(T>0.0 && T<1.0 && s_lodCloudGap.z>0.0)
        T=smoothstep(s_lodCloudGap.y,1.0,pow(T,s_lodCloudGap.z));
    return (1.0-T)*fade*s_lodCloudGap.x;
}

// Called by lane zero before the workgroup barrier in both consumers.
void initLodCloudGap(vec3 fSunDir, bool valid)
{
    float fSunElev=fSunDir.y;
    s_lodCloudGap=vec3(0);
    s_lodSunSlope=vec2(0);
    s_lodPlaneOrigin=vec2(0);
    if(valid && lodCloudActive(fSunElev)) {
        vec3 eye=cam.viewInverse[3].xyz;
        s_lodSunSlope=fSunDir.xz/fSunElev;
        s_lodPlaneOrigin=eye.xz-lodCloudCenter(eye.xz) +
            (LOD_CLOUD_PLANE-eye.y)*s_lodSunSlope;
        s_lodCloudGap.x=smoothstep(0.02,0.10,fSunElev)*min(cam.cloudProfileParams.w,1.0);
        bool dynamicGap=cam.skyModelParams.x>0.5 && cam.cloudMsParams2.y>0.01;
        if(dynamicGap || cam.cloudParams4.y>=0.5) {
            float width=dynamicGap ? 0.65 : clamp(cam.cloudParams4.w,0.0,1.0);
            s_lodCloudGap.y=0.45*(1.0-width)*smoothstep(0.02,0.28,fSunElev);
            s_lodCloudGap.z=dynamicGap ? clamp(cam.cloudMsParams2.y*1.45,0.25,3.2)
                                      : clamp(cam.cloudParams4.z,0.05,4.0);
        }
    }
}
