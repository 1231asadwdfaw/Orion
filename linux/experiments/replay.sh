#!/usr/bin/env bash
set -eu
cd "$(dirname "$0")/../.."
mkdir -p build/atlas-ab
sed -n '/^    if(g_voxyAtlasImage != VK_NULL_HANDLE \&\&$/,/^    FGDeviceWaitIdle(g_device);$/{ /FGDeviceWaitIdle/!p; }' "${1:-cpp/backend/Lod.cpp}" > build/atlas-ab/atlas-decision.inc
g++ -std=c++20 -Ibuild/atlas-ab linux/experiments/atlas-replay.cpp -o build/atlas-ab/replay
build/atlas-ab/replay
