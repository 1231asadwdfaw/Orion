"""Run with Python + Pillow in an x64 MSVC developer shell or with g++."""

import shutil
import subprocess
import tempfile
from pathlib import Path

from PIL import Image


def test_bc7_metal():
    cpp = Path(__file__).resolve().parents[2] / "cpp"
    encoder = cpp / "external/bc7enc"
    # Compile the actual CPU encoder without the JNI/Vulkan runtime.
    source = (cpp / "backend/Textures.cpp").read_text(encoding="utf-8")
    start = source.index("void pbrBc7ParamsInit(")
    end = source.index("\n}", source.index("void pbrEncodeBc7BlockRows(", start)) + 2
    driver = """
#include "bc7enc.h"
#include <cstring>
#include <cstdio>
#include <initializer_list>
""" + source[start:end] + """
int main() {
    bc7enc_compress_block_init();
    bc7enc_compress_block_params params;
    pbrBc7ParamsInit(params);
    for (int code : {238, 255, 237, 229, -1}) {
        unsigned char rgba[64], out[16];
        for (int i = 0; i < 16; ++i) {
            rgba[4*i] = i == 0 ? 103 : (i < 4 || i%4 == 0 ? 111 : 120);
            rgba[4*i+1] = code < 0 ? (i == 1 ? 237 : 238) : code;
            rgba[4*i+2] = 0;
            rgba[4*i+3] = 255;
        }
        for (bool spec : {false, true}) {
            pbrEncodeBc7BlockRows(rgba, 4, 4, 1, out, params, 0, 1, spec);
            for (auto byte : out) printf("%02x", byte);
            puts("");
        }
    }
}
"""
    with tempfile.TemporaryDirectory() as temp:
        binary = Path(temp) / "probe.exe"
        (Path(temp) / "probe.cpp").write_text(driver, encoding="utf-8")
        flags = (["cl", "/nologo", "/utf-8", "/EHsc", "/I" + str(encoder), "/Fe:probe.exe"]
                 if shutil.which("cl") else ["g++", "-std=c++17", "-I", str(encoder), "-o", "probe.exe"])
        subprocess.run(flags + ["probe.cpp", str(encoder / "bc7enc.cpp")], cwd=temp, check=True)
        blocks = subprocess.check_output([str(binary)]).decode().splitlines()
    assert len(blocks) == 10
    for i, code in enumerate((238, 255, 237, 229, -1)):
        control, spec = blocks[i*2:i*2+2]
        decoded = Image.frombytes("RGBA", (4, 4), bytes.fromhex(spec), "bcn", 7)
        assert decoded.getextrema()[3] == (255, 255)
        if code >= 238:
            assert decoded.getextrema()[1][0] >= 238
        else:
            # Silver, dielectric and mixed blocks must keep the original encoding.
            assert spec == control
            if code == 237:
                assert decoded.getextrema()[1] == (237, 237)


if __name__ == "__main__":
    test_bc7_metal()
