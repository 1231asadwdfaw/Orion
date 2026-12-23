import os,sys,struct,subprocess as sp
from pathlib import Path
sys.path.insert(0,os.path.join(os.environ['TEMP'],'surfpreview-pkgs'))
import moderngl as gl, imageio_ffmpeg as ff
from PIL import Image,ImageDraw,ImageFont
root=Path(__file__).resolve().parent
os.chdir(root)

c=gl.create_standalone_context(require=450)
def read(n):return Path(n).read_text(encoding='utf8')
src=root.parents[1]/'cpp'/'shaders'
main=read(src/'rgen_main_body.glsl')
i=main.index('vec3 waterVisibleInterface')
frag='\n'.join(['#version 450',read(src/'tdm_swell.glsl'),read(src/'surface_swell.glsl').replace('#include "tdm_swell.glsl"',''),read(src/'crest_spray.glsl'),read(src/'ocean_crest_scatter.glsl'),main[i:main.index('\n}',i)+2],read('ocean.frag').replace('    c=mix(c,sky(dir),1.-exp(-d*.001));','    c=vec3(spray,foam,caps.y);')])
prog=c.program(vertex_shader='#version 450\nvoid main(){gl_Position=vec4((gl_VertexID==1)?3.:-1.,(gl_VertexID==2)?3.:-1.,0.,1.);}',fragment_shader=frag)
vao=c.vertex_array(prog,[])
w,h=480,270
out=c.simple_framebuffer((w,h),components=3)
out.use()

prog['iResolution'].value=(w,h,1)
import numpy as np
prog['enabled'].value=1
a=[]
for k in range(180):
 prog['clockTime'].value=k/6
 vao.render(vertices=3)
 y=np.frombuffer(out.read(components=3),np.uint8).reshape(-1,3)
 a.append((round(k/6,2),*(y>110).sum(0).tolist()))
print(sorted(a,key=lambda x:-x[1])[:10])
print(a[13:43:4])
