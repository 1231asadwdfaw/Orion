// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
#ifndef ORION_CLOUD_V12_FILTER
#define ORION_CLOUD_V12_FILTER
// Quadratic B-spline: two bilinear vertical footprints, each with weight 1/2.
// Clamp in slice space so the packed far cascade never leaks into the near one.
vec2 cloudV12Rows(float row, float last, float strength) {
    float center = floor(row + .5);
    vec2 q = vec2(.5) + vec2(-1.,1.) * (row-center);
    vec2 rows = center + vec2(-1.,1.) * q*q;
    return clamp(mix(vec2(row),rows,strength),0.,last);
}
vec4 cloudV12Sample(sampler3D field, vec2 xz, vec2 rows) {
    return .5*(textureLod(field,vec3(xz.x,rows.x,xz.y),0.) +
               textureLod(field,vec3(xz.x,rows.y,xz.y),0.));
}
// All terms come from the current step. Bound rim gain to partly lit material
// and attenuate it behind the first lobes; no extra sun probes.
vec2 cloudV12Relief(float farWeight,float sunY,float mu,float visibility,
                    float fill,float h,float transmittance) {
    float lit=smoothstep(.04,.76,visibility);
    float strength=farWeight*smoothstep(-.045,.16,sunY)*(1.-.48*fill);
    float rim=4.*lit*(1.-lit)*smoothstep(.68,.98,mu)*transmittance;
    return vec2(1.+strength*(mix(-.16,.14,lit)+.17*rim),
                1.-.085*strength*(1.-lit)*(1.-.6*h));
}
#endif
