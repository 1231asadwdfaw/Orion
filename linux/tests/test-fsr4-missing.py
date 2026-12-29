"""Run the same backend in isolation without the FSR model files."""
from pathlib import Path
from shutil import copy2
from subprocess import run
from tempfile import TemporaryDirectory

build = Path(__file__).resolve().parents[2] / 'build/linux'
with TemporaryDirectory(dir=build) as tmp:
    dest = Path(tmp)
    for name in ('nrd-test', 'librtx_backend.so', 'libprime_nrd.so'):
        copy2(build / name, dest)
    (dest / 'shaders').mkdir()
    for shader in (build / 'shaders').glob('*.spv'):
        copy2(shader, dest / 'shaders')
    run([dest / 'nrd-test', '--fsr4-missing'], check=True)
