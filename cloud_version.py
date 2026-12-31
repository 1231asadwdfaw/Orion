# Copyright (c) 2026 yani-neko7 (Orion contributors)
# SPDX-License-Identifier: Apache-2.0
"""Switch Yunjing and sunset passes. Run with the game closed."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory, NamedTemporaryFile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
import _deploy_stale_spv as deploy

NAMES = ('cloud_v10_ms_net.comp', 'volumetric_clouds_v5.comp', 'volumetric_cloud_resolve.comp',
         'volumetric_cloud_composite.comp', 'rt_test.rmiss', 'rr_ae_adapt.comp', 'sky_aerial_lut.comp',
         'cloud_neural_map.comp', 'cloud_neural_ms_cache.comp', 'cloud_online_residual.comp',
         'cloud_refl_dome.comp', 'cloud_shadow_cache.comp', 'rt_cloud_shadow.comp')


def publish(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(dir=path.parent, delete=False) as handle:
        tmp = Path(handle.name)
        handle.write(data)
    try:
        tmp.replace(path)
    finally:
        if tmp.exists():
            tmp.unlink()


def switch(version, work):
    sources = Path(deploy.ROOT)
    config = sources / 'cloud_version.glsl'
    original = config.read_bytes()
    label = str(version).upper()
    if label == '23':
        label = '23B'
    releases = ('19', '20', '21', '22', '23B', '23C', '24', '31')
    level = releases.index(label)
    selected = original
    for i, release in enumerate(releases[1:], 1):
        key = b'#define ORION_CLOUD_V' + release.encode('ascii') + b' '
        selected, count = re.subn(key + rb'[01]', key + (b'1' if i <= level else b'0'), selected)
        if count != 1:
            raise RuntimeError('Expected a single selector for V' + release)
    manifest = Path(deploy.FINGERPRINT_FILE)
    before = manifest.read_bytes() if manifest.exists() else None
    info = deploy.load_manifest()
    if info.get('mode') not in (None, dict(counters=deploy.COUNTERS_ENABLED, rmiss_slim=deploy.RMISS_SLIM_ENABLED)):
        raise RuntimeError('Match the existing deployment flags first')
    targets = [x for x in deploy.collect_targets() if Path(x[0]).name in NAMES]
    if ({Path(x[0]).name for x in targets} != set(NAMES) or
            not {'rt_test.rmiss.spv','rt_test_ser.rmiss.spv','rt_test_nocloud.rmiss.spv'}
            <= {Path(x[1]).name for x in targets}):
        raise RuntimeError('Unexpected cloud build targets')
    inputs = {Path(p): Path(p).read_bytes() for src, _, _ in targets for p in deploy.include_closure(src)}
    for p, data in inputs.items():
        (work / p.name).write_bytes(data)
    (work / config.name).write_bytes(selected)
    directories = list(deploy.DEPLOY_DIRS)
    if (ROOT / 'bin/main/shaders').is_dir():
        directories.append('bin/main/shaders')
    updates = {config: selected}
    for src, binary, flags in targets:
        artifact = work / Path(binary).name
        ok, log, env = deploy.build(str(work / Path(src).name), str(artifact), flags)
        if not ok:
            raise RuntimeError(log)
        validator = Path(deploy.GLSLANG).with_name('spirv-val.exe')
        subprocess.check_call([str(validator), '--target-env', env, str(artifact)])
        updates[Path(binary)] = artifact.read_bytes()
        for directory in directories:
            updates[Path(directory) / artifact.name] = updates[Path(binary)]
        print(artifact.name, env, deploy.digest(str(artifact)))
    for directory in directories:
        updates[Path(directory) / 'cloud-version.txt'] = label.encode('ascii')
    if any(p.read_bytes() != data for p, data in inputs.items()):
        raise RuntimeError('Shader sources changed during build')
    if before != (manifest.read_bytes() if manifest.exists() else None):
        raise RuntimeError('Another deployment changed the manifest')
    saved = {}
    try:
        for path, data in updates.items():
            previous = path.read_bytes() if path.exists() else None
            if previous != data:
                saved[path] = previous
                publish(path, data)
        if any(path.read_bytes() != data for path, data in updates.items()):
            raise RuntimeError('Deployment mismatch')
        for src, binary, flags in targets:
            info.setdefault('entries', {})[Path(binary).name] = deploy.entry_fingerprint(src, binary, flags)
        saved[manifest] = before
        publish(manifest, json.dumps(info, ensure_ascii=False, indent=2, sort_keys=True).encode('utf8'))
    except BaseException:
        for path, data in reversed(list(saved.items())):
            if data is not None:
                publish(path, data)
            elif path.exists():
                path.unlink()
        raise
    print('Cloud V%s deployed. Restart the game.' % label)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('version', type=str.upper, choices=("19", "20", "21", "22", "23", "23B", "23C", "24", "31"))
    os.chdir(ROOT)
    (ROOT / '.build_scratch').mkdir(exist_ok=True)
    with TemporaryDirectory(dir=ROOT / '.build_scratch') as folder:
        label = parser.parse_args().version
        switch(label, Path(folder))
