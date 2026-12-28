// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// Sparse launch sites on the displaced surface. Each burst shares a launch
// time and direction, with different ballistic velocities per droplet.
float waterCrestSpray(vec2 flatXZ,vec2 crest,float h,vec3 eye,float dist,
                      vec2 wind,float t,float breaking,float projection,
                      float scale,float spacing)
{
    if(dist>=54.0 || breaking<0.008 || h<0.2) return 0.0;
    float aa=max(0.001,0.58*dist/max(projection,1.0));
    float coverage=0.0;
    const mat2 grid=mat2(0.8,0.6,-0.6,0.8);
    const float pitch=0.30;
    mat2 axes=mat2(wind,vec2(-wind.y,wind.x));
    vec2 center=floor((crest*grid)/pitch);
    vec2 parallax=swellRay(eye,scale/spacing,dist/spacing);
    for(int i=0;i<9;++i)
    {
        vec2 id=center+vec2(i%3-1,i/3-1);
        vec2 seed=swellHash(id+3.25);
        float cycle=t*(1.24+0.74*seed.y)+seed.x;
        vec2 key=id+floor(cycle)*vec2(5.71,13.32);
        vec2 r=swellHash(key);
        float age=fract(cycle)/(1.24+0.74*seed.y);
        if(age>0.49 || r.x<0.15) continue;
        vec2 source=grid*((id+0.07+0.86*swellHash(key+9.7))*pitch);
        float local=1.0-smoothstep(0.21,pitch,length(source-crest));
        if(local<=0.0) continue;
        // All drops have expired by the latest stagger plus max flight.
        if(age>=0.078+(0.78+0.85*r.y+0.68)/4.905) continue;
        float launch=t-age;
        float level=scale*1.17*swellLaunchHeight((source/spacing)*axes,launch);
        float strength=local*smoothstep(0.15,0.48,level);
        if(strength<0.01) continue;
        vec2 anchor=source-flatXZ-parallax*level;
        vec2 drift=wind*(0.26+0.50*r.y);
        for(int j=0;j<12;++j)
        {
            vec2 v=swellHash(key+float(j)*17.37+2.6);
            float a=age-v.x*0.078;
            float vy=0.78+0.85*r.y+0.68*v.y;
            float y=a*(vy-4.905*a);
            if(y<=0.0 || a<=0.0) continue;
            vec2 fan=swellHash(key-float(j)*7.23-4.5)-0.5;
            vec2 xz=anchor+fan*0.065+(drift+fan*1.16)*a;
            vec3 d=vec3(xz.x,y,xz.y);
            vec3 velocity=vec3(drift.x+fan.x*1.16,vy-9.81*a,drift.y+fan.y*1.16);
            vec3 tangent=velocity-eye*dot(velocity,eye);
            vec3 screen=d-eye*dot(d,eye);
            float shutter=clamp(dot(screen,tangent)/max(dot(tangent,tangent),1e-5),-0.007,0.007);
            float miss=length(screen-tangent*shutter);
            // Keep magnified drops translucent, with a tapered trail.
            float radius=mix(0.006,0.015,v.x*v.x)*(1.0-0.7*a);
            radius=min(radius,5.5*aa);
            float life=smoothstep(0.0,0.055,a)*(1.0-smoothstep(0.46,1.0,a*4.905/vy));
            float width=max(aa,0.83*radius);
            float alpha=(1.0-smoothstep(radius-width,radius+width,miss))*min(1.0,radius/aa);
            alpha*=0.79+0.21*shutter/0.007;
            coverage=max(coverage,alpha*life*strength);
        }
    }
    return min(0.79,coverage*breaking*2.0)*(1.0-smoothstep(23.0,54.0,dist));
}
