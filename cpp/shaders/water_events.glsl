// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// World-space falling sheet. Both faces of a block share a continuous
// horizontal coordinate around the corner, with a face-local derivative.
vec2 fallHash(vec2 p){
    vec3 q=fract(p.xyx*vec3(.1031,.11369,.13787));
    q+=dot(q,q.yzx+19.19);
    return fract((q.xx+q.yz)*q.zy)*2.-1.;
}
vec2 fallField(vec2 p){
    vec2 i=floor(p), f=fract(p);
    f=f*f*(3.-2.*f);
    return mix(mix(fallHash(i),fallHash(i+vec2(1,0)),f.x),
               mix(fallHash(i+vec2(0,1)),fallHash(i+vec2(1)),f.x),f.y);
}

vec2 fallBundle(float x,float y,float t){
 return fallField(vec2(x*3.65,(y+t*2.94)*.84));
}
vec4 rainRandom4(ivec2 id,int tick){
 uvec4 v=uvec4(id,tick,173u);
 v=v*1664525u+1013904223u;
 v.x+=v.y*v.w;v.y+=v.z*v.x;v.z+=v.x*v.y;v.w+=v.y*v.z;
 v^=v>>16u;
 v.x+=v.y*v.w;v.y+=v.z*v.x;v.z+=v.x*v.y;v.w+=v.y*v.z;
 return vec4(v>>8u)*(1./16777216.);
}
const float rainCell=.43;
vec4 rainEvent(ivec2 id,float t,out float age){
 float phase=t*1.28+fract(dot(vec2(id),vec2(.75487767,.5698403))+rainRandom4(id,-1).w);
 age=fract(phase)/1.28;
 return rainRandom4(id,int(floor(phase)));
}


float waterRainSize() {
    uint codes=uint(max(cam.godRayParams2.w,0.));
    return codes==0u ? 1. : clamp(float(codes&127u)*.05,.25,4.);
}
