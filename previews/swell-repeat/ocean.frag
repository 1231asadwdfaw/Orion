uniform vec3 iResolution;
uniform float clockTime;
const int enabled=1;
layout(location=0) out vec4 color;
vec3 L=normalize(vec3(.22,.32,-1.));
vec3 sun=vec3(1.,.91,.80)*1.3;
vec3 sky(vec3 r){
 float a=max(dot(r,L),0.);
 return mix(vec3(.57,.72,.82),vec3(.05,.19,.39),sqrt(max(0.,r.y)))
    + sun*(.32*pow(a,18.)+9.*pow(a,1800.));
}
void main(){
 vec2 uv=(2.*gl_FragCoord.xy-iResolution.xy)/iResolution.y;
 vec3 ro=vec3(1.8,64.0,clockTime*1.6);
 vec3 dir=normalize(vec3(uv.x,-1.85,-uv.y));
 vec3 c=sky(dir);
 if(dir.y<-.001){
    float d=ro.y/-dir.y;
    vec2 p=ro.xz+dir.xz*d;
    vec2 base=p;
    vec4 w=swellHit(p,-dir,vec2(1,0),clockTime,1.36,d,swellFootprint(d,iResolution.y*.925,-dir.y));
    vec3 n=waterVisibleInterface(normalize(vec3(-w.y,1.,-w.z)),-dir);
    float f=.02+.98*pow(clamp(1.+dot(n,dir),0.,1.),5.);
    vec3 body=vec3(.003,.03,.068);
    body+=oceanCrestScatter(w,-dir,L,L.y,vec3(.216,.049,.0402)*1.75,vec3(.05,.292,.292)*.35108,vec4(.55,2.,.5,1.1),1.35)*smoothstep(0.,.22,w.x)*sun;
    c=mix(body,sky(reflect(dir,n)),f);
    vec2 caps=swellBreak(w,vec2(0.35),2.65/3.0);
    caps*=breakingFront(p,w,vec2(1,0),clockTime);
    float pixel=swellFootprint(d,iResolution.y*.925,-dir.y);
    float edge=base.x;
    float wash=enabled==0 && edge>=0.0 ? swellWash(w,edge,vec2(1,0),1.2,pixel,base,clockTime):0.0;
    float foam=swellLace(p,base,vec2(1,0),clockTime,pixel,w,caps.x,wash);
    float spray=waterCrestSpray(base,p,w.x,-dir,d,vec2(1,0),clockTime,caps.y,iResolution.y*.925,1.36,1.);
    c=mix(c,vec3(1.08,1.15,1.18)*(1.+0.28*spray),foam+(1.-foam)*spray);
    if(enabled==0 && edge<0.) c=vec3(.72,.56,.35)*(.86+.14*foamNoise(floor(base*16.)));
    c=mix(c,sky(dir),1.-exp(-d*.001));
 }
 color=vec4(pow(1.-exp(-1.5*c),vec3(1./2.2)),1.);
}
