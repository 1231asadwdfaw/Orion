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
frag='\n'.join(['#version 450',read(src/'tdm_swell.glsl'),read(src/'surface_swell.glsl').replace('#include "tdm_swell.glsl"',''),read(src/'crest_spray.glsl'),read(src/'ocean_crest_scatter.glsl'),main[i:main.index('\n}',i)+2],read('ocean.frag')])
def before(n):return read(src.parent/'build'/'crest-perf'/n)
prev=frag
for n in ('tdm_swell.glsl','ocean_crest_scatter.glsl','crest_spray.glsl'):
 prev=prev.replace(read(src/n),before(n))
programs=[]
for frag in (prev,frag):
 prog=c.program(vertex_shader='#version 450\nvoid main(){gl_Position=vec4((gl_VertexID==1)?3.:-1.,(gl_VertexID==2)?3.:-1.,0.,1.);}',fragment_shader=frag)
 vao=c.vertex_array(prog,[])
 programs.append((prog,vao))
w,h=1280,720
out=c.simple_framebuffer((w,h),components=3)
out.use()

for prog,vao in programs:prog['iResolution'].value=(w,h,1)
import numpy as np
samples=[[],[]]
for k in range(112):
 for idx in ([0,1] if k%2 else [1,0]):
  prog,vao=programs[idx]
  prog['clockTime'].value=10+k%8*.5
  for _ in range(2):vao.render(vertices=3)
  with c.query(time=True) as q:
   for _ in range(6):vao.render(vertices=3)
  if k>=16:samples[idx].append(q.elapsed/6e6)
print(c.info['GL_RENDERER'],np.median(samples,axis=1),np.percentile(samples,[25,75],axis=1))
