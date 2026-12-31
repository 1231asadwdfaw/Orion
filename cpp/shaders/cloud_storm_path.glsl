// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
float hashStorm14(float n) {
    uint v=uint(n)+uint(cam.stormB.w)*747796405u;
    v=(v^(v>>16u))*2246822519u;
    return float(v^(v>>13u))*(1./4294967296.);
}
float stormNoise14(float t) {
    float f=floor(t);
    return mix(hashStorm14(f),hashStorm14(f+1.),fract(t))-.5;
}
vec3 arcPoint14(vec3 a,vec3 v,vec3 side,float t,float seed,float width) {
    float offset=stormNoise14(t*6.+seed)+.34*stormNoise14(t*22.+seed+20.)
                +.12*stormNoise14(t*71.+seed+60.)+.045*stormNoise14(t*169.+seed+151.);
    return a+t*v+side*(width*offset*min(1.,6.*min(t,1.-t)));
}
