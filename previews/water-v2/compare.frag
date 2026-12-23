// Adapted camera and lighting from Seascape by TDM, 2014. CC BY-NC-SA 3.0.
uniform int viewMode;
uniform float waveScale;
uniform float clockTime;
out vec4 outColor;
void main(){
    vec2 coord=vec2(gl_FragCoord.x,iResolution.y-gl_FragCoord.y);
    float time=clockTime*0.3;
    vec2 uv = coord / iResolution.xy;
    uv = uv * 2.0 - 1.0;
    uv.x *= iResolution.x / iResolution.y;    
        
    // ray
    vec3 ang = vec3(sin(time*3.0)*0.1,sin(time)*0.2+0.3,time);    
    vec3 ori = vec3(0.0,3.5,time*5.0);
    vec3 dir = normalize(vec3(uv.xy,-2.0)); dir.z += length(uv) * 0.14;
    dir = normalize(dir) * fromEuler(ang);
    

    if(viewMode==2){
        ori=vec3(1.8,2.05,clockTime*1.6);
        dir=normalize(vec3(uv.x,uv.y-0.52,-1.85));
    }
    vec3 col=getSkyColor(dir);
    if(viewMode==0) col=getPixel(coord,time);
    else if(dir.y < -0.001){
        ori.y-=0.695;
        float d=ori.y/(-dir.y);
        vec2 p=ori.xz+dir.xz*d;
        float px=d/max(iResolution.y*(-dir.y),1.);
        vec4 w=swellHit(p,-dir,vec2(1,0),clockTime,waveScale,d,px);
        vec3 n=normalize(vec3(-w.y,1.,-w.z));
        vec3 point=vec3(p.x,w.x+0.695,p.y);
        vec3 light=normalize(vec3(0.,1.,0.8));
        vec3 sea=getSeaColor(point,n,light,dir,point-vec3(ori.x,ori.y+0.695,ori.z));
        vec2 foam=swellBreak(w,vec2(0.14,0.35),1.);
        sea=mix(sea,vec3(0.91),foam.x);
        col=mix(col,sea,pow(smoothstep(0.,0.025,-dir.y),.2));
    }
    outColor=vec4(pow(max(col,vec3(0)),vec3(.65)),1.);
}
