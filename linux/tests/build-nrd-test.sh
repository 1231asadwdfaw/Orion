#!/bin/bash
set -eu
cd "$(dirname "$0")/../.."
jdk=${ORION_JDK:-/usr/lib/jvm/java-25-openjdk}
cp="build/libs/orion-linux.jar:$(cat build/classpath)"
mkdir -p build/nrd-tests build/linux/shaders
glslangValidator --quiet -V --target-env vulkan1.2 -Icpp/shaders \
  -o build/linux/shaders/night-test.comp.spv linux/tests/night.comp
spirv-val --target-env vulkan1.2 build/linux/shaders/night-test.comp.spv
glslangValidator --quiet -V --target-env vulkan1.2 -Icpp/shaders \
    -o build/linux/shaders/hdr-test.comp.spv linux/tests/hdr-test.comp
spirv-val --target-env vulkan1.2 build/linux/shaders/hdr-test.comp.spv
"$jdk/bin/javac" --release 25 -proc:none -cp "$cp" -d build/nrd-tests linux/tests/NrdSettingsTest.java
"$jdk/bin/java" --enable-native-access=ALL-UNNAMED -cp "build/nrd-tests:$cp" com.example.vulkan.NrdSettingsTest
g++ -Icpp/linux/nrd -O2 -march=native -std=c++20 -Icpp/backend -Icpp/external/bc7enc -I"$jdk/include" -I"$jdk/include/linux" \
    linux/tests/nrd.cpp -Lbuild/linux -lrtx_backend -lvulkan -Wl,-rpath,'$ORIGIN' -o build/linux/nrd-test
