// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Slots 1 and 4 are zero-filled per frame by Sharc.cpp. Mega-compact
// publishes one framed voxel per orientation before the trace barrier.
#ifndef ORION_APERTURE_MIS
#define ORION_APERTURE_MIS 1
#endif
#if defined(ORION_K2_INDIRECT_TRACE_ONLY) || defined(ORION_K2_DIRECT_SUN_STAGE_B)
vec3 apertureCenter(uint k)
{
    return floor(cam.viewInverse[3].xyz)+vec3(k&31u,(k>>10u)&31u,(k>>5u)&31u)-15.5;
}
#endif

#if defined(ORION_K2_DIRECT_SUN_STAGE_B)
bool apertureInSun(uint k,vec3 axis,vec3 pos,vec3 light,float slope)
{
    if(k==0u || abs(dot(axis,light))<0.1) return false;
    vec3 v=apertureCenter(k)-pos;
    float t=dot(axis,v)/dot(axis,light);
    if(t<=0.5 || t>32.0) return false;
    vec3 d=abs(t*light-v);
    return max(d.x,max(d.y,d.z)) < 0.55+t*slope/abs(dot(axis,light));
}
#endif
#if defined(ORION_K2_INDIRECT_TRACE_ONLY) && ORION_APERTURE_MIS
void considerAperture(uint k,vec3 axis,vec3 pos,vec3 n,
                      inout float best,inout vec3 toHole,inout vec3 plane)
{
    if(k==0u) return;
    vec3 v=apertureCenter(k)-pos;
    float h=abs(dot(v,axis)), f=dot(n,v);
    float d2=dot(v,v);
    // A one-block tunnel closes for sufficiently oblique views. Keep its
    // sampling support wholly inside the receiving hemisphere.
    if(h<1.25 || f<0.8 || d2>1024.0 || h*h<0.34*d2) return;
    float score=(f*h)/(d2*d2);
    if(score>best) { best=score; toHole=v; plane=axis; }
}

// One-sample mixture, with both PDFs in solid angle. Visibility and outdoor
// radiance still come from the ordinary path. The guide never creates light.
bool apertureSample(vec3 pos,vec3 n,uvec2 pixel,int sampleId,inout vec3 dir,
                    inout float weight,out bool throughHole,out vec3 holeCenter)
{
    throughHole=false;
    holeCenter=vec3(0);
    // Uniform empty scan: leave the cosine direction and mixture weight untouched.
    uint xKey=k2iSparseCompact.headers[4].pad0;
    uint yKey=k2iSparseCompact.headers[4].pad1;
    uint zKey=k2iSparseCompact.headers[1].pad0;
    if((xKey|yKey|zKey)==0u) return false;
    float best=0.0;
    vec3 v=vec3(0), axis=vec3(0);
    considerAperture(xKey,vec3(1,0,0),pos,n,best,v,axis);
    considerAperture(yKey,vec3(0,1,0),pos,n,best,v,axis);
    considerAperture(zKey,vec3(0,0,1),pos,n,best,v,axis);
    if(best<=0.0) return false;
    holeCenter=floor(pos+v);
    vec3 u=axis.yzx, w=axis.zxy;
    // Project both faces of the one-block aperture onto its center plane.
    // Clip the rectangle to the overlap, avoiding samples outside the tunnel.
    float h=abs(dot(v,axis));
    vec2 xy=vec2(dot(v,u),dot(v,w));
    vec2 lo=max((-0.5*h+0.5*xy)/(h-0.5),(-0.5*h-0.5*xy)/(h+0.5));
    vec2 hi=min(( 0.5*h+0.5*xy)/(h-0.5),( 0.5*h-0.5*xy)/(h+0.5));
    vec2 span=hi-lo;
    if(min(span.x,span.y)<0.01) return false;
    const float p=0.25;
    uint seed=91u+3u*uint(sampleId);
    if(glassBlueNoiseSample(pixel,cam.frameCount,seed)<p)
    {
        vec2 r=vec2(glassBlueNoiseSample(pixel,cam.frameCount,seed+1u),
                    glassBlueNoiseSample(pixel,cam.frameCount,seed+2u));
        vec2 offset=lo+span*r;
        dir=normalize(v+u*offset.x+w*offset.y);
    }
    float cosA=dot(axis,dir);
    float pdfA=0.0;
    if(cosA*dot(axis,v)>1e-6)
    {
        float t=h/abs(cosA);
        vec3 q=dir*t-v;
        vec2 st=vec2(dot(q,u),dot(q,w));
        throughHole=all(greaterThanEqual(st,lo)) && all(lessThanEqual(st,hi));
        if(throughHole) pdfA=t*t/(abs(cosA)*span.x*span.y);
    }
    float pdfB=max(dot(n,dir),0.0)*0.31830988618;
    weight=pdfB/max((1.0-p)*pdfB+p*pdfA,1e-9);
    return true;
}
#endif

// Binding 86/87 are full-resolution ping-pong RGBA16F. Only borrow them
// when the legacy GI temporal path is off. Negative normal half values pack
// frame parity/age and receiver/portal signatures; legacy depths are positive.
#ifndef ORION_APERTURE_HISTORY
#define ORION_APERTURE_HISTORY 1
#endif
#if ORION_APERTURE_HISTORY && defined(ORION_K2_INDIRECT_COMPOSE_ONLY)
vec3 apertureResolve(ivec2 px,vec3 pos,vec3 normal,vec4 sampleGI,bool traced)
{
    // Alpha 1 is the original trace. 2..33 tag hole and ordinary directions
    // from the same mixture (odd = ray direction in the opening).
    if(traced && sampleGI.a<1.5) return sampleGI.rgb;
    ivec2 size=giTemporalHistorySize();
    vec4 clip=cam.prevViewProj*vec4(pos,1.0);
    vec4 prev=vec4(0.0);
    if(cam.historyValid!=0u && clip.w>0.001)
    {
        vec2 uv=clip.xy/clip.w*vec2(0.5,-0.5)+0.5;
        ivec2 q=ivec2(floor(uv*vec2(size)));
        if(all(greaterThanEqual(q,ivec2(0))) && all(lessThan(q,size)) &&
           length(vec2(q-px))<24.0)
            prev=giTemporalHistoryLoad(q);
    }
    if(!traced && prev.w>=0.0) return vec3(0.0);
    uint old=packHalf2x16(vec2(-prev.w,0.0))&65535u;
    uint surface=vliHash32(ivec3(floor(pos*4.0-normal*0.02)))&63u;
    uint hole=traced ? ((uint(sampleGI.a)-2u)>>1u) : (old&15u);
    uint key=(surface<<4u)|hole;
    uint prevTag=((((cam.frameCount-1u)&15u)+1u)<<10u)|key;
    bool valid=prev.w<0.0 && old==prevTag && !any(isnan(prev.rgb)) && !any(isinf(prev.rgb));
    if(!traced && !valid) return vec3(0.0);
    bool via=traced && ((uint(sampleGI.a)&1u)!=0u);
    vec3 term=via ? sampleGI.rgb : vec3(0.0);
    // No spatial blur or luminance clipping across the projected silhouette.
    vec3 filtered=valid ? (traced ? mix(prev.rgb,term,0.16) : prev.rgb) : term;
    uint stamp=(((cam.frameCount&15u)+1u)<<10u)|key;
    giTemporalHistoryStore(px,vec4(filtered,-unpackHalf2x16(stamp).x));
    // Sparse compensation happens downstream, once. Never emit on a skipped pixel.
    return traced ? (via ? filtered : sampleGI.rgb+filtered) : vec3(0.0);
}
#endif
