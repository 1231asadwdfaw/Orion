// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0

// Each volume stores main and branch energy separately, before pulse gain.
layout(set=0,binding=12,rg16f) writeonly uniform image3D direct16;
layout(set=0,binding=13) uniform sampler3D source16;
layout(set=0,binding=8,rg16f) writeonly uniform image3D scatter16;
const vec3 span16=vec3(7200.,4800.,7200.);
vec3 closest16(vec3 p,vec3 a,vec3 b){
    vec3 v=b-a;
    return a+v*clamp(dot(p-a,v)/max(1.,dot(v,v)),0.,1.);
}
float ballistic16(vec3 point,vec3 target,vec3 eye,NcCloudParams params){
    vec3 d=target-point;
    float tau=0.;
    for(int i=0;i<6;i++){
        vec3 q=point+d*((float(i)+.5)/6.);
        tau+=v10MsSampleDensityFast(q,eye,params);
    }
    return exp(-tau*length(d)/6.)/(1.+9.e-6*dot(d,d));
}
vec2 flux16(vec2 direct,vec2 a,vec2 b,vec2 c,vec2 along,vec3 features){
    vec2 v=direct;
    for(int j=0;j<2;j++){
        vec4 x0=vec4(sqrt(direct[j]),features);
        vec4 x1=vec4(sqrt(vec3(a[j],b[j],c[j])/6.),along[j]/(.02+a[j]));
        float mixW=smoothstep(.015,.065,direct[j]);
        float light=0.;
        if(mixW<1.) light=(1.-mixW)*weak16(x0,x1);
        if(mixW>0.) light+=mixW*bright16(x0,x1);
        v[j]+=light;
    }
    return v;
}
vec2 sourceAt16(vec3 uv){
    if(any(greaterThanEqual(abs(uv-.5),vec3(.5))))return vec2(0.);
    return textureLod(source16,uv,0.).rg;
}
void bake16(ivec3 id,vec3 eye,NcCloudParams params){
    vec3 uv=(vec3(id)+.5)/vec3(48,32,48);
    vec3 shift=vec3(params.anchorXZ.x,0.,params.anchorXZ.y);
    vec3 a=cam.stormA.xyz-shift,b=cam.stormB.xyz-shift;
    vec3 center=.5*(a+b);
    vec3 p=center+(uv-.5)*span16;
    float edge=max(max(abs(uv.x-.5),abs(uv.y-.5)),abs(uv.z-.5));
    if(pc.mode==2u){
        vec3 mid=.5*(a+b);
        vec3 fork=mid+cam.stormShape.y*vec3(.51*cam.stormShape.w,-.22,-.51*cam.stormShape.z);
        vec3 side=cross(a-eye,b-eye);
        side/=max(.001,length(side));
        float width=min(length(b-a)*.17,cam.stormShape.y*.64);
        vec3 closest=a,prev=a;
        for(int j=1;j<=8;j++){
            vec3 next=arcPoint14(a,b-a,side,float(j)*.125,7.,width);
            vec3 q=closest16(p,prev,next);
            if(dot(p-q,p-q)<dot(p-closest,p-closest))closest=q;
            prev=next;
        }
        vec2 v=vec2(ballistic16(p,closest,eye,params),
                    ballistic16(p,closest16(p,mid,fork),eye,params));
        imageStore(direct16,id,vec4(v*(1.-smoothstep(.36,.49,edge)),0.,0.));
        return;
    }
    float h=ncHeight01(p,eye,params);
    float rho=v10MsSampleDensityFast(p,eye,params)*1000.;
    vec3 dir=normalize(p-eye);
    vec3 features=vec3(log(1.+rho)*.26,clamp(h,0.,1.),dot(dir,normalize(center-p)));
    vec2 nearSum=vec2(0),midSum=vec2(0),farSum=vec2(0),along=vec2(0);
    for(int axis=0;axis<3;axis++){
        vec3 off=vec3(0);off[axis]=1000./span16[axis];
        vec2 u=sourceAt16(uv+.15*off),v=sourceAt16(uv-.15*off);
        nearSum+=u+v;
        midSum+=sourceAt16(uv+.40*off)+sourceAt16(uv-.40*off);
        farSum+=sourceAt16(uv+.86*off)+sourceAt16(uv-.86*off);
        along+=dir[axis]*(u-v);
    }
    vec2 value=flux16(sourceAt16(uv),nearSum,midSum,farSum,along,features);
    imageStore(scatter16,id,vec4(value*(1.-smoothstep(.44,.5,edge)),0.,0.));
}
