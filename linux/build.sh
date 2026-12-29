#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
export JAVA_HOME=${ORION_JDK:-/usr/lib/jvm/java-25-openjdk}
mkdir -p build/libs build/shader-override
rt="${ORION_RT_ROOT:-$PWD/../../RT}"
nrd="$rt/src/main/resources/rtest/natives/linux-x86_64/libprime_nrd.so"
test -s "$nrd" || { echo "Set ORION_RT_ROOT to your RTest checkout for libprime_nrd.so" >&2; exit 1; }
# Local RTest source archive. Never generate files in the source project.
fsr=""
archive="$rt/FSR-4.1.1-linux-main.zip"
if [[ -f "$archive" && ${ORION_BUILD_FSR4:-1} != 0 ]]; then
    echo "35314b728f005ff4c97599aebc985b63fef8f0ae44ea29387b93c22458fc197e  $archive" | sha256sum --check
    fsr="$PWD/build/FSR-4.1.1-linux-main"
    unzip -qo "$archive" '*/src/*' '*/assets/*' '*/LICENSE' '*/NOTICE.md' '*/notices/*' -d build
fi
cmake -S cpp -B build/linux -G Ninja -DCMAKE_BUILD_TYPE=Release -DFSR411_SOURCE="$fsr"
cmake --build build/linux --parallel 6
cargo build --locked --offline --release --manifest-path rust/orion-farfield/Cargo.toml --target-dir "$PWD/build/rust"
if [[ ${1:-} != --quick ]]; then python3 linux/shaders.py . build/shader-override; fi
test -s build/shader-override/rt_test_k1.rgen.spv
glslangValidator --quiet -V --target-env vulkan1.2 -DORION_PRIME_NRD=1 -Icpp/shaders \
    -o build/shader-override/prime_prepare.comp.spv cpp/shaders/nrd_prepare.comp
glslangValidator --quiet -V --target-env vulkan1.2 -DORION_PRIME_NRD=1 -Icpp/shaders \
    -o build/shader-override/nrd_composite.comp.spv cpp/shaders/nrd_composite.comp
glslangValidator --quiet -V --target-env vulkan1.2 -DORION_PRIME_NRD=1 -DPRIME_COVERAGE=1 -Icpp/shaders \
    -o build/shader-override/prime_coverage.comp.spv cpp/shaders/nrd_prepare.comp
glslangValidator --quiet -V --target-env vulkan1.2 -DORION_PRIME_NRD=1 -Icpp/shaders \
    -o build/shader-override/lod_neural_infer.comp.spv cpp/shaders/lod_neural_infer.comp
glslangValidator --quiet -V --target-env vulkan1.2 -DORION_PRIME_NRD=1 -Icpp/shaders \
    -o build/shader-override/orion_lod_night_rt.comp.spv cpp/shaders/orion_lod_night_rt.comp
for spv in prime_prepare prime_coverage nrd_composite lod_neural_infer orion_lod_night_rt; do
    spirv-val --target-env vulkan1.2 "build/shader-override/$spv.comp.spv"
done
mkdir -p build/linux/shaders
cp build/shader-override/{prime_prepare,prime_coverage,nrd_composite}.comp.spv build/linux/shaders/
for shader in rr_display_post orion_hdr_present; do
    glslangValidator --quiet -V --target-env vulkan1.2 -DORION_HDR_UI=1 -Icpp/shaders \
        -o "build/shader-override/$shader.comp.spv" "cpp/shaders/$shader.comp"
    spirv-val --target-env vulkan1.2 "build/shader-override/$shader.comp.spv"
    cp "build/shader-override/$shader.comp.spv" build/linux/shaders/
done
cp "$nrd" build/linux/
python3 linux/classpath.py
out=$(mktemp -d "$PWD/build/stage.XXXXXXXX")
mkdir -p "$out/natives/linux-x86_64"
mkdir -p "$out/META-INF/licenses/rtest"
cp "$rt"/third_party/{NRD-LICENSE,PRIME-LICENSE,PRIME-LICENSE-EXCEPTIONS}.txt "$out/META-INF/licenses/rtest/"
cp "$rt/LICENSE" "$out/META-INF/licenses/rtest/LICENSE"
cp build/linux/libprime_nrd.so build/linux/librtx_backend.so build/rust/release/liborion_farfield.so "$out/natives/linux-x86_64/"
find src/main/java -name '*.java' >build/main.list
find src/client/java -name '*.java' >build/client.list
for list in main client; do
 "$JAVA_HOME/bin/javac" --release 25 -proc:none -implicit:none -encoding UTF-8 -cp "$out:$(cat build/classpath)" -d "$out" "@build/$list.list"
done
for f in src/main/resources/* src/client/resources/*; do
 if [[ ${f##*/} != natives ]]; then cp -r "$f" "$out/"; fi
done
if [[ -f "$out/assets/orion/sounds/end/CREDITS.txt" ]]; then
 mv "$out/assets/orion/sounds/end/CREDITS.txt" "$out/END_SOUND_CREDITS.txt"
fi
cp build/shader-override/*.spv "$out/shaders/"
if [[ -n "$fsr" ]]; then
    # NativeVulkan extracts nested shader directories next to the backend.
    mkdir -p "$out/META-INF/licenses/fsr411" "$out/shaders/fsr411"
    cp -r "$fsr"/{LICENSE,NOTICE.md,notices,src} "$out/META-INF/licenses/fsr411/"
    cp -r "$fsr/assets/." "$out/shaders/fsr411/"
    mkdir -p build/linux/shaders/fsr411
    cp -r "$fsr/assets/." build/linux/shaders/fsr411/
fi
sed -i 's/${version}/0.69.0-linux.1/g' "$out/fabric.mod.json"
cp LICENSE THIRD_PARTY_NOTICES.md "$out/"
"$JAVA_HOME/bin/jar" --create --file build/libs/orion-linux.jar -C "$out" .
echo "Built $PWD/build/libs/orion-linux.jar"
