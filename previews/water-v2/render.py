import os,sys,struct,subprocess as sp
from pathlib import Path
sys.path.insert(0,os.path.join(os.environ['TEMP'],'surfpreview-pkgs'))
import moderngl as gl, imageio_ffmpeg as ff
from PIL import Image,ImageDraw,ImageFont
root=Path(__file__).resolve().parent
os.chdir(root)

c=gl.create_standalone_context(require=450)
def read(n):return Path(n).read_text(encoding='utf8')
frag="""#version 450
uniform vec3 iResolution;
uniform float iTime;
const vec4 iMouse=vec4(0);
"""+read('Seascape.glsl')+'\n'+read('tdm_swell.glsl')+'\n'+read('compare.frag')
prog=c.program(vertex_shader='#version 450\nvoid main(){gl_Position=vec4((gl_VertexID==1)?3.:-1.,(gl_VertexID==2)?3.:-1.,0.,1.);}',fragment_shader=frag)
vao=c.vertex_array(prog,[])
w,h=1280,720
out=c.simple_framebuffer((w,h),components=3)
out.use()

prog['iResolution'].value=(w,h,1)
def label(shot):
 im=Image.new('RGBA',(490,85))
 d=ImageDraw.Draw(im)
 def f(n):return ImageFont.truetype('C:/Windows/Fonts/msyh.ttc',n)
 d.rounded_rectangle((0,0,476,77),9,fill=(5,21,30,177))
 d.text((16,7),['01   原版 Seascape  /  参考','02   改编版  /  同机位 · 增强涌浪','03   改编版  /  平直镜头 · 低机位'][shot],font=f(23),fill='white')
 d.text((17,45),'Seascape · Alexander Alekseev (TDM) · CC BY-NC-SA 3.0',font=f(15),fill='#c0dce3')
 return im
labels=list(map(label,range(3)))
movie=len(sys.argv)>1
if movie:
 enc=sp.Popen([ff.get_ffmpeg_exe(),'-loglevel','error','-y','-f','rawvideo','-pix_fmt','rgb24','-s','1280x720','-r','30','-i','-','-metadata','comment=Seascape by Alexander Alekseev (TDM), 2014. Original and adaptation. https://creativecommons.org/licenses/by-nc-sa/3.0/','-c:v','libx264','-preset','veryfast','-crf','15','-pix_fmt','yuv420p','-movflags','+faststart','Swell-v2.mp4'],stdin=sp.PIPE)
grid=Image.new('RGB',(1100,3*309))
for k in (range(720) if movie else [35,164,275,404,515,644]):
 shot=k//240
 t=k%240/30+2.2
 prog['iTime'].value=t
 prog['clockTime'].value=t
 prog['waveScale'].value=1.36
 prog['viewMode'].value=shot
 vao.render(vertices=3)
 im=Image.frombytes('RGB',(w,h),out.read(components=3))
 im.paste(labels[shot],(26,24),labels[shot])
 if movie:enc.stdin.write(im.tobytes())
 if k%240 in (35,164):grid.paste(im.resize((550,309)),(0 if k%240==35 else 550,shot*309))
 if k%120==0:print(k,flush=True)
if movie:
 enc.stdin.close()
 assert enc.wait()==0
grid.save('shots.jpg',quality=94)
