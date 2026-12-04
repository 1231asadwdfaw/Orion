# Orion

A real-time **path-traced renderer for Minecraft**, implemented as a Fabric mod with a custom
Vulkan backend (`rtx_backend.dll`) written in C++.

Rather than a hybrid raster/path-tracing pipeline, Orion builds its own acceleration structures
from the world's section data and renders the frame entirely with hardware ray tracing, then
uses NVIDIA DLSS Ray Reconstruction / Streamline for denoising and frame generation.

## Self-Trained Neural Rendering

The atmosphere stack — volumetric clouds, volumetric fog and the far-field LOD — is powered by
**tiny neural networks trained entirely in-house** (no GTA/other-game assets or models are used;
every network is distilled from our own Monte-Carlo ground truth and shipped as FP16 weights in
`cpp/backend/*Weights.h`):

* **Offline distillation from physically-based ground truth.** A CPU/volume path tracer
  (delta tracking + next-event estimation, dual-lobe Henyey–Greenstein, up to 48 scattering
  orders) generates per-voxel reference radiance across hundreds of randomized 3D cloud scenes.
  Each network is trained with order-decomposed targets (`k=2` double scattering, `k>=3`
  diffusion, sky/ground hemisphere escape) under a log-space Huber loss with quantization-aware
  FP16 fine-tuning.
* **Micro-networks that run inside compute shaders.** Every network is tiny (1.6k–10k params,
  2–12 KB of FP16 weights) and is inferred directly in Vulkan compute shaders with fully
  unrolled `vec4` register math (zero local arrays, zero local-memory spills). There is **no
  PyTorch / ONNX / TensorRT / CUDA runtime dependency** — inference is plain GLSL, weights sit
  in a device-local UBO, and future RTX hardware can accelerate the same math via
  `VK_NV_cooperative_vector`.
* **Neural modules currently shipped:**
  * `CloudFroxelNeuralWeights` — physics-conditioned **frustum-aligned froxel neural light
    field** (24→64×2→7): one inference per froxel replaces all per-step sun-shadow marching in
    the cloud raymarcher (~85% fewer 3D texture taps than the equivalent analytic pipeline);
  * `CloudNeuralMsWeights` — dual-cascade 3D multiple-scattering cache (order-decomposed);
  * `CloudOnlineResidual` — an **online path-traced residual pass** that keeps re-fitting a
    small correction network against live 1-spp path-traced samples at runtime, so the cloud
    look keeps converging toward ground truth even as weather changes;
  * `CloudWeatherNeural` / `CloudResolveNeural` / `CloudSrNeural` — neural weather-map
    evolution, neural temporal resolve, and neural cloud super-resolution (ST-NCSR);
  * `FogNeuralWeights` — neural volumetric-fog multiple scattering (hold-out R² up to 0.999);
  * **NRC-LOD** (`lod_neural_*`) — a neural radiance cache for the built-in far-field LOD that
    **trains itself on-GPU with an Adam compute kernel** (`lod_neural_adam.comp`) while the
    game is running.
* All hold-out metrics are printed by the offline trainers in `tools/` and are recorded in the
  headers themselves (e.g. fog `msSky R²=0.999`, cloud super-res `PSNR=31.3 dB`).

> Status: **beta**. Behaviour and configuration keys may change between builds.

## Requirements

* A legitimate copy of **Minecraft Java Edition** (26.3). Minecraft itself is **not** included
  or redistributed by this project; you must own it.
* **Windows x64**.
* An **NVIDIA RTX** GPU (Vulkan ray tracing + DLSS). Non-RTX GPUs are not supported.
* Java 25+ (the mod targets Java 25 bytecode).

Optional integrations:

* **Distant Horizons** 3.3.x — detected at runtime; without it the DH LOD path is skipped.
* **Voxy** — optional LOD provider, loaded reflectively when present.

## Building

### Java side (the mod)

```
gradlew build
```

Outputs `build/libs/orion-*.jar` (and `build/distributions/*.zip` with the shaders/DLL layout
used by releases). Requires JDK 25+; Gradle resolves the toolchain itself.

Precompiled SPIR-V is shipped in the repo under `src/main/resources/shaders/`. `distZip`
prefers `run/shaders/` when it exists (dev machines keep a deployed copy there) and falls back
to `src/main/resources/shaders/`, so a fresh clone builds without any manual setup.

To launch a dev client: `gradlew runClient`.

### Native side (`rtx_backend.dll`)

Prerequisites: **Vulkan SDK**, **JDK** (JNI headers), **Visual Studio 2022** (MSVC x64),
**CMake ≥ 3.20**.

```
cmake -S cpp -B cpp/build -G "Visual Studio 17 2022" -A x64
cmake --build cpp/build --config Release --target rtx_backend
```

The backend links against NVIDIA SDKs that are **not** included in this repository (size and
SDK terms), so `cpp/deps/` has to be populated first — the CMake configure step stops with
`NRD.lib not found` until it is:

| Path | What |
|---|---|
| `cpp/deps/streamline/include` | Streamline SDK headers |
| `cpp/deps/NRD/Include` | NRD 4.18 headers |
| `cpp/deps/NRD/_Bin/Release/NRD.lib` | NRD static library, built with `NRD_STATIC_LIBRARY=ON`, `NRD_NRI=OFF`, `NRD_SUPPORTS_QUAD_INTRINSICS=OFF` |
| `cpp/deps/NRD/build/_deps/shadermake-build/Release/ShaderMakeBlob.lib` | produced by that same NRD build |

The prebuilt runtime (`rtx_backend.dll` + the NVIDIA `nvngx_*` / `sl.*` DLLs) is checked in under
`src/main/resources/natives/windows/`, so building the mod alone is enough to run it.

Offline tools that used to live in `tools/` (cloud previewer, ACES validator) are not part of
this repository; `cpp/CMakeLists.txt` skips those targets automatically when the sources are
absent.

## Running (development)

```
gradlew runClient
```

## Debug switches

The native backend has 47 `ORION_*` environment variables that gate budgets, diagnostics,
A/B rollbacks and experimental features. They are documented in
[`docs/env-switches.md`](docs/env-switches.md) (default value, effect, restart requirement,
and which ones may not be combined).

Design decisions that used to live as long comment blocks in the source (why a threshold
is what it is, what was tried and rejected) are kept in [docs/decisions/](docs/decisions).

## License

Orion's own source code and assets are released under the **MIT License** — see [LICENSE](LICENSE).

Third-party components redistributed with it keep their own licenses (NVIDIA RTX SDKs binaries,
Distant Horizons, ImGui, and several textures). Full texts are in the [`licenses/`](licenses)
directory and summarized in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Trademarks and disclaimer

DLSS, Reflex, RTX and NVIDIA are trademarks of NVIDIA Corporation. Minecraft is a trademark of
Mojang Studios. This project is **not affiliated with, endorsed by, or sponsored by** NVIDIA,
Mojang, Microsoft or the Fabric project.
