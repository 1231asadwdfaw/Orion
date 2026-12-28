// Copyright (c) 2026 yani-neko7 (Orion contributors)
// SPDX-License-Identifier: Apache-2.0
// GlassLightGuide reserves class 2 tags 24..29 for RGB555-filtered caps.
// No extra reads in candidate ranking. Only resolve a selected light, and
// skip full-power lamps: the shortest guide gives round(15 * 28 / 40) = 11.
bool filteredGuideTip(uint word)
{
    uint tag = word >> 27u;
    return (word & 3u) == 2u && tag >= 24u && tag <= 29u;
}

vec3 guideFilter(uint word)
{
    if(!filteredGuideTip(word)) return vec3(1.0);
    return vec3((uvec3(word) >> uvec3(11,16,21)) & 31u) / 31.0;
}
