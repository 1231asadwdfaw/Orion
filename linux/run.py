"""Run the isolated 26.3 Fabric port with locally installed libraries, without account credentials."""
from pathlib import Path
import json,os,sys,shutil,resource
root=Path(__file__).resolve().parents[1]
mc=Path.home()/'.minecraft'
v=mc/'versions/26.3-Fabric'
game=root/'run/linux'
mods=game/'mods'
mods.mkdir(parents=True,exist_ok=True)
j=json.loads((v/'26.3-Fabric.json').read_text())
cp=[]
for lib in j['libraries']:
    if 'rules' in lib and not any(i.get('os',{}).get('name')=='linux' and i['action']=='allow' for i in lib['rules']):continue
    s=lib['name'].split(':')
    if len(s)>3 and s[-1]!='natives-linux':continue
    file=mc/'libraries'/s[0].replace('.','/')/s[1]/s[2]/('-'.join(s[1:])+'.jar')
    if not file.is_file():raise FileNotFoundError(file)
    cp.append(file)
cp.append(v/'26.3-Fabric.jar')
import fcntl
lock=(game/'.orion.lock').open('w')
fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
os.set_inheritable(lock.fileno(), True)
variant = 'orion-linux-atlas-ab.jar' if os.getenv('ORION_ATLAS_AB') == '1' else 'orion-linux.jar'
print('Orion test build', variant, flush=True)
shutil.copyfile(root/'build/libs'/variant,mods/'orion-linux.jar')
api = next((v/'mods').glob('fabric-api-*+26.3.jar'))
shutil.copyfile(api,mods/api.name)
if not (game/'options.txt').exists():
    (game/'options.txt').write_text('version:5023\npreferredGraphicsBackend:"vulkan"\nrenderDistance:6\nsimulationDistance:5\nmaxFps:60\nfullscreen:false\npauseOnLostFocus:false\nlang:zh_cn\n')
window = os.getenv('ORION_WINDOW_EXTENT', '960x540').split('x')
if len(window) != 2 or not all(s.isascii() and s.isdecimal() and 64 <= int(s) <= 16384 for s in window):
    raise ValueError('Expected ORION_WINDOW_EXTENT=WIDTHxHEIGHT')
java=Path(os.getenv('ORION_JDK','/usr/lib/jvm/java-25-openjdk'))/'bin/java'
resource.setrlimit(resource.RLIMIT_CORE,(0,0))
os.chdir(game)
args=[str(java),'-Xmx5G','--enable-native-access=ALL-UNNAMED','-Djava.net.preferIPv4Stack=true',
      '-cp',os.pathsep.join(map(str,cp)),j['mainClass'],'--username','OrionLocal','--uuid','00000000000040008000000000000001',
      '--accessToken','0','--version','26.3-Fabric','--gameDir',str(game),'--assetsDir',str(mc/'assets'),
      '--assetIndex',j['assetIndex']['id'],'--width',window[0],'--height',window[1],*sys.argv[1:]]
os.execv(str(java),args)
