// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Post-resolve only. Never feed this estimate back into either history.
vec4 denoiseFar23C(vec4 center, vec2 uv, vec2 invSize, float dist)
{
#if ORION_CLOUD_V31
    if(dist>=900000. || dist<1450.)return center;
#else
    if(dist <= 6000. || dist >= 900000. || center.a >= .9995) return center;
#endif
    float amount = .69*smoothstep(6000.,14500.,dist);
    // Four bilinear taps on the resolved lattice. Opposite samples test
    // coherent slopes, separately from isolated high-frequency residuals.
#if ORION_CLOUD_V24
#if ORION_CLOUD_V31
    vec2 d = mix(.92,.76,smoothstep(5000.,15000.,dist))*invSize;
#else
    vec2 d = .72*invSize;
#endif
#else
    vec2 d = .68*invSize;
#endif
    vec2 e = vec2(d.x,-d.y);
    vec4 a = textureLod(cloudInput,uv+d,0.);
    vec4 b = textureLod(cloudInput,uv-d,0.);
    vec4 c = textureLod(cloudInput,uv+e,0.);
    vec4 f = textureLod(cloudInput,uv-e,0.);
    vec4 mean = .25*(a+b+c+f);
    vec4 slope = max(abs(a-b),abs(c-f));
    vec4 residual = abs(center-mean);
    const vec3 Y = vec3(.2126,.7152,.0722);
    float base = .038+dot(max(mean.rgb,vec3(0)),Y);
    float grad = max(slope.a*2.3,dot(slope.rgb,Y)/base);
    float peak = max(residual.a*3.5,dot(residual.rgb,Y)/base);
    amount *= 1.-smoothstep(.18,.77,grad);
    amount *= 1.-smoothstep(.22,.72,peak);
    // Avoid pulling the colour of a neighbouring lobe into an empty ray.
    amount *= smoothstep(.0005,.014,1.-center.a);
#if ORION_CLOUD_V24
    // Opposite-pair disagreement estimates variance in the resolved footprint.
    vec4 dx=a-b,dy=c-f;
    float edge24=max(abs(dx.a),abs(dy.a));
    vec2 slopes=vec2(dot(dx.rgb,Y),dot(dy.rgb,Y))/base;
    float var24=dot(slopes,slopes)+4.*edge24*edge24;
    float smooth24=1.-smoothstep(.012,.19,var24);
    float grain24=smoothstep(.003,.048,peak);
    amount*=.84+.52*smooth24+.12*grain24;
    float far24=smoothstep(6000.,13500.,dist);
    float outlier24=far24*(1.-smoothstep(.11,.39,edge24))*smoothstep(.013,.14,peak);
    amount=max(amount,.64*outlier24);
    // Sparse, high-contrast pixels still need support during panning.
    amount=max(amount,far24*(.85-.25*smoothstep(.25,.7,edge24)));
    amount=mix(amount,.72,smoothstep(0.,.08,cam.weatherParams.y));
#if ORION_CLOUD_V31
    // Opposing pairs quantify whether a sharp feature has support along a tangent.
    float span30=max(max(a.a,b.a),max(c.a,f.a))-min(min(a.a,b.a),min(c.a,f.a));
    float isolated30=smoothstep(.03,.25,residual.a)*(1.-smoothstep(.18,.58,span30));
    float border30=smoothstep(.01,.12,span30);
    float rim30=smoothstep(.001,.035,1.-min(center.a,mean.a))*smoothstep(.02,.28,max(center.a,mean.a));
    float agree30=1.-smoothstep(.16,.58,min(abs(dx.a),abs(dy.a)));
    amount=max(amount,rim30*max(.94*isolated30,border30*(.48+.30*agree30)));
    float split31=max(abs(residual.a),dot(residual.rgb,Y)/base);
    amount=max(amount,.91*smoothstep(.04,.24,split31)*(1.-smoothstep(.16,.47,span30)));
    vec4 stable=mix(center,mean,min(.95,amount));
    bool tower31=cam.ueCloudA.x==4. || cam.ueCloudA.x==5.;
    float inside31=tower31 ? 1.-smoothstep(.24,.71,stable.a) : 0.;
    if(inside31>0. || ((span30>.09 || isolated30>.05) && stable.a>.01)){
        vec2 u31=invSize*(1.42+.31*inside31);
        vec4 cross31=.25*(textureLod(cloudInput,uv+vec2(u31.x,0.),0.)+
             textureLod(cloudInput,uv-vec2(u31.x,0.),0.)+textureLod(cloudInput,uv+vec2(0.,u31.y),0.)+
             textureLod(cloudInput,uv-vec2(0.,u31.y),0.));
        float w31=smoothstep(.07,.22,span30)+isolated30;
        stable=mix(stable,cross31,.39*clamp(w31,0.,1.));
        float hold31=inside31*(1.-smoothstep(.055,.21,abs(cross31.a-stable.a)));
        vec3 broad31=.46*mean.rgb+.54*cross31.rgb;
        stable.rgb=mix(stable.rgb,broad31,.82*hold31);
    }
#else
    vec4 stable=mix(center,mean,min(.94,amount));
#endif
    // Mid-frequency contrast on the filtered signal only. Do not sharpen opacity.
#if ORION_CLOUD_V31
    if(dist>2200. && stable.a<.97){
        vec2 offset=invSize*mix(10.5,5.,smoothstep(5400.,18500.,dist));
#else
    if(dist>7000. && stable.a<.989){
        vec2 offset=invSize*3.6;
#endif
        vec4 wide=.25*(textureLod(cloudInput,uv+vec2(offset.x,0.),0.)+
                     textureLod(cloudInput,uv-vec2(offset.x,0.),0.)+
                     textureLod(cloudInput,uv+vec2(0.,offset.y),0.)+
                     textureLod(cloudInput,uv-vec2(0.,offset.y),0.));
        float mid=dot(stable.rgb-wide.rgb,Y)/(.045+dot(stable.rgb+wide.rgb,Y));
        float gate=smoothstep(.011,.27,1.-stable.a)*(1.-smoothstep(.18,.51,abs(stable.a-wide.a)));
#if ORION_CLOUD_V31
        float safe31=(1.-smoothstep(.11,.35,edge24))*smoothstep(.06,.47,1.-stable.a);
        float amount31=mix(tower31?1.28:.82,1.10,smoothstep(7200.,16800.,dist));
        stable.rgb*=1.+amount31*gate*safe31*clamp(mid,-.17,.16);
#else
        stable.rgb*=1.+.20*gate*smoothstep(7000.,14500.,dist)*clamp(mid,-.22,.22);
#endif
    }
    return stable;
#else
    return mix(center,mean,amount);
#endif
}

#if ORION_CLOUD_V24
// Blend the volatile Bayer depth with the projected cloud layer.
// Trust geometry when flying through or above the layer.
float farFootprint24(float dist, vec3 ray) {
    float below=cam.cloudParams0.x-cam.viewInverse[3].y;
    float weight=.90*smoothstep(0.,800.,below)*smoothstep(.0,.06,ray.y);
    float estimate=(below+.24*cam.cloudParams0.y)/max(.06,ray.y);
    float stable=mix(clamp(dist,3600.,24000.),clamp(estimate,3600.,24000.),weight);
    return mix(stable,14000.,smoothstep(0.,.08,cam.weatherParams.y));
}
#endif
