// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// The lower 96x96 texels of the 256x256 shadow alpha channel store
// transmittance for parallel solar rays indexed at world height 64.
const int LOD_CLOUD_SIZE = 96;
const float LOD_CLOUD_PITCH = 128.0;
const float LOD_CLOUD_PLANE = 64.0;
// Same alpha atlas, adjacent 48x48 tile. The central 16x16 cells are
// outside every outer bilinear footprint, even at a half-pitch rebase.
const int LOD_OUTER_SIZE=48;
const float LOD_OUTER_PITCH=448.0;
const ivec2 LOD_OUTER_TILE=ivec2(LOD_CLOUD_SIZE,0);
const float LOD_SHAFT_END=8192.0;
vec2 lodOuterCenter(vec2 eyeXZ)
{
    return floor(eyeXZ/LOD_OUTER_PITCH+0.5)*LOD_OUTER_PITCH;
}
vec2 lodCloudCenter(vec2 eyeXZ)
{
    return floor(eyeXZ/LOD_CLOUD_PITCH+0.5)*LOD_CLOUD_PITCH;
}
bool lodCloudActive(float sunY)
{
    return sunY>0.02 && abs(cam.weatherParams.z-1.0)<0.25 &&
           cam.cloudParams1.w>=0.5 && cam.cloudParams7.x>=0.5 &&
           cam.godRayParams0.x>=0.5 && cam.godRayParams0.w>0.001 &&
           cam.cloudProfileParams.w>0.001 && cam.waterSimState.w==0u;
}
