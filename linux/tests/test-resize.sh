#!/bin/bash
set -eu
cd "$(dirname "$0")/../.."
jdk=${ORION_JDK:-/usr/lib/jvm/java-25-openjdk}
g++ -Icpp/linux/nrd -O2 -march=native -std=c++20 -Icpp/backend -Icpp/external/bc7enc -I"$jdk/include" -I"$jdk/include/linux" \
    linux/tests/resize.cpp -Lbuild/linux -lrtx_backend -lvulkan -Wl,-rpath,'$ORIGIN' -o build/linux/resize-test
build/linux/resize-test
