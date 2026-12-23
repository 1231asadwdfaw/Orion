import sys,os,pathlib,concurrent.futures as cf
sys.path.insert(0,os.getcwd())
import _deploy_stale_spv as d
import shutil
root=pathlib.Path(__file__).resolve().parent
folder=pathlib.Path('cpp/build/surf-preview/tdm-check').resolve()
folder.mkdir(parents=True,exist_ok=True)
for file in pathlib.Path('cpp/shaders').iterdir():
 if file.suffix in ('.glsl','.h','.rgen','.comp','.inc','.rchit','.rahit','.rmiss','.rint','.rcall'):
  shutil.copyfile(file,folder/file.name)
s=(folder/'surface_swell.glsl').read_text(encoding='utf8')
s='#ifndef SURFACE_SWELL_GLSL\n#define SURFACE_SWELL_GLSL\n'+(root/'tdm_swell.glsl').read_text(encoding='utf8')+'\n'+s[s.index('float swellWash'):]
(folder/'surface_swell.glsl').write_text(s,encoding='utf8')
def test(t):
 src,out,flags=t
 dest=folder/pathlib.Path(out).name
 src=str(folder/pathlib.Path(src).name)
 ok,msg,ver=d.build(src,str(dest),flags+["-I"+str(pathlib.Path("cpp/shaders").resolve())])
 if not ok: print(out,msg[:1200],flush=True)
 return ok
ts=[t for t in d.collect_targets() if any('rgen_main_body.glsl' in str(f) or 'rgen_pbr_eval.glsl' in str(f) for f in d.include_closure(t[0]))]
with cf.ThreadPoolExecutor(4) as pool:
 results=list(pool.map(test,ts))
print('compiled',sum(results),'of',len(ts))
