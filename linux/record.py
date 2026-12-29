"""Archive local Orion test runs, or parse saved logs without launching Minecraft."""
import argparse
import csv
import datetime as dt
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
GAME = ROOT/'run/linux'
DEST = ROOT.parent/'测试记录'

def fields(line):
    return dict(re.findall(r'([A-Za-z0-9_]+)=([0-9.-]+)',line))

def coverage_row(line, number):
    data = fields(line.split('[NRD-COVERAGE]', 1)[1])
    primary = ('split', 'skyRange', 'unsplit', 'badGuide', 'lod')
    subsets = ('diffuseHit', 'moving', 'residual10', 'softLimit')
    try:
        row = {k: int(data[k]) for k in ('cameraFrame','width','height', *primary, *subsets)}
    except (KeyError, ValueError):
        return None
    try:
        row['lodSplit'] = int(data.get('lodSplit', 0))  # P0/P1 logs only had bypassed LOD.
        row['lodNightCache'] = int(data.get('lodNightCache', 0))
    except ValueError:
        return None
    total = row['width'] * row['height']
    if (min(row.values()) < 0 or not total or sum(row[k] for k in primary) != total
            or row['lodSplit'] + row['diffuseHit'] > row['split']
            or row['lodNightCache'] > row['lodSplit']
            or any(row[k] > row['split'] for k in subsets)):
        return None
    lod_total = row['lod'] + row['lodSplit']
    row['lodCoveragePct'] = round(100 * row['lodSplit'] / lod_total, 3) if lod_total else None
    row['splitPct'] = round(100 * row['split'] / total, 3)
    for k in subsets:
        row[k+'PctOfSplit'] = round(100 * row[k] / row['split'], 3) if row['split'] else None
    return dict(line=number, **row)


def log_lines(path):
    with path.open(errors='replace') as client:
        yield from enumerate(client, 1)


