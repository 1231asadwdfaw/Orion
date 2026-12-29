# Third-Party Notices

`LICENSE` (Apache-2.0) covers **Orion's own source code and assets only**. The third-party
components redistributed alongside it (NVIDIA RTX SDKs binaries, Distant Horizons,
Dear ImGui, third-party textures, ...) remain under their own terms — see the
sections below and the full texts in `licenses/`.

---

The Tyndall cumulus cloud preset and density-shaping approach were adapted
from `tyndall-clouds`, Copyright (c) 2026 ProxySudo contributors, supplied
with this project as `tyndall-clouds-main.zip`.

The source project is licensed under the MIT License. This project does not
include its Rust/wgpu renderer; its ideas were reimplemented for the existing
Vulkan compute-cloud pipeline.

MIT License

Copyright (c) 2026 ProxySudo contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

--------------------------------------------------------------------------------

## Additional source records

The scope of these entries includes source, adapted assets and compiled forms.
See [the provenance review](SOURCE_GAPS.md) for missing evidence.

| Component | Origin and changes | License or evidence |
|---|---|---|
| `cpp/shaders/tdm_swell.glsl`, Seascape-derived code in `previews/` and compiled wave implementation | [Seascape](https://www.shadertoy.com/view/Ms2SD1), Alexander Alekseev (TDM), 2014. Adapted wave bands, filtering, intersections and biome response. | [CC BY-NC-SA 3.0](https://creativecommons.org/licenses/by-nc-sa/3.0/). See `SEASCAPE_CREDITS.txt` in the JAR. |
| `assets/orion/sounds/end/roll_1.ogg` through `roll_3.ogg` | [rbh-thunder-storm](https://freesound.org/people/RHumphries/sounds/2523/) by RHumphries (2005), edited excerpts with pitch, filtering, reflections and fades | [CC BY 3.0](https://creativecommons.org/licenses/by/3.0/), see adjacent `CREDITS.txt`. |
| `shaders/lens_water.rgba8` | [ambientCG](https://ambientcg.com/), Lennart Demes. Leaking013C, Leaking014A, Leaking016C and Leaking018C displacement maps rescaled and packed into four channels | [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/), individual links in `LENS_WATER_CREDITS.txt`. |
| `assets/orion/textures/rt_lightning.png` | [lightnings](https://opengameart.org/content/lightnings) by hdst, source file `lighting_0.png`, recorded in EntityRtCapture at commit 9eedc08 | CC0 |
| `shaders/blue_noise_128x128x64.r8` and its source-tree copy | NVIDIA Corporation (2021), [DXVK Remix blue noise table](https://github.com/NVIDIAGameWorks/dxvk-remix/blob/main/src/util/util_blueNoise_128x128x64.h), exported as R8 bytes | File-specific MIT notice in `licenses/NVIDIA-BlueNoise-MIT.txt`. |
| `cpp/external/bc7enc/bc7enc.{cpp,h}` | bc7enc (see the vendored header and license), Richard Geldreich, Jr. (2020–2021) | Upstream alternatives in `licenses/bc7enc.txt`. |
| `com.example.client.cull` | [OcclusionCulling](https://github.com/LogisticsCraft/OcclusionCulling), LogisticsCraft (2021), adapted for Orion. The integration also cites [tr7zw](https://github.com/tr7zw)'s entity culling scheduling and [PlayTechs grid traversal](http://playtechs.blogspot.de/2007/03/raytracing-on-grid.html). | `licenses/OcclusionCulling-MIT.txt` covers LogisticsCraft's code only. |
| Gradle wrapper scripts and `gradle/wrapper/gradle-wrapper.jar` | [Gradle](https://github.com/gradle/gradle), build tooling | See script headers and `licenses/Apache-2.0.txt`. |

## Cloud weather map

`cloud_weather_nubis_512.rgba8` was reproduced byte for byte from the local
Godot Volumetric Clouds demo input `lib_godot_clayjohn/cloud_sky/weather.bmp`.
Input SHA-256: `4956dd6d9b0b95853ecd5e7de0dfa1824ea9d32f5cb6b589a726b2d0304d6af4`.
Orion remaps RGB, normalizes coverage, applies periodic Gaussian filters
and derives a height channel. The local generator is generate_nubis_weather_512.py.
The demo's code notices are preserved in licenses/Godot-Cloud-Demo.txt.
The bitmap's original authorship and terms remain open.

## Training and generated resources

Local trainers include train_ae_v1, train_neural_cloud_ms, train_cloud_stsr,
train_cloud_weather, train_cloud_resolve, train_fog_ms, train_sky_v1,
train_uds_sky, train_uds_weather, train_uds_cloud_ms, train_caustic_resolve_v1
and train_water_ms_v1. See SOURCE_GAPS.md for the limits of this record.
The upper rain tiles in rt_rain_streaks.png are generated by the local
rain_atlas/gen_streaks.py tool. Snow tile credits follow below.

## psrdnoise (water_psrdnoise.glsl)

The water surface's non-repeating wave field uses `psrdnoise2.glsl`, vendored
verbatim from https://github.com/stegu/psrdnoise (src/psrdnoise2.glsl, version
2021-12-02), Copyright (c) 2021 Stefan Gustavson and Ian McEwan, supplied with
this project as `cpp/shaders/water_psrdnoise.glsl` (MIT license text preserved
in the file header). The 2-D simplex gradient noise with analytic derivatives
provides the non-periodic wave octaves; the octaves themselves (domain
rotation, advection, amplitude table) are this project's own composition in
`cpp/shaders/water_noise_wave.glsl`.

MIT License

Copyright (c) 2021 Stefan Gustavson and Ian McEwan

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

--------------------------------------------------------------------------------

## Snowflake icons (rt_rain_streaks.png, bottom half; tools/snow_atlas/)

The 16 snowflake tiles in the bottom half of the weather atlas
`assets/orion/textures/rt_rain_streaks.png` are derived from two icons by
Lorc, downloaded from https://game-icons.net/ (snowflake-1, snowflake-2;
white-on-transparent 512x512 PNGs), used and modified (rotated, mirrored,
rescaled, re-tiled) under the Creative Commons Attribution 3.0 Unported
License (CC BY 3.0).

Copyright (c) Lorc, via game-icons.net

Licensed under CC BY 3.0: https://creativecommons.org/licenses/by/3.0/


--------------------------------------------------------------------------------

## SHaRC (cpp/shaders/sharc/*.h)

This software contains source code provided by NVIDIA Corporation.

Vendored verbatim from https://github.com/NVIDIAGameWorks/Spatial-Hash-Radiance-Cache
(revision 4e21b58, v1.8.3), supplied with this project as
`cpp/shaders/sharc/SharcCommon.h`, `HashGridCommon.h`, `SharcTypes.h`,
`HashGridTypes.h` and `SharcGlslHelpers.h`. See `cpp/shaders/sharc/NOTICE.txt`
for the distribution requirements that apply, and the upstream `License.md`
for the full NVIDIA RTX SDKs License text.

The vendored files are unmodified; the surrounding renderer, the cache
resource management and the Update/Resolve/Query pass wiring are this
project's own work.

--------------------------------------------------------------------------------

## NVIDIA RTX SDKs — redistributed binaries (`src/main/resources/natives/windows/`)

This software contains NVIDIA Corporation binaries. Redistributed under the
**NVIDIA RTX SDKs License**, which permits distribution only as part of an
application and requires the license text to accompany it.

| File | Component | Terms |
|---|---|---|
| `nvngx_dlss.dll` | DLSS (Super Resolution) | NVIDIA RTX SDKs License |
| `nvngx_dlssd.dll` | DLSS Ray Reconstruction | NVIDIA RTX SDKs License |
| `nvngx_dlssg.dll` | DLSS Frame Generation | NVIDIA RTX SDKs License |
| `nvngx_deepdvc.dll` | DeepDVC | NVIDIA RTX SDKs License |
| `NvLowLatencyVk.dll` | Reflex (Vulkan low latency) | NVIDIA SDK License Agreement |
| `sl.common.dll`, `sl.interposer.dll` | Streamline runtime | NVIDIA SDK License Agreement |
| `sl.dlss.dll`, `sl.dlss_d.dll`, `sl.dlss_g.dll` | Streamline DLSS plugins | NVIDIA SDK License Agreement |
| `sl.reflex.dll`, `sl.pcl.dll`, `sl.nvperf.dll` | Streamline Reflex / PCL / NVPerf | NVIDIA SDK License Agreement |
| `sl.nis.dll`, `sl.directsr.dll`, `sl.deepdvc.dll` | Streamline NIS / DirectSR / DeepDVC | NVIDIA SDK License Agreement |

Full texts:

* `licenses/NVIDIA-RTX-SDKs-License.txt`
* `licenses/NVIDIA-SDK-License-Agreement.txt`

`rtx_backend.dll` and `orion_farfield.dll` are this project's own code and are covered by the Apache-2.0 license.

NVIDIA, DLSS, Reflex and RTX are trademarks of NVIDIA Corporation.

--------------------------------------------------------------------------------

## NVIDIA NRD / OMM (vendored at build time, `cpp/deps/`)

The NRD (`cpp/deps/NRD`) and OMM (`cpp/deps/OMM`) SDK headers and prebuilt
libraries are pulled in for the build only and are **not** part of this
repository. They ship under the NVIDIA RTX SDKs License
(`cpp/deps/NRD/LICENSE.txt`, `cpp/deps/OMM/LICENSE.txt` in a local checkout).

Small NRD helper function ports in `cpp/shaders/nrd_prepare.comp`,
`rt_di_prepare.comp` and `rt_direct_atrous.comp` also remain subject to the
NVIDIA RTX SDKs License. This software contains source code provided by
NVIDIA Corporation.

--------------------------------------------------------------------------------

## Distant Horizons (`cpp/shaders/DistantHorizons-*.jar`, `libs/DistantHorizonsApi-*.jar`)

Distant Horizons is licensed under **LGPL-3.0**. The mod is a compile-time and
runtime dependency only: it is never bundled into the Orion jar. The copies
kept under `cpp/shaders/` and `libs/` exist so the client sources compile on a
machine where DH is not installed in `run/mods`.

Upstream: https://gitlab.com/distant-horizons-team/distant-horizons
Sources for the LGPL binaries are available from upstream.
Full texts: `licenses/DistantHorizons-LGPL-3.0.txt`,
`licenses/DistantHorizons-GPL-3.0.txt`,
`licenses/DistantHorizons-LOGOS-CC-BY-SA-4.0.txt`.

--------------------------------------------------------------------------------

## Dear ImGui (`cpp/external/imgui`)

Vendored verbatim, MIT license, Copyright (c) 2014-2024 Omar Cornut.
Full text: `licenses/ImGui-MIT.txt`.

--------------------------------------------------------------------------------

## ACES 2.0 output transform (`tools/aces2/`)

The colour pipeline's tone-mapping / output-transform constants
(`tools/aces2/aces2_tables.glsl`) are generated by `tools/aces2/port.py`, a
function-by-function port of the official **ACES 2.0 CTL** reference
implementation, licensed **Apache-2.0** (ACES Project / Academy Software
Foundation).

Upstream: https://github.com/ampas/aces-dev — Apache-2.0
text: https://www.apache.org/licenses/LICENSE-2.0

Copyright Contributors to the ACES Project. See `licenses/Apache-2.0.txt`.
The local CTL references are build inputs. Orion distributes the generated tables.

## Planet and sky textures

NASA SVS / Ernie Wright, [Deep Star Maps 2020](https://svs.gsfc.nasa.gov/4851/)
and [CGI Moon Kit](https://svs.gsfc.nasa.gov/4720/). See
`assets/orion/textures/END_SKY_CREDITS.txt` for current processing and
historical Solar System Scope (CC BY 4.0) and NASA Visible Earth credits.

## Minecraft / Fabric

Minecraft is not redistributed by this project. Orion is a mod that runs on top
of a user-supplied, legitimately licensed Minecraft installation. Minecraft is a
trademark of Mojang Studios; the Fabric loader is a separate project with its
own license.

## Crest foam texture

`crest_foam.r8` contains the original 450 × 450 grayscale samples of
[Wave Harmonic's Foam2.png](https://github.com/wave-harmonic/crest/blob/03cad6837584918bfcc9c8cb54b8888b987178cc/crest/Assets/Crest/Crest/Textures/Foam2.png)
decoded without resampling.

MIT License

Copyright (c) 2019 Wave Harmonic and contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

--------------------------------------------------------------------------------

## NVIDIA RTX Remix source-level portions (MIT)

Orion's own source code is licensed under Apache-2.0 (`LICENSE`). Source-level
portions derived from NVIDIA RTX Remix — including the base material in
`cpp/shaders/rgen_main_body.glsl`, `uintHash` / `unorm23ToFloat` in
`cpp/shaders/rgen_rng.glsl`, and alpha-blend surface state accumulation in
`cpp/shaders/glass_chain_common.glsl` — remain under the MIT license,
Copyright (c) 2023-2024 NVIDIA CORPORATION. Full license text is preserved
in `licenses/RTX-Remix-MIT.txt` (bundled in the JAR) and in the file header of
`rgen_main_body.glsl`.

## Experimental Linux port

`cpp/shaders/prime_nrd_common.glsl` adapts material factors and signal
normalization from RTest's `src/main/resources/prime/shaders/nrd_motion.comp`.
See the file header and [RTest GPL v3 text](licenses/RTest-GPL-3.0.txt).

The Linux build consumes an external RTest NRD bridge and can optionally
consume a local FSR 4.1.1 Vulkan port. These runtime packages and model
assets are not included in this contribution. See [Linux build notes](linux/README.md)
for local dependencies and packaging limitations.
