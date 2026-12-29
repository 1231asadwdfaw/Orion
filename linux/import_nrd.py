"""Preview or import compatible RTest settings into the isolated Orion instance."""
import argparse
import fcntl
import json
import math
import os
from pathlib import Path
import subprocess
import tempfile
import tomllib

ROOT = Path(__file__).resolve().parents[1]
GAME = ROOT / 'run/linux'


def compare(source, current):
    jdk = Path(os.environ.get('ORION_JDK', '/usr/lib/jvm/java-25-openjdk'))
    jar = ROOT / 'build/libs/orion-linux.jar'
    deps = ROOT / 'build/classpath'
    if not jar.is_file() or not deps.is_file():
        raise ValueError('请先构建 Orion Linux 版')
    values = {k: v for k, v in source.items() if k.startswith('nrd')
              and isinstance(v, (bool, int, float)) and math.isfinite(v)}
    proc = subprocess.run(
        [jdk / 'bin/java', '-cp', f'{jar}:{deps.read_text().strip()}', ROOT / 'linux/NrdProfile.java'],
        input=json.dumps(dict(source=values, current=current), allow_nan=False),
        stdout=subprocess.PIPE, text=True, check=True, cwd=ROOT)
    return json.loads(proc.stdout)


def transfer(source_path, game, apply=False):
    with source_path.open('rb') as f:
        source = tomllib.load(f)
    target = game / 'config/rtx-settings.json'
    if target.is_symlink() or not target.resolve().is_relative_to(game.resolve()):
        raise ValueError('目标必须是 Orion 实例内的普通配置文件')
    original = target.read_bytes()
    config = json.loads(original)
    if not isinstance(config, dict) or not isinstance(config.get('nrd', {}), dict):
        raise ValueError('Orion 配置结构异常，未写入')
    plan = compare(source, config.get('nrd', {}))
    accepted, before, after = plan['accepted'], plan['before'], plan['after']
    if not accepted:
        raise ValueError('未找到兼容的 RTest 降噪参数，未写入')
    skipped = sorted(k for k in source if k.startswith('nrd') and k not in accepted)
    print(f'匹配 {len(accepted)} 项，跳过 {", ".join(skipped) or "0 项"}')
    for k, name in accepted.items():
        if source[k] != after[name]:
            print(f'  {k} 按 Orion 约束调整为 {after[name]}')
    changes = {k: v for k, v in after.items() if v != before[k]}
    for k, v in changes.items():
        print(f'  {k}  {before[k]} → {v}')
    if not changes:
        print('实际取值一致，无需写入')
        return
    if not apply:
        print('仅预览，添加 --apply 可写入 Orion')
        return
    config.setdefault('nrd', {}).update(changes)
    data = json.dumps(config, ensure_ascii=False, indent=2, allow_nan=False) + '\n'
    with (game / '.orion.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if target.read_bytes() != original:
            raise ValueError('预览期间 Orion 配置有变化，请重新预览')
        with tempfile.NamedTemporaryFile(dir=target.parent, prefix='rtx-settings-', suffix='.bak',
                                         delete=False) as backup:
            backup.write(original)
        with tempfile.TemporaryDirectory(dir=target.parent) as staging:
            tmp = Path(staging) / target.name
            tmp.write_text(data, encoding='utf-8')
            tmp.chmod(target.stat().st_mode & 0o777)
            os.replace(tmp, target)
        print(f'已更新 Orion，备份位于 {backup.name}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='RTest 的 rtest-client.toml 路径')
    parser.add_argument('--apply', action='store_true', help='写入隔离实例，默认仅预览')
    args = parser.parse_args()
    try:
        transfer(args.source, GAME, args.apply)
    except BlockingIOError:
        parser.error('Orion 正在运行，请退出游戏后再导入')
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
