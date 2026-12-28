// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_STORM_V14
#define ORION_STORM_V14
bool stormActive14(){
    return cam.stormA.w>0. && cam.stormPulse.x>0. && abs(cam.weatherParams.z-1.)<.25 &&
           cam.weatherParams.y>.01 && cam.weatherParams.x>.01;
}
vec3 stormOffset14(vec3 p){
    vec3 ab=cam.stormB.xyz-cam.stormA.xyz;
    vec3 ap=p-cam.stormA.xyz;
    return ap-ab*clamp(dot(ap,ab)/max(dot(ab,ab),1.),0.,cam.stormShape.x);
}
vec3 stormTint14(float hot){
    return mix(vec3(.42,.5,1.),vec3(.88,.94,1.),smoothstep(.025,.56,hot));
}
#endif
