// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// One integer pixel per stratum. Inverse mapping in the solar writer is exact.
struct SolarFactors {
    vec4 sunNl;
    vec4 shadowPom;
    vec4 diffuseCloud;
    vec3 finalSun;
    uint frame;
};
ivec2 factorPixel(uint id, uint seed, ivec2 extent) {
    uint h = (seed*747796405u + id*2891336453u)^0xa6510c3bu;
    h = ((h >> ((h >> 28u)+4u))^h)*277803737u;
    h ^= h >> 22u;
    ivec2 cell=ivec2(id&127u,id>>7u), grid=ivec2(128,64);
    ivec2 lo=cell*extent/grid, hi=(cell+1)*extent/grid;
    return lo+ivec2(h&65535u,h>>16u)*(hi-lo)/65536;
}
