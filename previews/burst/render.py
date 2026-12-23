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
before=read(src.parent/'build/surf-preview/vkcheck/shore.comp')
prev='#version 450\n'+before[before.index('/*'):before.index('void main()')]+frag[frag.index('#ifndef OCEAN_CREST_SCATTER_GLSL'):].replace('2.89,mix(.23,1.36,float(enabled)),1.);','2.89);')
programs=[]
for frag in (prev,frag):
 prog=c.program(vertex_shader='#version 450\nvoid main(){gl_Position=vec4((gl_VertexID==1)?3.:-1.,(gl_VertexID==2)?3.:-1.,0.,1.);}',fragment_shader=frag)
 vao=c.vertex_array(prog,[])
 programs.append((prog,vao))
w,h=1280,720
out=c.simple_framebuffer((w,h),components=3)
out.use()

for prog,vao in programs:prog['iResolution'].value=(w,h,1)
def label(shot):
 im=Image.new('RGBA',(490,85))
 d=ImageDraw.Draw(im)
 def f(n):return ImageFont.truetype('C:/Windows/Fonts/msyh.ttc',n)
 d.rounded_rectangle((0,0,476,77),9,fill=(5,21,30,177))
 d.text((16,7),['01  原版浪尖   /   独立预览','02  新版浪尖   /   独立预览'][shot],font=f(23),fill='white')
 d.text((17,45),'Seascape · Alexander Alekseev (TDM) · CC BY-NC-SA 3.0',font=f(15),fill='#c0dce3')
 return im
labels=list(map(label,range(2)))
movie=len(sys.argv)>1
if movie:
 enc=sp.Popen([ff.get_ffmpeg_exe(),'-loglevel','error','-y','-f','rawvideo','-pix_fmt','rgb24','-s','1280x720','-r','30','-i','-','-metadata','comment=Seascape by Alexander Alekseev (TDM), 2014. Original and adaptation. https://creativecommons.org/licenses/by-nc-sa/3.0/','-c:v','libx264','-preset','veryfast','-crf','15','-pix_fmt','yuv420p','-movflags','+faststart','burst.mp4'],stdin=sp.PIPE)
grid=Image.new('RGB',(1280,720))
for k in (range(300) if movie else [55,104,205,254]):
 shot=k//150
 prog,vao=programs[shot]
 prog['clockTime'].value=k%150/30+10.0
 if 'enabled' in prog:prog['enabled'].value=1
 vao.render(vertices=3)
 im=Image.frombytes('RGB',(w,h),out.read(components=3))
 im.paste(labels[shot],(26,24),labels[shot])
 if movie:enc.stdin.write(im.tobytes())
 if k%150 in (55,104):grid.paste(im.resize((640,360)),(shot*640,0 if k%150==55 else 360))
if movie:
 enc.stdin.close()
 assert enc.wait()==0
grid.save('shots.jpg',quality=94)
