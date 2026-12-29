#!/bin/bash
set -eu
cd "$(dirname "$0")/../.."
jdk=${ORION_JDK:-/usr/lib/jvm/java-25-openjdk}
cp="build/libs/orion-linux.jar:$(cat build/classpath):$HOME/.minecraft/libraries/org/lwjgl/lwjgl/3.4.3/lwjgl-3.4.3-natives-linux.jar"
mkdir -p build/nrd-tests
"$jdk/bin/javac" -proc:none --release 25 -cp "$cp" -d build/nrd-tests linux/tests/Fsr4FeaturesTest.java
"$jdk/bin/java" --enable-native-access=ALL-UNNAMED -cp "build/nrd-tests:$cp" com.example.vulkan.Fsr4FeaturesTest
