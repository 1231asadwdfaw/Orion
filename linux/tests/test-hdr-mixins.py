"""Load real transformed classes in a scratch Fabric directory. No game launch."""
import json,os,shutil,subprocess,sys,zipfile
from pathlib import Path
root=Path(__file__).resolve().parents[2]
mc=Path.home()/'.minecraft'
v=mc/'versions/26.3-Fabric'
out=root/'build/hdr/transform'
(out/'mods').mkdir(exist_ok=True,parents=True)
cp=[out]
for lib in json.loads((v/'26.3-Fabric.json').read_text())['libraries']:
    if 'rules' in lib and not any(i.get('os',{}).get('name')=='linux' and i['action']=='allow' for i in lib['rules']):continue
    s=lib['name'].split(':')
    if len(s)>3 and s[-1]!='natives-linux':continue
    cp.append(mc/'libraries'/s[0].replace('.','/')/s[1]/s[2]/('-'.join(s[1:])+'.jar'))
cp.append(v/'26.3-Fabric.jar')
cp=os.pathsep.join(map(str,cp))
shutil.copyfile(root/'build/libs/orion-linux.jar',out/'mods/orion-linux.jar')
shutil.copy(next((v/'mods').glob('fabric-api-*+26.3.jar')),out/'mods')
jdk=Path(os.getenv('ORION_JDK','/usr/lib/jvm/java-25-openjdk'))/'bin'
subprocess.run([jdk/'javac','-proc:none','-cp',cp,'-d',out,root/'linux/tests/HdrMixinTest.java'],check=True)
tests=out.parent/'tests'
tests.mkdir(exist_ok=True)
subprocess.run([jdk/'javac','-proc:none','-cp',str(out/'mods/orion-linux.jar')+os.pathsep+cp,'-d',tests,root/'linux/tests/HdrSmoke.java'],check=True)
with zipfile.ZipFile(out/'mods/hdrsmoke.jar','w') as archive:
    archive.writestr('fabric.mod.json',json.dumps(dict(schemaVersion=1,id='hdrsmoke',version='1.0.0')))
    archive.write(tests/'oriontest/HdrSmoke.class','oriontest/HdrSmoke.class')
mode='true' if '--wsi' in sys.argv else 'false'
raise SystemExit(subprocess.run([jdk/'java','-Dtest.wsi='+mode,'--enable-native-access=ALL-UNNAMED','-Djava.awt.headless=true','-cp',cp,'HdrMixinTest'],cwd=out,timeout=45).returncode)
