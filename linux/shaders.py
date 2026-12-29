"""Rebuild Orion variants without OMM or SER on RADV."""
import ast
from collections import Counter
from pathlib import Path
import subprocess
import sys


def run(*cmd):
    return subprocess.run(cmd, check=True, stdout=subprocess.PIPE, text=True).stdout


def requirements(path):
    # Capabilities and OpExtension precede the memory model. Do not count comments.
    header = run("spirv-dis", path).split("OpMemoryModel", 1)[0]
    return ("micromap" in header.lower(), "reorder" in header.lower())


def main(root, out):
    root = root.resolve()
    src = root / "cpp/shaders"
    shipped = root / "src/main/resources/shaders"
    out.mkdir(parents=True, exist_ok=True)
    src_copy = src / 'rt_test.rgen'
    # Read only literal build parameters from the upstream deployment tool.
    tree = ast.parse((root / "_deploy_stale_spv.py").read_text())
    settings = {}
    for item in ast.walk(tree):
        if isinstance(item, ast.Assign) and isinstance(item.targets[0], ast.Name):
            name = item.targets[0].id
            if name in {"BASE_FLAGS", "EXTRA_FLAGS", "sharc_update_flags"}:
                settings[name] = ast.literal_eval(item.value)
    flags = settings["EXTRA_FLAGS"]
    flags.update({
        "rt_test.rgen.spv": [],
        "rt_test_gi_half.rgen.spv": ["-DGI_HALFRES=1"],
        "rt_test_sharc_update.rgen.spv": settings["sharc_update_flags"],
        # Diagnostic branch in material_callable.glsl, not in collect_targets().
        "rt_test_k2_nocall.rgen.spv": ["-DORION_K2_TRANSPORT", "-DORION_K2_NO_CALLABLE"],
    })
    caps = {}
    for spv in sorted(shipped.glob("*.spv")):
        run("spirv-val", "--target-env", "vulkan1.4", spv)
        caps[spv.name] = requirements(spv)
    print("Shipped SPIR-V validated:", len(caps), " (OMM, SER):", Counter(caps.values()))
    targets = [k for k, (omm, _) in caps.items() if omm and "_ser." not in k]
    if len(targets) != 19:
        raise ValueError("Unexpected shader inventory for ab2768d")

    # K2-I composition also consumes the Linux diffuse distance tag.
    if "rt_test_k2i_compose.comp.spv" not in targets:
        targets.append("rt_test_k2i_compose.comp.spv")

    def compile_shader(source, name, macros, disable):
        stage = "comp" if name.endswith(".comp.spv") else "rgen"
        dest = out / name
        command = ["glslangValidator", "-V", "--target-env", "vulkan1.2",
                   "-S", stage, "-e", "main", "-I" + str(src), *settings["BASE_FLAGS"],
                   "-DORION_RMISS_SLIM=1", "-DORION_PRIME_NRD=1", *macros]
        if disable:
            command.append("-DORION_SECONDARY_OMM_2STATE=0")
        subprocess.run([*command, "--quiet", "-o", dest, source], check=True)
        run("spirv-val", "--target-env", "vulkan1.4", dest)
        return requirements(dest)

    for name in targets:
        if compile_shader(src_copy, name, flags[name], True) != (False, False):
            raise ValueError("OMM/SER capability still present: " + name)
        print("Validated without OMM or SER:", name)

if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(Path(sys.argv[1]), Path(sys.argv[2]))