def parse(directory):
    frames, memory, cpu, events, ranges = [], [], [], [], []
    gpu = []
    active = False
    denoiser = "unknown"
    tuning = []
    coverage = []
    rejected = 0
    nrd_seen = False
    fsr4_seen = False
    fsr4_fallbacks = 0
    nrd_fallbacks = 0
    fault = None
    last = 0
    for n, line in log_lines(directory/'client.log'):
        if '[NRD-COVERAGE]' in line:
            row = coverage_row(line, n)
            if row is None:
                rejected += 1
            else:
                coverage.append(row)
        if '[NRD-PRIME] tuning ' in line:
            tuning.append(dict(line=n, **fields(line.split('[NRD-PRIME] tuning ', 1)[1])))
        if '[NRD-PRIME] RAW fallback' in line:
            nrd_fallbacks += 1
        if '[NRD-BLIT] blit' in line:
            denoiser = "REBLUR"
            nrd_seen = active = True
        elif '[RAW-NO-DENOISE] blit' in line:
            denoiser = "RAW"
            active = True
        elif '[FSR4] recorded' in line:
            fsr4_seen = active = True
            denoiser = "REBLUR+FSR4" if "input=REBLUR" in line else "RAW+FSR4"
        elif '[FSR4]' in line and 'linear fallback' in line:
            fsr4_fallbacks += 1
        if '[HEARTBEAT]' in line:
            last = int(fields(line).get('frame',last))
        if '[FRAME BUDGET]' in line and active:
            data = fields(line)
            ms = float(data['avgIntervalMs'])
            frames.append(dict(time=line[1:9], line=n, output_at_log=denoiser, fps=round(1000/ms,2) if ms else '', **data))
        if '[PERF L10 GPU]' in line and ' avgMs ' in line:
            meta, stages = line.split(' avgMs ', 1)
            info = fields(meta)
            ms = fields(stages)
            gpu.append(dict(line=n, serial=info['frame'], window=info['win'],
                            output_at_log=denoiser, dispatch=meta.split('dispatch=')[-1].strip() if 'dispatch=' in meta else '',
                            frame_ms=ms.pop('frame'), **ms))
        if '[VRAM PROBE]' in line:
            memory.append(dict(line=n, **fields(line)))
        if '[PERF L10 CPUPHASE]' in line and ' avgMs ' in line and active:
            cpu.append(dict(line=n, **fields(line)))
        if '[ORION-FREE]' in line:
            match = re.search(r'address=(0x[0-9a-fA-F]+) bytes=(\d+)',line)
            if match:
                ranges.append((int(match[1],16),int(match[2]),n,line.rstrip()))
        if match := re.search(r'GPUVM fault detected at address (0x[0-9a-fA-F]+)',line):
            fault = int(match[1],16)
        if any(t in line for t in ['Orion test build', '[ORION-WINDOW]', '[ORION-OVERLAY]', '[ORION-LOD-ATLAS]', '[ORION-LOD-REUSE]', 'Using graphics backend',
            'Failed to create backend Vulkan', 'ERROR]: vk', '[RT BOOT]', '[RT RESIZE]', '[RT REBIND]', '[DLSS DEPTH DESCRIPTOR]', 'Using graphics device:', 'Starting integrated',
            '[RAW-NO-DENOISE]', '[NRD-COVERAGE]', '[NRD-PRIME]', '[NRD-BLIT]', '[FSR4]', '[HEARTBEAT]', '[REGION BLAS]', '[VRAM PROBE]',
            '[TLAS UPDATE]', '[PERF L10 GPU]', 'VUID-', 'GPUVM fault', 'hard recovery',
            'FAULT_STATUS', 'RW:', 'CLIENT_ID:', '[CHECK FAILED]', 'terminate in ', 'VK_ERROR_DEVICE_LOST']):
            events.append(f'{n}: {line.rstrip()}')
    for name, rows in [('frames',frames),('vram',memory),('cpu',cpu),('gpu_avg_ms',gpu),('nrd_tuning',tuning),('nrd_coverage',coverage)]:
        with (directory/(name+'.csv')).open('w',newline='') as out:
            if not rows: continue
            wr = csv.DictWriter(out,fieldnames=list(dict.fromkeys(k for row in rows for k in row)))
            wr.writeheader()
            wr.writerows(rows)
    (directory/'events.log').write_text('\n'.join(events)+'\n')
    hits = [f'{n}: {line}' for addr,size,n,line in ranges if fault is not None and addr <= fault < addr+size]
    # RADV sometimes reports a 48-bit VA while Vulkan prints sign-extended addresses.
    # Compare the low bits separately. Aliases and later reuse are both possible.
    mask = (1 << 48) - 1
    aliases = [f'{n}: {line}' for addr,size,n,line in ranges if fault is not None
               and 0 <= (fault & mask) - (addr & mask) < size]
    lost = fault is not None or any('VK_ERROR_DEVICE_LOST' in e or 'VkResult=-4' in e or 'hard recovery' in e for e in events)
    tail = frames[-3:]
    total_pixels = sum(r['width'] * r['height'] for r in coverage)
    lod_split = sum(r['lodSplit'] for r in coverage)
    lod_total = lod_split + sum(r['lod'] for r in coverage)
    result = dict(lod_coverage_pct=round(100 * lod_split / lod_total, 3) if lod_total else None,
                  lod_night_cache_pixels=sum(r['lodNightCache'] for r in coverage),
                  coverage_samples=len(coverage), coverage_rejected=rejected,
                  split_pixel_pct=round(100 * sum(r['split'] for r in coverage) / total_pixels, 3) if total_pixels else None,
                  fsr4_seen=fsr4_seen,fsr4_fallbacks=fsr4_fallbacks,
                  device_lost=lost, nrd_blit_seen=nrd_seen, nrd_fallbacks=nrd_fallbacks, gpu_fault=hex(fault) if fault is not None else None,
                  last_heartbeat=last, released_ranges=len(ranges), low48_candidates=aliases[-10:], possible_address_matches=hits[-10:],
                  frame_windows=len(frames), last_three_windows_fps=round(sum(int(r['frames']) for r in tail)*1000 /
                  sum(float(r['avgIntervalMs'])*int(r['frames']) for r in tail),2) if tail else None)
    (directory/'summary.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result),flush=True)
    return 2 if lost else (0 if active and last >= 1201 else 1)

def sensors():
    for dev in sorted(Path('/sys/class/drm').glob('card[0-9]*/device')):
        if not (dev/'gpu_busy_percent').exists(): continue
        hw = next((dev/'hwmon').glob('hwmon*'),None)
        if hw and (hw/'name').read_text().strip() == 'amdgpu':
            return {'busy_percent':dev/'gpu_busy_percent','vram_bytes':dev/'mem_info_vram_used',
                    'edge_millic':hw/'temp1_input','junction_millic':hw/'temp2_input',
                    'power_microwatts':hw/'power1_average'}
    return {}

def record(validate):
    directory = DEST/dt.datetime.now().strftime('%Y%m%d-%H%M%S')
    directory.mkdir(parents=True)
    print(directory,flush=True)
    env = dict(os.environ,ORION_PERF_TIMESTAMPS='1',ORION_LOG_FREES='1',ORION_TRACE_OVERLAY='1')
    env.setdefault('ORION_NRD_COVERAGE', '60')
    if validate: env['VK_INSTANCE_LAYERS']='VK_LAYER_KHRONOS_validation'
    paths = sensors()
    with (directory/'client.log').open('w') as out, (directory/'sensors.csv').open('w',newline='',buffering=1) as samples:
        wr = csv.writer(samples)
        wr.writerow(['time','elapsed_s','log_bytes',*paths])
        start = time.monotonic()
        proc = subprocess.Popen([sys.executable,str(ROOT/'linux/run.py'),'--quickPlaySingleplayer','OrionTest'],
                                env=env,stdout=out,stderr=subprocess.STDOUT)
        while proc.poll() is None:
            values = []
            for path in paths.values():
                try: values.append(int(path.read_text()))
                except (OSError,ValueError): values.append('')
            wr.writerow([dt.datetime.now().astimezone().isoformat(timespec='milliseconds'),
                         round(time.monotonic()-start,3),os.fstat(out.fileno()).st_size,*values])
            time.sleep(0.5)
    for src in (GAME/'options.txt', GAME/'config/rtx-settings.json'):
        if src.exists(): shutil.copyfile(src,directory/src.name)
    (directory/'run.json').write_text(json.dumps(dict(exit=proc.returncode,validation=validate,maximized_requested=env.get('ORION_MAXIMIZED')=='1',
                      coverage_interval=env['ORION_NRD_COVERAGE'],nrd_lod=env.get('ORION_NRD_LOD')!='0',nrd_view=env.get('ORION_NRD_VIEW'),
                      window_requested=env.get('ORION_WINDOW_EXTENT','960x540'),
                      rt_requested=env.get('ORION_RT_EXTENT'),denoiser_override=env.get('ORION_DENOISER'),atlas_ab=env.get('ORION_ATLAS_AB')=='1'),indent=2))
    result = parse(directory)
    return result if result else int(proc.returncode != 0)

if __name__=='__main__':
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--parse',type=Path)
    mode.add_argument('--record',action='store_true')
    parser.add_argument('--validate',action='store_true')
    args=parser.parse_args()
    sys.exit(parse(args.parse) if args.parse else record(args.validate))
