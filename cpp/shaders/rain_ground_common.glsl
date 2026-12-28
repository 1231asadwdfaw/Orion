// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// std430 layout matches kRainGroundBytes. Grid origin snaps to whole blocks.
layout(std430, set = 0, binding = 38)
#ifndef RAIN_GROUND_UPDATE
readonly
#endif
buffer RainGround {
    vec4 feet[2];    // xyz, vertical speed in blocks/tick
    vec4 impact[2];  // xyz, seconds since landing
    float floorY[1024];
    uvec2 field[32768]; // two banks of packed velocity.xy, concentration, lift
} rg;

vec2 rainOrigin(int bank) { return floor(rg.feet[bank].xz) - 16.0; }
float rainFloor(ivec2 p) {
    p = clamp(p, ivec2(0), ivec2(31));
    return rg.floorY[p.x + 32*p.y];
}
vec4 rainCell(int bank, ivec2 p) {
    p = clamp(p, ivec2(0), ivec2(127));
    uvec2 v = rg.field[bank*16384 + p.x + 128*p.y];
    return vec4(unpackHalf2x16(v.x), unpackHalf2x16(v.y));
}
vec4 rainSample(int bank, vec2 grid) {
    vec2 f = fract(grid);
    ivec2 p = ivec2(floor(grid));
    return mix(mix(rainCell(bank,p), rainCell(bank,p+ivec2(1,0)), f.x),
               mix(rainCell(bank,p+ivec2(0,1)), rainCell(bank,p+ivec2(1)), f.x), f.y);
}
