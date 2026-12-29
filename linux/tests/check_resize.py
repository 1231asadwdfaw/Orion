"""Verify completed, size-matched GPU windows in an Orion resize test recording."""
import re
import sys
from pathlib import Path


def check(path):
    log = (path / "client.log").read_text(errors="replace")
    kernel = (path / "amdgpu.log").read_text(errors="replace")
    changes = list(re.finditer(r"\[RT RESIZE\] prepared (\d+x\d+)", log))
    sizes = [c[1] for c in changes]
    if len(set(sizes)) < 2:
        print(path.name, "no size switch")
        return False
    faults = kernel.count("[gfxhub] page fault")
    tail = log[changes[1].start():]
    print(path.name, " -> ".join(sizes), "GPU page faults:", faults,
          "NRD restarts:", tail.count(" restart=1 "))
    ok = not faults and not any(token in tail for token in
        ("VK_ERROR_DEVICE_LOST", "GPUVM fault", "RAW fallback", "VUID-"))
    for i, change in enumerate(changes[1:], 1):
        if sizes[i] == sizes[i-1]:
            continue
        end = changes[i+1].start() if i+1 < len(changes) else len(log)
        window = log[change.end():end]
        if not re.search(r"\[PERF L10 GPU\].* dispatch=" + sizes[i] + r" avgMs ", window):
            print("No completed GPU window at", sizes[i])
            ok = False
    return ok


if __name__ == "__main__":
    results = [check(Path(d)) for d in sys.argv[1:]]
    sys.exit(not results or not all(results))
