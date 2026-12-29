import json,pathlib
p=pathlib.Path
c=p.home()/'.gradle/caches/'
m=json.loads((c/'fabric-loom/26.3/mojang_minecraft_info.json').read_text())
cp=[c/'fabric-loom/minecraftMaven/net/minecraft/minecraft-merged-deobf/26.3/minecraft-merged-deobf-26.3.jar']
def add(dep):
    s=dep.split(':')
    if len(s)!=3: return
    cp.append(next((c/'modules-2/files-2.1'/s[0]/s[1]/s[2]).glob(f'*/{s[1]}-{s[2]}.jar')))
for l in m['libraries']:add(l['name'])
for dep in ['net.fabricmc:fabric-loader:0.19.5','net.fabricmc:sponge-mixin:0.17.3+mixin.0.8.7','io.github.llamalad7:mixinextras-fabric:0.5.4','org.ow2.asm:asm:9.10.1','org.ow2.asm:asm-tree:9.10.1','org.jetbrains:annotations:26.0.2-1']:add(dep)
cp.extend(sorted(p('libs').glob('*.jar')))
cp.extend(sorted(p('cpp/shaders').glob('DistantHorizons-*.jar')))
assert all(i.exists() for i in cp)
p('build/classpath').write_text(':'.join(map(str,cp)))
