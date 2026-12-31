// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Evaluate only the small portion of the discharge near this view ray.
// Axis and seed stay fixed across the leader and all return strokes.
#include "cloud_storm_path.glsl"
float arcStrip14(vec3 rd,vec3 a,vec3 b,vec3 side,float width,float seed,
                 float pixelAngle,float limit,float reach,out float depth) {
    vec3 v=b-a;
    vec3 n=cross(rd,side);
    float denom=dot(n,v);
    depth=0.;
    if(abs(denom)<.0001)return 0.;
    float t=-dot(n,a)/denom;
    if(t<0. || t>reach)return 0.;
    vec3 q=a+t*v;
    float z=dot(q,rd);
    if(z<.5 || length(q-rd*z)>width+z*pixelAngle*12.)return 0.;
    vec3 p=arcPoint14(a,v,side,t,seed,width);
    depth=dot(p,rd);
    if(depth<.5 || depth>limit+.25)return 0.;
    float px=max(.018,pixelAngle*depth);
    float d=length(p-rd*depth)/px;
    return exp(-d*d*1.12)+.084*exp(-.52*d)+.006*exp(-.17*d);
}
vec3 stormComposite14(vec3 scene,vec2 uv,vec2 ndc,vec3 ray,float pixelAngle) {
    vec3 eye=cam.viewInverse[3].xyz;
    ivec2 px=lodScreenPixel(uv);
    float limit=farBandSceneDistance(ndc,texelFetch(sceneDepth,px,0).r,px);
    vec3 a=cam.stormA.xyz-eye,b=cam.stormB.xyz-eye;
    vec4 pulse=cam.stormPulse;
    float kind=cam.stormA.w;
    // Scene-depth and terrain constrained bounce, including LOD receivers.
    if(limit<5200.){
        vec3 p=ray*limit;
        vec3 delta=stormOffset14(eye+p);
        float r2=dot(delta,delta);
        float broad=dot(pulse.xy,vec2(.77,.29))/(2.+r2*1.e-6);
        vec3 foot=p-b;
        float ground=(kind>=3. && cam.stormShape.x>=1.) ?
            .095*pulse.x/(.05+dot(foot,foot)*.00018) : 0.;
        float visibility=shaftMountainVisibility(ray,limit)*smoothstep(.6,6.,limit);
        vec3 bounce=vec3(.55,.66,1.)*(broad+ground)*visibility;
        scene+=bounce*(.016+.46*sqrt(clamp(scene,vec3(0.),vec3(.82))));
    }
    if(kind<2. || pulse.z<.0007)return scene;
    // The real lightning entity already has captured geometry at its base.
    if(kind>3.5){
        // Eight 16-block segments in EntityRtCapture. Meet the captured trunk exactly.
        b.y+=min(128.,max(0.,a.y-b.y));
    }
    vec3 side=cross(a,b);
    float sideLen=length(side);
    if(sideLen<.001)return scene;
    side/=sideLen;
    float width=min(length(b-a)*.17,cam.stormShape.y*.64);
    float depth=0.;
    float mainArc=arcStrip14(ray,a,b,side,width,7.,pixelAngle,limit,cam.stormShape.x,depth);
    float light=mainArc*pulse.z*11.;
    float lightDepth=depth;
    if(pulse.w>.002){
        for(int j=0;j<4;++j){
            float root=.19+.18*float(j);
            if(root>=cam.stormShape.x)break;
            vec3 q=arcPoint14(a,b-a,side,root,7.,width);
            float s=(j%2==0?-1.:1.)*(.39+.45*hashStorm14(813.+float(j)));
            vec3 end=q+(b-a)*.135+side*(s*width);
            if(kind>=3.)end.y=max(end.y,b.y);
            float branchD;
            float branch=arcStrip14(ray,q,end,side,width*.19,400.+float(j)*350.,
                pixelAngle*.7,limit,min(1.,(cam.stormShape.x-root)*8.),branchD)*pulse.w*3.;
            if(branch>light)lightDepth=branchD;
            light+=branch;
        }
    }
    if(light>.0001){
        float front=sampleCloudBandDistance(uv);
        float T=clamp(textureLod(cloudInput,uv,0.).a,0.,1.);
        float behind=smoothstep(0.,max(70.,cam.stormShape.y*.47),lightDepth-front);
        float atten=mix(1.,T,behind)*exp(-.000085*lightDepth);
        scene+=stormTint14(light)*(min(light,28.)*atten);
    }
    return scene;
}
// In split mode the far pass also owns the final output at terrain-only
// pixels, where normal cloud reconstruction would exit before compositing.
void stormTerrain14(ivec2 pixel,vec2 uv,vec2 ndc,float pixelAngle) {
    if(!stormActive14())return;
    vec4 v=cam.projInverse*vec4(ndc,1.,1.);
    vec3 rd=normalize(mat3(cam.viewInverse)*v.xyz);
    vec4 scene=imageLoad(sceneOutputFar,pixel);
    scene.rgb=stormComposite14(scene.rgb,uv,ndc,rd,pixelAngle);
    imageStore(sceneOutputFar,pixel,scene);
}
